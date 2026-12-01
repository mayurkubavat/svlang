# `svlang-sdk` — Pure C++23 & Frozen C11 ABI Hardware/EDA Compiler SDK

`svlang-sdk` (`v0.7.0`) is a zero-dependency, pure-C++23 (`-std=c++23 -fno-exceptions -fno-rtti`) Hardware/EDA compiler spine and binary-stable C11 SDK covering IEEE 1800-2023 SystemVerilog parsing and elaboration, word-level RTL netlists, IEEE 1801-2024 (UPF 3.1) power intent, static linting & LSP 3.17, Salsa-style incremental queries, an OpenUSD-style layered `DesignGraph`, macro-aware transactional refactoring, a 6-SPI plugin microkernel, and zero-copy Apache Arrow C Data Interface export (`libsvlang_sdk_c`).

- **Zero third-party runtime dependencies** — pure C++23 STL + strict C11 headers (`svsdk/{c_api,arrow_abi,plugin_abi}.h`).
- **Frozen v1.0 C11 ABI firewall** — `libsvlang_sdk_c` exports *only* `svsdk_*` C symbols (zero leaked C++ `_Z*` symbols, enforced by [`scripts/abi_gate.sh`](scripts/abi_gate.sh)).
- **Header-only C++23 RAII facade** — `<svsdk/session.hpp>` (`sv::sdk_cpp`) wraps `libsvlang_sdk_c` using `std::expected` with zero internal `sv/*` headers.
- **Zero-copy columnar data plane** — exports `DesignGraph` entity tables directly via the official Apache Arrow C Data Interface (`ARROW_C_DATA_INTERFACE`) for PyArrow, DuckDB, Polars, or `arrow-rs`.
- **Host-isolated microkernel** — zero direct filesystem I/O or `dlopen`/`system`/`popen` in core libraries; external dynamic plugins load exclusively via host-injected callbacks.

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

`cmake --install` publishes both `svlang-sdk` (`0.7`) and `svlang` (`0.6`) package configs exporting the `sv::` target namespace:

```cmake
# Recommended: ABI-stable C++23 RAII facade (or link sv::sdk_c directly for C11)
find_package(svlang-sdk 0.7 CONFIG REQUIRED)
target_link_libraries(my_tool PRIVATE sv::sdk_cpp)

# Or full internal C++23 compiler spine (also supports legacy find_package(svlang 0.6 CONFIG REQUIRED))
find_package(svlang 0.6 CONFIG REQUIRED)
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

### Pure C11 ABI (`sv::sdk_c`, `<svsdk/c_api.h>`)

See the standalone, CI-verified C11 examples under [`examples/getting_started/`](examples/getting_started/README.md):
- [`examples/getting_started/c_abi_smoke/main.c`](examples/getting_started/c_abi_smoke/main.c) — VFS -> Snapshot -> DesignGraph -> JSON & Arrow -> Lint.
- [`examples/getting_started/c_plugin/custom_plugin.c`](examples/getting_started/c_plugin/custom_plugin.c) — `svsdk_plugin_descriptor_v1` custom pass authoring overlays.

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

`svsdk_graph_export_entities_arrow` exports a 6-column Arrow StructArray (`entity_id:I`, `parent_id:I`, `kind:u`, `name:u`, `path:u`, `width:I`) with self-contained release callbacks — importable directly into PyArrow, DuckDB, or Polars without copying buffers:

```python
import ctypes, pyarrow as pa

