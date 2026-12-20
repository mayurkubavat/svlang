# `svlang-sdk` — Pure C++23 & Frozen C11/Arrow Multi-Domain Hardware/EDA Compiler SDK

`svlang-sdk` (`v0.10.4`) is a zero-dependency, pure-C++23 (`-std=c++23 -fno-exceptions -fno-rtti`) multi-domain Hardware/EDA compiler spine and binary-stable C11 SDK unifying **IEEE 1800-2023 SystemVerilog/SVA**, **IEEE 1801-2024 (UPF 3.1)** power intent, **IEEE 1666-2023 SystemC 3.0 & TLM-2.0**, **Synopsys SDC** multi-mode timing constraints, and **Accellera SystemRDL 2.0 / IEEE 1685 IP-XACT** register maps over one dense `EntityId` graph. It powers Salsa-style incremental queries with epoch-scoped memory, parallel post-elaboration IEEE 1800-2023 static analysis (`sv::analysis`), OpenUSD-style non-destructive domain overlays (`ExplainValueSource`), word-level SSA RTL netlists, immutable `.svdb` v2 snapshots, Hydra-style merging views, macro-aware transactional refactoring (`AtomicChange`), a 6-SPI plugin microkernel, a zero-copy Apache Arrow C Data Interface data plane (`libsvlang_sdk_c`), official C++23 / Python / Safe Rust / TypeScript bindings, and uniform LSP 3.17, native MCP 2026-07-28, DAP v1.71, and Surfer WCP servers.

- **Zero third-party runtime dependencies** — pure C++23 STL + strict C11 headers (`svsdk/{c_api,arrow_abi,plugin_abi}.h`).
- **Frozen v1.2 C11 ABI firewall** — `libsvlang_sdk_c` exports *only* 49 `svsdk_*` C symbols (zero leaked C++ `_Z*` symbols, enforced by [`scripts/abi_gate.sh`](scripts/abi_gate.sh)).
- **Polyglot bindings without C++ ABI lock-in** — official [C++23 RAII](bindings/cpp/README.md) (`<svsdk/session.hpp>`), [Python PyCapsule](bindings/python/README.md) (`svlang-sdk`), [Safe Rust](bindings/rust/README.md) (`svlang-sdk`), and [TypeScript/Node.js](bindings/ts/README.md) (`@svlang/sdk`).
- **Zero-copy columnar data plane** — exports `DesignGraph` entity tables directly via the header-only Apache Arrow C Data Interface (`ARROW_C_DATA_INTERFACE`) for PyArrow, DuckDB, Polars, or `arrow-rs`.
- **Host-isolated microkernel** — zero direct filesystem I/O or `dlopen`/`system`/`popen` in core libraries; external dynamic plugins load exclusively via host-injected callbacks.

### Which Layer Should You Target?

| Audience | Recommended Entry Point | Why |
| --- | --- | --- |
| **Compiled EDA Engine Authors** (simulators, formal provers, synthesis frontends) | Layers 0–2 (`find_package(svlang-sdk)` → `sv::sdk` / `sv::syntax`, `sv::sema`, `sv::ir_*`) | Direct zero-overhead C++23 types, SSA `Netlist`, `AnalysisHost`, and `DesignGraph` |
| **DV / CAD Sign-Off Script & Tool Builders** (UPF/SDC/RDL auditors, coverage/cone analytics, custom lint passes) | Layer 3 (`libsvlang_sdk_c` via Python `svlang-sdk` + PyArrow, Safe Rust `svlang-sdk`, or strict C11) | Survives compiler upgrades with zero C++ rebuilds; zero-copy Arrow tables into Polars/DuckDB/PyArrow |
| **IDE & Agentic AI Workflows** | Layer 4 (`svlang-cpp lsp`, `svlang-cpp mcp`, `sv::dap_wcp`, TypeScript `@svlang/sdk`) | Snapshot-enforced read-only isolation, `budget_bytes` clamping, and cooperative cancellation |

---

## Installation

Build and install from the `sdk/` directory (out-of-source builds are enforced via `CMakePresets.json`):

