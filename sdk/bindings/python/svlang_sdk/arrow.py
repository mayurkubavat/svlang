"""Apache Arrow C Data & PyCapsule Interface wrapper (`ArrowEntityTable`).

Exports ``DesignGraph`` entity tables across the frozen C11 ABI into PyArrow,
Polars, DuckDB, or nanoarrow with zero data copies and zero build dependencies.
Also provides pure-Python inspection (``row_count``, ``column_count``,
``column_names``, ``to_pylist()``) when ``pyarrow`` is not installed.
"""

from __future__ import annotations

import ctypes
import sys
from typing import Any, Optional

from ._ffi import (
    ARROW_ARRAY_RELEASE_FN,
    ARROW_SCHEMA_RELEASE_FN,
    ArrowArray,
    ArrowSchema,
)


def _load_libc() -> ctypes.CDLL:
    if sys.platform in ("win32", "cygwin"):
        libc = ctypes.CDLL("msvcrt")
    else:
        libc = ctypes.CDLL(None)
    libc.calloc.argtypes = [ctypes.c_size_t, ctypes.c_size_t]
    libc.calloc.restype = ctypes.c_void_p
    libc.free.argtypes = [ctypes.c_void_p]
    libc.free.restype = None
    return libc


_LIBC = _load_libc()

# ---------------------------------------------------------------------------
# CPython PyCapsule C API bindings & persistent capsule names/destructors
# ---------------------------------------------------------------------------

# PyCapsule_Destructor takes a raw `PyObject*`. Using `c_void_p` (NEVER
# `py_object`) avoids touching the dying capsule's refcount during tp_dealloc.
_PYCAPSULE_DESTRUCTOR = ctypes.CFUNCTYPE(None, ctypes.c_void_p)

_PyCapsule_New = ctypes.pythonapi.PyCapsule_New
_PyCapsule_New.argtypes = [ctypes.c_void_p, ctypes.c_void_p, _PYCAPSULE_DESTRUCTOR]
_PyCapsule_New.restype = ctypes.py_object

_PyCapsule_GetName = ctypes.pythonapi.PyCapsule_GetName
_PyCapsule_GetName.argtypes = [ctypes.c_void_p]
_PyCapsule_GetName.restype = ctypes.c_void_p

_PyCapsule_GetPointer = ctypes.pythonapi.PyCapsule_GetPointer
_PyCapsule_GetPointer.argtypes = [ctypes.c_void_p, ctypes.c_void_p]
_PyCapsule_GetPointer.restype = ctypes.c_void_p

_PyErr_Clear = ctypes.pythonapi.PyErr_Clear
_PyErr_Clear.argtypes = []
_PyErr_Clear.restype = None

# PyCapsule_New stores the raw `const char*` without copying it, so these
# buffers MUST stay pinned at module scope for the process lifetime.
_SCHEMA_CAPSULE_NAME_BUF = ctypes.create_string_buffer(b"arrow_schema")
_ARRAY_CAPSULE_NAME_BUF = ctypes.create_string_buffer(b"arrow_array")
_SCHEMA_CAPSULE_NAME_ADDR = ctypes.addressof(_SCHEMA_CAPSULE_NAME_BUF)
_ARRAY_CAPSULE_NAME_ADDR = ctypes.addressof(_ARRAY_CAPSULE_NAME_BUF)

_P_SCHEMA = ctypes.POINTER(ArrowSchema)
_P_ARRAY = ctypes.POINTER(ArrowArray)


def _release_schema_ptr(
    ptr: int,
    *,
    _cast=ctypes.cast,
    _p_schema=_P_SCHEMA,
    _release_fn=ARROW_SCHEMA_RELEASE_FN,
    _free=_LIBC.free,
) -> None:
    if not ptr:
        return
    schema_p = _cast(ptr, _p_schema)
    release_addr = schema_p.contents.release
    if release_addr:
        _release_fn(release_addr)(schema_p)
    _free(ptr)


def _release_array_ptr(
    ptr: int,
    *,
    _cast=ctypes.cast,
    _p_array=_P_ARRAY,
    _release_fn=ARROW_ARRAY_RELEASE_FN,
    _free=_LIBC.free,
) -> None:
    if not ptr:
        return
    array_p = _cast(ptr, _p_array)
    release_addr = array_p.contents.release
    if release_addr:
        _release_fn(release_addr)(array_p)
    _free(ptr)


