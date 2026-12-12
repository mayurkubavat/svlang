"""High-level context-managed Python facade over the frozen svlang C11 ABI v1.2."""

from __future__ import annotations

import ctypes
import json
import os
from enum import IntEnum, IntFlag
from typing import Any, Optional, Union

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


class StatusCode(IntEnum):
    """Frozen C ABI v1.1 status codes (``enum svsdk_status_code``)."""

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
        self.code: int = int(code)
        self.message: str = message
        text = f"[svsdk error {self.code}] {message}" if message else f"[svsdk error {self.code}]"
        super().__init__(text)


def _encode_utf8(value: str) -> bytes:
    return value.encode("utf-8")


def _encode_path(path: PathLike) -> bytes:
    return os.fsencode(path)


def _check_status(lib: ctypes.CDLL, status: int, err_ptr: ctypes.c_void_p) -> None:
    err_addr = err_ptr.value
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
    raise SdkError(code, message)


def _take_cstring(lib: ctypes.CDLL, str_ptr: ctypes.c_void_p) -> str:
    addr = str_ptr.value
    if not addr:
        return ""
    try:
        return ctypes.string_at(addr).decode("utf-8")
    finally:
        lib.svsdk_string_destroy(addr)


def _take_json(lib: ctypes.CDLL, str_ptr: ctypes.c_void_p) -> dict[str, Any]:
    raw = _take_cstring(lib, str_ptr)
    if not raw:
        return {}
    return json.loads(raw)


# ---------------------------------------------------------------------------
# Top-Level Helpers
# ---------------------------------------------------------------------------


def abi_version() -> tuple[int, int]:
    """Return the loaded C ABI ``(major, minor)`` version tuple."""
    lib = get_lib()
    major = ctypes.c_uint32(0)
    minor = ctypes.c_uint32(0)
    lib.svsdk_abi_version(ctypes.byref(major), ctypes.byref(minor))
    return (int(major.value), int(minor.value))


def inspect_svdb(path: PathLike) -> dict[str, Any]:
    """Inspect a ``.svdb`` snapshot file without loading the full graph."""
    lib = get_lib()
    out_json = ctypes.c_void_p()
    out_err = ctypes.c_void_p()
    st = lib.svsdk_svdb_inspect_json(
        _encode_path(path), ctypes.byref(out_json), ctypes.byref(out_err)
    )
    if st != SVSDK_OK:
        if out_json.value:
            lib.svsdk_string_destroy(out_json.value)
        _check_status(lib, st, out_err)
    return _take_json(lib, out_json)


# ---------------------------------------------------------------------------
# Base Managed Handle
# ---------------------------------------------------------------------------


