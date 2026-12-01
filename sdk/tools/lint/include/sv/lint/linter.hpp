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

enum class FixSafety : uint8_t {
  kSafe = 0,         ///< Behavior-preserving rewrite; applied by `--fix`.
  kUnsafe = 1,       ///< May change simulation behavior; requires `--unsafe-fixes`.
  kDisplayOnly = 2,  ///< Suggestion shown in reports; never automatically applied.
};

struct TextEdit {
  uint32_t byte_offset = 0;
  uint32_t byte_length = 0;
  std::string replacement;
};

struct LintFix {
  std::string title;
  bool safe = true;
  FixSafety safety = FixSafety::kSafe;
  std::vector<TextEdit> edits;

  [[nodiscard]] FixSafety EffectiveSafety() const noexcept {
    if (safety != FixSafety::kSafe) {
      return safety;
    }
    return safe ? FixSafety::kSafe : FixSafety::kUnsafe;
  }
};

struct FixApplyOptions {
  bool unsafe_ok = false;
  std::vector<std::string> only_rules;  ///< Empty = all rules; supports trailing `*` wildcards.
};

struct FixApplyResult {
  std::string content;
  uint32_t applied = 0;
  uint32_t skipped_unsafe = 0;
  uint32_t skipped_overlap = 0;
  uint32_t skipped_macro = 0;
  std::string unified_diff;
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
  /// Port names connected via `.connect(...)` across sibling files in a multi-file lint session
  /// (used by `UVM-TLM-001` / `UVM-TLM-003`).
  std::vector<std::string> external_tlm_connects;
  /// Public property names read via `.<prop>` across sibling files in a multi-file lint session
  /// (used by `SVL-DED-005` for non-`local`/non-`protected` properties).
  std::vector<std::string> external_member_reads;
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

/// Scans a SystemVerilog source buffer (masking comments/strings) and appends port names
/// connected via `<port>.connect(...)` (or `.<port>.connect(...)`) to `out`.
void CollectTlmConnectedPorts(std::string_view content, std::vector<std::string>& out);

/// Scans a SystemVerilog source buffer (masking comments/strings) and appends public member
/// property names read via `.<prop>` (excluding `this.`/`super.`, method calls, and pure writes)
/// to `out`.
void CollectExternalMemberReads(std::string_view content, std::vector<std::string>& out);

/// Runs the C++23 static linter across multiple SystemVerilog files on disk, sharing cross-file
/// TLM port connections (`UVM-TLM-001`/`003`) and public member reads (`SVL-DED-005`).
[[nodiscard]] Result<LintResult> LintFiles(const std::vector<std::filesystem::path>& paths,
                                           const LintOptions& options = {});

/// Returns true if replacing `source[offset..offset+length]` with `replacement` would remove
/// a preprocessor macro invocation (`` `ident ``) that was present in the replaced span.
[[nodiscard]] bool DropsMacroCall(std::string_view source, uint32_t offset, uint32_t length,
                                  std::string_view replacement);

/// Applies non-overlapping `--fix` edits from `findings` to `source` under `options`,
/// skipping macro-dropping edits, display-only fixes, and (unless `unsafe_ok`) unsafe fixes.
[[nodiscard]] FixApplyResult ApplyFixes(std::string_view source, std::string_view filename,
                                        const std::vector<LintFinding>& findings,
                                        const FixApplyOptions& options = {});

/// Applies all non-overlapping safe `--fix` edits from `findings` to `source`.
[[nodiscard]] std::string ApplySafeFixes(std::string_view source,
                                         const std::vector<LintFinding>& findings);

/// Runs `--fix` passes on `content` until convergence, cycle detection, or `max_passes`.
/// Never modifies a buffer that has `CMP-ERR-001` compile errors.
[[nodiscard]] std::string ApplyFixesToFixedPoint(
    std::string_view filename, std::string_view content, const LintOptions& lint_opts,
    const FixApplyOptions& fix_opts = {}, uint32_t max_passes = 10, uint32_t* passes_run = nullptr);

/// Renders lint findings as deterministic RFC 8259 JSON.
[[nodiscard]] std::string RenderLintJson(const LintResult& result);

/// Lists all registered native C++23 rule IDs (sorted).
[[nodiscard]] std::vector<std::string> RegisteredRuleIds();

}  // namespace sv::lint