@_PYCAPSULE_DESTRUCTOR
def _schema_capsule_destructor(
    capsule_ptr: int,
    _get_name=_PyCapsule_GetName,
    _get_pointer=_PyCapsule_GetPointer,
    _err_clear=_PyErr_Clear,
    _release_schema=_release_schema_ptr,
) -> None:
    if not capsule_ptr:
        return
    name_ptr = _get_name(capsule_ptr)
    ptr = _get_pointer(capsule_ptr, name_ptr)
    if not ptr:
        _err_clear()
        return
    _release_schema(ptr)


@_PYCAPSULE_DESTRUCTOR
def _array_capsule_destructor(
    capsule_ptr: int,
    _get_name=_PyCapsule_GetName,
    _get_pointer=_PyCapsule_GetPointer,
    _err_clear=_PyErr_Clear,
    _release_array=_release_array_ptr,
) -> None:
    if not capsule_ptr:
        return
    name_ptr = _get_name(capsule_ptr)
    ptr = _get_pointer(capsule_ptr, name_ptr)
    if not ptr:
        _err_clear()
        return
    _release_array(ptr)


def alloc_arrow_pair() -> tuple[int, int]:
    """Allocate zero-initialized heap ``ArrowSchema`` and ``ArrowArray`` structs."""
    schema_ptr = _LIBC.calloc(1, ctypes.sizeof(ArrowSchema))
    if not schema_ptr:
        raise MemoryError("Failed to allocate ArrowSchema via libc.calloc")
    array_ptr = _LIBC.calloc(1, ctypes.sizeof(ArrowArray))
    if not array_ptr:
        _LIBC.free(schema_ptr)
        raise MemoryError("Failed to allocate ArrowArray via libc.calloc")
    return int(schema_ptr), int(array_ptr)


def free_raw_arrow_pair(schema_ptr: Optional[int], array_ptr: Optional[int]) -> None:
    """Release (if initialized) and free a heap-allocated ArrowSchema/ArrowArray pair."""
    if array_ptr:
        _release_array_ptr(array_ptr)
    if schema_ptr:
        _release_schema_ptr(schema_ptr)


