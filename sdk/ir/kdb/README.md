# `sv::kdb` — `.svkdb` v1 Compiled Knowledge DB & `informal` Artifact Bridge

Provides deterministic, FNV-1a checksummed `.svkdb` v1 binary persistence for `sv::ir_rtl::Netlist` + optional `sv::ir_power::PowerIntent`, zero-FFI compiled formal artifact bundle emission for `informal`, and closed-loop BTOR2 counterexample witness parsing with deterministic SystemVerilog replay testbench generation.

## CMake Target & Dependencies

- **Target:** `sv::kdb` (`sv_kdb`, static library)
- **Public dependencies:** `sv::ir_power`, `sv::ir_rtl`, `sv::base`
- **Public header:** `include/sv/kdb/kdb.hpp`

## Key Types & Functions (`namespace sv::kdb`)

- **Binary KDB Persistence:** `kSvkdbFormatVersion` (`1u`), `KdbSnapshot` (`format_version`, `producer`, `netlist`, `power_intent`), `SerializeKdb(snapshot)`, `DeserializeKdb(bytes)`, `SaveKdbFile(snapshot, path)`, `LoadKdbFile(path)`
- **Formal Bundle Emission:** `InformalBundleResult` (`btor2_path`, `aiger_path`, `kdb_path`, `manifest_path`, `power_json_path`), `EmitInformalBundle(snapshot, out_dir)` — writes `design.btor2`, `design.aag`, `design.svkdb`, optional `power_intent.json`, and `manifest.json`
- **Counterexample Replay:** `WitnessFrame`, `WitnessTrace`, `ParseBtor2Witness(witness_text, nl)`, `EmitReplayTestbench(trace, nl)`

## Usage

```cpp
#include "sv/kdb/kdb.hpp"

sv::kdb::KdbSnapshot snap;
snap.netlist = std::move(netlist);
snap.power_intent = std::move(power_intent);

auto bytes = sv::kdb::SerializeKdb(snap);
auto restored = sv::kdb::DeserializeKdb(*bytes);
auto bundle = sv::kdb::EmitInformalBundle(*restored, "out/formal_bundle");
(void)bundle;
```

## Tests

- [`tests/test_power_kdb.cpp`](../../tests/test_power_kdb.cpp) (`sv_power_kdb_test`)