```bash
cd sdk
cmake --preset release
cmake --build --preset release
cmake --install build/release --prefix /usr/local
```

### CMake (`find_package`)

`cmake --install` publishes both `svlang-sdk` (`0.10`) and `svlang` (`0.10`) package configs exporting the `sv::` target namespace:

```cmake
# Recommended: ABI-stable C++23 RAII facade (or link sv::sdk_c directly for C11)
find_package(svlang-sdk 0.10 CONFIG REQUIRED)
target_link_libraries(my_tool PRIVATE sv::sdk_cpp)

# Or full internal C++23 compiler spine (also supports legacy find_package(svlang 0.10 CONFIG REQUIRED))
find_package(svlang 0.10 CONFIG REQUIRED)
target_link_libraries(my_compiler PRIVATE sv::sdk)
```

### `pkg-config` (C11 / FFI / Python / Rust)

```bash
pkg-config --cflags --libs svlang-sdk   # -I<prefix>/include -L<prefix>/lib -lsvlang_sdk_c
```

---

## Quickstart

### C++23 RAII Facade (`sv::sdk_cpp`, `<svsdk/session.hpp>`)

```cpp
#include <cstdio>
#include "svsdk/session.hpp"

int main() {
  svsdk::Host host;
  if (!host.SetFile("rtl/top.sv",
                    "module top(input logic [7:0] a, output logic [7:0] y); assign y = a + 8'd1; endmodule\n")) {
    return 1;
  }
  auto snap = host.TakeSnapshot();
  auto graph = snap ? snap->BuildGraph("top") : std::unexpected(snap.error());
  auto table = graph ? graph->ExportEntitiesArrow() : std::unexpected(graph.error());
  if (!table) return 1;
  std::printf("rev=%llu entities=%zu\n", static_cast<unsigned long long>(snap->Revision()), table->RowCount());
  return 0;
}
```

### Polyglot Small-Tool Examples (<150 LOC Each)

See all five runnable small-tool examples under [`examples/getting_started/`](examples/getting_started/README.md):
- [`c_abi_smoke/main.c`](examples/getting_started/c_abi_smoke/main.c) — Strict C11 end-to-end VFS -> Snapshot -> DesignGraph -> JSON & Arrow -> Lint.
- [`c_plugin/custom_plugin.c`](examples/getting_started/c_plugin/custom_plugin.c) — Strict C11 `svsdk_plugin_descriptor_v1` custom pass authoring overlays.
- [`python_upf_audit/upf_crossing_audit.py`](examples/getting_started/python_upf_audit/upf_crossing_audit.py) — Python + PyArrow zero-copy UPF crossing & provenance auditor (`68` LOC).
- [`cpp_sdc_rdl_audit/sdc_rdl_drift_audit.cpp`](examples/getting_started/cpp_sdc_rdl_audit/sdc_rdl_drift_audit.cpp) — C++23 multi-domain SDC clock & SystemRDL CSR drift auditor (`81` LOC).
- [`rust_cone_svdb_audit/src/main.rs`](examples/getting_started/rust_cone_svdb_audit/src/main.rs) — Safe Rust fanin-cone slicing, Arrow export, and `.svdb` v2 round-trip check (`62` LOC).

---

## Concepts & Features

### 1. Incremental `AnalysisHost` / `AnalysisSnapshot` & Cooperative Cancellation

[`sv::query`](core/query/README.md) provides Salsa-style durability tiers (`kLow`, `kMedium`, `kHigh`), input-hash early cutoff, `changed_at` backdating, snapshot-scoped `EpochArena` reclamation, and automatic `CancelReason::kPendingWrite` cancellation on concurrent edits:

