#include "sv/refactor/atomic_change.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sv/base/diagnostic.hpp"
#include "sv/base/format.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/preprocessor.hpp"
#include "sv/syntax/source.hpp"

namespace sv::refactor {

namespace {

std::string EscapeJson(std::string_view text) {
  std::string out;
  out.reserve(text.size() + 8);
  out.push_back('"');
  for (const char ch : text) {
    const auto byte = static_cast<unsigned char>(ch);
    switch (ch) {
      case '"':
        out.append("\\\"");
        break;
      case '\\':
        out.append("\\\\");
        break;
      case '\b':
        out.append("\\b");
        break;
      case '\f':
        out.append("\\f");
        break;
      case '\n':
        out.append("\\n");
        break;
      case '\r':
        out.append("\\r");
        break;
      case '\t':
        out.append("\\t");
        break;
      default:
        if (byte < 0x20u) {
          out.append("\\u00");
          out.append(sv::FormatHex2(byte));
        } else {
          out.push_back(ch);
        }
        break;
    }
  }
  out.push_back('"');
  return out;
}

std::vector<std::string_view> SplitLines(std::string_view text) {
  std::vector<std::string_view> lines;
  size_t pos = 0;
  while (pos < text.size()) {
    const size_t nl = text.find('\n', pos);
    const size_t end = (nl == std::string_view::npos) ? text.size() : nl;
    std::string_view line = text.substr(pos, end - pos);
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    lines.push_back(line);
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1;
  }
  return lines;
}

std::string BuildUnifiedDiff(std::string_view path, std::string_view before,
                             std::string_view after) {
  if (before == after) {
    return {};
  }
  const std::vector<std::string_view> old_lines = SplitLines(before);
  const std::vector<std::string_view> new_lines = SplitLines(after);

  size_t prefix = 0;
  while (prefix < old_lines.size() && prefix < new_lines.size() &&
         old_lines[prefix] == new_lines[prefix]) {
    ++prefix;
  }

  size_t suffix = 0;
  while (suffix + prefix < old_lines.size() && suffix + prefix < new_lines.size() &&
         old_lines[old_lines.size() - 1 - suffix] == new_lines[new_lines.size() - 1 - suffix]) {
    ++suffix;
  }

  const size_t old_mid = old_lines.size() - prefix - suffix;
  const size_t new_mid = new_lines.size() - prefix - suffix;
  if (old_mid == 0 && new_mid == 0) {
    return {};
  }

  const size_t ctx_before = (prefix > 3) ? 3 : prefix;
  const size_t ctx_after = (suffix > 3) ? 3 : suffix;
  const size_t hunk_old_start = prefix - ctx_before;
  const size_t hunk_new_start = prefix - ctx_before;
  const size_t hunk_old_len = ctx_before + old_mid + ctx_after;
  const size_t hunk_new_len = ctx_before + new_mid + ctx_after;
  const size_t disp_old_start = (hunk_old_len == 0) ? hunk_old_start : (hunk_old_start + 1);
  const size_t disp_new_start = (hunk_new_len == 0) ? hunk_new_start : (hunk_new_start + 1);

  const std::string_view fname = path.empty() ? "<buffer>" : path;
  std::string diff;
  diff.reserve(128 + before.size() / 2 + after.size() / 2);
  diff += sv::Format("--- a/{}\n+++ b/{}\n@@ -{},{} +{},{} @@\n", fname, fname, disp_old_start,
                     hunk_old_len, disp_new_start, hunk_new_len);

  for (size_t i = hunk_old_start; i < prefix; ++i) {
    diff.push_back(' ');
    diff.append(old_lines[i]);
    diff.push_back('\n');
  }
  for (size_t i = prefix; i < prefix + old_mid; ++i) {
    diff.push_back('-');
    diff.append(old_lines[i]);
    diff.push_back('\n');
  }
  for (size_t i = prefix; i < prefix + new_mid; ++i) {
    diff.push_back('+');
    diff.append(new_lines[i]);
    diff.push_back('\n');
  }
  const size_t suffix_start = old_lines.size() - suffix;
  for (size_t i = suffix_start; i < suffix_start + ctx_after; ++i) {
    diff.push_back(' ');
    diff.append(old_lines[i]);
    diff.push_back('\n');
  }
  return diff;
}

bool IsSvSourcePath(std::string_view path) {
  const size_t slash = path.find_last_of('/');
  const std::string_view base = (slash == std::string_view::npos) ? path : path.substr(slash + 1);
  const size_t dot = base.find_last_of('.');
  if (dot == std::string_view::npos || dot + 1 >= base.size()) {
    return false;
  }
  std::string ext;
  ext.reserve(base.size() - dot);
  for (const char ch : base.substr(dot)) {
    ext.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
  }
  return ext == ".sv" || ext == ".svh" || ext == ".v" || ext == ".vh";
}

bool ParsesAsValidSv(const std::string& path, const std::string& content) {
  syntax::SourceManager sources;
  DiagnosticBag diags;
  syntax::PreprocessOptions pp_opts;
  syntax::FeatureFlags features{.enable_crv = true, .enable_coverage = true};
  auto parsed =
      syntax::ParseSourceString(sources, path, content, std::move(pp_opts), features, &diags);
  return parsed.has_value() && !diags.HasErrors();
}

}  // namespace

std::string ChangePreview::ToJson() const {
  std::string out;
  out.reserve(256 + files.size() * 192 + conflicts.size() * 128 + combined_unified_diff.size());
  out += "{\n";
  out += sv::Format("  \"ok\": {},\n", ok);
  out += sv::Format("  \"title\": {},\n", EscapeJson(title));

  out += "  \"files\": [";
  if (!files.empty()) {
    out.push_back('\n');
    for (size_t i = 0; i < files.size(); ++i) {
      const FileChangePreview& f = files[i];
      const bool changed = f.updated_content != f.original_content;
      out += sv::Format(
          "    {\"path\": {}, \"applied_edits\": {}, \"changed\": {}, "
          "\"syntax_valid_before\": {}, \"syntax_valid_after\": {}, \"unified_diff\": {}}",
          EscapeJson(f.path), f.applied_edits, changed, f.syntax_valid_before, f.syntax_valid_after,
          EscapeJson(f.unified_diff));
      if (i + 1 < files.size()) {
        out.push_back(',');
      }
      out.push_back('\n');
    }
    out += "  ";
  }
  out += "],\n";

  out += "  \"conflicts\": [";
  if (!conflicts.empty()) {
    out.push_back('\n');
    for (size_t i = 0; i < conflicts.size(); ++i) {
      const EditConflict& c = conflicts[i];
      out += sv::Format(
          "    {\"path\": {}, \"reason\": {}, \"byte_offset\": {}, \"byte_length\": {}, "
          "\"rule_id\": {}}",
          EscapeJson(c.path), EscapeJson(c.reason), c.byte_offset, c.byte_length,
          EscapeJson(c.rule_id));
      if (i + 1 < conflicts.size()) {
        out.push_back(',');
      }
      out.push_back('\n');
    }
    out += "  ";
  }
  out += "],\n";

  out += sv::Format("  \"combined_unified_diff\": {}\n", EscapeJson(combined_unified_diff));
  out += "}\n";
  return out;
}

void AtomicChange::AddEdit(FileEdit edit) {
  edits_.push_back(std::move(edit));
}

AtomicChange AtomicChange::FromLintFindings(std::string_view path,
                                            const std::vector<lint::LintFinding>& findings,
                                            const lint::FixApplyOptions& opts, std::string title) {
  AtomicChange change(std::move(title));
  for (const lint::LintFinding& finding : findings) {
    if (!finding.fix.has_value() || finding.fix->edits.empty()) {
      continue;
    }
    if (!opts.only_rules.empty()) {
      const bool matched = std::ranges::any_of(opts.only_rules, [&](const std::string& sel) {
        return lint::RuleSelectorMatches(sel, finding.rule_id);
      });
      if (!matched) {
        continue;
      }
    }
    const lint::FixSafety safety = finding.fix->EffectiveSafety();
    if (safety == lint::FixSafety::kDisplayOnly) {
      continue;
    }
    if (safety == lint::FixSafety::kUnsafe && !opts.unsafe_ok) {
      continue;
    }
    const std::string target_path = !path.empty() ? std::string(path) : finding.file;
    const std::string& rationale =
        !finding.fix->title.empty() ? finding.fix->title : finding.message;
    for (const lint::TextEdit& te : finding.fix->edits) {
      change.AddEdit(FileEdit{
          .path = target_path,
          .byte_offset = te.byte_offset,
          .byte_length = te.byte_length,
          .replacement = te.replacement,
          .safety = safety,
          .rule_id = finding.rule_id,
          .rationale = rationale,
      });
    }
  }
  return change;
}

Result<ChangePreview> AtomicChange::Preview(const VfsSnapshot& vfs, const PreviewOptions& options,
                                            const CancellationToken& cancel) const {
  SV_RETURN_IF_ERROR(cancel.Check("AtomicChange::Preview"));

  ChangePreview preview;
  preview.title = title_;

  std::map<std::string, std::vector<const FileEdit*>> grouped;
  for (const FileEdit& edit : edits_) {
    grouped[NormalizeVfsPath(edit.path)].push_back(&edit);
  }

  preview.files.reserve(grouped.size());
  for (const auto& [norm_path, file_edits] : grouped) {
    SV_RETURN_IF_ERROR(cancel.Check("AtomicChange::Preview"));

    const std::optional<std::string_view> content_opt = vfs.ReadFile(norm_path);
    if (!content_opt.has_value()) {
      for (const FileEdit* edit : file_edits) {
        preview.conflicts.push_back(EditConflict{
            .path = norm_path,
            .reason = "file_not_found",
            .byte_offset = edit->byte_offset,
            .byte_length = edit->byte_length,
            .rule_id = edit->rule_id,
        });
      }
      continue;
    }

    const std::string_view original = *content_opt;
    std::vector<const FileEdit*> candidates;
    candidates.reserve(file_edits.size());

    for (const FileEdit* edit : file_edits) {
      if (edit->safety == lint::FixSafety::kDisplayOnly) {
        preview.conflicts.push_back(EditConflict{
            .path = norm_path,
            .reason = "display_only",
            .byte_offset = edit->byte_offset,
            .byte_length = edit->byte_length,
            .rule_id = edit->rule_id,
        });
        continue;
      }
      if (edit->safety == lint::FixSafety::kUnsafe && !options.allow_unsafe) {
        preview.conflicts.push_back(EditConflict{
            .path = norm_path,
            .reason = "unsafe_disallowed",
            .byte_offset = edit->byte_offset,
            .byte_length = edit->byte_length,
            .rule_id = edit->rule_id,
        });
        continue;
      }
      const auto start = static_cast<uint64_t>(edit->byte_offset);
      const uint64_t end = start + static_cast<uint64_t>(edit->byte_length);
      if (start > original.size() || end > original.size()) {
        preview.conflicts.push_back(EditConflict{
            .path = norm_path,
            .reason = "out_of_bounds",
            .byte_offset = edit->byte_offset,
            .byte_length = edit->byte_length,
            .rule_id = edit->rule_id,
        });
        continue;
      }
      if (options.reject_macro_drops &&
          lint::DropsMacroCall(original, edit->byte_offset, edit->byte_length, edit->replacement)) {
        preview.conflicts.push_back(EditConflict{
            .path = norm_path,
            .reason = "drops_macro_call",
            .byte_offset = edit->byte_offset,
            .byte_length = edit->byte_length,
            .rule_id = edit->rule_id,
        });
        continue;
      }
      candidates.push_back(edit);
    }

    std::ranges::sort(candidates, [](const FileEdit* a, const FileEdit* b) {
      if (a->byte_offset != b->byte_offset) {
        return a->byte_offset < b->byte_offset;
      }
      if (a->byte_length != b->byte_length) {
        return a->byte_length < b->byte_length;
      }
      if (a->replacement != b->replacement) {
        return a->replacement < b->replacement;
      }
      return a->rule_id < b->rule_id;
    });

    std::vector<const FileEdit*> accepted;
    accepted.reserve(candidates.size());
    uint64_t last_start = 0;
    uint64_t last_end = 0;
    bool has_prev = false;

    for (const FileEdit* edit : candidates) {
      if (has_prev && edit->byte_offset == accepted.back()->byte_offset &&
          edit->byte_length == accepted.back()->byte_length &&
          edit->replacement == accepted.back()->replacement) {
        continue;
      }
      const auto cur_start = static_cast<uint64_t>(edit->byte_offset);
      const uint64_t cur_end = cur_start + static_cast<uint64_t>(edit->byte_length);
      if (has_prev && (cur_start < last_end || cur_start == last_start)) {
        preview.conflicts.push_back(EditConflict{
            .path = norm_path,
            .reason = "overlap",
            .byte_offset = edit->byte_offset,
            .byte_length = edit->byte_length,
            .rule_id = edit->rule_id,
        });
        continue;
      }
      accepted.push_back(edit);
      last_start = cur_start;
      last_end = cur_end;
      has_prev = true;
    }

    FileChangePreview fc;
    fc.path = norm_path;
    fc.original_content.assign(original);
    fc.updated_content.assign(original);
    fc.applied_edits = static_cast<uint32_t>(accepted.size());

    for (size_t i = accepted.size(); i > 0; --i) {
      const FileEdit* edit = accepted[i - 1];
      fc.updated_content.replace(edit->byte_offset, edit->byte_length, edit->replacement);
    }

    if (options.verify_parse && IsSvSourcePath(norm_path)) {
      SV_RETURN_IF_ERROR(cancel.Check("AtomicChange::Preview"));
      fc.syntax_valid_before = ParsesAsValidSv(norm_path, fc.original_content);
      if (fc.updated_content == fc.original_content) {
        fc.syntax_valid_after = fc.syntax_valid_before;
      } else {
        SV_RETURN_IF_ERROR(cancel.Check("AtomicChange::Preview"));
        fc.syntax_valid_after = ParsesAsValidSv(norm_path, fc.updated_content);
      }
      if (fc.syntax_valid_before && !fc.syntax_valid_after) {
        preview.conflicts.push_back(EditConflict{
            .path = norm_path,
            .reason = "introduces_parse_error",
            .byte_offset = !accepted.empty() ? accepted.front()->byte_offset : 0u,
            .byte_length = !accepted.empty() ? accepted.front()->byte_length : 0u,
            .rule_id = !accepted.empty() ? accepted.front()->rule_id : std::string{},
        });
        if (!options.atomic_all_or_nothing) {
          fc.updated_content = fc.original_content;
          fc.applied_edits = 0;
        }
      }
    }

    if (fc.updated_content != fc.original_content) {
      fc.unified_diff = BuildUnifiedDiff(norm_path, fc.original_content, fc.updated_content);
      preview.combined_unified_diff.append(fc.unified_diff);
    }
    preview.files.push_back(std::move(fc));
  }

  if (options.atomic_all_or_nothing) {
    preview.ok = preview.conflicts.empty();
  } else {
    const bool any_applied = std::ranges::any_of(
        preview.files, [](const FileChangePreview& f) { return f.applied_edits > 0u; });
    preview.ok = preview.conflicts.empty() || any_applied;
  }

  return preview;
}

Result<ChangePreview> AtomicChange::ApplyToVfs(VfsOverlay& vfs, Revision next_rev,
                                               const PreviewOptions& options,
                                               const CancellationToken& cancel) const {
  SV_RETURN_IF_ERROR(cancel.Check("AtomicChange::ApplyToVfs"));

  const auto snapshot = vfs.Freeze(0);
  SV_ASSIGN_OR_RETURN(ChangePreview preview, Preview(*snapshot, options, cancel));
  SV_RETURN_IF_ERROR(cancel.Check("AtomicChange::ApplyToVfs"));

  if (preview.ok) {
    for (const FileChangePreview& fc : preview.files) {
      if (fc.updated_content == fc.original_content) {
        continue;
      }
      Durability durability = Durability::kLow;
      if (const auto existing = vfs.GetEntry(fc.path); existing.has_value()) {
        durability = existing->durability;
      }
      (void)vfs.SetFile(fc.path, fc.updated_content, durability, next_rev);
    }
  }

  return preview;
}

}  // namespace sv::refactor
