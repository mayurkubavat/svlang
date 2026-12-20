# svlang-sdk — Pure C++23 & C11 ABI SystemVerilog / EDA SDK {#mainpage}

**svlang-sdk** (`0.10.4`) is a zero-dependency, `-fno-exceptions -fno-rtti` C++23 compiler,
elaboration, static analysis, multi-domain design graph, and EDA tooling SDK with a frozen
versioned C11 ABI (`v1.2`, 49 exported `svsdk_*` symbols, 0 leaked C++ symbols) and a thin
header-only C++23 RAII facade (`<svsdk/session.hpp>`).

## Layered Architecture (Acyclic Vertical Spine)

| Layer | Libraries | Responsibilities |
|---|---|---|
| **Layer 0 — Core** | `sv::base`, `sv::query` | 4-state `Logic4`, diagnostics, arenas, work pool, RFC 8259 JSON, overflow-safe `CheckedRangeSpan`, VFS snapshots, Salsa-style incremental `AnalysisHost` |
| **Layer 1 — Frontends** | `sv::syntax`, `sv::sema`, `sv::ir_power`, `sv::ir_sc`, `sv::ir_sdc`, `sv::ir_rdl` | IEEE 1800-2023 preprocessor/parser/AST, elaboration, constant evaluation, type/call resolution, UPF/CPF, SystemC, SDC, SystemRDL / IP-XACT |
| **Layer 1.5 — Analysis** | `sv::analysis` | Bit-level multi-driver tracking, CRTP lattice dataflow & inferred-latch detection, case decision & assertion checks |
| **Layer 2 — IR & Spine** | `sv::ir_rtl`, `sv::spine`, `sv::kdb`, `sv::db`, `sv::views`, `sv::plugin` | Word-level RTL netlist IR & lowering, canonical-path `DesignGraph`, layered overlays, `.svkdb` / `.svdb` persistence, merging UI bridge, microkernel plugin registry |
| **Layer 3 — ABI & Bindings** | `sv::c_api`, `sv::sdk_c`, `sv::sdk_cpp`, `sv::sdk` | Frozen C11 ABI (`svsdk/c_api.h`), Apache Arrow C Data Interface (`svsdk/arrow_abi.h`), v1 C plugin SPI (`svsdk/plugin_abi.h`), header-only C++23 RAII facade (`svsdk/session.hpp`) |
| **Layer 4 — Tools** | `sv::lint`, `sv::refactor`, `sv::lsp`, `sv::mcp`, `sv::dap_wcp` | Static linter & safe `--fix`, macro-aware transactional `AtomicChange`, LSP server, native MCP 2026-07-28 server, DAP/WCP waveform debug servers |

## Key Invariants

- **Error handling:** All C++23 core targets build with `-fno-exceptions -fno-rtti`. Recoverable
  errors propagate by value via `sv::Result<T>` (`std::expected<T, sv::Error>`).
- **ABI firewall:** `libsvlang_sdk_c` exports strictly `svsdk_*` C11 entry points with hidden C++
  visibility. Callers own handles returned by `_create` / `_take` / `out_*` and free them with the
  matching `_destroy` / `svsdk_string_destroy` routine.
- **Zero third-party runtime dependencies:** Every parser, JSON codec, Arrow struct, and protocol
  engine is implemented directly on the C++23 standard library.
