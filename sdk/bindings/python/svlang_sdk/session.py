"""High-level context-managed Python facade over the frozen svlang C11 ABI v1.2."""

from __future__ import annotations

import ctypes
import json
import os
from enum import IntEnum, IntFlag
from typing import Any, Optional, TypeVar, Union

from ._ffi import (
    SVSDK_ANALYSIS_ALL,
    SVSDK_ANALYSIS_ALLOW_INITIAL_OVERLAY,
    SVSDK_ANALYSIS_ASSERTION_AND_COMPARE,
    SVSDK_ANALYSIS_CASE_DECISION,
    SVSDK_ANALYSIS_DRIVER_TRACKING,
    SVSDK_ANALYSIS_FOUR_STATE_CASE_COVERAGE,
    SVSDK_ANALYSIS_LATCH_AND_DATAFLOW,
    SVSDK_DURABILITY_HIGH,
    SVSDK_DURABILITY_LOW,
    SVSDK_DURABILITY_MEDIUM,
    SVSDK_ERR_CANCELLED,
    SVSDK_ERR_CONFLICT,
    SVSDK_ERR_ELAB,
    SVSDK_ERR_INTERNAL,
    SVSDK_ERR_INVALID_ARG,
    SVSDK_ERR_NOT_FOUND,
    SVSDK_ERR_PARSE,
    SVSDK_OK,
    ArrowArray,
    ArrowSchema,
    get_lib,
)
from .arrow import ArrowEntityTable, alloc_arrow_pair, free_raw_arrow_pair

PathLike = Union[str, os.PathLike[str]]
_HandleT = TypeVar("_HandleT", bound="_ManagedHandle")


class StatusCode(IntEnum):
    """Frozen C ABI v1.2 status codes (``enum svsdk_status_code``)."""

    OK = SVSDK_OK
    INVALID_ARG = SVSDK_ERR_INVALID_ARG
    CANCELLED = SVSDK_ERR_CANCELLED
    PARSE = SVSDK_ERR_PARSE
    ELAB = SVSDK_ERR_ELAB
    NOT_FOUND = SVSDK_ERR_NOT_FOUND
    CONFLICT = SVSDK_ERR_CONFLICT
    INTERNAL = SVSDK_ERR_INTERNAL


class Durability(IntEnum):
    """Incremental cache durability tier (``enum svsdk_durability_tier``)."""

    LOW = SVSDK_DURABILITY_LOW
    MEDIUM = SVSDK_DURABILITY_MEDIUM
    HIGH = SVSDK_DURABILITY_HIGH


class AnalysisFlags(IntFlag):
    """IEEE 1800-2023 static analysis pass bitmask (``enum svsdk_analysis_flag``)."""

    ALL = SVSDK_ANALYSIS_ALL
    DRIVER_TRACKING = SVSDK_ANALYSIS_DRIVER_TRACKING
    LATCH_AND_DATAFLOW = SVSDK_ANALYSIS_LATCH_AND_DATAFLOW
    CASE_DECISION = SVSDK_ANALYSIS_CASE_DECISION
    ASSERTION_AND_COMPARE = SVSDK_ANALYSIS_ASSERTION_AND_COMPARE
    FOUR_STATE_CASE_COVERAGE = SVSDK_ANALYSIS_FOUR_STATE_CASE_COVERAGE
    ALLOW_INITIAL_OVERLAY = SVSDK_ANALYSIS_ALLOW_INITIAL_OVERLAY


class SdkError(RuntimeError):
    """Error raised when a frozen C ABI call returns a non-``SVSDK_OK`` status."""

    def __init__(self, code: int, message: str = "") -> None:
        """Initialize an SDK error with its numeric status code and message.

        Args:
            code: Numeric ``svsdk_status_code`` value.
            message: Optional human-readable diagnostic message.

        """
        self.code: int = int(code)
        self.message: str = message
        text = (
            f"[svsdk error {self.code}] {message}"
            if message
            else f"[svsdk error {self.code}]"
        )
        super().__init__(text)


def _encode_utf8(value: str) -> bytes:
    """Encode a Python string to UTF-8 bytes for C ABI calls.

    Args:
        value: Input string to encode.

    Returns:
        UTF-8 encoded byte string.

    """
    return value.encode("utf-8")


def _encode_path(path: PathLike) -> bytes:
    """Encode a filesystem path using the platform filesystem encoding.

    Args:
        path: String or ``os.PathLike`` filesystem path.

    Returns:
        Encoded path bytes suitable for C ``const char*`` parameters.

    """
    return os.fsencode(path)