```cpp
#include "sv/query/host.hpp"

sv::query::AnalysisHost host;
host.SetFile("pkg/types.sv", "package types; localparam int W = 8; endpackage\n", sv::Durability::kHigh);
host.SetFile("rtl/top.sv", "module top; endmodule\n", sv::Durability::kLow);

auto snap = host.Snapshot();
auto entry = snap.Vfs().GetEntry("rtl/top.sv");
auto bytes = snap.Memoize<size_t>(
    "byte_len", "rtl/top.sv", entry->durability, entry->content_hash,
    [](const sv::query::AnalysisSnapshot& s) -> sv::Result<size_t> {
      SV_TRY(s.CheckCancelled("byte_len"));
      return s.Vfs().ReadFile("rtl/top.sv")->size();
    },
    [](const size_t& n) { return static_cast<uint64_t>(n); });

// Committing a new revision cancels in-flight readers of `snap` with CancelReason::kPendingWrite.
host.SetFile("rtl/top.sv", "module top; logic q; endmodule\n", sv::Durability::kLow);
```

### 2. OpenUSD-Style Applied Domain Overlays & `ExplainValueSource`

[`sv::spine`](core/spine/README.md) attaches non-mutating, precedence-ranked opinions (`kFunctionalDefault` < `kIpSublayer` < `kSocSublayer` < `kModeOverlay` < `kWhatIfOverride`) to universal `EntityId`s and reports full winning + shadowed provenance:

```cpp
#include "sv/spine/design_graph.hpp"

auto graph = sv::spine::DesignGraph::Build(&elab, &netlist, &upf);
auto id = graph->FindByPath("/top/u_alu/y");
auto mode = graph->Overlays().AddLayer("func_mode", sv::spine::LayerPrecedence::kModeOverlay);
auto override_l = graph->Overlays().AddLayer("what_if", sv::spine::LayerPrecedence::kWhatIfOverride);

graph->Overlays().ApplyOpinion(mode, *id, "upf.power_domain", "domain", std::string("PD_ALU"));
graph->Overlays().ApplyOpinion(override_l, *id, "upf.power_domain", "domain", std::string("PD_AON"));

auto exp = graph->Overlays().ExplainValueSource(*id, "upf.power_domain", "domain");
std::string provenance_json = graph->Overlays().DumpExplanationJson(exp);
auto crossings = graph->FindPowerCrossings();
```

### 3. Transactional Macro-Aware `AtomicChange`

[`sv::refactor`](core/refactor/README.md) stages multi-file edits over immutable `VfsSnapshot`s, rejects edits that erase preprocessor macro invocations (`drops_macro_call`) or introduce parse errors (`introduces_parse_error`), and commits all-or-nothing:

```cpp
#include "sv/refactor/atomic_change.hpp"

auto lint_res = sv::lint::LintBuffer("rtl/top.sv", *vfs.Freeze(1)->ReadFile("rtl/top.sv"));
auto change = sv::refactor::AtomicChange::FromLintFindings("rtl/top.sv", lint_res.findings);

sv::refactor::PreviewOptions opts{.allow_unsafe = false, .reject_macro_drops = true, .verify_parse = true};
auto preview = change.ApplyToVfs(vfs, /*next_rev=*/2, opts);
if (preview && preview->ok) {
  std::string diff = preview->combined_unified_diff;
}
```

### 4. 6-SPI Microkernel Plugins

[`sv::plugin`](core/plugin/README.md) (`PluginRegistry`) and [`svsdk/plugin_abi.h`](abi/c/README.md) (`svsdk_plugin_descriptor_v1`) support `kFrontend`, `kOverlaySchema`, `kPass`, `kBackend`, `kSidecar`, and `kProjection` plugins in deterministic sorted `id` order:

```cpp
#include "sv/plugin/registry.hpp"

sv::plugin::PluginRegistry reg;
(void)reg.RegisterCoreBuiltins();  // svlang.frontend.sv, svlang.overlay.upf, svlang.pass.power_crossings

sv::plugin::PluginDescriptor desc;
desc.manifest.id = "acme.pass.clock_audit";
desc.manifest.name = "Clock Audit";
desc.manifest.version = "1.0.0";
desc.manifest.capabilities = static_cast<uint32_t>(sv::plugin::PluginCapability::kPass);
desc.on_pass = [](sv::spine::DesignGraph& g, const sv::CancellationToken& c) -> sv::Status {
  SV_TRY(c.Check("acme.pass.clock_audit"));
  (void)g.FindPowerCrossings();
  return sv::OkStatus();
};
(void)reg.RegisterPlugin(std::move(desc));
(void)reg.RunPasses(*graph);
```

