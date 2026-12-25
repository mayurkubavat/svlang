/// @file
/// @brief Layer 2 Scoped TOML Waivers and Layer 3 Inline Source Pragma Waivers
///
/// Implements two complementary waiver layers evaluated on top of Layer 1 CLI
/// `DiagnosticFilter` rules inside `sv::DiagnosticBag`:
///   - Layer 2 (`WaiverSet`, `ParseWaiverToml`, `LoadWaiverFile`): project-scoped
///     `[[waiver]]` TOML rules matching target code/slug/group, optional file path
///     globs (`*`, `**`, `?`), line ranges, and message substrings, with actions
///     `waive`, `warn`, and `error`.
///   - Layer 3 (`InlineWaiverTable`, `ScanInlineWaivers`): source-inline comment
///     pragmas (`// svlang:waive`, `// svlang:waive-next-line`, `// svlang:off`,
///     `// svlang:on`) with an O(N) fast-path skip when `"svlang:"` is absent.
///
/// Hard errors (`DiagnosticWaivability::kHardError`) can never be waived or demoted,
/// and `--strict-ieee` blocks waiving or demoting `DiagnosticWaivability::kRelaxableError`
/// and enforces `DiagnosticWaivability::kStrictIeeeWarning` as a non-waivable error.

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "sv/base/diagnostic.hpp"
#include "sv/base/error.hpp"

namespace sv {

/// Action applied when a Layer 2 TOML waiver rule matches a diagnostic.
enum class WaiverAction : uint8_t {
  /// Suppress the matching diagnostic and increment `DiagnosticBag::WaivedCount()`.
  kWaive = 0,
  /// Demote a matching relaxable error (or keep a warning) at `DiagnosticSeverity::kWarning`.
  kWarn = 1,
  /// Promote a matching warning (or enforce a relaxable error) at `DiagnosticSeverity::kError`.
  kError = 2,
};

/// Returns lowercase action label (`"waive"`, `"warn"`, or `"error"`).
[[nodiscard]] std::string_view WaiverActionName(WaiverAction action) noexcept;

/// Single parsed `[[waiver]]` rule from a Layer 2 waiver TOML file.
struct WaiverRule {
  /// Target specifier (`"all"`, code ID, kebab-case slug, or warning/diagnostic group).
  std::string target;
  /// Action taken when this rule matches.
  WaiverAction action = WaiverAction::kWaive;
  /// Optional path glob pattern supporting `*`, `**`, and `?`.
  std::string file_glob;
  /// Optional 1-based inclusive start line (`0` = any line).
  uint32_t start_line = 0;
  /// Optional 1-based inclusive end line (`0` = any line).
  uint32_t end_line = 0;
  /// Optional case-sensitive substring required in `Diagnostic::message`.
  std::string message_contains;
  /// Optional human-readable justification recorded in the waiver file.
  std::string reason;
  /// Optional owner or team identifier recorded in the waiver file.
  std::string owner;
  /// 1-based line number in `source_path` where this `[[waiver]]` table began.
  uint32_t source_line = 0;
  /// Origin TOML file path (or `<waivers>` for in-memory text).
  std::string source_path;
};

/// Immutable collection of Layer 2 TOML waiver rules.
class WaiverSet {
 public:
  /// Appends a validated waiver rule to the set.
  void AddRule(WaiverRule rule);

  /// Appends all rules from `other` into this set in encounter order.
  void AppendFrom(const WaiverSet& other);

  /// Returns all waiver rules in declaration order.
  [[nodiscard]] const std::vector<WaiverRule>& Rules() const noexcept { return rules_; }

  /// Returns `true` when the set contains no waiver rules.
  [[nodiscard]] bool Empty() const noexcept { return rules_.empty(); }

  /// Returns the number of waiver rules in the set.
  [[nodiscard]] size_t Size() const noexcept { return rules_.size(); }

