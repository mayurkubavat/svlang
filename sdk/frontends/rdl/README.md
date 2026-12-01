# `sv::ir_rdl` — SystemRDL 2.0 & IP-XACT Register-Map Frontend & Overlays

Zero-dependency pure-C++23 (`-fno-exceptions -fno-rtti`) SystemRDL 2.0 and IEEE 1685 IP-XACT XML register-map parser, `DesignGraph` ingester, deterministic JSON dumper, and `PluginRegistry` hook.

## CMake Target & Dependencies

- **Target:** `sv::ir_rdl` (`sv_ir_rdl`, static library, `EXPORT_NAME ir_rdl`)
- **Public dependencies:** `sv::base`, `sv::spine`, `sv::plugin`
- **Public header:** `include/sv/ir_rdl/rdl.hpp`

## Key Types & Functions (`namespace sv::ir_rdl`)

- `RdlField`, `RdlRegister`, `RdlAddrMap`
- `ParseSystemRdl(source)` — parses SystemRDL 2.0 `addrmap`, inline and named `reg` definitions/instantiations, `field` bit slices (`[msb:lsb]` and single-bit `[bit]`), `sw`/`hw`/`reset`/`desc` properties, explicit `@ offset` addressing, and automatic offset progression
- `ParseIpXactXml(xml_source)` — parses IEEE 1685 IP-XACT XML (`ipxact:`, `spirit:`, or unprefixed `component`/`memoryMap`/`addressBlock`/`registerFile`/`register`/`field`) with XML comments, CDATA, entity decoding, access normalization, and register/field reset extraction into `RdlAddrMap`
- `IngestRdlToGraph(graph, map, source_uri = {}, cancel = CancellationToken::None())` — populates `/<addrmap>/<reg>/<field>` entities in `DesignGraph` and attaches `"rdl.register"` (`offset`, `width_bits`, `abs_addr`) and `"rdl.field"` (`msb`, `lsb`, `sw_access`, `hw_access`, `reset`) Applied Domain Overlays
- `DumpRdlJson(map)` — emits deterministic RFC 8259 JSON
- `RegisterRdlPlugin(registry)` — registers `"svlang.frontend.rdl"` (`kFrontend | kOverlaySchema`, extensions `".rdl"` & `".xml"`, schemas `"rdl.register"`, `"rdl.field"`)

## Usage

```cpp
#include "sv/ir_rdl/rdl.hpp"

auto map = sv::ir_rdl::ParseSystemRdl(rdl_source);
auto xml_map = sv::ir_rdl::ParseIpXactXml(ipxact_xml);
if (map.has_value() && xml_map.has_value()) {
  sv::spine::DesignGraph graph;
  (void)sv::ir_rdl::IngestRdlToGraph(graph, *map, "csr.rdl");
  (void)sv::ir_rdl::IngestRdlToGraph(graph, *xml_map, "spi.xml");
  if (auto field = graph.FindByPath("/uart_csr/CTRL/enable"); field.has_value()) {
    auto sw = graph.Overlays().ExplainValueSource(*field, "rdl.field", "sw_access");
    (void)sw;
  }
}
```

## Tests

- [`tests/sdc_rdl_test.cpp`](../../tests/sdc_rdl_test.cpp)
