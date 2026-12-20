# Multi-Domain C++23 & Frozen C11 SDK (`svlang-sdk`)

Alongside the pure-Rust `svlang` toolchain (`crates/`), the `sdk/` subtree provides **`svlang-sdk`**: a zero-dependency C++23 (`-std=c++23 -fno-exceptions -fno-rtti`) multi-domain hardware compiler spine and binary-stable C11/Apache Arrow ABI (`libsvlang_sdk_c`) unifying RTL, power, timing, register, and system-level models over one dense `EntityId` graph.

## Layered Architecture

```mermaid
flowchart TB
  L0["Layer 0: Core Runtime\n(sv::core, EpochArena, Salsa-style AnalysisHost / AnalysisSnapshot)"]
  L1["Layer 1: Multi-Domain Frontends\n(SystemVerilog 1800-2023, UPF 3.1 / CPF, SystemC 3.0 / TLM-2.0, SDC, SystemRDL 2.0 / IP-XACT)"]
  L2["Layer 2: Unified Spine & IR\n(EntityId DesignGraph, OpenUSD-Style Overlays, SSA Netlist, .svdb v2, AtomicChange)"]
  L3["Layer 3: Frozen C11 & Apache Arrow ABI v1.2\n(libsvlang_sdk_c — 49 svsdk_* symbols, zero C++ ABI leakage)"]
  L4["Layer 4: Bindings & Servers\n(C++23 RAII, Python PyCapsule, Safe Rust, TypeScript, LSP 3.17, MCP 2026-07-28, DAP, Surfer WCP)"]

  L0 --> L1 --> L2 --> L3 --> L4
```

## Core Capabilities

### 1. Unified Multi-Domain `EntityId` Graph

All frontends resolve cross-domain links into a single dense `EntityId` graph (`DesignGraph`):

- **IEEE 1800-2023 SystemVerilog & SVA**: modules, ports, nets, classes, assertions, and word-level SSA netlists.
- **IEEE 1801-2024 UPF 3.1 & CPF**: power domains, supply nets, isolation/level-shifter strategies, and retention cells bound to RTL instances.
- **SDC Multi-Mode Timing**: clocks, generated clocks, false paths, and multicycle exceptions linked to RTL pins and registers.
- **Accellera SystemRDL 2.0 & IEEE 1685 IP-XACT**: address maps, registers, bitfields, access policies, and cross-links to RTL CSRs and UVM RAL classes.
- **IEEE 1666-2023 SystemC 3.0 & TLM-2.0**: modules, sockets, and initiator/target bindings.

### 2. Incremental `AnalysisHost` / `AnalysisSnapshot`

- Durability-tiered memoization (`kLow`, `kMedium`, `kHigh`) with input-hash early cutoff and `changed_at` backdating.
- Snapshot-scoped `EpochArena` memory reclamation.
- Cooperative cancellation (`CancelReason::kPendingWrite`) when a concurrent write commits a new VFS revision.

### 3. OpenUSD-Style Non-Destructive Overlays & Provenance

Domain tools and plugins attach precedence-ranked opinions (`kFunctionalDefault` < `kIpSublayer` < `kSocSublayer` < `kModeOverlay` < `kWhatIfOverride`) to any `EntityId` without mutating base RTL facts. `ExplainValueSource` reports both the winning opinion and every shadowed layer.

### 4. Immutable `.svdb` v2 Snapshots & Transactional Refactoring

- **`.svdb` v2**: Binary snapshot serialization for fast cross-process reload, diffing, and Hydra-style merging views.
- **`AtomicChange`**: Macro-aware transactional edits validated against source provenance before committing to host files.

### 5. Frozen C11 ABI v1.2 & Zero-Copy Apache Arrow Plane

`libsvlang_sdk_c` enforces a strict C11 firewall:

- Exports **49 `svsdk_*` C symbols** (`svsdk/c_api.h`, `svsdk/arrow_abi.h`, `svsdk/plugin_abi.h`) with zero leaked C++ (`_Z*`) symbols.
- Host-isolated microkernel: core libraries perform zero direct filesystem I/O, `dlopen`, or subprocess execution; external plugins register via host-injected callbacks (`svsdk_plugin_descriptor_v1`).
- Exports `DesignGraph` entity tables directly through the header-only **Apache Arrow C Data Interface** (`ArrowArray` / `ArrowSchema`), enabling zero-copy ingestion into PyArrow, Polars, DuckDB, and `arrow-rs`.

### 6. Native Protocol Servers (`svlang-cpp`)

Layer 4 ships uniform read-only snapshot servers with `budget_bytes` clamping and cooperative cancellation:

- **LSP 3.17** (`svlang-cpp lsp`)
- **Native MCP 2026-07-28** (`svlang-cpp mcp`) for AI tool workflows
- **DAP v1.71 & Surfer WCP** for waveform and simulation trace integration

## Official Polyglot Bindings

| Language | Package / Header | Mechanism | Documentation |
| :--- | :--- | :--- | :--- |
| **C11** | `<svsdk/c_api.h>` | Direct `libsvlang_sdk_c` | [Multi-Domain SDK API](../api/svlang-sdk.md) |
| **C++23** | `<svsdk/session.hpp>` (`sv::sdk_cpp`) | Header-only RAII wrapper (`std::expected`) | [Multi-Domain SDK API](../api/svlang-sdk.md) |
| **Python** | `svlang_sdk` (`sdk/bindings/python/`) | `ctypes` + Arrow PyCapsule (`__arrow_c_array__`) | [Multi-Domain SDK API](../api/svlang-sdk.md) |
| **Rust** | `svlang-sdk` (`sdk/bindings/rust/`) | Safe FFI wrapper over `libsvlang_sdk_c` | [Multi-Domain SDK API](../api/svlang-sdk.md) |
| **TypeScript** | `@svlang/sdk` (`sdk/bindings/ts/`) | Zero-dependency Node.js MCP & CLI client | [Multi-Domain SDK API](../api/svlang-sdk.md) |

## Building from Source

```bash
cd sdk
cmake --preset release
cmake --build --preset release
ctest --preset release --output-on-failure
```