def _check_status(
    lib: ctypes.CDLL,
    status: int,
    err_ptr: ctypes.c_void_p,
    fallback_message: str = "",
) -> None:
    """Validate a C ABI return status and release any associated error handle.

    Clears ``err_ptr.value`` immediately after reading it so callers cannot
    accidentally double-free the native error object.

    Args:
        lib: Loaded ``libsvlang_sdk_c`` library handle.
        status: Numeric status code returned by the C ABI function.
        err_ptr: Output ``c_void_p`` populated with a native error handle.
        fallback_message: Fallback message used if ``err_ptr`` has no text.

    Raises:
        SdkError: If ``status != SVSDK_OK``.

    """
    err_addr = err_ptr.value
    err_ptr.value = None
    if status == SVSDK_OK:
        if err_addr:
            lib.svsdk_error_destroy(err_addr)
        return

    code = int(status)
    message = ""
    if err_addr:
        try:
            code = int(lib.svsdk_error_code(err_addr))
            raw_msg = lib.svsdk_error_message(err_addr)
            if raw_msg:
                message = raw_msg.decode("utf-8", errors="replace")
        finally:
            lib.svsdk_error_destroy(err_addr)
    if not message:
        message = fallback_message
    raise SdkError(code, message)


def _take_cstring(lib: ctypes.CDLL, str_ptr: ctypes.c_void_p) -> str:
    """Copy a heap-allocated C string into Python and destroy the native buffer.

    Args:
        lib: Loaded ``libsvlang_sdk_c`` library handle.
        str_ptr: Output ``c_void_p`` holding an owned native UTF-8 string.

    Returns:
        Decoded Python string (empty if ``str_ptr`` is null).

    """
    addr = str_ptr.value
    str_ptr.value = None
    if not addr:
        return ""
    try:
        return ctypes.string_at(addr).decode("utf-8")
    finally:
        lib.svsdk_string_destroy(addr)


def _take_json(lib: ctypes.CDLL, str_ptr: ctypes.c_void_p) -> dict[str, Any]:
    """Consume a native JSON string handle and parse it into a dictionary.

    Args:
        lib: Loaded ``libsvlang_sdk_c`` library handle.
        str_ptr: Output ``c_void_p`` holding an owned native JSON string.

    Returns:
        Parsed JSON object dictionary, or an empty dict if the string is empty.

    """
    raw = _take_cstring(lib, str_ptr)
    if not raw:
        return {}
    return json.loads(raw)


def _take_json_or_raise(
    lib: ctypes.CDLL,
    status: int,
    out_json: ctypes.c_void_p,
    out_err: ctypes.c_void_p,
    *,
    fallback_json_as_error: bool = False,
) -> dict[str, Any]:
    """Check status, free native buffers on failure, or return parsed JSON.

    Args:
        lib: Loaded ``libsvlang_sdk_c`` library handle.
        status: Numeric status code returned by the C ABI function.
        out_json: Output ``c_void_p`` holding an owned native JSON string.
        out_err: Output ``c_void_p`` holding an optional native error handle.
        fallback_json_as_error: When ``True``, use ``out_json`` text as the
            ``SdkError`` message if ``out_err`` carries no message.

    Returns:
        Parsed JSON object dictionary when ``status == SVSDK_OK``.

    Raises:
        SdkError: If ``status != SVSDK_OK``.

    """
    if status != SVSDK_OK:
        fallback = ""
        if fallback_json_as_error:
            fallback = _take_cstring(lib, out_json)
        elif out_json.value:
            json_addr = out_json.value
            out_json.value = None
            lib.svsdk_string_destroy(json_addr)
        _check_status(lib, status, out_err, fallback_message=fallback)
    _check_status(lib, status, out_err)
    return _take_json(lib, out_json)


# ---------------------------------------------------------------------------
# Top-Level Helpers
# ---------------------------------------------------------------------------


def abi_version() -> tuple[int, int]:
    """Return the loaded C ABI ``(major, minor)`` version tuple.

    Returns:
        Two-element tuple ``(major, minor)`` reported by ``svsdk_abi_version``.

    """
    lib = get_lib()
    major = ctypes.c_uint32(0)
    minor = ctypes.c_uint32(0)
    lib.svsdk_abi_version(ctypes.byref(major), ctypes.byref(minor))
    return (int(major.value), int(minor.value))


