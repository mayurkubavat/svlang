"""svlang_sdk — Zero-build-dependency Python SDK over the frozen C11 ABI v1.1.

Provides context-managed Python wrappers for the svlang incremental VFS host,
cancellable snapshots, multi-domain ``DesignGraph`` (SystemVerilog + UPF +
SystemC), transactional ``AtomicChange``, ``.svdb`` snapshot persistence,
plugin registry, and zero-copy Apache Arrow PyCapsule export.
"""

from .arrow import ArrowEntityTable
from .session import (
    AtomicChange,
    Durability,
    Graph,
    Host,
    Registry,
    SdkError,
    Snapshot,
    StatusCode,
    abi_version,
    inspect_svdb,
)

__version__ = "0.9.0"

__all__ = [
    "__version__",
    "ArrowEntityTable",
    "AtomicChange",
    "Durability",
    "Graph",
    "Host",
    "Registry",
    "SdkError",
    "Snapshot",
    "StatusCode",
    "abi_version",
    "inspect_svdb",
]
