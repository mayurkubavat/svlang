# `sv::ir_sc` — IEEE 1666-2023 SystemC 3.0 & TLM-2.0 Frontend / Emitter

Zero-dependency pure-C++23 (`-fno-exceptions -fno-rtti`) IEEE 1666-2023 SystemC 3.0 and TLM-2.0 frontend, bidirectional RTL/UVM emitter, `DesignGraph` ingester, and `PluginRegistry` hook.

## CMake Target & Dependencies

- **Target:** `sv::ir_sc` (`sv_ir_sc`, static library, `EXPORT_NAME ir_sc`)
- **Public dependencies:** `sv::base`, `sv::syntax`, `sv::ir_rtl`, `sv::spine`, `sv::plugin`
- **Acyclic invariant:** must not depend on `sv::kdb`, `sv::lint`, `sv::lsp`, `sv::refactor`, `sv::query`, or `sv::c_api`
- **Public header:** `include/sv/ir_sc/systemc.hpp`

## Key Types & Functions (`namespace sv::ir_sc`)

- **Bidirectional SystemC 3.0 <-> RTL Bridge:**
  - `EmitSystemCOptions` (`include_systemc_header`, `emit_metadata`)
  - `EmitSystemC(nl, options)` — emits a deterministic `SC_MODULE` header from `sv::ir_rtl::Netlist`
  - `ParseSystemCModule(sc_source)` — parses an RTL `SC_MODULE` back into a verified `sv::ir_rtl::Netlist`
  - `EmitSystemVerilog(nl)` — emits deterministic IEEE 1800-2023 SystemVerilog RTL from `sv::ir_rtl::Netlist`
- **SV -> UVM-SystemC / CRAVE / FC4SC Bridge:**
  - `EmitUvmOptions` (`include_uvm_headers`, `emit_crave`, `emit_fc4sc`)
  - `EmitUvmTestbench(unit, options)` — maps SV classes, `rand`/`randc`, `constraint`, and `covergroup` ASTs to UVM-SystemC + CRAVE + FC4SC C++
- **TLM-2.0 & SystemC Structural Hierarchy + Spine Integration:**
  - `ScPort`, `ScSocket`, `ScSubInstance`, `ScModuleSummary`
  - `ExtractSystemCHierarchy(sc_source)` — extracts modules (`SC_MODULE` / `struct : sc_module`), ports (`sc_in`/`sc_out`/`sc_inout`), TLM-2.0 initiator/target sockets, signals, `SC_METHOD`/`SC_THREAD`/`SC_CTHREAD` processes, and child module instances
  - `IngestSystemCToGraph(graph, source_uri, sc_source, cancel)` — populates `kScModule`, `kPort`, `kScSocket`, `kVar`, `kProcess`, and `kInstance` entities with `"sc.object"` domain overlay opinions (`kind`, `socket_role`, `bus_width`, `source_uri`) under `LayerPrecedence::kFunctionalDefault`
  - `RegisterSystemCPlugin(registry)` — registers `"svlang.frontend.systemc"` (`kFrontend | kOverlaySchema`, `.sc.h`/`.sc.hpp`/`.sysc.h`, schema `"sc.object"`)

## Usage

```cpp
#include "sv/ir_sc/systemc.hpp"

sv::plugin::PluginRegistry registry;
auto reg_st = sv::ir_sc::RegisterSystemCPlugin(registry);

sv::spine::DesignGraph graph;
auto ing_st = registry.RunFrontend(".sc.h", graph, "dma.sc.h", sc_source);
if (reg_st.has_value() && ing_st.has_value()) {
  if (auto sock = graph.FindByPath("/DmaEngine/axi_m"); sock.has_value()) {
    auto why = graph.Overlays().ExplainValueSource(*sock, "sc.object", "socket_role");
    (void)why;
  }
}
```

## Tests

- [`tests/systemc_test.cpp`](../../tests/systemc_test.cpp) (`sv_systemc_test`)
