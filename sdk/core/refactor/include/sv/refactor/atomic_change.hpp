// =============================================================================
// sv/refactor/atomic_change.hpp — Macro-Aware Transactional Multi-File Edits
// =============================================================================
//
// Pure-C++23, zero-dependency, zero-filesystem-I/O refactoring engine operating
// exclusively over immutable `sv::VfsSnapshot`s and transactional `sv::VfsOverlay`
// commits:
//   1. Deterministic multi-file edit grouping, validation, and overlap checks.
//   2. Macro-call preservation guard (`sv::lint::DropsMacroCall`).
//   3. Speculative SystemVerilog re-parse verification (`sv::syntax::ParseSourceString`)
//      preventing edits from breaking valid RTL/SV syntax.
//   4. All-or-nothing atomic commit to `sv::VfsOverlay` + RFC 8259 JSON dry-run
//      summaries and unified diffs.
// =============================================================================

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
  std::string path;
  uint32_t byte_offset = 0;
  uint32_t byte_length = 0;
  std::string replacement;
  lint::FixSafety safety = lint::FixSafety::kSafe;
  std::string rule_id;
  std::string rationale;
};

/// Structured conflict recorded during preview validation.
///
/// Standard `reason` values include: `"file_not_found"`, `"out_of_bounds"`,
/// `"overlap"`, `"drops_macro_call"`, `"unsafe_disallowed"`, `"display_only"`,
/// and `"introduces_parse_error"`.
struct EditConflict {
  std::string path;
  std::string reason;
  uint32_t byte_offset = 0;
  uint32_t byte_length = 0;
  std::string rule_id;
};

/// Per-file dry-run result produced by `AtomicChange::Preview`.
struct FileChangePreview {
  std::string path;
  std::string original_content;
  std::string updated_content;
  std::string unified_diff;
  uint32_t applied_edits = 0;
  bool syntax_valid_before = true;
  bool syntax_valid_after = true;
};

/// Validation and transaction policy controlling `Preview` and `ApplyToVfs`.
struct PreviewOptions {
  bool allow_unsafe = false;
  bool reject_macro_drops = true;
  bool verify_parse = true;
  bool atomic_all_or_nothing = true;
};

/// Aggregated multi-file dry-run preview with deterministic diffs and JSON output.
struct ChangePreview {
  bool ok = false;
  std::string title;
  std::vector<FileChangePreview> files;
  std::vector<EditConflict> conflicts;
  std::string combined_unified_diff;

  /// Renders a deterministic RFC 8259 JSON summary suitable for MCP/CLI dry-run output.
  [[nodiscard]] std::string ToJson() const;
};

/// Macro-aware, transactional multi-file edit bundle.
class AtomicChange {
 public:
  explicit AtomicChange(std::string title = {}) : title_(std::move(title)) {}

  /// Appends a single edit to this transaction.
  void AddEdit(FileEdit edit);

  [[nodiscard]] const std::string& Title() const noexcept { return title_; }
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