def inspect_svdb(path: PathLike) -> dict[str, Any]:
    """Inspect a ``.svdb`` snapshot file without loading the full graph.

    Args:
        path: Filesystem path to the ``.svdb`` snapshot file.

    Returns:
        Parsed JSON metadata dictionary describing the snapshot header.

    Raises:
        SdkError: If the file cannot be read or is not a valid ``.svdb``.

    """
    lib = get_lib()
    out_json = ctypes.c_void_p()
    out_err = ctypes.c_void_p()
    st = lib.svsdk_svdb_inspect_json(
        _encode_path(path), ctypes.byref(out_json), ctypes.byref(out_err)
    )
    return _take_json_or_raise(lib, st, out_json, out_err)


# ---------------------------------------------------------------------------
# Base Managed Handle
# ---------------------------------------------------------------------------


class _ManagedHandle:
    """Common context-managed and GC-safe lifecycle over opaque C pointers."""

    def __init__(self, handle: int, lib: ctypes.CDLL, destroy_fn: Any) -> None:
        """Wrap an owned native handle with its destructor callback.

        Args:
            handle: Non-zero native pointer address.
            lib: Loaded ``libsvlang_sdk_c`` library handle.
            destroy_fn: C ABI destructor callable accepting ``handle``.

        """
        self._handle: Optional[int] = int(handle) if handle else None
        self._lib = lib
        self._destroy_fn = destroy_fn

    def _require_handle(self) -> int:
        """Return the live native handle or raise if closed.

        Returns:
            Non-zero native handle integer.

        Raises:
            RuntimeError: If this handle has already been closed.

        """
        if self._handle is None:
            raise RuntimeError(f"{type(self).__name__} handle is closed")
        return self._handle

    @property
    def is_closed(self) -> bool:
        """Return ``True`` if the underlying native handle has been released."""
        return self._handle is None

    def close(self) -> None:
        """Release the underlying native handle; safe to call multiple times."""
        handle = self._handle
        if handle is not None:
            self._handle = None
            self._destroy_fn(handle)

    def __enter__(self: _HandleT) -> _HandleT:
        """Enter context manager after validating the handle is open."""
        self._require_handle()
        return self

    def __exit__(self, exc_type: Any, exc: Any, tb: Any) -> None:
        """Exit context manager and release the native handle."""
        self.close()

    def __del__(self) -> None:
        """Release the native handle on garbage collection."""
        try:
            self.close()
        except Exception:
            pass


# ---------------------------------------------------------------------------
# Design Graph
# ---------------------------------------------------------------------------


