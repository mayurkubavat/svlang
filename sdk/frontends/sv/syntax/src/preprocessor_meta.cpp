/// @file
/// @brief Optional preprocessor metadata recording (`macro_defs`, `macro_refs`, `inactive_ranges`,
/// `celldefines`).
///
/// Invariant: zero overhead when `PreprocessOptions::record_metadata` is false.

// =============================================================================
// sv/syntax/src/preprocessor_meta.cpp — Preprocessor Provenance Metadata Helpers
// =============================================================================

#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sv/syntax/preprocessor.hpp"

namespace sv::syntax {

void Preprocessor::ResetMetadata() noexcept {
  pending_inactive_ = PendingInactiveSpan{};
  recorded_macro_defs_.clear();
  recorded_macro_refs_.clear();
  recorded_inactive_ranges_.clear();
}

void Preprocessor::RecordMacroDef(const MacroDef& def) {
  if (!options_.record_metadata) {
    return;
  }
  recorded_macro_defs_.push_back(def);
}

void Preprocessor::RecordMacroRef(std::string_view name, SourceLoc call_loc, SourceLoc call_end_loc,
                                  SourceLoc def_loc, const std::vector<std::string>& args) {
  if (!options_.record_metadata) {
    return;
  }
  recorded_macro_refs_.push_back(MacroRef{
      .name = std::string(name),
      .call_loc = call_loc,
      .call_end_loc = call_end_loc,
      .def_loc = def_loc,
      .args = args,
  });
}

void Preprocessor::OnCondStateTransition(bool was_active, bool now_active, uint32_t file_id,
                                         uint32_t base_offset, std::string_view text,
                                         size_t directive_pos, size_t after_pos) {
  if (!options_.record_metadata || file_id == 0) {
    return;
  }
  if (was_active && !now_active) {
    size_t p = after_pos;
    while (p < text.size() && (text[p] == ' ' || text[p] == '\t' || text[p] == '\r')) {
      ++p;
    }
    if (p + 1 < text.size() && text[p] == '/' && text[p + 1] == '/') {
      while (p < text.size() && text[p] != '\n') {
        ++p;
      }
    }
    if (p < text.size() && text[p] == '\n') {
      ++p;
    }
    const uint32_t start_off = base_offset + static_cast<uint32_t>(p);
    const SourceLoc start_loc = sources_.LookupLoc(file_id, start_off);
    pending_inactive_ = PendingInactiveSpan{
        .active = true,
        .file_id = file_id,
        .start_line = start_loc.line,
        .start_offset = start_off,
    };
    return;
  }
  if (!was_active && now_active && pending_inactive_.active &&
      pending_inactive_.file_id == file_id) {
    size_t line_begin = directive_pos;
    while (line_begin > 0 && (text[line_begin - 1] == ' ' || text[line_begin - 1] == '\t')) {
      --line_begin;
    }
    const size_t trimmed_end =
        (line_begin == 0 || text[line_begin - 1] == '\n') ? line_begin : directive_pos;
    const uint32_t end_off = base_offset + static_cast<uint32_t>(trimmed_end);
    if (end_off > pending_inactive_.start_offset) {
      const SourceLoc end_loc = sources_.LookupLoc(file_id, end_off - 1u);
      recorded_inactive_ranges_.push_back(InactiveRange{
          .file_id = file_id,
          .start_line = pending_inactive_.start_line,
          .end_line = end_loc.line,
          .start_offset = pending_inactive_.start_offset,
          .end_offset = end_off,
      });
    }
    pending_inactive_.active = false;
  }
}

void Preprocessor::ClosePendingInactiveRange(uint32_t file_id, size_t file_end_offset) {
  if (!options_.record_metadata || !pending_inactive_.active ||
      pending_inactive_.file_id != file_id) {
    return;
  }
  const auto end_off = static_cast<uint32_t>(file_end_offset);
  if (end_off > pending_inactive_.start_offset) {
    const SourceLoc end_loc = sources_.LookupLoc(file_id, end_off - 1u);
    recorded_inactive_ranges_.push_back(InactiveRange{
        .file_id = file_id,
        .start_line = pending_inactive_.start_line,
        .end_line = end_loc.line,
        .start_offset = pending_inactive_.start_offset,
        .end_offset = end_off,
    });
  }
  pending_inactive_.active = false;
}

void Preprocessor::FinalizeMetadata(PreprocessOutput& out) {
  if (!options_.record_metadata) {
    return;
  }
  out.macro_defs = std::move(recorded_macro_defs_);
  out.macro_refs = std::move(recorded_macro_refs_);
  out.inactive_ranges = std::move(recorded_inactive_ranges_);
  ResetMetadata();
}

}  // namespace sv::syntax
