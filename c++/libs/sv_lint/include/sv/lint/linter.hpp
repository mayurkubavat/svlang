// =============================================================================
// sv/lint/linter.hpp — Pure-C++23 SystemVerilog/UVM Static Linter & `--fix`
// =============================================================================
// Thread-safe per-session static linter built on `sv::syntax` (with lossless
// trivia for safe `--fix`), `sv::sema`, and `sv::ir_rtl`. Follows the strict
// `DOM-GRP-NNN` (`CMP`/`RTL`/`SVL`/`SVA`/`UVM`) taxonomy and prefix wildcard
// selectors (`RTL-*`, `SVL-CON-*`, etc.), plus inline/scoped block waivers.
// =============================================================================

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "sv/base/error.hpp"
#include "sv/syntax/source.hpp"

namespace sv::lint {

enum class LintSeverity : uint8_t {
  kInfo = 0,
  kWarning = 1,
  kError = 2,
};

struct TextEdit {
  uint32_t byte_offset = 0;
  uint32_t byte_length = 0;
  std::string replacement;
};

struct LintFix {
  std::string title;
  bool safe = true;
  std::vector<TextEdit> edits;
};

struct LintFinding {
  std::string rule_id;  ///< Strict `DOM-GRP-NNN` (e.g. `"RTL-SYN-007"`, `"SVL-STY-001"`).
  LintSeverity severity = LintSeverity::kWarning;
  std::string file;
  uint32_t line = 1;
  uint32_t column = 1;
  uint32_t length = 1;
  std::string message;
  std::optional<LintFix> fix;
};

struct LintOptions {
  std::vector<std::string> select;  ///< Empty = all rules; supports trailing `*` wildcards.
  std::vector<std::string> ignore;  ///< Rules or prefixes to exclude.
  std::vector<std::filesystem::path> include_dirs;
  bool respect_waivers = true;
  bool report_unused_waivers = false;
};

struct LintResult {
  std::vector<LintFinding> findings;
  uint32_t waived_count = 0;
  uint32_t error_count = 0;
  uint32_t warning_count = 0;
};

/// Matches a `DOM-GRP-NNN` rule ID against a selector (`"RTL-*"`, `"SVL-CON-*"`, or exact ID).
[[nodiscard]] bool RuleSelectorMatches(std::string_view selector,
                                       std::string_view rule_id) noexcept;

/// Returns true if `rule_id` is active under `options.select` and `options.ignore`.
[[nodiscard]] bool IsRuleEnabled(const LintOptions& options, std::string_view rule_id) noexcept;

/// Runs the C++23 static linter on an in-memory SystemVerilog buffer.
[[nodiscard]] LintResult LintBuffer(std::string_view filename, std::string_view content,
                                    const LintOptions& options = {});

/// Runs the C++23 static linter on a SystemVerilog file on disk.
[[nodiscard]] Result<LintResult> LintFile(const std::filesystem::path& path,
                                          const LintOptions& options = {});

/// Applies all non-overlapping safe `--fix` edits from `findings` to `source`.
[[nodiscard]] std::string ApplySafeFixes(std::string_view source,
                                         const std::vector<LintFinding>& findings);

/// Renders lint findings as deterministic RFC 8259 JSON.
[[nodiscard]] std::string RenderLintJson(const LintResult& result);

/// Lists all registered native C++23 rule IDs (sorted).
[[nodiscard]] std::vector<std::string> RegisteredRuleIds();

}  // namespace sv::lint