class Graph(_ManagedHandle):
    """Multi-domain elaborated ``DesignGraph`` (SV + RTL netlist + UPF + SystemC)."""

    def __init__(self, handle: int, lib: Optional[ctypes.CDLL] = None) -> None:
        """Wrap an owned native ``svsdk_graph_t*`` handle.

        Args:
            handle: Native graph handle address.
            lib: Optional pre-loaded ``libsvlang_sdk_c`` library handle.

        """
        resolved = lib or get_lib()
        super().__init__(handle, resolved, resolved.svsdk_graph_destroy)

    @property
    def entity_count(self) -> int:
        """Return the total number of entities in the design graph."""
        return int(self._lib.svsdk_graph_entity_count(self._require_handle()))

    def find_entity(self, path: str) -> Optional[int]:
        """Look up an entity's numeric ID by canonical hierarchical path.

        Args:
            path: Canonical hierarchical path (for example ``"/top/u_a"``).

        Returns:
            Numeric entity ID, or ``None`` if no entity matches ``path``.

        Raises:
            SdkError: If the lookup fails with an error other than not found.

        """
        out_id = ctypes.c_uint32(0)
        st = self._lib.svsdk_graph_find_entity(
            self._require_handle(), _encode_utf8(path), ctypes.byref(out_id)
        )
        if st == SVSDK_OK:
            return int(out_id.value)
        if st == SVSDK_ERR_NOT_FOUND:
            return None
        raise SdkError(st, f"svsdk_graph_find_entity failed for '{path}'")

    def export_entities(
        self, max_entities: int = 256, budget_bytes: int = 65536
    ) -> dict[str, Any]:
        """Export bounded entity summaries as a parsed JSON dictionary.

        Args:
            max_entities: Maximum number of entities to include.
            budget_bytes: Maximum serialized JSON byte budget.

        Returns:
            Parsed JSON dictionary containing exported entities.

        Raises:
            SdkError: If the C ABI export call fails.

        """
        out_json = ctypes.c_void_p()
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_graph_export_entities_json(
            self._require_handle(),
            int(max_entities),
            int(budget_bytes),
            ctypes.byref(out_json),
            ctypes.byref(out_err),
        )
        return _take_json_or_raise(self._lib, st, out_json, out_err)

    def fanin_cone(
        self,
        entity_id: int,
        max_depth: int = 8,
        max_nodes: int = 256,
        budget_bytes: int = 65536,
    ) -> dict[str, Any]:
        """Compute a bounded structural fanin cone around ``entity_id``.

        Args:
            entity_id: Target entity numeric ID.
            max_depth: Maximum traversal depth.
            max_nodes: Maximum number of cone nodes to return.
            budget_bytes: Maximum serialized JSON byte budget.

        Returns:
            Parsed JSON dictionary describing the fanin cone.

        Raises:
            SdkError: If ``entity_id`` does not exist or traversal fails.

        """
        out_json = ctypes.c_void_p()
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_graph_fanin_cone_json(
            self._require_handle(),
            int(entity_id),
            int(max_depth),
            int(max_nodes),
            int(budget_bytes),
            ctypes.byref(out_json),
            ctypes.byref(out_err),
        )
        return _take_json_or_raise(self._lib, st, out_json, out_err)

    def explain_overlay(
        self, entity_id: int, schema: str, prop: str
    ) -> dict[str, Any]:
        """Explain provenance of an overlay property on ``entity_id``.

        Args:
            entity_id: Target entity numeric ID.
            schema: Overlay schema identifier.
            prop: Property name within ``schema``.

        Returns:
            Parsed JSON dictionary describing overlay provenance.

        Raises:
            SdkError: If the query fails.

        """
        out_json = ctypes.c_void_p()
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_graph_explain_overlay_json(
            self._require_handle(),
            int(entity_id),
            _encode_utf8(schema),
            _encode_utf8(prop),
            ctypes.byref(out_json),
            ctypes.byref(out_err),
        )
        return _take_json_or_raise(self._lib, st, out_json, out_err)

    def apply_overlay_str(
        self,
        entity_id: int,
        layer_name: str,
        schema: str,
        prop: str,
        value: str,
    ) -> None:
        """Apply a string overlay opinion onto ``entity_id`` in ``layer_name``.

        Args:
            entity_id: Target entity numeric ID.
            layer_name: Overlay layer identifier.
            schema: Overlay schema identifier.
            prop: Property name within ``schema``.
            value: String property value to attach.

        Raises:
            SdkError: If applying the overlay fails.

        """
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_graph_apply_overlay_str(
            self._require_handle(),
            int(entity_id),
            _encode_utf8(layer_name),
            _encode_utf8(schema),
            _encode_utf8(prop),
            _encode_utf8(value),
            ctypes.byref(out_err),
        )
        _check_status(self._lib, st, out_err)

    def power_crossings(self) -> dict[str, Any]:
        """Analyze inter-domain UPF power crossings across the graph.

        Returns:
            Parsed JSON dictionary summarizing detected power crossings.

        Raises:
            SdkError: If power crossing analysis fails.

        """
        out_json = ctypes.c_void_p()
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_graph_power_crossings_json(
            self._require_handle(), ctypes.byref(out_json), ctypes.byref(out_err)
        )
        return _take_json_or_raise(self._lib, st, out_json, out_err)

    def load_upf(self, upf_text: str) -> None:
        """Parse IEEE 1801 UPF power intent text and apply it as a graph overlay.

        Args:
            upf_text: UPF source text.

        Raises:
            SdkError: If UPF parsing or overlay application fails.

        """
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_graph_load_upf(
            self._require_handle(), _encode_utf8(upf_text), ctypes.byref(out_err)
        )
        _check_status(self._lib, st, out_err)

    def load_cpf(self, cpf_text: str) -> None:
        """Parse CPF power intent text and apply it as a graph overlay.

        Args:
            cpf_text: CPF source text.

        Raises:
            SdkError: If CPF parsing or overlay application fails.

        """
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_graph_load_cpf(
            self._require_handle(), _encode_utf8(cpf_text), ctypes.byref(out_err)
        )
        _check_status(self._lib, st, out_err)

    def load_sdc(
        self, sdc_text: str, mode_name: Optional[str] = None
    ) -> None:
        """Parse SDC timing constraint text and apply it under ``mode_name``.

        Args:
            sdc_text: SDC constraint text.
            mode_name: Optional timing mode name (defaults to native default mode).

        Raises:
            SdkError: If SDC parsing or overlay application fails.

        """
        out_err = ctypes.c_void_p()
        mode_arg = _encode_utf8(mode_name) if mode_name is not None else None
        st = self._lib.svsdk_graph_load_sdc(
            self._require_handle(),
            _encode_utf8(sdc_text),
            mode_arg,
            ctypes.byref(out_err),
        )
        _check_status(self._lib, st, out_err)

    def load_rdl(self, rdl_text: str) -> None:
        """Parse SystemRDL 2.0 register description text and ingest into the graph.

        Args:
            rdl_text: SystemRDL 2.0 source text.

        Raises:
            SdkError: If SystemRDL parsing or ingestion fails.

        """
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_graph_load_rdl(
            self._require_handle(), _encode_utf8(rdl_text), ctypes.byref(out_err)
        )
        _check_status(self._lib, st, out_err)

    def load_ipxact(self, xml_text: str) -> None:
        """Parse IEEE 1685 IP-XACT XML register description into the graph.

        Args:
            xml_text: IP-XACT XML document text.

        Raises:
            SdkError: If IP-XACT parsing or ingestion fails.

        """
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_graph_load_ipxact(
            self._require_handle(), _encode_utf8(xml_text), ctypes.byref(out_err)
        )
        _check_status(self._lib, st, out_err)

    def validate_multi_domain(self) -> dict[str, Any]:
        """Run unified multi-domain validation across RTL, UPF/CPF, SDC, and RDL.

        Returns:
            Parsed JSON dictionary containing validation status and findings.

        Raises:
            SdkError: If multi-domain validation fails.

        """
        out_json = ctypes.c_void_p()
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_graph_validate_multi_domain_json(
            self._require_handle(), ctypes.byref(out_json), ctypes.byref(out_err)
        )
        return _take_json_or_raise(self._lib, st, out_json, out_err)

    def entities_arrow(self) -> ArrowEntityTable:
        """Export the entity table via the zero-copy Apache Arrow C Data Interface.

        The returned :class:`ArrowEntityTable` implements the official Apache
        Arrow PyCapsule Interface (``__arrow_c_schema__`` and
        ``__arrow_c_array__``), so it can be passed directly to
        ``pyarrow.array(graph.entities_arrow())``.

        Returns:
            Owning :class:`ArrowEntityTable` wrapping the exported StructArray.

        Raises:
            SdkError: If the native Arrow export fails.
            MemoryError: If allocating the Arrow C structs fails.

        """
        handle = self._require_handle()
        schema_ptr, array_ptr = alloc_arrow_pair()
        out_err = ctypes.c_void_p()
        try:
            st = self._lib.svsdk_graph_export_entities_arrow(
                handle,
                ctypes.cast(schema_ptr, ctypes.POINTER(ArrowSchema)),
                ctypes.cast(array_ptr, ctypes.POINTER(ArrowArray)),
                ctypes.byref(out_err),
            )
            _check_status(self._lib, st, out_err)
            return ArrowEntityTable(schema_ptr, array_ptr)
        except Exception:
            free_raw_arrow_pair(schema_ptr, array_ptr)
            err_addr = out_err.value
            if err_addr:
                out_err.value = None
                self._lib.svsdk_error_destroy(err_addr)
            raise

    def save_svdb(self, path: PathLike) -> None:
        """Persist this graph as an immutable ``.svdb`` binary snapshot.

        Args:
            path: Destination filesystem path for the ``.svdb`` file.

        Raises:
            SdkError: If saving the snapshot fails.

        """
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_graph_save_svdb(
            self._require_handle(), _encode_path(path), ctypes.byref(out_err)
        )
        _check_status(self._lib, st, out_err)

    @classmethod
    def load_svdb(cls, path: PathLike) -> Graph:
        """Load an immutable ``.svdb`` binary snapshot into a new :class:`Graph`.

        Args:
            path: Filesystem path to an existing ``.svdb`` file.

        Returns:
            Newly loaded :class:`Graph` instance.

        Raises:
            SdkError: If loading fails or returns a null handle.

        """
        lib = get_lib()
        out_graph = ctypes.c_void_p()
        out_err = ctypes.c_void_p()
        st = lib.svsdk_graph_load_svdb(
            _encode_path(path), ctypes.byref(out_graph), ctypes.byref(out_err)
        )
        _check_status(lib, st, out_err)
        if not out_graph.value:
            raise SdkError(
                SVSDK_ERR_INTERNAL,
                "svsdk_graph_load_svdb returned null handle",
            )
        return cls(int(out_graph.value), lib=lib)

    @staticmethod
    def inspect_svdb(path: PathLike) -> dict[str, Any]:
        """Inspect a ``.svdb`` file header/summary without loading the full graph.

        Args:
            path: Filesystem path to the ``.svdb`` file.

        Returns:
            Parsed JSON metadata dictionary.

        Raises:
            SdkError: If inspecting the snapshot fails.

        """
        return inspect_svdb(path)