lib = ctypes.CDLL("libsvlang_sdk_c.so")  # or .dylib on macOS
# Allocate ArrowSchema & ArrowArray buffers (matching svsdk/arrow_abi.h) and call:
# lib.svsdk_graph_export_entities_arrow(graph, ctypes.byref(schema), ctypes.byref(array), None)
struct_arr = pa.Array._import_from_c(ctypes.addressof(array), ctypes.addressof(schema))
table = pa.Table.from_arrays(
    [struct_arr.field(i) for i in range(struct_arr.type.num_fields)],
    names=[f.name for f in struct_arr.type],
)
```

---

## Architecture

Strict 5-layer acyclic dependency graph enforced by [`scripts/gate.sh`](scripts/gate.sh) and `CMAKE_VERIFY_INTERFACE_HEADER_SETS=ON`:

| Layer | Directory | CMake Targets | Responsibility |
| --- | --- | --- | --- |
| **Layer 0 — Core Foundation** | [`core/base/`](core/base/README.md), [`core/query/`](core/query/README.md) | `sv::base`, `sv::query` | Strong IDs, `Result<T>`, `Arena`/`EpochArena`, `SideTable`, `Logic4`, `VfsOverlay`/`VfsSnapshot`, `CancellationToken`, and Salsa-style `AnalysisHost`/`AnalysisSnapshot`. |
| **Layer 1 — Frontends** | [`frontends/sv/`](frontends/sv/README.md), [`frontends/upf/`](frontends/upf/README.md) | `sv::syntax`, `sv::sema`, `sv::ir_power` | IEEE 1800-2023 SV lexing (lossless trivia), preprocessing, parsing, elaboration, and IEEE 1801-2024 (UPF 3.1) low-power parsing & checking. |
| **Layer 2 — IR, Spine & Plugins** | [`ir/rtl/`](ir/rtl/README.md), [`ir/kdb/`](ir/kdb/README.md), [`core/spine/`](core/spine/README.md), [`core/plugin/`](core/plugin/README.md) | `sv::ir_rtl`, `sv::kdb`, `sv::spine`, `sv::plugin` | Word-level SSA `Netlist` + `PassManager` + BTOR2/AIGER/Yosys emitters, `.svkdb` v1 + `informal` bundle/CEX bridge, multi-domain `DesignGraph` + layered overlays, and 6-SPI `PluginRegistry`. |
| **Layer 3 — ABI & Bindings** | [`abi/c/`](abi/c/README.md), [`bindings/cpp/`](bindings/cpp/README.md) | `sv::sdk_c`, `sv::c_api`, `sv::sdk_cpp`, `sv::sdk` | Frozen v1.0 C11 ABI (`libsvlang_sdk_c`), Apache Arrow C Data Interface, C11 plugin SPI, header-only C++23 RAII facade (`<svsdk/session.hpp>`), and umbrella `sv::sdk` target. |
| **Layer 4 — Tools & CLI** | [`tools/lint/`](tools/lint/README.md), [`tools/lsp/`](tools/lsp/README.md), [`core/refactor/`](core/refactor/README.md), `apps/cli/` | `sv::lint`, `sv::lsp`, `sv::refactor`, `svlang-cpp` | Static SV/UVM linter + fixed-point `--fix`, LSP 3.17 server, macro-aware transactional `AtomicChange`, and standalone `svlang-cpp` parity CLI. |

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
- **IR & Persistence ([`ir/README.md`](ir/README.md))**
  - [`ir/rtl/README.md`](ir/rtl/README.md) — `sv::ir_rtl` (word-level SSA `Netlist`, `PassManager`, BTOR2/AIGER/Yosys emitters)
  - [`ir/kdb/README.md`](ir/kdb/README.md) — `sv::kdb` (`.svkdb` v1, `informal` formal bundles, BTOR2 CEX replay)
- **Tools ([`tools/README.md`](tools/README.md))**
  - [`tools/lint/README.md`](tools/lint/README.md) — `sv::lint` (static linter, waivers, `--fix`)
  - [`tools/lsp/README.md`](tools/lsp/README.md) — `sv::lsp` (LSP 3.17 JSON-RPC server)
- **ABI & Language Bindings ([`abi/README.md`](abi/README.md), [`bindings/README.md`](bindings/README.md))**
  - [`abi/c/README.md`](abi/c/README.md) — `sv::sdk_c` & `sv::c_api` (frozen v1.0 C11 ABI, Arrow C Data Interface, C plugin SPI)
  - [`bindings/cpp/README.md`](bindings/cpp/README.md) — `sv::sdk_cpp` (header-only C++23 RAII `<svsdk/session.hpp>`)
- **Examples, Agent Skills & Metadata**
  - [`examples/README.md`](examples/README.md) — standalone C11 examples, fixtures, and deep-dive roadmap
  - [`skills/svlang-sdk/SKILL.md`](skills/svlang-sdk/SKILL.md) — AI agent engineering skill & topic references
  - [`llms.txt`](llms.txt) — machine-readable sitemap for LLM/agent ingestion
  - [`CHANGELOG.md`](CHANGELOG.md) — release history

---

## Verification

```bash
./scripts/gate.sh                                    # 7-stage gate: fmt/DAG, dev+headers, clang-tidy, ASan/UBSan, TSan, Release, abi_gate, install+examples
./scripts/abi_gate.sh                                # Strict C11/C++23 header hygiene + libsvlang_sdk_c symbol export firewall
python3 ./scripts/diff_rust_gate.py                  # Differential parity vs Rust svlang + lossless trivia check
```
