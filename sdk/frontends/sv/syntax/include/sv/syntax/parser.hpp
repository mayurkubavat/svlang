// =============================================================================
// sv/syntax/parser.hpp — Recursive-Descent + Pratt Parser for IEEE 1800-2023 SV
// =============================================================================
//
// HOW THIS MODULE WORKS
// ---------------------
// `ParseTokens` consumes the preprocessed `PreprocessOutput` token stream and
// builds a `CompilationUnit` AST.
//
// Expression precedence follows IEEE 1800-2023 Table 11-2 exactly via Pratt
// precedence climbing (lowest to highest):
//   1. `?:` (right-associative ternary)
//   2. `||`
//   3. `&&`
//   4. `|`
//   5. `^`, `~^`, `^~`
//   6. `&`
//   7. `==`, `!=`, `===`, `!==`, `==?`, `!=?`
//   8. `<`, `<=`, `>`, `>=`, `inside`
//   9. `<<`, `>>`, `<<<`, `>>>`
//  10. `+`, `-`
//  11. `*`, `/`, `%`
//  12. `**` (left-associative in IEEE 1800 §11.3.2)
//  13. Unary prefix (`+`, `-`, `!`, `~`, `&`, `~&`, `|`, `~|`, `^`, `~^`, `++`, `--`)
//  14. Postfix (`.member`, `[idx]`, `[hi:lo]`, `[b+:w]`, `[b-:w]`, `(args)`, `++`, `--`, `'(expr)`)
//
// Simulation-only scope guardrail:
//   `rand`, `randc`, `constraint`, and `covergroup` are recognized explicitly
//   and rejected with `ErrorCode::kUnsupportedConstruct` (CLI exit code 4).
// =============================================================================

#pragma once

#include <cstdint>
#include <string_view>

#include "sv/base/diagnostic.hpp"
#include "sv/base/error.hpp"
#include "sv/syntax/ast.hpp"
#include "sv/syntax/edition.hpp"
#include "sv/syntax/preprocessor.hpp"
#include "sv/syntax/source.hpp"

namespace sv::syntax {

/// Optional HVL feature gates controlling IEEE 1800-2023 §18 (CRV), §19 (Coverage),
/// target LRM edition, and pluggable `EditionPolicy` retirement controls.
///
/// Defaults to simulation-only (`false`/`false`) and IEEE 1800-2023 so core parser unit tests
/// and `--sim-only` invocations continue to reject `rand`/`constraint`/`covergroup`
/// with `ErrorCode::kUnsupportedConstruct` (CLI exit code 4).
struct FeatureFlags {
  bool enable_crv = false;
  bool enable_coverage = false;
  LrmEdition edition = LrmEdition::kSv2023;
  EditionPolicy edition_policy = EditionPolicy::All();
};

/// Best-effort partial parse result produced by `ParseTokensRecovering`.
struct RecoveringParseResult {
  CompilationUnit unit;
  bool had_errors = false;
};

/// Parses a preprocessed token stream into a `CompilationUnit` AST.
///
/// When `diags != nullptr`, enables panic-mode error recovery synchronizing at
/// `;`, `endmodule`, `endclass`, `endpackage`, `endfunction`, `endtask`, and `}`
/// so multiple syntax errors per file are collected into `*diags`.
[[nodiscard]] Result<CompilationUnit> ParseTokens(const PreprocessOutput& preprocessed,
                                                  FeatureFlags features = {},
                                                  const SourceManager* sources = nullptr,
                                                  DiagnosticBag* diags = nullptr);

/// Parses a preprocessed token stream with panic-mode recovery and always returns
/// the best-effort partial `CompilationUnit` containing all successfully parsed items,
/// recording any syntax errors into `diags`.
[[nodiscard]] RecoveringParseResult ParseTokensRecovering(const PreprocessOutput& preprocessed,
                                                          FeatureFlags features,
                                                          const SourceManager* sources,
                                                          DiagnosticBag& diags);

/// Convenience helper: lexes, preprocesses, and parses a single in-memory buffer.
[[nodiscard]] Result<CompilationUnit> ParseSourceString(
    SourceManager& sources, std::string virtual_path, std::string content,
    PreprocessOptions pp_opts = {}, FeatureFlags features = {}, DiagnosticBag* diags = nullptr);

}  // namespace sv::syntax