# ---------------------------------------------------------------------------
# Immutable Cancellable Snapshot
# ---------------------------------------------------------------------------


class Snapshot(_ManagedHandle):
    """Immutable, cooperatively cancellable VFS snapshot taken from a :class:`Host`."""

    def __init__(self, handle: int, lib: Optional[ctypes.CDLL] = None) -> None:
        """Wrap an owned native ``svsdk_snapshot_t*`` handle.

        Args:
            handle: Native snapshot handle address.
            lib: Optional pre-loaded ``libsvlang_sdk_c`` library handle.

        """
        resolved = lib or get_lib()
        super().__init__(handle, resolved, resolved.svsdk_snapshot_destroy)

    @property
    def revision(self) -> int:
        """Return the host VFS revision captured by this snapshot."""
        return int(self._lib.svsdk_snapshot_revision(self._require_handle()))

    @property
    def is_cancelled(self) -> bool:
        """Return ``True`` if a subsequent host write superseded this snapshot."""
        return bool(self._lib.svsdk_snapshot_is_cancelled(self._require_handle()))

    def build_graph(self, top_module: Optional[str] = None) -> Graph:
        """Elaborate all SV, UPF, and SystemC sources in this snapshot.

        Args:
            top_module: Optional top-level module name to elaborate.

        Returns:
            Newly elaborated :class:`Graph` handle.

        Raises:
            SdkError: If elaboration fails, is cancelled, or returns null.

        """
        out_graph = ctypes.c_void_p()
        out_err = ctypes.c_void_p()
        top_arg = _encode_utf8(top_module) if top_module is not None else None
        st = self._lib.svsdk_snapshot_build_graph(
            self._require_handle(),
            top_arg,
            ctypes.byref(out_graph),
            ctypes.byref(out_err),
        )
        _check_status(self._lib, st, out_err)
        if not out_graph.value:
            raise SdkError(
                SVSDK_ERR_INTERNAL,
                "svsdk_snapshot_build_graph returned null handle",
            )
        return Graph(int(out_graph.value), lib=self._lib)

    def lint_file(self, path: str) -> dict[str, Any]:
        """Run the built-in static linter on ``path`` in this snapshot.

        Args:
            path: Virtual file path previously registered on the host.

        Returns:
            Parsed JSON dictionary containing lint findings.

        Raises:
            SdkError: If the file is missing, cancelled, or linting fails.

        """
        out_json = ctypes.c_void_p()
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_snapshot_lint_file_json(
            self._require_handle(),
            _encode_utf8(path),
            ctypes.byref(out_json),
            ctypes.byref(out_err),
        )
        return _take_json_or_raise(self._lib, st, out_json, out_err)

    def run_analysis(
        self,
        top_module: Optional[str] = None,
        flags: Union[AnalysisFlags, int] = AnalysisFlags.ALL,
        worker_count: int = 0,
    ) -> dict[str, Any]:
        """Run IEEE 1800-2023 static analysis on this snapshot.

        Args:
            top_module: Optional top-level module name to analyze.
            flags: Bitmask of :class:`AnalysisFlags` passes to run.
            worker_count: Number of worker threads (0 for automatic).

        Returns:
            Parsed JSON dictionary containing analysis metrics and findings.

        Raises:
            SdkError: If analysis fails or the snapshot was cancelled.

        """
        out_json = ctypes.c_void_p()
        out_err = ctypes.c_void_p()
        top_arg = _encode_utf8(top_module) if top_module is not None else None
        st = self._lib.svsdk_snapshot_run_analysis_json(
            self._require_handle(),
            top_arg,
            int(flags),
            int(worker_count),
            ctypes.byref(out_json),
            ctypes.byref(out_err),
        )
        return _take_json_or_raise(self._lib, st, out_json, out_err)


