"""Low-level ctypes bindings for the frozen svlang C11 ABI v1.2 (`libsvlang_sdk_c`).

This module discovers the compiled shared library with zero build dependencies
and binds exact ``argtypes`` / ``restype`` signatures for all 49 ``svsdk_*``
entry points declared in ``svsdk/c_api.h``, plus byte-exact ``ctypes.Structure``
definitions for ``ArrowSchema``, ``ArrowArray``, and ``svsdk_plugin_descriptor_v1``.
"""

from __future__ import annotations

import ctypes
import ctypes.util
import os
import sys
from pathlib import Path
from typing import Optional

# ---------------------------------------------------------------------------
# ABI Constants (svsdk/c_api.h & svsdk/plugin_abi.h)
# ---------------------------------------------------------------------------

SVSDK_ABI_VERSION_MAJOR = 1
SVSDK_ABI_VERSION_MINOR = 2
SVSDK_PLUGIN_ABI_VERSION = 1

SVSDK_OK = 0
SVSDK_ERR_INVALID_ARG = 1
SVSDK_ERR_CANCELLED = 2
SVSDK_ERR_PARSE = 3
SVSDK_ERR_ELAB = 4
SVSDK_ERR_NOT_FOUND = 5
SVSDK_ERR_CONFLICT = 6
SVSDK_ERR_INTERNAL = 7

SVSDK_DURABILITY_LOW = 0
SVSDK_DURABILITY_MEDIUM = 1
SVSDK_DURABILITY_HIGH = 2

SVSDK_ANALYSIS_ALL = 0
SVSDK_ANALYSIS_DRIVER_TRACKING = 0x01
SVSDK_ANALYSIS_LATCH_AND_DATAFLOW = 0x02
SVSDK_ANALYSIS_CASE_DECISION = 0x04
SVSDK_ANALYSIS_ASSERTION_AND_COMPARE = 0x08
SVSDK_ANALYSIS_FOUR_STATE_CASE_COVERAGE = 0x10
SVSDK_ANALYSIS_ALLOW_INITIAL_OVERLAY = 0x20

SVSDK_CAP_NONE = 0x00
SVSDK_CAP_FRONTEND = 0x01
SVSDK_CAP_OVERLAY_SCHEMA = 0x02
SVSDK_CAP_PASS = 0x04
SVSDK_CAP_BACKEND = 0x08
SVSDK_CAP_SIDECAR = 0x10
SVSDK_CAP_PROJECTION = 0x20

# ---------------------------------------------------------------------------
# Apache Arrow C Data Interface Structures (svsdk/arrow_abi.h)
# ---------------------------------------------------------------------------


class ArrowSchema(ctypes.Structure):
    """Byte-exact match for ``struct ArrowSchema`` in ``svsdk/arrow_abi.h``."""


ARROW_SCHEMA_RELEASE_FN = ctypes.CFUNCTYPE(None, ctypes.POINTER(ArrowSchema))

ArrowSchema._fields_ = [
    ("format", ctypes.c_char_p),
    ("name", ctypes.c_char_p),
    ("metadata", ctypes.c_char_p),
    ("flags", ctypes.c_int64),
    ("n_children", ctypes.c_int64),
    ("children", ctypes.POINTER(ctypes.POINTER(ArrowSchema))),
    ("dictionary", ctypes.POINTER(ArrowSchema)),
    # Store function pointer as c_void_p so NULL checks are exact and invoking
    # release callbacks does not trigger ctypes callback-object lifetime issues.
    ("release", ctypes.c_void_p),
    ("private_data", ctypes.c_void_p),
]


class ArrowArray(ctypes.Structure):
    """Byte-exact match for ``struct ArrowArray`` in ``svsdk/arrow_abi.h``."""


ARROW_ARRAY_RELEASE_FN = ctypes.CFUNCTYPE(None, ctypes.POINTER(ArrowArray))

ArrowArray._fields_ = [
    ("length", ctypes.c_int64),
    ("null_count", ctypes.c_int64),
    ("offset", ctypes.c_int64),
    ("n_buffers", ctypes.c_int64),
    ("n_children", ctypes.c_int64),
    ("buffers", ctypes.POINTER(ctypes.c_void_p)),
    ("children", ctypes.POINTER(ctypes.POINTER(ArrowArray))),
    ("dictionary", ctypes.POINTER(ArrowArray)),
    ("release", ctypes.c_void_p),
    ("private_data", ctypes.c_void_p),
]