### 5. Zero-Copy Apache Arrow C Data Interface / PyArrow

`svsdk_graph_export_entities_arrow` exports a 6-column Arrow StructArray (`entity_id:I`, `parent_id:I`, `kind:u`, `name:u`, `path:u`, `width:I`) with self-contained release callbacks — importable zero-copy into PyArrow, DuckDB, or Polars via the official Python [`svlang-sdk`](bindings/python/README.md) package's PyCapsule protocol (`__arrow_c_array__`):

```python
import pyarrow as pa
from svlang_sdk import Durability, Host

with Host() as host:
    host.set_file("rtl/top.sv", "module top(input logic a, output logic y); assign y = a; endmodule\n", Durability.LOW)
    with host.take_snapshot() as snap:
        with snap.build_graph("top") as graph:
            pa_arr = pa.array(graph.entities_arrow())  # zero-copy PyCapsule import
            print(pa_arr.field("name").to_pylist(), pa_arr.field("kind").to_pylist())
```

---

## Architecture

Strict 6-layer acyclic dependency graph enforced by [`scripts/gate.sh`](scripts/gate.sh) and `CMAKE_VERIFY_INTERFACE_HEADER_SETS=ON`:

| Layer | Directory | CMake Targets | Responsibility |
| --- | --- | --- | --- |
| **Layer 0 — Core Foundation** | [`core/base/`](core/base/README.md), [`core/query/`](core/query/README.md) | `sv::base`, `sv::query` | Strong IDs, `Result<T>`, `Arena`/`EpochArena`, `SideTable`, `Logic4`, RFC 8259 JSON, `CheckedRangeSpan`, `WorkPool`, `VfsOverlay`/`VfsSnapshot`, `CancellationToken`, and Salsa-style `AnalysisHost`/`AnalysisSnapshot`. |
| **Layer 1 — Frontends** | [`frontends/sv/`](frontends/sv/README.md), [`frontends/upf/`](frontends/upf/README.md), [`frontends/systemc/`](frontends/systemc/README.md), [`frontends/sdc/`](frontends/sdc/README.md), [`frontends/rdl/`](frontends/rdl/README.md) | `sv::syntax`, `sv::sema`, `sv::ir_power`, `sv::ir_sc`, `sv::ir_sdc`, `sv::ir_rdl` | IEEE 1800-2023 SV parser/elaborator, IEEE 1801-2024 (UPF 3.1) low-power parser/checker, IEEE 1666-2023 SystemC 3.0 & TLM-2.0, Synopsys SDC multi-mode timing overlays, and SystemRDL 2.0 / IEEE 1685 IP-XACT register maps. |
| **Layer 1.5 — Static Analysis** | [`analysis/`](analysis/README.md) | `sv::analysis` | Parallel post-elaboration IEEE 1800-2023 static analysis (`AnalysisManager`, bit-range LSP driver tracking, CFG definite-assignment & latch analysis, unique/priority case & assertion checking). |
| **Layer 2 — IR, Views & Persistence** | [`ir/rtl/`](ir/rtl/README.md), [`ir/svdb/`](ir/svdb/README.md), [`ir/views/`](ir/views/README.md), [`ir/kdb/`](ir/kdb/README.md), [`core/spine/`](core/spine/README.md), [`core/plugin/`](core/plugin/README.md) | `sv::ir_rtl`, `sv::db`, `sv::views`, `sv::kdb`, `sv::spine`, `sv::plugin` | Word-level SSA `Netlist` + `PassManager`, opt-in immutable content-addressed `.svdb` v2 container + causal traces/sidecars, Hydra 2.0 `MergingViewIndex` / `UiBridge` / DICE `ArtifactCache`, legacy `.svkdb` v1, multi-domain `DesignGraph` + layered overlays, and 6-SPI `PluginRegistry`. |
| **Layer 3 — ABI & Bindings** | [`abi/c/`](abi/c/README.md), [`bindings/cpp/`](bindings/cpp/README.md), [`bindings/python/`](bindings/python/README.md), [`bindings/rust/`](bindings/rust/README.md), [`bindings/ts/`](bindings/ts/README.md) | `sv::sdk_c`, `sv::c_api`, `sv::sdk_cpp`, `sv::sdk`, Python `svlang-sdk`, Rust `svlang-sdk`, TypeScript `@svlang/sdk` | Frozen v1.2 C11 ABI (`libsvlang_sdk_c`, 49 `svsdk_*` symbols), Apache Arrow C Data Interface, C11 plugin SPI, C++23 RAII, Python PyCapsule, Safe Rust, and TypeScript/Node.js MCP+WCP bindings. |
| **Layer 4 — Tools, MCP, DAP/WCP & CLI** | [`tools/lint/`](tools/lint/README.md), [`tools/lsp/`](tools/lsp/README.md), [`tools/mcp/`](tools/mcp/README.md), [`tools/dap_wcp/`](tools/dap_wcp/README.md), [`core/refactor/`](core/refactor/README.md), [`apps/`](apps/README.md) | `sv::lint`, `sv::lsp`, `sv::mcp`, `sv::dap_wcp`, `sv::refactor`, `svlang-cpp` | Static SV/UVM linter + `--fix`, LSP 3.17 server, native MCP 2026-07-28 server SDK (`TaskStore`, 15 DB-free tools, `RegisterTool`), DAP v1.71 + Surfer-compatible WCP servers, macro-aware transactional `AtomicChange`, and `svlang-cpp` CLI (`check`, `lint`, `lsp`, `mcp`, ...). |

