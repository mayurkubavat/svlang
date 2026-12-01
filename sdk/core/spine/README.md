# `sv::spine` — Unified Multi-Domain Design Graph & Layered Overlays

Bridges SystemVerilog elaboration (`sv::sema::ElaboratedDesign`), word-level RTL netlists (`sv::ir_rtl::Netlist`), IEEE 1801 UPF power intent (`sv::ir_power::PowerIntent`), and external plugin domains (SystemC, SDC, RDL) into a single dense-`EntityId` graph with OpenUSD-style non-mutating layered overlays.

## CMake Target & Dependencies

- **Target:** `sv::spine` (`sv_spine`, static library)
- **Public dependencies:** `sv::base`, `sv::syntax`, `sv::sema`, `sv::ir_rtl`, `sv::ir_power`
- **Acyclic invariant:** must not depend on `sv::query`, `sv::kdb`, `sv::lint`, `sv::refactor`, `sv::plugin`, or `sv::lsp`
- **Public headers (`include/sv/spine/`):** `canonical_path.hpp`, `overlay.hpp`, `design_graph.hpp`

## Key Types & Functions (`namespace sv::spine`)

- **Canonical paths (`canonical_path.hpp`):** `CanonicalPath` (`Root()`, `Parse()`, `JoinChild()`, `WithProperty()`, `WithDomain()`, `Parent()`, `LeafName()`, `PropertyName()`, `DomainName()`, `Segments()`, `MatchesGlob()`)
- **Layered overlays (`overlay.hpp`):**
  - `LayerPrecedence` (`kFunctionalDefault` < `kIpSublayer` < `kSocSublayer` < `kModeOverlay` < `kWhatIfOverride`)
  - `OverlayValue` (`std::variant<bool, int64_t, uint64_t, double, std::string, std::vector<std::string>>`), `OverlayOpinion`, `ValueExplanation`
  - `OverlayRegistry`: `AddLayer()`, `ApplyOpinion()`, `HasSchema()`, `GetValue()`, `ExplainValueSource()`, `SchemasForEntity()`, `DumpEntityOverlaysJson()`, `DumpExplanationJson()`
- **Design graph (`design_graph.hpp`):**
  - `EntityKind` (`kRoot`, `kModule`, `kInstance`, `kPort`, `kNet`, `kVar`, `kProcess`, `kMemory`, `kPowerDomain`, `kPowerSwitch`, `kIsolationRule`, `kScModule`, `kScSocket`, `kCustom`), `EntityRecord`, `EdgeRecord`, `ConeSlice`, `PowerCrossing`
  - `DesignGraph`: `Build(elab, nl, upf, cancel)`, `AddEntity()`, `AddEdge()`, `MergeDesign()`, `ApplyPowerIntent()`, `FindByPath()`, `Children()`, `Overlays()`, `ResolvePowerDomain()`, `FaninCone()`, `FanoutCone()`, `FindPowerCrossings()`, `ExportEntitiesJson()`, `ExportConeJson()`

## Usage

```cpp
#include "sv/spine/design_graph.hpp"

auto graph = sv::spine::DesignGraph::Build(&elab, &netlist, &power_intent);
if (graph.has_value()) {
  if (auto id = graph->FindByPath("/top/y")) {
    auto layer = graph->Overlays().AddLayer("what_if", sv::spine::LayerPrecedence::kWhatIfOverride);
    graph->Overlays().ApplyOpinion(layer, *id, "upf.power_domain", "domain", std::string("PD_AON"));
    auto exp = graph->Overlays().ExplainValueSource(*id, "upf.power_domain", "domain");
    auto json = graph->Overlays().DumpExplanationJson(exp);
    auto cone = graph->FaninCone(*id, /*max_depth=*/8, /*max_nodes=*/256);
    (void)json;
    (void)cone;
  }
}
```

## Tests

- [`tests/spine_plugin_test.cpp`](../../tests/spine_plugin_test.cpp) (`sv_spine_plugin_test`)