# ---------------------------------------------------------------------------
# C Plugin Vtable SPI Structure (svsdk/plugin_abi.h)
# ---------------------------------------------------------------------------

SVSDK_PLUGIN_PASS_FN = ctypes.CFUNCTYPE(
    ctypes.c_int32, ctypes.c_void_p, ctypes.c_void_p
)


class SvsdkPluginDescriptorV1(ctypes.Structure):
    """Byte-exact match for ``struct svsdk_plugin_descriptor_v1``."""

    _fields_ = [
        ("abi_version", ctypes.c_uint32),
        ("struct_size", ctypes.c_uint32),
        ("id", ctypes.c_char_p),
        ("name", ctypes.c_char_p),
        ("version", ctypes.c_char_p),
        ("capabilities", ctypes.c_uint32),
        ("on_pass", ctypes.c_void_p),
        ("user_data", ctypes.c_void_p),
        ("reserved", ctypes.c_uint64 * 8),
    ]


# ---------------------------------------------------------------------------
# All 49 Frozen C ABI v1.2 Symbols
# ---------------------------------------------------------------------------

BOUND_SYMBOLS: tuple[str, ...] = (
    # Version, Error, and Heap String Lifecycle (5)
    "svsdk_abi_version",
    "svsdk_error_code",
    "svsdk_error_message",
    "svsdk_error_destroy",
    "svsdk_string_destroy",
    # Incremental Analysis Host & Immutable Snapshots (12)
    "svsdk_host_create",
    "svsdk_host_destroy",
    "svsdk_host_set_file",
    "svsdk_host_remove_file",
    "svsdk_host_add_include_dir",
    "svsdk_host_add_define",
    "svsdk_host_load_filelist",
    "svsdk_host_revision",
    "svsdk_host_snapshot_take",
    "svsdk_snapshot_destroy",
    "svsdk_snapshot_revision",
    "svsdk_snapshot_is_cancelled",
    # IEEE 1800-2023 Static Analysis — ABI v1.2 Additive (1)
    "svsdk_snapshot_run_analysis_json",
    # Multi-Domain Design Graph, Overlays & Arrow Export (16)
    "svsdk_snapshot_build_graph",
    "svsdk_graph_destroy",
    "svsdk_graph_entity_count",
    "svsdk_graph_find_entity",
    "svsdk_graph_export_entities_json",
    "svsdk_graph_fanin_cone_json",
    "svsdk_graph_explain_overlay_json",
    "svsdk_graph_apply_overlay_str",
    "svsdk_graph_power_crossings_json",
    "svsdk_graph_load_upf",
    "svsdk_graph_load_cpf",
    "svsdk_graph_load_sdc",
    "svsdk_graph_load_rdl",
    "svsdk_graph_load_ipxact",
    "svsdk_graph_validate_multi_domain_json",
    "svsdk_graph_export_entities_arrow",
    # Opt-In Immutable .svdb Snapshot Persistence — ABI v1.1 Additive (3)
    "svsdk_graph_save_svdb",
    "svsdk_graph_load_svdb",
    "svsdk_svdb_inspect_json",
    # Static Linting & Macro-Aware Transactional AtomicChange (6)
    "svsdk_snapshot_lint_file_json",
    "svsdk_change_create",
    "svsdk_change_destroy",
    "svsdk_change_add_edit",
    "svsdk_change_preview_json",
    "svsdk_change_apply_to_host",
    # Microkernel Plugin Registry & C Plugin SPI (6)
    "svsdk_registry_create",
    "svsdk_registry_destroy",
    "svsdk_registry_register_builtins",
    "svsdk_registry_register_c_plugin",
    "svsdk_registry_list_json",
    "svsdk_registry_run_passes",
)


def _platform_lib_names() -> tuple[str, ...]:
    """Return platform-specific shared library filenames for ``libsvlang_sdk_c``.

    Returns:
        Tuple of candidate shared library filenames for the current OS.

    """
    if sys.platform == "darwin":
        return ("libsvlang_sdk_c.dylib",)
    if sys.platform in ("win32", "cygwin"):
        return ("svlang_sdk_c.dll", "libsvlang_sdk_c.dll")
    return ("libsvlang_sdk_c.so",)