---

## Component Documentation

- **Core Runtime & Microkernel ([`core/README.md`](core/README.md))**
  - [`core/base/README.md`](core/base/README.md) — `sv::base` (IDs, `Result<T>`, `Arena`/`EpochArena`, `SideTable`, `Logic4`, VFS, cancellation, diagnostics)
  - [`core/query/README.md`](core/query/README.md) — `sv::query` (`AnalysisHost`, `AnalysisSnapshot`, durability, early cutoff)
  - [`core/spine/README.md`](core/spine/README.md) — `sv::spine` (`CanonicalPath`, `OverlayRegistry`, `DesignGraph`)
  - [`core/refactor/README.md`](core/refactor/README.md) — `sv::refactor` (macro-aware transactional `AtomicChange`)
  - [`core/plugin/README.md`](core/plugin/README.md) — `sv::plugin` (6-SPI `PluginRegistry` & JSON manifests)
- **Frontends ([`frontends/README.md`](frontends/README.md))**
  - [`frontends/sv/README.md`](frontends/sv/README.md) — `sv::syntax` & `sv::sema` (IEEE 1800-2023 SV parser & elaborator)
  - [`frontends/upf/README.md`](frontends/upf/README.md) — `sv::ir_power` (IEEE 1801-2024 UPF 3.1 parser & LP checker)
  - [`frontends/systemc/README.md`](frontends/systemc/README.md) — `sv::ir_sc` (IEEE 1666-2023 SystemC 3.0 & TLM-2.0 frontend/emitter)
  - [`frontends/sdc/README.md`](frontends/sdc/README.md) — `sv::ir_sdc` (Synopsys SDC multi-mode timing constraint parser & overlays)
  - [`frontends/rdl/README.md`](frontends/rdl/README.md) — `sv::ir_rdl` (SystemRDL 2.0 & IEEE 1685 IP-XACT register-map frontend)
- **Static Analysis ([`analysis/README.md`](analysis/README.md))** — `sv::analysis` (parallel post-elaboration LSP driver tracking, CFG dataflow/latch analysis, case/assertion checking)
- **IR, Views & Persistence ([`ir/README.md`](ir/README.md))**
  - [`ir/rtl/README.md`](ir/rtl/README.md) — `sv::ir_rtl` (word-level SSA `Netlist`, `PassManager`, emitters)
  - [`ir/svdb/README.md`](ir/svdb/README.md) — `sv::db` (opt-in immutable `.svdb` v2 snapshots, causal traces, sidecars)
  - [`ir/views/README.md`](ir/views/README.md) — `sv::views` (Hydra 2.0 `MergingViewIndex`, `UiBridge`, DICE `ArtifactCache`)
  - [`ir/kdb/README.md`](ir/kdb/README.md) — `sv::kdb` (legacy `.svkdb` v1, `informal` formal bundles, BTOR2 CEX replay)