# ---------------------------------------------------------------------------
# Incremental Analysis Host
# ---------------------------------------------------------------------------


class Host(_ManagedHandle):
    """Mutable incremental VFS host producing immutable :class:`Snapshot` views."""

    def __init__(self) -> None:
        """Create a new incremental analysis host.

        Raises:
            SdkError: If native host allocation returns a null handle.

        """
        lib = get_lib()
        handle = lib.svsdk_host_create()
        if not handle:
            raise SdkError(SVSDK_ERR_INTERNAL, "svsdk_host_create failed")
        super().__init__(int(handle), lib, lib.svsdk_host_destroy)

    @property
    def revision(self) -> int:
        """Return the monotonically increasing host VFS revision number."""
        return int(self._lib.svsdk_host_revision(self._require_handle()))

    def set_file(
        self,
        path: str,
        content: Union[str, bytes],
        durability: Durability = Durability.LOW,
    ) -> None:
        """Insert or update a virtual file; supersedes active snapshots.

        Args:
            path: Virtual file path within the host.
            content: Source file text or raw bytes.
            durability: Cache durability tier for incremental invalidation.

        Raises:
            SdkError: If updating the virtual file fails.

        """
        data = _encode_utf8(content) if isinstance(content, str) else bytes(content)
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_host_set_file(
            self._require_handle(),
            _encode_utf8(path),
            data,
            len(data),
            int(durability),
            ctypes.byref(out_err),
        )
        _check_status(self._lib, st, out_err)

    def remove_file(self, path: str) -> None:
        """Remove a virtual file from the host VFS.

        Args:
            path: Virtual file path to remove.

        Raises:
            SdkError: If removing the file fails.

        """
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_host_remove_file(
            self._require_handle(), _encode_utf8(path), ctypes.byref(out_err)
        )
        _check_status(self._lib, st, out_err)

    def add_include_dir(self, dir_path: PathLike) -> None:
        """Add an include search directory to the host compilation context.

        Args:
            dir_path: Directory path for `` `include `` resolution.

        Raises:
            SdkError: If registering the include directory fails.

        """
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_host_add_include_dir(
            self._require_handle(), _encode_path(dir_path), ctypes.byref(out_err)
        )
        _check_status(self._lib, st, out_err)

    def add_define(self, name: str, value: Optional[str] = None) -> None:
        """Define a preprocessor macro ``name`` (optionally with ``value``).

        Args:
            name: Macro identifier.
            value: Optional macro expansion text.

        Raises:
            SdkError: If defining the macro fails.

        """
        out_err = ctypes.c_void_p()
        val_arg = _encode_utf8(value) if value is not None else None
        st = self._lib.svsdk_host_add_define(
            self._require_handle(),
            _encode_utf8(name),
            val_arg,
            ctypes.byref(out_err),
        )
        _check_status(self._lib, st, out_err)

    def load_filelist(
        self, filelist_path: PathLike, relative_to_filelist: bool = False
    ) -> None:
        """Ingest a ``-f`` / ``-F`` filelist into the host compilation context.

        Args:
            filelist_path: Filesystem path to the filelist.
            relative_to_filelist: When ``True``, resolve relative entries
                against the filelist's parent directory (``-F`` semantics).

        Raises:
            SdkError: If the filelist cannot be read or parsed.

        """
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_host_load_filelist(
            self._require_handle(),
            _encode_path(filelist_path),
            bool(relative_to_filelist),
            ctypes.byref(out_err),
        )
        _check_status(self._lib, st, out_err)

    def take_snapshot(self) -> Snapshot:
        """Capture an immutable, cancellable snapshot at the current revision.

        Returns:
            Newly captured :class:`Snapshot` handle.

        Raises:
            SdkError: If snapshot creation fails or returns null.

        """
        out_snap = ctypes.c_void_p()
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_host_snapshot_take(
            self._require_handle(), ctypes.byref(out_snap), ctypes.byref(out_err)
        )
        _check_status(self._lib, st, out_err)
        if not out_snap.value:
            raise SdkError(
                SVSDK_ERR_INTERNAL,
                "svsdk_host_snapshot_take returned null handle",
            )
        return Snapshot(int(out_snap.value), lib=self._lib)