def _candidate_library_paths() -> list[str]:
    """Build the ordered list of candidate paths for ``libsvlang_sdk_c``.

    Returns:
        Ordered list of filesystem paths and library names to probe.

    """
    candidates: list[str] = []
    lib_names = _platform_lib_names()

    # 1) Exact file path override.
    env_lib = os.environ.get("SVLANG_SDK_LIB")
    if env_lib:
        candidates.append(env_lib)

    # 2) Directory override.
    env_dir = os.environ.get("SVLANG_SDK_LIB_DIR")
    if env_dir:
        base = Path(env_dir)
        for name in lib_names:
            candidates.append(str(base / name))

    # 3) Sibling repo build directories relative to this file:
    #    sdk/bindings/python/svlang_sdk/_ffi.py -> parents[3] == sdk/
    here = Path(__file__).resolve()
    if len(here.parents) >= 4:
        sdk_root = here.parents[3]
        for profile in ("release", "dev"):
            build_dir = sdk_root / "build" / profile / "abi" / "c"
            for name in lib_names:
                candidates.append(str(build_dir / name))

    # 4) Standard OS library search.
    found = ctypes.util.find_library("svlang_sdk_c")
    if found:
        candidates.append(found)
    candidates.extend(lib_names)
    return candidates


def _configure_signatures(lib: ctypes.CDLL) -> None:
    """Bind ``argtypes`` and ``restype`` for all 49 frozen C ABI v1.2 symbols.

    Args:
        lib: Loaded ``ctypes.CDLL`` handle for ``libsvlang_sdk_c``.

    """
    c_void_p = ctypes.c_void_p
    c_char_p = ctypes.c_char_p
    c_bool = ctypes.c_bool
    c_uint8 = ctypes.c_uint8
    c_int32 = ctypes.c_int32
    c_uint32 = ctypes.c_uint32
    c_uint64 = ctypes.c_uint64
    c_size_t = ctypes.c_size_t
    p_void = ctypes.POINTER(c_void_p)
    p_u32 = ctypes.POINTER(c_uint32)
    p_schema = ctypes.POINTER(ArrowSchema)
    p_array = ctypes.POINTER(ArrowArray)
    p_plugin = ctypes.POINTER(SvsdkPluginDescriptorV1)

    # Version, Error, and Heap String Lifecycle
    lib.svsdk_abi_version.argtypes = [p_u32, p_u32]
    lib.svsdk_abi_version.restype = None

    lib.svsdk_error_code.argtypes = [c_void_p]
    lib.svsdk_error_code.restype = c_int32

    lib.svsdk_error_message.argtypes = [c_void_p]
    lib.svsdk_error_message.restype = c_char_p

    lib.svsdk_error_destroy.argtypes = [c_void_p]
    lib.svsdk_error_destroy.restype = None

    lib.svsdk_string_destroy.argtypes = [c_void_p]
    lib.svsdk_string_destroy.restype = None

    # Incremental Analysis Host & Immutable Snapshots
    lib.svsdk_host_create.argtypes = []
    lib.svsdk_host_create.restype = c_void_p

    lib.svsdk_host_destroy.argtypes = [c_void_p]
    lib.svsdk_host_destroy.restype = None

    lib.svsdk_host_set_file.argtypes = [
        c_void_p,
        c_char_p,
        c_char_p,
        c_size_t,
        c_uint8,
        p_void,
    ]
    lib.svsdk_host_set_file.restype = c_int32

    lib.svsdk_host_remove_file.argtypes = [c_void_p, c_char_p, p_void]
    lib.svsdk_host_remove_file.restype = c_int32

    # Compilation Context & Filelist Ingestion (ABI v1.2 Additive)
    lib.svsdk_host_add_include_dir.argtypes = [c_void_p, c_char_p, p_void]
    lib.svsdk_host_add_include_dir.restype = c_int32

    lib.svsdk_host_add_define.argtypes = [c_void_p, c_char_p, c_char_p, p_void]
    lib.svsdk_host_add_define.restype = c_int32

    lib.svsdk_host_load_filelist.argtypes = [c_void_p, c_char_p, c_bool, p_void]
    lib.svsdk_host_load_filelist.restype = c_int32

    lib.svsdk_host_revision.argtypes = [c_void_p]
    lib.svsdk_host_revision.restype = c_uint64

    lib.svsdk_host_snapshot_take.argtypes = [c_void_p, p_void, p_void]
    lib.svsdk_host_snapshot_take.restype = c_int32

    lib.svsdk_snapshot_destroy.argtypes = [c_void_p]
    lib.svsdk_snapshot_destroy.restype = None

    lib.svsdk_snapshot_revision.argtypes = [c_void_p]
    lib.svsdk_snapshot_revision.restype = c_uint64

    lib.svsdk_snapshot_is_cancelled.argtypes = [c_void_p]
    lib.svsdk_snapshot_is_cancelled.restype = c_bool

    # IEEE 1800-2023 Static Analysis (ABI v1.2 Additive)
    lib.svsdk_snapshot_run_analysis_json.argtypes = [
        c_void_p,
        c_char_p,
        c_uint32,
        c_uint32,
        p_void,
        p_void,
    ]
    lib.svsdk_snapshot_run_analysis_json.restype = c_int32

    # Multi-Domain Design Graph, Overlays & Arrow Export
    lib.svsdk_snapshot_build_graph.argtypes = [c_void_p, c_char_p, p_void, p_void]
    lib.svsdk_snapshot_build_graph.restype = c_int32

    lib.svsdk_graph_destroy.argtypes = [c_void_p]
    lib.svsdk_graph_destroy.restype = None

    lib.svsdk_graph_entity_count.argtypes = [c_void_p]
    lib.svsdk_graph_entity_count.restype = c_size_t

    lib.svsdk_graph_find_entity.argtypes = [c_void_p, c_char_p, p_u32]
    lib.svsdk_graph_find_entity.restype = c_int32

    lib.svsdk_graph_export_entities_json.argtypes = [
        c_void_p,
        c_size_t,
        c_size_t,
        p_void,
        p_void,
    ]
    lib.svsdk_graph_export_entities_json.restype = c_int32

    lib.svsdk_graph_fanin_cone_json.argtypes = [
        c_void_p,
        c_uint32,
        c_uint32,
        c_size_t,
        c_size_t,
        p_void,
        p_void,
    ]
    lib.svsdk_graph_fanin_cone_json.restype = c_int32

    lib.svsdk_graph_explain_overlay_json.argtypes = [
        c_void_p,
        c_uint32,
        c_char_p,
        c_char_p,
        p_void,
        p_void,
    ]
    lib.svsdk_graph_explain_overlay_json.restype = c_int32

    lib.svsdk_graph_apply_overlay_str.argtypes = [
        c_void_p,
        c_uint32,
        c_char_p,
        c_char_p,
        c_char_p,
        c_char_p,
        p_void,
    ]
    lib.svsdk_graph_apply_overlay_str.restype = c_int32

    lib.svsdk_graph_power_crossings_json.argtypes = [c_void_p, p_void, p_void]
    lib.svsdk_graph_power_crossings_json.restype = c_int32

    # First-Class Multi-Domain Collateral Loaders & Validation (ABI v1.2 Additive)
    lib.svsdk_graph_load_upf.argtypes = [c_void_p, c_char_p, p_void]
    lib.svsdk_graph_load_upf.restype = c_int32

    lib.svsdk_graph_load_cpf.argtypes = [c_void_p, c_char_p, p_void]
    lib.svsdk_graph_load_cpf.restype = c_int32

    lib.svsdk_graph_load_sdc.argtypes = [c_void_p, c_char_p, c_char_p, p_void]
    lib.svsdk_graph_load_sdc.restype = c_int32

    lib.svsdk_graph_load_rdl.argtypes = [c_void_p, c_char_p, p_void]
    lib.svsdk_graph_load_rdl.restype = c_int32

    lib.svsdk_graph_load_ipxact.argtypes = [c_void_p, c_char_p, p_void]
    lib.svsdk_graph_load_ipxact.restype = c_int32

    lib.svsdk_graph_validate_multi_domain_json.argtypes = [c_void_p, p_void, p_void]
    lib.svsdk_graph_validate_multi_domain_json.restype = c_int32

    lib.svsdk_graph_export_entities_arrow.argtypes = [
        c_void_p,
        p_schema,
        p_array,
        p_void,
    ]
    lib.svsdk_graph_export_entities_arrow.restype = c_int32

    # Opt-In Immutable .svdb Snapshot Persistence (ABI v1.1 Additive)
    lib.svsdk_graph_save_svdb.argtypes = [c_void_p, c_char_p, p_void]
    lib.svsdk_graph_save_svdb.restype = c_int32

    lib.svsdk_graph_load_svdb.argtypes = [c_char_p, p_void, p_void]
    lib.svsdk_graph_load_svdb.restype = c_int32

    lib.svsdk_svdb_inspect_json.argtypes = [c_char_p, p_void, p_void]
    lib.svsdk_svdb_inspect_json.restype = c_int32

    # Static Linting & Macro-Aware Transactional AtomicChange
    lib.svsdk_snapshot_lint_file_json.argtypes = [c_void_p, c_char_p, p_void, p_void]
    lib.svsdk_snapshot_lint_file_json.restype = c_int32

    lib.svsdk_change_create.argtypes = [c_char_p]
    lib.svsdk_change_create.restype = c_void_p

    lib.svsdk_change_destroy.argtypes = [c_void_p]
    lib.svsdk_change_destroy.restype = None

    lib.svsdk_change_add_edit.argtypes = [
        c_void_p,
        c_char_p,
        c_uint32,
        c_uint32,
        c_char_p,
        c_bool,
        c_char_p,
    ]
    lib.svsdk_change_add_edit.restype = c_int32

    lib.svsdk_change_preview_json.argtypes = [
        c_void_p,
        c_void_p,
        c_bool,
        c_bool,
        p_void,
        p_void,
    ]
    lib.svsdk_change_preview_json.restype = c_int32

    lib.svsdk_change_apply_to_host.argtypes = [
        c_void_p,
        c_void_p,
        c_bool,
        c_bool,
        p_void,
        p_void,
    ]
    lib.svsdk_change_apply_to_host.restype = c_int32

    # Microkernel Plugin Registry & C Plugin SPI
    lib.svsdk_registry_create.argtypes = []
    lib.svsdk_registry_create.restype = c_void_p

    lib.svsdk_registry_destroy.argtypes = [c_void_p]
    lib.svsdk_registry_destroy.restype = None

    lib.svsdk_registry_register_builtins.argtypes = [c_void_p, p_void]
    lib.svsdk_registry_register_builtins.restype = c_int32

    lib.svsdk_registry_register_c_plugin.argtypes = [c_void_p, p_plugin, p_void]
    lib.svsdk_registry_register_c_plugin.restype = c_int32

    lib.svsdk_registry_list_json.argtypes = [c_void_p, p_void, p_void]
    lib.svsdk_registry_list_json.restype = c_int32

    lib.svsdk_registry_run_passes.argtypes = [c_void_p, c_void_p, p_void]
    lib.svsdk_registry_run_passes.restype = c_int32


