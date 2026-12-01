# `sv::ir_power` — IEEE 1801-2024 (UPF 3.1) Low-Power Frontend & Checker

Pure-C++23 IEEE 1801-2024 (UPF 3.1) script parser, `PowerIntent` domain model, static structural/semantic low-power checker, and deterministic RFC 8259 JSON exporter. Consumed directly by `sv::spine` (as `kSocSublayer` overlays), `sv::kdb` (`.svkdb` v1 + `informal` formal bundles), and downstream EDA simulators.

## CMake Target & Dependencies

- **Target:** `sv::ir_power` (`sv_ir_power`, static library)
- **Public dependencies:** `sv::ir_rtl`, `sv::sema`, `sv::base`
- **Acyclic invariant:** must not depend on `sv::spine`, `sv::kdb`, `sv::lint`, `sv::refactor`, `sv::plugin`, or `sv::lsp`
- **Public header:** `include/sv/ir_power/upf.hpp`

## Key Types & Functions (`namespace sv::ir_power`)

- **Enums:** `ClampValue` (`kZero`, `kOne`, `kLatch`, `kAny`), `IsolationSense` (`kHigh`, `kLow`), `PowerStateKind` (`kOn`, `kOff`, `kRetain`, `kPartialOn`), `LpViolationSeverity` (`kWarning`, `kError`)
- **UPF IR Objects:** `SupplyPort`, `SupplyNet`, `SupplySet`, `PowerDomain`, `PowerSwitch`, `IsolationRule`, `RetentionRule`, `LevelShifterRule`, `PowerState`, `PstRow`, `PowerStateTable`, `PowerIntent` (`FindDomain`, `FindSupplySet`, `HasSwitchableDomain`)
- **Validation & I/O:**
  - `ParseUpf(source, base_dir, diags)` / `ParseUpfFile(path, diags)`
  - `ValidatePowerIntent(intent, design, nl)` returning `std::vector<LpViolation>` (`LP-DOM-*`, `LP-SW-*`, `LP-ISO-*`, `LP-RET-*`)
  - `DumpPowerIntentJson(intent)`

## Usage

```cpp
#include "sv/ir_power/upf.hpp"

auto upf = sv::ir_power::ParseUpf(
    "upf_version 3.1\n"
    "create_power_domain PD_TOP -include_scope\n"
    "create_power_domain PD_CORE -elements {u_core}\n");
if (upf.has_value()) {
  auto violations = sv::ir_power::ValidatePowerIntent(*upf);
  auto json = sv::ir_power::DumpPowerIntentJson(*upf);
  (void)violations;
  (void)json;
}
```

## Tests

- [`tests/test_power_kdb.cpp`](../../tests/test_power_kdb.cpp) (`sv_power_kdb_test`)