- **Tools ([`tools/README.md`](tools/README.md))**
  - [`tools/lint/README.md`](tools/lint/README.md) — `sv::lint` (static linter, waivers, `--fix`)
  - [`tools/lsp/README.md`](tools/lsp/README.md) — `sv::lsp` (LSP 3.17 JSON-RPC server)
  - [`tools/mcp/README.md`](tools/mcp/README.md) — `sv::mcp` (extensible native MCP 2026-07-28 server SDK + `TaskStore`)
  - [`tools/dap_wcp/README.md`](tools/dap_wcp/README.md) — `sv::dap_wcp` (DAP v1.71 trace stepper & Surfer-compatible WCP server)
- **CLI Applications ([`apps/README.md`](apps/README.md))** — `svlang-cpp` standalone parity CLI
- **ABI & Language Bindings ([`abi/README.md`](abi/README.md), [`bindings/README.md`](bindings/README.md))**
  - [`abi/c/README.md`](abi/c/README.md) — `sv::sdk_c` & `sv::c_api` (frozen v1.2 C11 ABI, Arrow C Data Interface, C plugin SPI)
  - [`bindings/cpp/README.md`](bindings/cpp/README.md) — `sv::sdk_cpp` (header-only C++23 RAII `<svsdk/session.hpp>`)
  - [`bindings/python/README.md`](bindings/python/README.md) — Python `svlang-sdk` (`ctypes` + Arrow PyCapsule)
  - [`bindings/rust/README.md`](bindings/rust/README.md) — Rust `svlang-sdk-sys` + `svlang-sdk` (safe RAII, zero external crates)
  - [`bindings/ts/README.md`](bindings/ts/README.md) — TypeScript/Node.js `@svlang/sdk` (MCP 2026-07-28 + `AbortSignal` + WCP)
- **Examples, API Docs, Agent Skills & Metadata**
  - [`docs/Doxyfile`](docs/Doxyfile) & [`docs/Doxyfile.internals`](docs/Doxyfile.internals) — Doxygen public API (`WARN_AS_ERROR = YES`) and full internals reference generators
  - [`examples/README.md`](examples/README.md) — standalone C11 examples, fixtures, and deep-dive roadmap
  - [`skills/svlang-sdk/SKILL.md`](skills/svlang-sdk/SKILL.md) — AI agent engineering skill & topic references
  - [`llms.txt`](llms.txt) — machine-readable sitemap for LLM/agent ingestion
  - [`CHANGELOG.md`](CHANGELOG.md) — release history

---

## Verification

```bash
./scripts/gate.sh                                    # 7-stage gate: fmt/DAG, dev+headers, clang-tidy, ASan/UBSan, TSan, Release, abi_gate, install+examples
./scripts/abi_gate.sh                                # Strict C11/C++23 header hygiene + libsvlang_sdk_c symbol export firewall (49 svsdk_* / 0 _Z*)
(cd .. && doxygen sdk/docs/Doxyfile)                 # Public API reference (run from repo root; 0 warnings under WARN_AS_ERROR = YES)
python3 ./scripts/lint_parity_gate.py --all          # Paired bad.sv/good.sv lint fixture & --fix parity (428/428)
python3 ./scripts/diff_rust_gate.py                  # Differential parity vs Rust svlang + lossless trivia check
```

## Publication & Citation

If you use `svlang-sdk` in academic or industrial work, please cite:

> M. Kubavat, M. Kubavat, and Y. Kubavat, "svlang-sdk: A Zero-Dependency Multi-Domain Compiler SDK for Modular VLSI Frontend Verification and EDA," arXiv preprint [arXiv:2612.03431](https://arxiv.org/abs/2612.03431), Dec. 2026.