_CACHED_LIB: Optional[ctypes.CDLL] = None
_CACHED_LIB_PATH: Optional[str] = None


def load_lib(path: Optional[str] = None) -> ctypes.CDLL:
    """Load ``libsvlang_sdk_c`` from an explicit path or standard discovery order.

    Args:
        path: Optional explicit filesystem path to the shared library.

    Returns:
        Configured ``ctypes.CDLL`` handle with all ABI signatures bound.

    Raises:
        OSError: If the shared library cannot be found or loaded.

    """
    if path is not None:
        lib = ctypes.CDLL(path)
        _configure_signatures(lib)
        return lib

    errors: list[str] = []
    for candidate in _candidate_library_paths():
        # Skip non-existent filesystem paths eagerly so bare OS names still run.
        if os.sep in candidate or (os.altsep and os.altsep in candidate):
            if not os.path.isfile(candidate):
                errors.append(f"  - {candidate} (not found)")
                continue
        try:
            lib = ctypes.CDLL(candidate)
            _configure_signatures(lib)
            global _CACHED_LIB_PATH
            _CACHED_LIB_PATH = candidate
            return lib
        except OSError as exc:
            errors.append(f"  - {candidate} ({exc})")

    detail = "\n".join(errors)
    raise OSError(
        "Failed to locate libsvlang_sdk_c shared library. Set SVLANG_SDK_LIB or "
        "SVLANG_SDK_LIB_DIR, or build sdk/build/release.\nSearched:\n" + detail
    )


def get_lib() -> ctypes.CDLL:
    """Return the process-wide cached ``libsvlang_sdk_c`` handle.

    Returns:
        Cached ``ctypes.CDLL`` handle for ``libsvlang_sdk_c``.

    Raises:
        OSError: If the shared library cannot be found or loaded on first call.

    """
    global _CACHED_LIB
    if _CACHED_LIB is None:
        _CACHED_LIB = load_lib()
    return _CACHED_LIB


def loaded_library_path() -> Optional[str]:
    """Return the resolved path or name of the currently loaded shared library.

    Returns:
        Filesystem path or library name used to load ``libsvlang_sdk_c``,
        or ``None`` if loaded via an explicit path outside the cache.

    """
    get_lib()
    return _CACHED_LIB_PATH
