// =============================================================================
// lint_internal.hpp — Internal Shared Context & Helpers for `sv::lint` Rules
// =============================================================================

#pragma once

#include <cctype>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sv/lint/linter.hpp"
#include "sv/syntax/ast.hpp"
#include "sv/syntax/lexer.hpp"

namespace sv::lint::detail {

struct LintContext {
  std::string filename;
  std::string_view content;
  uint32_t primary_file_id = 1;
  const std::vector<syntax::Token>& raw_tokens;
  const syntax::CompilationUnit* unit = nullptr;  ///< Null if parsing failed.
  const LintOptions& options;
  std::vector<LintFinding>& findings;

  [[nodiscard]] bool InPrimaryFile(SourceLoc loc) const noexcept {
    return loc.file == 0 || loc.file == primary_file_id;
  }

  [[nodiscard]] bool Enabled(std::string_view rule_id) const noexcept {
    return IsRuleEnabled(options, rule_id);
  }

  void Emit(std::string_view rule_id, LintSeverity sev, uint32_t line, uint32_t col, uint32_t len,
            std::string message, std::optional<LintFix> fix = std::nullopt) {
    if (!Enabled(rule_id)) {
      return;
    }
    findings.push_back(LintFinding{
        .rule_id = std::string(rule_id),
        .severity = sev,
        .file = filename,
        .line = line == 0 ? 1u : line,
        .column = col == 0 ? 1u : col,
        .length = len == 0 ? 1u : len,
        .message = std::move(message),
        .fix = std::move(fix),
    });
  }

  /// Computes 1-based `(line, col)` from a byte offset in `content`.
  [[nodiscard]] std::pair<uint32_t, uint32_t> LineCol(size_t offset) const noexcept {
    uint32_t line = 1;
    uint32_t col = 1;
    const size_t lim = offset < content.size() ? offset : content.size();
    for (size_t i = 0; i < lim; ++i) {
      if (content[i] == '\n') {
        ++line;
        col = 1;
      } else {
        ++col;
      }
    }
    return {line, col};
  }

