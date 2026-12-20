# `sv::syntax` & `sv::sema` — IEEE 1800-2023 SystemVerilog Frontend

Full pure-C++23 SystemVerilog frontend split into two strictly acyclic libraries under `frontends/sv/syntax/` and `frontends/sv/sema/`:

1. **`sv::syntax`**: `SourceManager` with O(log L) line/column lookup and macro expansion backtraces, IEEE §5 `Lexer` with optional lossless token trivia (`LexOptions::capture_trivia`), IEEE §22 `Preprocessor`, AST (`CompilationUnit`), and recursive-descent + Pratt `Parser` with panic-mode recovery.
2. **`sv::sema`**: Compile-time constant and const-function evaluator, packed struct/union/enum bit-layout resolver, `generate if`/`for` unroller, parameterized class specializer, and hierarchy elaborator (`Elaborate`).

## CMake Targets & Dependencies

- **`sv::syntax`** (`sv_syntax`, static): depends publicly on `sv::base`.
  - Public headers (`syntax/include/sv/syntax/`): `ast.hpp`, `edition.hpp`, `lexer.hpp`, `parser.hpp`, `preprocessor.hpp`, `protect.hpp`, `rewriter.hpp`, `source.hpp`, `token.hpp`, `workspace_driver.hpp`
  - Acyclic invariant: must not depend on `sv::sema` or any higher layer.
- **`sv::sema`** (`sv_sema`, static): depends publicly on `sv::syntax`, `sv::base`.
  - Public headers (`sema/include/sv/sema/`): `design_index.hpp`, `elab.hpp`, `elab_const_value.hpp`, `sdf_annotator.hpp`, `type_format.hpp`, `type_resolver.hpp`
  - Acyclic invariant: must not depend on `sv::analysis`, `sv::ir_rtl`, `sv::ir_power`, `sv::spine`, or tools.

## Key Types & Functions

- **`namespace sv::syntax`:** `SourceFile`, `SourceManager` (`AddBuffer`, `LoadFile`, `AddIncludeDir`, `LookupLoc`, `FormatLoc`, `EnrichDiagnostic`), `LexOptions`, `LexBuffer()`, `LexSnippet()`, `Timescale`, `MacroDef`, `PreprocessOptions`, `PreprocessOutput`, `Preprocessor`, `FeatureFlags` (`enable_crv`, `enable_coverage`), `ParseTokens()`, `ParseSourceString()`
- **`namespace sv::sema`:** `ConstValue`, `ResolvedType`, `ResolvedStructField`, `ResolvedUnpackedDim`, `ClassSpecialization`, `FormatClassSpecMangledName()`, `ElaboratedSignal`, `ElaboratedInstance`, `ElaborateOptions` (`top_module`, `param_overrides`, `max_hierarchy_depth`, `max_generate_iters`, `allow_no_modules`), `ElaboratedDesign` (`TotalInstances`, `TotalSignals`), `Elaborate(unit, options)`

## Usage

```cpp
#include "sv/sema/elab.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/source.hpp"

sv::syntax::SourceManager sm;
auto unit = sv::syntax::ParseSourceString(
    sm, "top.sv", "module top #(parameter W=8) (input logic [W-1:0] a, output logic [W-1:0] y); assign y = a; endmodule\n");
if (unit.has_value()) {
  sv::sema::ElaborateOptions opts{.top_module = "top", .sources = &sm};
  auto elab = sv::sema::Elaborate(*unit, opts);
  (void)elab;
}
```

## Tests

- [`tests/syntax_sema_test.cpp`](../../tests/syntax_sema_test.cpp) (`sv_syntax_sema_test`)
