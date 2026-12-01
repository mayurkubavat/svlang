# `sv::lint` — Static SystemVerilog/UVM Linter & `--fix` Engine

Thread-safe per-session static linter built on lossless-trivia `sv::syntax`, `sv::sema`, and `sv::ir_rtl`. Uses the `DOM-GRP-NNN` rule taxonomy (`CMP`, `RTL`, `SVL`, `SVA`, `UVM`) with prefix wildcard selectors (`RTL-*`, `SVL-CON-*`), inline and scoped block waivers, macro-call preservation (`DropsMacroCall`), and fixed-point rewrite convergence.

## CMake Target & Dependencies

- **Target:** `sv::lint` (`sv_lint`, static library)
- **Public dependencies:** `sv::ir_rtl`, `sv::sema`, `sv::syntax`, `sv::base`
- **Acyclic invariant:** must not depend on `sv::refactor`, `sv::plugin`, or `sv::lsp`
- **Public header:** `include/sv/lint/linter.hpp`

## Key Types & Functions (`namespace sv::lint`)

- **Findings & Fixes:** `LintSeverity` (`kInfo`, `kWarning`, `kError`), `FixSafety` (`kSafe`, `kUnsafe`, `kDisplayOnly`), `TextEdit`, `LintFix` (`EffectiveSafety()`), `LintFinding`, `LintOptions` (`select`, `ignore`, `include_dirs`, `respect_waivers`, `report_unused_waivers`), `LintResult`
- **Rule Selection & Introspection:** `RuleSelectorMatches(selector, rule_id)`, `IsRuleEnabled(options, rule_id)`, `RegisteredRuleIds()`
- **Lint Execution:** `LintBuffer(filename, content, options)`, `LintFile(path, options)`, `RenderLintJson(result)`
- **Fix Application:** `FixApplyOptions` (`unsafe_ok`, `only_rules`), `FixApplyResult`, `DropsMacroCall(source, offset, length, replacement)`, `ApplyFixes(source, filename, findings, options)`, `ApplySafeFixes(source, findings)`, `ApplyFixesToFixedPoint(filename, content, lint_opts, fix_opts, max_passes, passes_run)`

## Usage

```cpp
#include "sv/lint/linter.hpp"

sv::lint::LintOptions opts{.select = {"RTL-*", "SVL-*"}};
auto res = sv::lint::LintBuffer("dut.sv", "module dut(output reg q); endmodule\n", opts);
auto fixed = sv::lint::ApplyFixesToFixedPoint("dut.sv", "module dut(output reg q); endmodule\n", opts);
auto json = sv::lint::RenderLintJson(res);
(void)fixed;
(void)json;
```

## Tests

- [`tests/test_lint_lsp.cpp`](../../tests/test_lint_lsp.cpp) (`sv_lint_lsp_test`)