class ArrowEntityTable:
    """Owning zero-copy Apache Arrow StructArray of ``DesignGraph`` entities.

    Implements the official Apache Arrow PyCapsule Interface:
      - ``__arrow_c_schema__()`` -> ``PyCapsule("arrow_schema")``
      - ``__arrow_c_array__(requested_schema=None)`` ->
        ``(PyCapsule("arrow_schema"), PyCapsule("arrow_array"))``

    Ownership transfers cleanly via move semantics on capsule export so no
    double-free can ever occur. If closed or garbage-collected without being
    exported, the underlying C Data Interface ``release`` callbacks are invoked
    and both heap-allocated structs are freed.
    """

    def __init__(self, schema_ptr: int, array_ptr: int) -> None:
        self._schema_ptr: Optional[int] = int(schema_ptr) if schema_ptr else None
        self._array_ptr: Optional[int] = int(array_ptr) if array_ptr else None

    def __enter__(self) -> ArrowEntityTable:
        return self

    def __exit__(self, exc_type: Any, exc: Any, tb: Any) -> None:
        self.close()

    def close(self) -> None:
        """Release any unexported Arrow schema/array resources."""
        array_ptr = self._array_ptr
        schema_ptr = self._schema_ptr
        self._array_ptr = None
        self._schema_ptr = None
        if array_ptr:
            _release_array_ptr(array_ptr)
        if schema_ptr:
            _release_schema_ptr(schema_ptr)

    def __del__(self) -> None:
        try:
            self.close()
        except Exception:
            pass

    @property
    def is_valid(self) -> bool:
        """Return True if both schema and array are still owned and unexported."""
        return self._schema_ptr is not None and self._array_ptr is not None

    @property
    def row_count(self) -> int:
        """Number of entity rows (0 if already exported or closed)."""
        if self._array_ptr is None:
            return 0
        arr = ctypes.cast(self._array_ptr, _P_ARRAY).contents
        return int(arr.length) if arr.length > 0 else 0

    @property
    def column_count(self) -> int:
        """Number of struct columns (0 if already exported or closed)."""
        if self._schema_ptr is None:
            return 0
        schema = ctypes.cast(self._schema_ptr, _P_SCHEMA).contents
        return int(schema.n_children) if schema.n_children > 0 else 0

    @property
    def column_names(self) -> list[str]:
        """Ordered names of the exported Arrow struct columns."""
        if self._schema_ptr is None:
            return []
        schema = ctypes.cast(self._schema_ptr, _P_SCHEMA).contents
        names: list[str] = []
        for idx in range(int(schema.n_children)):
            child = schema.children[idx].contents
            names.append(child.name.decode("utf-8") if child.name else "")
        return names

    @property
    def column_formats(self) -> list[str]:
        """Ordered Arrow C Data Interface format strings for each column."""
        if self._schema_ptr is None:
            return []
        schema = ctypes.cast(self._schema_ptr, _P_SCHEMA).contents
        formats: list[str] = []
        for idx in range(int(schema.n_children)):
            child = schema.children[idx].contents
            formats.append(child.format.decode("utf-8") if child.format else "")
        return formats

    def to_pylist(self) -> list[dict[str, Any]]:
        """Pure-Python materialization of entity rows (works without ``pyarrow``)."""
        if self._schema_ptr is None or self._array_ptr is None:
            raise RuntimeError(
                "ArrowEntityTable has already been exported or closed"
            )

        schema = ctypes.cast(self._schema_ptr, _P_SCHEMA).contents
        array = ctypes.cast(self._array_ptr, _P_ARRAY).contents
        n_rows = int(array.length)
        n_cols = int(schema.n_children)
        if n_rows <= 0 or n_cols <= 0:
            return []

        columns: list[tuple[str, list[Any]]] = []
        for col_idx in range(n_cols):
            child_schema = schema.children[col_idx].contents
            child_array = array.children[col_idx].contents
            col_name = child_schema.name.decode("utf-8") if child_schema.name else f"col_{col_idx}"
            col_fmt = child_schema.format.decode("utf-8") if child_schema.format else ""

            if col_fmt == "I":
                buf = ctypes.cast(
                    child_array.buffers[1], ctypes.POINTER(ctypes.c_uint32)
                )
                values: list[Any] = [int(buf[row]) for row in range(n_rows)]
            elif col_fmt == "u":
                offsets = ctypes.cast(
                    child_array.buffers[1], ctypes.POINTER(ctypes.c_int32)
                )
                data_addr = int(child_array.buffers[2] or 0)
                values = []
                for row in range(n_rows):
                    begin = int(offsets[row])
                    end = int(offsets[row + 1])
                    if end > begin and data_addr:
                        values.append(
                            ctypes.string_at(data_addr + begin, end - begin).decode("utf-8")
                        )
                    else:
                        values.append("")
            else:
                raise NotImplementedError(
                    f"Unsupported Arrow column format '{col_fmt}' for column '{col_name}'"
                )
            columns.append((col_name, values))

        return [
            {col_name: col_vals[row] for col_name, col_vals in columns}
            for row in range(n_rows)
        ]

    # -----------------------------------------------------------------------
    # Official Apache Arrow PyCapsule Interface
    # -----------------------------------------------------------------------

    def __arrow_c_schema__(self) -> Any:
        """Export an owning ``PyCapsule('arrow_schema')`` via move semantics."""
        if self._schema_ptr is None:
            raise RuntimeError(
                "ArrowEntityTable schema has already been exported or closed"
            )
        schema_ptr = self._schema_ptr
        self._schema_ptr = None
        try:
            return _PyCapsule_New(
                ctypes.c_void_p(schema_ptr),
                ctypes.c_void_p(_SCHEMA_CAPSULE_NAME_ADDR),
                _schema_capsule_destructor,
            )
        except Exception:
            _release_schema_ptr(schema_ptr)
            raise

    def __arrow_c_array__(self, requested_schema: Any = None) -> tuple[Any, Any]:
        """Export ``(PyCapsule('arrow_schema'), PyCapsule('arrow_array'))`` via move semantics."""
        if requested_schema is not None:
            raise NotImplementedError(
                "ArrowEntityTable.__arrow_c_array__ does not support requested_schema casting"
            )
        if self._schema_ptr is None or self._array_ptr is None:
            raise RuntimeError(
                "ArrowEntityTable has already been exported or closed"
            )

        schema_ptr = self._schema_ptr
        array_ptr = self._array_ptr
        self._schema_ptr = None
        self._array_ptr = None

        schema_capsule = None
        try:
            schema_capsule = _PyCapsule_New(
                ctypes.c_void_p(schema_ptr),
                ctypes.c_void_p(_SCHEMA_CAPSULE_NAME_ADDR),
                _schema_capsule_destructor,
            )
        except Exception:
            _release_schema_ptr(schema_ptr)
            _release_array_ptr(array_ptr)
            raise

        try:
            array_capsule = _PyCapsule_New(
                ctypes.c_void_p(array_ptr),
                ctypes.c_void_p(_ARRAY_CAPSULE_NAME_ADDR),
                _array_capsule_destructor,
            )
        except Exception:
            # schema_capsule already owns schema_ptr; only release array_ptr directly.
            _release_array_ptr(array_ptr)
            raise

        return schema_capsule, array_capsule