class _ManagedHandle:
    """Common context-managed / GC-safe handle lifecycle over opaque C pointers."""

    def __init__(self, handle: int, lib: ctypes.CDLL, destroy_fn: Any) -> None:
        self._handle: Optional[int] = int(handle) if handle else None
        self._lib = lib
        self._destroy_fn = destroy_fn

    def _require_handle(self) -> int:
        if self._handle is None:
            raise RuntimeError(f"{type(self).__name__} handle is closed")
        return self._handle

    @property
    def is_closed(self) -> bool:
        return self._handle is None

    def close(self) -> None:
        handle = self._handle
        if handle is not None:
            self._handle = None
            self._destroy_fn(handle)

    def __enter__(self) -> Any:
        self._require_handle()
        return self

    def __exit__(self, exc_type: Any, exc: Any, tb: Any) -> None:
        self.close()

    def __del__(self) -> None:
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
        resolved = lib or get_lib()
        super().__init__(handle, resolved, resolved.svsdk_graph_destroy)

    @property
    def entity_count(self) -> int:
        return int(self._lib.svsdk_graph_entity_count(self._require_handle()))

    def find_entity(self, path: str) -> Optional[int]:
        """Look up an entity's numeric ID by canonical hierarchical path."""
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
        """Export bounded entity summaries as a parsed JSON dict."""
        out_json = ctypes.c_void_p()
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_graph_export_entities_json(
            self._require_handle(),
            int(max_entities),
            int(budget_bytes),
            ctypes.byref(out_json),
            ctypes.byref(out_err),
        )
        if st != SVSDK_OK:
            if out_json.value:
                self._lib.svsdk_string_destroy(out_json.value)
            _check_status(self._lib, st, out_err)
        return _take_json(self._lib, out_json)

    def fanin_cone(
        self,
        entity_id: int,
        max_depth: int = 8,
        max_nodes: int = 256,
        budget_bytes: int = 65536,
    ) -> dict[str, Any]:
        """Compute a bounded structural fanin cone around ``entity_id``."""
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
        if st != SVSDK_OK:
            if out_json.value:
                self._lib.svsdk_string_destroy(out_json.value)
            _check_status(self._lib, st, out_err)
        return _take_json(self._lib, out_json)

    def explain_overlay(
        self, entity_id: int, schema: str, prop: str
    ) -> dict[str, Any]:
        """Explain provenance of an overlay property on ``entity_id``."""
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
        if st != SVSDK_OK:
            if out_json.value:
                self._lib.svsdk_string_destroy(out_json.value)
            _check_status(self._lib, st, out_err)
        return _take_json(self._lib, out_json)

    def apply_overlay_str(
        self,
        entity_id: int,
        layer_name: str,
        schema: str,
        prop: str,
        value: str,
    ) -> None:
        """Apply a string overlay opinion onto ``entity_id`` in ``layer_name``."""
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
        """Analyze inter-domain UPF power crossings across the graph."""
        out_json = ctypes.c_void_p()
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_graph_power_crossings_json(
            self._require_handle(), ctypes.byref(out_json), ctypes.byref(out_err)
        )
        if st != SVSDK_OK:
            if out_json.value:
                self._lib.svsdk_string_destroy(out_json.value)
            _check_status(self._lib, st, out_err)
        return _take_json(self._lib, out_json)

    def load_upf(self, upf_text: str) -> None:
        """Parse IEEE 1801 UPF power intent text and apply it as a graph overlay."""
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_graph_load_upf(
            self._require_handle(), _encode_utf8(upf_text), ctypes.byref(out_err)
        )
        _check_status(self._lib, st, out_err)

    def load_cpf(self, cpf_text: str) -> None:
        """Parse CPF power intent text and apply it as a graph overlay."""
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_graph_load_cpf(
            self._require_handle(), _encode_utf8(cpf_text), ctypes.byref(out_err)
        )
        _check_status(self._lib, st, out_err)

    def load_sdc(
        self, sdc_text: str, mode_name: Optional[str] = None
    ) -> None:
        """Parse SDC timing constraint text and apply it under ``mode_name``."""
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
        """Parse SystemRDL 2.0 register description text and ingest into the graph."""
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_graph_load_rdl(
            self._require_handle(), _encode_utf8(rdl_text), ctypes.byref(out_err)
        )
        _check_status(self._lib, st, out_err)

    def load_ipxact(self, xml_text: str) -> None:
        """Parse IEEE 1685 IP-XACT XML register description and ingest into the graph."""
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_graph_load_ipxact(
            self._require_handle(), _encode_utf8(xml_text), ctypes.byref(out_err)
        )
        _check_status(self._lib, st, out_err)

    def validate_multi_domain(self) -> dict[str, Any]:
        """Run unified multi-domain validation across RTL, UPF/CPF, SDC, and RDL/IP-XACT."""
        out_json = ctypes.c_void_p()
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_graph_validate_multi_domain_json(
            self._require_handle(), ctypes.byref(out_json), ctypes.byref(out_err)
        )
        if st != SVSDK_OK:
            if out_json.value:
                self._lib.svsdk_string_destroy(out_json.value)
            _check_status(self._lib, st, out_err)
        return _take_json(self._lib, out_json)

    def entities_arrow(self) -> ArrowEntityTable:
        """Export the entity table via the zero-copy Apache Arrow C Data Interface.

        The returned :class:`ArrowEntityTable` implements the official Apache
        Arrow PyCapsule Interface (``__arrow_c_schema__`` and
        ``__arrow_c_array__``), so it can be passed directly to
        ``pyarrow.array(graph.entities_arrow())``.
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
            if st != SVSDK_OK:
                free_raw_arrow_pair(schema_ptr, array_ptr)
                _check_status(self._lib, st, out_err)
        except Exception:
            if out_err.value:
                self._lib.svsdk_error_destroy(out_err.value)
            raise
        return ArrowEntityTable(schema_ptr, array_ptr)

    def save_svdb(self, path: PathLike) -> None:
        """Persist this graph as an immutable ``.svdb`` binary snapshot."""
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_graph_save_svdb(
            self._require_handle(), _encode_path(path), ctypes.byref(out_err)
        )
        _check_status(self._lib, st, out_err)

    @classmethod
    def load_svdb(cls, path: PathLike) -> Graph:
        """Load an immutable ``.svdb`` binary snapshot into a new :class:`Graph`."""
        lib = get_lib()
        out_graph = ctypes.c_void_p()
        out_err = ctypes.c_void_p()
        st = lib.svsdk_graph_load_svdb(
            _encode_path(path), ctypes.byref(out_graph), ctypes.byref(out_err)
        )
        _check_status(lib, st, out_err)
        if not out_graph.value:
            raise SdkError(SVSDK_ERR_INTERNAL, "svsdk_graph_load_svdb returned null handle")
        return cls(int(out_graph.value), lib=lib)

    @staticmethod
    def inspect_svdb(path: PathLike) -> dict[str, Any]:
        """Inspect a ``.svdb`` file header/summary without loading the full graph."""
        return inspect_svdb(path)


# ---------------------------------------------------------------------------
# Immutable Cancellable Snapshot
# ---------------------------------------------------------------------------


class Snapshot(_ManagedHandle):
    """Immutable, cooperatively cancellable VFS snapshot taken from a :class:`Host`."""

    def __init__(self, handle: int, lib: Optional[ctypes.CDLL] = None) -> None:
        resolved = lib or get_lib()
        super().__init__(handle, resolved, resolved.svsdk_snapshot_destroy)

    @property
    def revision(self) -> int:
        return int(self._lib.svsdk_snapshot_revision(self._require_handle()))

    @property
    def is_cancelled(self) -> bool:
        return bool(self._lib.svsdk_snapshot_is_cancelled(self._require_handle()))

    def build_graph(self, top_module: Optional[str] = None) -> Graph:
        """Elaborate all SV, UPF, and SystemC sources in this snapshot."""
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
                SVSDK_ERR_INTERNAL, "svsdk_snapshot_build_graph returned null handle"
            )
        return Graph(int(out_graph.value), lib=self._lib)

    def lint_file(self, path: str) -> dict[str, Any]:
        """Run the built-in static linter on ``path`` in this snapshot."""
        out_json = ctypes.c_void_p()
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_snapshot_lint_file_json(
            self._require_handle(),
            _encode_utf8(path),
            ctypes.byref(out_json),
            ctypes.byref(out_err),
        )
        if st != SVSDK_OK:
            if out_json.value:
                self._lib.svsdk_string_destroy(out_json.value)
            _check_status(self._lib, st, out_err)
        return _take_json(self._lib, out_json)

    def run_analysis(
        self,
        top_module: Optional[str] = None,
        flags: Union[AnalysisFlags, int] = AnalysisFlags.ALL,
        worker_count: int = 0,
    ) -> dict[str, Any]:
        """Run IEEE 1800-2023 static analysis on this snapshot and return parsed findings."""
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
        if st != SVSDK_OK:
            if out_json.value:
                self._lib.svsdk_string_destroy(out_json.value)
            _check_status(self._lib, st, out_err)
        return _take_json(self._lib, out_json)


# ---------------------------------------------------------------------------
# Incremental Analysis Host
# ---------------------------------------------------------------------------


class Host(_ManagedHandle):
    """Mutable incremental VFS host producing immutable :class:`Snapshot` views."""

    def __init__(self) -> None:
        lib = get_lib()
        handle = lib.svsdk_host_create()
        if not handle:
            raise SdkError(SVSDK_ERR_INTERNAL, "svsdk_host_create failed")
        super().__init__(int(handle), lib, lib.svsdk_host_destroy)

    @property
    def revision(self) -> int:
        return int(self._lib.svsdk_host_revision(self._require_handle()))

    def set_file(
        self,
        path: str,
        content: Union[str, bytes],
        durability: Durability = Durability.LOW,
    ) -> None:
        """Insert or update a virtual file; supersedes active snapshots."""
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
        """Remove a virtual file from the host VFS."""
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_host_remove_file(
            self._require_handle(), _encode_utf8(path), ctypes.byref(out_err)
        )
        _check_status(self._lib, st, out_err)

    def add_include_dir(self, dir_path: PathLike) -> None:
        """Add an include search directory to the host compilation context."""
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_host_add_include_dir(
            self._require_handle(), _encode_path(dir_path), ctypes.byref(out_err)
        )
        _check_status(self._lib, st, out_err)

    def add_define(self, name: str, value: Optional[str] = None) -> None:
        """Define a preprocessor macro ``name`` (optionally with ``value``)."""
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
        """Ingest a ``-f`` / ``-F`` filelist (files, ``+incdir+``, ``+define+``) into the host."""
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_host_load_filelist(
            self._require_handle(),
            _encode_path(filelist_path),
            bool(relative_to_filelist),
            ctypes.byref(out_err),
        )
        _check_status(self._lib, st, out_err)

    def take_snapshot(self) -> Snapshot:
        """Capture an immutable, cancellable :class:`Snapshot` at the current revision."""
        out_snap = ctypes.c_void_p()
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_host_snapshot_take(
            self._require_handle(), ctypes.byref(out_snap), ctypes.byref(out_err)
        )
        _check_status(self._lib, st, out_err)
        if not out_snap.value:
            raise SdkError(
                SVSDK_ERR_INTERNAL, "svsdk_host_snapshot_take returned null handle"
            )
        return Snapshot(int(out_snap.value), lib=self._lib)


# ---------------------------------------------------------------------------
# Macro-Aware Transactional AtomicChange
# ---------------------------------------------------------------------------


class AtomicChange(_ManagedHandle):
    """Macro-aware, all-or-nothing multi-file edit transaction."""

    def __init__(self, title: str = "") -> None:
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
        """Append a byte-range replacement edit to this transaction."""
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
        """Dry-run this change against ``snapshot`` and return unified diff/conflict JSON."""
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
        if st != SVSDK_OK:
            if out_json.value:
                self._lib.svsdk_string_destroy(out_json.value)
            _check_status(self._lib, st, out_err)
        return _take_json(self._lib, out_json)

    def apply_to_host(
        self,
        host: Host,
        allow_unsafe: bool = False,
        verify_parse: bool = True,
    ) -> dict[str, Any]:
        """Atomically apply this change to ``host`` if conflict-free."""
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
        if st != SVSDK_OK:
            preview_text = _take_cstring(self._lib, out_json)
            err_addr = out_err.value
            code = int(st)
            message = ""
            if err_addr:
                try:
                    code = int(self._lib.svsdk_error_code(err_addr))
                    raw_msg = self._lib.svsdk_error_message(err_addr)
                    if raw_msg:
                        message = raw_msg.decode("utf-8", errors="replace")
                finally:
                    self._lib.svsdk_error_destroy(err_addr)
            if not message:
                message = preview_text
            raise SdkError(code, message)
        return _take_json(self._lib, out_json)


# ---------------------------------------------------------------------------
# Microkernel Plugin Registry
# ---------------------------------------------------------------------------


class Registry(_ManagedHandle):
    """Microkernel plugin registry for built-in frontends and graph passes."""

    def __init__(self) -> None:
        lib = get_lib()
        handle = lib.svsdk_registry_create()
        if not handle:
            raise SdkError(SVSDK_ERR_INTERNAL, "svsdk_registry_create failed")
        super().__init__(int(handle), lib, lib.svsdk_registry_destroy)

    def register_builtins(self) -> None:
        """Register all core built-in frontends, overlays, and passes (including SystemC)."""
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_registry_register_builtins(
            self._require_handle(), ctypes.byref(out_err)
        )
        _check_status(self._lib, st, out_err)

    def list_plugins(self) -> dict[str, Any]:
        """Return registered plugin manifests as a parsed JSON dict."""
        out_json = ctypes.c_void_p()
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_registry_list_json(
            self._require_handle(), ctypes.byref(out_json), ctypes.byref(out_err)
        )
        if st != SVSDK_OK:
            if out_json.value:
                self._lib.svsdk_string_destroy(out_json.value)
            _check_status(self._lib, st, out_err)
        return _take_json(self._lib, out_json)

    def run_passes(self, graph: Graph) -> None:
        """Execute all registered graph passes on ``graph``."""
        out_err = ctypes.c_void_p()
        st = self._lib.svsdk_registry_run_passes(
            self._require_handle(),
            graph._require_handle(),
            ctypes.byref(out_err),
        )
        _check_status(self._lib, st, out_err)
