"""svlang_sdk — Zero-build-dependency Python SDK over the frozen C11 ABI v1.2.

Provides context-managed Python wrappers for the svlang incremental VFS host,
cancellable snapshots, IEEE 1800-2023 static analysis, multi-domain
``DesignGraph`` (SystemVerilog + IEEE 1801 UPF/CPF + SDC + SystemRDL 2.0 /
IEEE 1685 IP-XACT + IEEE 1666 SystemC), transactional ``AtomicChange``,
``.svdb`` snapshot persistence, plugin registry, and zero-copy Apache Arrow
PyCapsule export.
"""

from .arrow import ArrowEntityTable
from .session import (
    AnalysisFlags,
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

__version__ = "0.10.2.post1"

__all__ = [
    "__version__",
    "AnalysisFlags",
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
