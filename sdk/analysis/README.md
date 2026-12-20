# `sv::analysis` — Post-Elaboration IEEE 1800-2023 Static Analysis Engine

Layer 1.5 parallel static analysis library operating over an immutable `sv::sema::ElaboratedDesign`. Coordinates bit-range longest-static-prefix (LSP) driver tracking, CFG definite-assignment / latch / sensitivity analysis, unique/priority case overlap & completeness checking, and SVA clock inference / tautological comparison checking using `sv::WorkPool`, emitting deterministic pre-order `AnalysisFinding` diagnostics regardless of worker count.

## CMake Target & Dependencies

- **Target:** `sv::analysis` (`sv_analysis`, static library)
- **Public dependencies:** `sv::sema` (transitively `sv::syntax`, `sv::base`)
- **Acyclic invariant:** must not depend on `sv::ir_*`, `sv::spine`, `sv::tools`, or `sv::c_api`
- **Public headers (`include/sv/analysis/`):**
  - `types.hpp` — `AnalysisFlag`, `AnalysisOptions`, `AnalysisFinding`, `AnalysisReport`
  - `driver_tracker.hpp` — `BitInterval`, `DriverKind`, `DriverRecord`, `InstanceDriverSummary`, `AnalyzeInstanceDrivers()` (IEEE 1800-2023 §9.2.2 / §11.5.3)
  - `dataflow.hpp` — `ProcedureDataflowResult`, `InstanceDataflowSummary`, `AnalyzeInstanceDataflow()` (IEEE 1800-2023 §9.2.2.2)
  - `case_and_assert.hpp` — `CaseStatementSummary`, `AssertionSummary`, `InstanceCaseAssertSummary`, `AnalyzeInstanceCaseAndAssert()` (IEEE 1800-2023 §12.5.3 / §16.14.6)
  - `manager.hpp` — `FullAnalysisOutput`, `AnalysisManager` (`Analyze`, `AnalyzeDetailed`)

## Usage

```cpp
#include "sv/analysis/manager.hpp"
#include "sv/sema/elab.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/source.hpp"

sv::syntax::SourceManager sm;
auto unit = sv::syntax::ParseSourceString(
    sm, "top.sv",
    "module top(input logic sel, input logic a, output logic y);\n"
    "  always_comb if (sel) y = a;\n"
    "endmodule\n");
if (unit.has_value()) {
  auto elab = sv::sema::Elaborate(*unit, {.top_module = "top", .sources = &sm});
  if (elab.has_value()) {
    sv::analysis::AnalysisManager mgr;
    auto report = mgr.Analyze(*elab);
    (void)report;  // contains ANL-LAT-001 latch finding on `y`
  }
}
```

## Tests

- [`tests/analysis_test.cpp`](../tests/analysis_test.cpp) (`sv_analysis_test`)
- [`tests/incremental_soundness_test.cpp`](../tests/incremental_soundness_test.cpp) (`sv_incremental_soundness_test`)