  /// Computes 0-based byte offset in `content` for a 1-based `(line, col)` position.
  [[nodiscard]] size_t ByteOffset(uint32_t line, uint32_t col) const noexcept {
    if (line <= 1) {
      const size_t c = col > 0 ? static_cast<size_t>(col - 1) : 0u;
      return c < content.size() ? c : content.size();
    }
    uint32_t cur_line = 1;
    size_t i = 0;
    while (i < content.size() && cur_line < line) {
      if (content[i] == '\n') {
        ++cur_line;
      }
      ++i;
    }
    const size_t c = col > 0 ? static_cast<size_t>(col - 1) : 0u;
    const size_t target = i + c;
    return target < content.size() ? target : content.size();
  }
};

/// Constructs a single-edit `LintFix` with explicit `FixSafety`.
inline LintFix MakeFix(std::string title, size_t offset, size_t length, std::string replacement,
                       FixSafety safety = FixSafety::kSafe) {
  LintFix fix;
  fix.title = std::move(title);
  fix.safe = (safety == FixSafety::kSafe);
  fix.safety = safety;
  fix.edits.push_back(TextEdit{
      .byte_offset = static_cast<uint32_t>(offset),
      .byte_length = static_cast<uint32_t>(length),
      .replacement = std::move(replacement),
  });
  return fix;
}

/// Constructs a multi-edit `LintFix` with explicit `FixSafety`.
inline LintFix MakeMultiFix(std::string title, std::vector<TextEdit> edits,
                            FixSafety safety = FixSafety::kSafe) {
  LintFix fix;
  fix.title = std::move(title);
  fix.safe = (safety == FixSafety::kSafe);
  fix.safety = safety;
  fix.edits = std::move(edits);
  return fix;
}

/// Returns true for ASCII identifier characters (`[A-Za-z0-9_$]`).
inline bool IsIdentChar(char c) noexcept {
  const auto uc = static_cast<unsigned char>(c);
  return std::isalnum(uc) != 0 || c == '_' || c == '$';
}

/// Splits `src` into individual lines (excluding trailing `\r`/`\n`), returning `(line_sv,
/// start_byte_offset)` pairs.
inline std::vector<std::pair<std::string_view, size_t>> SplitLinesWithOffsets(
    std::string_view src) {
  std::vector<std::pair<std::string_view, size_t>> lines;
  size_t pos = 0;
  while (pos <= src.size()) {
    const size_t nl = src.find('\n', pos);
    const size_t end = (nl == std::string_view::npos) ? src.size() : nl;
    size_t trim_end = end;
    if (trim_end > pos && src[trim_end - 1] == '\r') {
      --trim_end;
    }
    lines.emplace_back(src.substr(pos, trim_end - pos), pos);
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1;
  }
  return lines;
}

/// Replaces `// ...` and `/* ... */` comments (and optionally string literals) with spaces,
/// preserving newlines and exact byte offsets.
inline std::string MaskComments(std::string_view src, bool mask_strings = false) {
  std::string out(src);
  bool in_block = false;
  bool in_line = false;
  bool in_str = false;
  for (size_t i = 0; i < out.size(); ++i) {
    const char c = out[i];
    if (in_line) {
      if (c == '\n') {
        in_line = false;
      } else {
        out[i] = ' ';
      }
      continue;
    }
    if (in_block) {
      if (c == '*' && i + 1 < out.size() && out[i + 1] == '/') {
        out[i] = ' ';
        out[i + 1] = ' ';
        ++i;
        in_block = false;
      } else if (c != '\n') {
        out[i] = ' ';
      }
      continue;
    }
    if (in_str) {
      if (c == '\\' && i + 1 < out.size()) {
        if (mask_strings) {
          out[i] = ' ';
          out[i + 1] = ' ';
        }
        ++i;
        continue;
      }
      if (c == '"') {
        in_str = false;
        if (mask_strings) {
          out[i] = ' ';
        }
        continue;
      }
      if (mask_strings && c != '\n') {
        out[i] = ' ';
      }
      continue;
    }
    if (c == '/' && i + 1 < out.size() && out[i + 1] == '/') {
      out[i] = ' ';
      out[i + 1] = ' ';
      ++i;
      in_line = true;
    } else if (c == '/' && i + 1 < out.size() && out[i + 1] == '*') {
      out[i] = ' ';
      out[i + 1] = ' ';
      ++i;
      in_block = true;
    } else if (c == '"') {
      in_str = true;
      if (mask_strings) {
        out[i] = ' ';
      }
    }
  }
  return out;
}

/// Finds a whole-word identifier `word` inside `haystack` starting at `from`.
inline size_t FindWord(std::string_view haystack, std::string_view word, size_t from = 0) noexcept {
  if (word.empty()) {
    return std::string_view::npos;
  }
  size_t pos = from;
  while ((pos = haystack.find(word, pos)) != std::string_view::npos) {
    const bool left_ok = (pos == 0) || !IsIdentChar(haystack[pos - 1]);
    const bool right_ok =
        (pos + word.size() >= haystack.size()) || !IsIdentChar(haystack[pos + word.size()]);
    if (left_ok && right_ok) {
      return pos;
    }
    pos += 1;
  }
  return std::string_view::npos;
}

/// Modular rule-family entry points.
void RunRtlRules(LintContext& ctx);
void RunSvaRules(LintContext& ctx);
void RunStyleSecurityRules(LintContext& ctx);
void RunTypesReadabilityRules(LintContext& ctx);
void RunPerfDesignRules(LintContext& ctx);
void RunCorrectnessConcurrencyRules(LintContext& ctx);
void RunCoverageOopRules(LintContext& ctx);
void RunRandomizationRules(LintContext& ctx);
void RunMethodologyRules(LintContext& ctx);
void RunUvmComponentsRules(LintContext& ctx);
void RunUvmSeqRalTlmRules(LintContext& ctx);

}  // namespace sv::lint::detail