# ---------------------------------------------------------------------------
# Macro-Aware Transactional AtomicChange
# ---------------------------------------------------------------------------


class AtomicChange(_ManagedHandle):
    """Macro-aware, all-or-nothing multi-file edit transaction."""

    def __init__(self, title: str = "") -> None:
        """Create a new atomic multi-file edit transaction.

        Args:
            title: Optional descriptive title for the edit batch.

        Raises:
            SdkError: If native allocation returns a null handle.

        """
        lib = get_lib()
        handle = lib.svsdk_change_create(_encode_utf8(title))
        if not handle:
            raise SdkError(SVSDK_ERR_INTERNAL, "svsdk_change_create failed")
        super().__init__(int(handle), lib, lib.svsdk_change_destroy)

    def add_edit(
        self,
        path: str,
        byte_offset: int,
        byte_length: int,
        replacement: str,
        unsafe_edit: bool = False,
        rule_id: str = "",
    ) -> None:
        """Append a byte-range replacement edit to this transaction.

        Args:
            path: Target virtual file path.
            byte_offset: Zero-based start byte offset in ``path``.
            byte_length: Number of bytes to replace.
            replacement: UTF-8 replacement text.
            unsafe_edit: Mark edit as potentially behavior-changing.
            rule_id: Optional rule identifier attributing the edit.

        Raises:
            SdkError: If adding the edit fails.

        """
        st = self._lib.svsdk_change_add_edit(
            self._require_handle(),
            _encode_utf8(path),
            int(byte_offset),
            int(byte_length),
            _encode_utf8(replacement),
            bool(unsafe_edit),
            _encode_utf8(rule_id),
        )
        if st != SVSDK_OK:
            raise SdkError(st, "svsdk_change_add_edit failed")

    def preview(
        self,
        snapshot: Snapshot,
        allow_unsafe: bool = False,
        verify_parse: bool = True,
    ) -> dict[str, Any]:
        """Dry-run this change against ``snapshot`` and return diff/conflict JSON.

        Args:
            snapshot: Immutable snapshot to evaluate the edits against.
            allow_unsafe: Allow edits flagged as unsafe.
            verify_parse: Re-parse modified files to reject syntax breaks.

        Returns:
            Parsed JSON dictionary containing preview status and diffs.

        Raises:
            SdkError: If preview evaluation fails.

        """
        out_json = ctypes.c_void_p()
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_change_preview_json(
            self._require_handle(),
            snapshot._require_handle(),
            bool(allow_unsafe),
            bool(verify_parse),
            ctypes.byref(out_json),
            ctypes.byref(out_err),
        )
        return _take_json_or_raise(self._lib, st, out_json, out_err)

    def apply_to_host(
        self,
        host: Host,
        allow_unsafe: bool = False,
        verify_parse: bool = True,
    ) -> dict[str, Any]:
        """Atomically apply this change to ``host`` if conflict-free.

        Args:
            host: Target incremental analysis host to mutate.
            allow_unsafe: Allow edits flagged as unsafe.
            verify_parse: Re-parse modified files before committing.

        Returns:
            Parsed JSON dictionary summarizing the applied transaction.

        Raises:
            SdkError: If conflicts or validation errors reject the transaction.

        """
        out_json = ctypes.c_void_p()
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_change_apply_to_host(
            self._require_handle(),
            host._require_handle(),
            bool(allow_unsafe),
            bool(verify_parse),
            ctypes.byref(out_json),
            ctypes.byref(out_err),
        )
        return _take_json_or_raise(
            self._lib, st, out_json, out_err, fallback_json_as_error=True
        )


