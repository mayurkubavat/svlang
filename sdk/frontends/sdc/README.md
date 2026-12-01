# `sv::ir_sdc` — Synopsys Design Constraints (SDC) Frontend & Multi-Mode Overlays

Zero-dependency pure-C++23 (`-fno-exceptions -fno-rtti`) SDC timing constraint parser, OpenUSD-style multi-apply named overlay applier, deterministic JSON dumper, and `PluginRegistry` hook.

## CMake Target & Dependencies

- **Target:** `sv::ir_sdc` (`sv_ir_sdc`, static library, `EXPORT_NAME ir_sdc`)
- **Public dependencies:** `sv::base`, `sv::spine`, `sv::plugin`
- **Public header:** `include/sv/ir_sdc/sdc.hpp`

## Key Types & Functions (`namespace sv::ir_sdc`)

- `SdcClock`, `SdcIoDelay`, `SdcException`, `SdcConstraints`
- `ParseSdc(source, mode_name = "default")` — parses `#` comments, backslash line continuations, `create_clock`, `create_generated_clock`, `set_input_delay`, `set_output_delay`, `set_false_path`, `set_multicycle_path`, and `set_clock_groups`
- `ApplySdcOverlay(graph, sdc, source_uri = {}, cancel = CancellationToken::None())` — matches targets against `DesignGraph` entities (`CanonicalPath::MatchesGlob` and leaf-name matching) and attaches multi-apply named overlays `"sdc.clock:<mode>"`, `"sdc.io_delay:<mode>"`, and `"sdc.exception:<mode>"` under `LayerPrecedence::kModeOverlay`
- `DumpSdcJson(sdc)` — emits deterministic RFC 8259 JSON
- `RegisterSdcPlugin(registry)` — registers `"svlang.frontend.sdc"` (`kFrontend | kOverlaySchema`, `.sdc`, schemas `"sdc.clock"`, `"sdc.io_delay"`, `"sdc.exception"`)

## Usage

```cpp
#include "sv/ir_sdc/sdc.hpp"

auto func_sdc = sv::ir_sdc::ParseSdc(func_text, "func");
auto scan_sdc = sv::ir_sdc::ParseSdc(scan_text, "scan");
if (func_sdc.has_value() && scan_sdc.has_value()) {
  (void)sv::ir_sdc::ApplySdcOverlay(graph, *func_sdc, "func.sdc");
  (void)sv::ir_sdc::ApplySdcOverlay(graph, *scan_sdc, "scan.sdc");
  if (auto clk = graph.FindByPath("/top/clk"); clk.has_value()) {
    auto func_p = graph.Overlays().ExplainValueSource(*clk, "sdc.clock:func", "period_ns");
    auto scan_p = graph.Overlays().ExplainValueSource(*clk, "sdc.clock:scan", "period_ns");
    (void)func_p;
    (void)scan_p;
  }
}
```

## Tests

- [`tests/sdc_rdl_test.cpp`](../../tests/sdc_rdl_test.cpp)