  /// Evaluates all rules against `diag` using `diag.span.file_path`, returning the action of
  /// the last matching rule (or `std::nullopt` if none match or policy forbids waiving).
  [[nodiscard]] std::optional<WaiverAction> Match(
      const Diagnostic& diag, bool strict_ieee, size_t* matched_rule_idx = nullptr) const noexcept;

  /// Evaluates all rules against `diag` using an explicit `resolved_file_path`, returning the
  /// action of the last matching rule (or `std::nullopt` if none match or policy forbids waiving).
  [[nodiscard]] std::optional<WaiverAction> Match(
      const Diagnostic& diag, std::string_view resolved_file_path, bool strict_ieee,
      size_t* matched_rule_idx = nullptr) const noexcept;

 private:
  std::vector<WaiverRule> rules_;
};

/// Matches a normalized file path against a glob pattern supporting `*`, `**`, and `?`.
[[nodiscard]] bool GlobMatchPath(std::string_view pattern, std::string_view path) noexcept;

/// Parses Layer 2 `[[waiver]]` TOML text and validates targets against diagnostic waivability.
[[nodiscard]] Result<WaiverSet> ParseWaiverToml(std::string_view toml_text,
                                                std::string_view source_path = "<waivers>");

/// Loads and parses a Layer 2 waiver TOML file from disk.
[[nodiscard]] Result<WaiverSet> LoadWaiverFile(const std::filesystem::path& path);

/// Formats a human-readable waiver utilization report listing matched and unused rules.
[[nodiscard]] std::string FormatWaiverReportHuman(const WaiverSet& waivers,
                                                  std::span<const size_t> hit_counts);

/// Formats a structured JSON waiver utilization report listing matched and unused rules.
[[nodiscard]] std::string FormatWaiverReportJson(const WaiverSet& waivers,
                                                 std::span<const size_t> hit_counts);

/// Single Layer 3 inline pragma waiver span scanned from a source file.
struct InlineWaiverEntry {
  /// Normalized source file path where the pragma appeared.
  std::string file_path;
  /// 1-based inclusive start line covered by the pragma.
  uint32_t start_line = 0;
  /// 1-based inclusive end line covered by the pragma (`UINT32_MAX` for unclosed `off`).
  uint32_t end_line = 0;
  /// One or more diagnostic targets (code ID, slug, group, or `"all"`).
  std::vector<std::string> targets;
  /// Optional case-sensitive message substring filter.
  std::string message_contains;
};

/// Table of Layer 3 inline pragma waiver entries scanned across one or more source files.
class InlineWaiverTable {
 public:
  /// Adds an inline waiver entry to the table.
  void AddEntry(InlineWaiverEntry entry);

  /// Returns all recorded inline waiver entries.
  [[nodiscard]] const std::vector<InlineWaiverEntry>& Entries() const noexcept { return entries_; }

  /// Returns `true` when no inline waiver entries are present.
  [[nodiscard]] bool Empty() const noexcept { return entries_.empty(); }

  /// Returns the number of inline waiver entries.
  [[nodiscard]] size_t Size() const noexcept { return entries_.size(); }

  /// Returns `true` when `diag` is waived by an inline pragma using `diag.span.file_path`.
  [[nodiscard]] bool IsWaived(const Diagnostic& diag, bool strict_ieee) const noexcept;

  /// Returns `true` when `diag` is waived by an inline pragma using `resolved_file_path`.
  [[nodiscard]] bool IsWaived(const Diagnostic& diag, std::string_view resolved_file_path,
                              bool strict_ieee) const noexcept;

 private:
  std::vector<InlineWaiverEntry> entries_;
};

/// Scans `source_text` for `// svlang:waive`, `// svlang:waive-next-line`, `// svlang:off`,
/// and `// svlang:on` comment pragmas (ignoring string literals) and appends entries to `out`.
void ScanInlineWaivers(std::string_view file_path, std::string_view source_text,
                       InlineWaiverTable& out);

}  // namespace sv
