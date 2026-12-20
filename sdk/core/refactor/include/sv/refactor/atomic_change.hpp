/// @file
/// @brief Macro-Aware Transactional Multi-File Edits
///
///
/// Pure-C++23, zero-dependency, zero-filesystem-I/O refactoring engine operating
/// exclusively over immutable `sv::VfsSnapshot`s and transactional `sv::VfsOverlay`
/// commits:
///   1. Deterministic multi-file edit grouping, validation, and overlap checks.
///   2. Macro-call preservation guard (`sv::lint::DropsMacroCall`).
///   3. Speculative SystemVerilog re-parse verification (`sv::syntax::ParseSourceString`)
///      preventing edits from breaking valid RTL/SV syntax.
///   4. All-or-nothing atomic commit to `sv::VfsOverlay` + RFC 8259 JSON dry-run
///      summaries and unified diffs.

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sv/base/cancel.hpp"
#include "sv/base/error.hpp"
#include "sv/base/ids.hpp"
#include "sv/base/vfs.hpp"
#include "sv/lint/linter.hpp"

namespace sv::refactor {

/// Single byte-range text replacement targeting one virtual file path.
struct FileEdit {
  /// File or hierarchical canonical path.
  std::string path;
  /// 0-based starting byte offset.
  uint32_t byte_offset = 0;
  /// Byte length of the span or edit.
  uint32_t byte_length = 0;
  /// Replacement UTF-8 text.
  std::string replacement;
  /// Safety.
  lint::FixSafety safety = lint::FixSafety::kSafe;
  /// Lint rule identifier (`DOM-GRP-NNN`).
  std::string rule_id;
  /// Rationale.
  std::string rationale;
};

/// Structured conflict recorded during preview validation.
///
/// Standard `reason` values include: `"file_not_found"`, `"out_of_bounds"`,
/// `"overlap"`, `"drops_macro_call"`, `"unsafe_disallowed"`, `"display_only"`,
/// and `"introduces_parse_error"`.
struct EditConflict {
  /// File or hierarchical canonical path.
  std::string path;
  /// Reason.
  std::string reason;
  /// 0-based starting byte offset.
  uint32_t byte_offset = 0;
  /// Byte length of the span or edit.
  uint32_t byte_length = 0;
  /// Lint rule identifier (`DOM-GRP-NNN`).
  std::string rule_id;
};

/// Per-file dry-run result produced by `AtomicChange::Preview`.
struct FileChangePreview {
  /// File or hierarchical canonical path.
  std::string path;
  /// Original content.
  std::string original_content;
  /// Updated content.
  std::string updated_content;
  /// Unified diff.
  std::string unified_diff;
  /// Applied edits.
  uint32_t applied_edits = 0;
  /// Syntax valid before.
  bool syntax_valid_before = true;
  /// Syntax valid after.
  bool syntax_valid_after = true;
};

/// Validation and transaction policy controlling `Preview` and `ApplyToVfs`.
struct PreviewOptions {
  /// Flag indicating whether allow unsafe.
  bool allow_unsafe = false;
  /// Reject macro drops.
  bool reject_macro_drops = true;
  /// Verify parse.
  bool verify_parse = true;
  /// Atomic all or nothing.
  bool atomic_all_or_nothing = true;
};

/// Aggregated multi-file dry-run preview with deterministic diffs and JSON output.
struct ChangePreview {
  /// True when the operation or validation succeeded.
  bool ok = false;
  /// Human-readable title.
  std::string title;
  /// Files.
  std::vector<FileChangePreview> files;
  /// Conflicts.
  std::vector<EditConflict> conflicts;
  /// Combined unified diff.
  std::string combined_unified_diff;

  /// Renders a deterministic RFC 8259 JSON summary suitable for MCP/CLI dry-run output.
  [[nodiscard]] std::string ToJson() const;
};

/// Macro-aware, transactional multi-file edit bundle.
class AtomicChange {
 public:
  /// Constructs a `AtomicChange` instance.
  explicit AtomicChange(std::string title = {}) : title_(std::move(title)) {}

  /// Appends a single edit to this transaction.
  void AddEdit(FileEdit edit);

  /// Title.
  [[nodiscard]] const std::string& Title() const noexcept { return title_; }
  /// Edits.
  [[nodiscard]] const std::vector<FileEdit>& Edits() const noexcept { return edits_; }

  /// Bridges fixable `sv::lint::LintFinding`s for `path` into an `AtomicChange`.
  [[nodiscard]] static AtomicChange FromLintFindings(std::string_view path,
                                                     const std::vector<lint::LintFinding>& findings,
                                                     const lint::FixApplyOptions& opts = {},
                                                     std::string title = "lint-fix");

  /// Speculatively validates and previews all edits against an immutable `VfsSnapshot`.
  [[nodiscard]] Result<ChangePreview> Preview(
      const VfsSnapshot& vfs, const PreviewOptions& options = {},
      const CancellationToken& cancel = CancellationToken::None()) const;

  /// Previews against `vfs` and commits ALL updated files ONLY if `preview.ok == true`.
  [[nodiscard]] Result<ChangePreview> ApplyToVfs(
      VfsOverlay& vfs, Revision next_rev, const PreviewOptions& options = {},
      const CancellationToken& cancel = CancellationToken::None()) const;

 private:
  std::string title_;
  std::vector<FileEdit> edits_;
};

}  // namespace sv::refactor