# ---------------------------------------------------------------------------
# Microkernel Plugin Registry
# ---------------------------------------------------------------------------


class Registry(_ManagedHandle):
    """Microkernel plugin registry for built-in frontends and graph passes."""

    def __init__(self) -> None:
        """Create a new plugin registry handle.

        Raises:
            SdkError: If native registry allocation returns a null handle.

        """
        lib = get_lib()
        handle = lib.svsdk_registry_create()
        if not handle:
            raise SdkError(SVSDK_ERR_INTERNAL, "svsdk_registry_create failed")
        super().__init__(int(handle), lib, lib.svsdk_registry_destroy)

    def register_builtins(self) -> None:
        """Register all core built-in frontends, overlays, and passes.

        Raises:
            SdkError: If registering built-in plugins fails.

        """
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_registry_register_builtins(
            self._require_handle(), ctypes.byref(out_err)
        )
        _check_status(self._lib, st, out_err)

    def list_plugins(self) -> dict[str, Any]:
        """Return registered plugin manifests as a parsed JSON dictionary.

        Returns:
            Parsed JSON dictionary listing registered plugins.

        Raises:
            SdkError: If listing plugins fails.

        """
        out_json = ctypes.c_void_p()
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_registry_list_json(
            self._require_handle(), ctypes.byref(out_json), ctypes.byref(out_err)
        )
        return _take_json_or_raise(self._lib, st, out_json, out_err)

    def run_passes(self, graph: Graph) -> None:
        """Execute all registered graph passes on ``graph``.

        Args:
            graph: Target elaborated :class:`Graph` instance.

        Raises:
            SdkError: If any registered pass reports an error.

        """
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_registry_run_passes(
            self._require_handle(),
            graph._require_handle(),
            ctypes.byref(out_err),
        )
        _check_status(self._lib, st, out_err)
