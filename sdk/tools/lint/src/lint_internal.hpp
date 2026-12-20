/// @file
/// @brief Internal shared `LintContext`, comment masking, assignment finder, and scanner
/// declarations for `sv::lint`.
///
/// Invariant: internal to `sv::lint`; never installed as a public header.

// =============================================================================
// lint_internal.hpp — Internal Shared Context & Helpers for `sv::lint` Rules
// =============================================================================

#pragma once

#include <cctype>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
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
          if (out[i + 1] != '\n') {
            out[i + 1] = ' ';
          }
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

/// Result of locating a top-level assignment operator (`=`, `<=`, `+=`, `-=`, etc.) on a trimmed
/// SystemVerilog statement fragment while skipping comparisons (`==`, `!=`, `<=` in conditions,
/// `>=`).
struct AssignOpMatch {
  size_t op_pos = std::string_view::npos;
  size_t rhs_start = std::string_view::npos;
  bool is_compound = false;

  [[nodiscard]] bool Found() const noexcept { return op_pos != std::string_view::npos; }
};

/// Finds the first top-level (paren/bracket depth 0) assignment operator in trimmed statement `t`.
inline AssignOpMatch FindAssignOp(std::string_view t) noexcept {
  auto starts_with_kw = [&](std::string_view kw) noexcept -> bool {
    return t.starts_with(kw) && (t.size() == kw.size() || !IsIdentChar(t[kw.size()]));
  };
  const bool non_nba_stmt = starts_with_kw("if") || starts_with_kw("while") ||
                            starts_with_kw("return") || starts_with_kw("assert") ||
                            starts_with_kw("assume") || starts_with_kw("cover") ||
                            starts_with_kw("wait") || starts_with_kw("case") ||
                            starts_with_kw("casex") || starts_with_kw("casez");

  int paren_depth = 0;
  int bracket_depth = 0;
  for (size_t i = 0; i < t.size(); ++i) {
    const char c = t[i];
    if (c == '(') {
      ++paren_depth;
      continue;
    }
    if (c == ')') {
      if (paren_depth > 0) {
        --paren_depth;
      }
      continue;
    }
    if (c == '[') {
      ++bracket_depth;
      continue;
    }
    if (c == ']') {
      if (bracket_depth > 0) {
        --bracket_depth;
      }
      continue;
    }
    if (paren_depth != 0 || bracket_depth != 0 || c != '=') {
      continue;
    }
    const char prev = (i > 0) ? t[i - 1] : '\0';
    const char next = (i + 1 < t.size()) ? t[i + 1] : '\0';
    // Skip equality / inequality / wild-equality (`==`, `===`, `==?`, `!=`, `!==`, `!=?`).
    if (next == '=') {
      ++i;
      if (i + 1 < t.size() && (t[i + 1] == '=' || t[i + 1] == '?')) {
        ++i;
      }
      continue;
    }
    if (prev == '=' || prev == '!') {
      continue;
    }
    // Check shift-assign (`<<<=`, `>>>=`, `<<=`, `>>=`) before `>=` / `<=`.
    if ((prev == '<' || prev == '>') && i >= 2 && t[i - 2] == prev) {
      const size_t start = (i >= 3 && t[i - 3] == prev) ? (i - 3) : (i - 2);
      return AssignOpMatch{.op_pos = start, .rhs_start = i + 1, .is_compound = true};
    }
    // `>=` is always a comparison.
    if (prev == '>') {
      continue;
    }
    // `<=` is a nonblocking assignment only on non-condition/non-return statements.
    if (prev == '<') {
      if (non_nba_stmt) {
        continue;
      }
      return AssignOpMatch{.op_pos = i - 1, .rhs_start = i + 1, .is_compound = false};
    }
    // Single-char compound assignments: `+=`, `-=`, `*=`, `/=`, `%=`, `&=`, `|=`, `^=`.
    if (prev == '+' || prev == '-' || prev == '*' || prev == '/' || prev == '%' || prev == '&' ||
        prev == '|' || prev == '^') {
      return AssignOpMatch{.op_pos = i - 1, .rhs_start = i + 1, .is_compound = true};
    }
    return AssignOpMatch{.op_pos = i, .rhs_start = i + 1, .is_compound = false};
  }
  return {};
}

/// Scanned `class ... endclass` region in comment-masked SystemVerilog source.
struct ClassSpan {
  std::string name;
  std::string base;
  std::string base_param;
  std::string type_param_name;
  std::string type_param_default;
  bool is_virtual = false;
  bool is_parameterized = false;
  std::unordered_set<std::string> type_params;
  size_t start = 0;
  size_t end = 0;
  uint32_t start_line = 1;
};

/// Scanned `function`/`task` routine span in comment-masked SystemVerilog source.
struct RoutineSpan {
  bool is_func = false;
  bool is_automatic = false;
  bool is_virtual = false;
  bool is_pure = false;
  bool is_extern = false;
  std::string ret_type;
  std::string name;
  std::string params_raw;
  size_t start = 0;
  size_t header_start = 0;
  size_t body_start = 0;
  size_t body_end = 0;
};

/// Trims leading horizontal whitespace (` `, `\t`, `\r`).
[[nodiscard]] std::string_view TrimLeft(std::string_view s) noexcept;

/// Trims leading and trailing horizontal whitespace (` `, `\t`, `\r`).
[[nodiscard]] std::string_view Trim(std::string_view s) noexcept;

/// Trims leading and trailing whitespace including newlines (` `, `\t`, `\r`, `\n`).
[[nodiscard]] std::string_view TrimAll(std::string_view s) noexcept;

/// Reads an ASCII identifier starting at or after horizontal whitespace from `pos`.
[[nodiscard]] std::string ReadIdent(std::string_view s, size_t pos);

/// Finds the matching `)` for `s[lp] == '('`, or `std::string_view::npos`.
[[nodiscard]] size_t FindMatchingParen(std::string_view s, size_t lp) noexcept;

/// Finds the matching `}` for `s[lb] == '{'`, or `std::string_view::npos`.
[[nodiscard]] size_t FindMatchingBrace(std::string_view s, size_t lb) noexcept;

/// Collapses runs of ASCII whitespace into single spaces and trims ends.
[[nodiscard]] std::string CollapseWs(std::string_view s);

/// Parses a decimal or SystemVerilog-based (`'h`, `'b`, `'d`) signed integer.
[[nodiscard]] bool ParseInt(std::string_view s, int64_t& out) noexcept;

/// Extracts the `idx`-th top-level comma-separated argument from a call argument list.
[[nodiscard]] std::string_view GetCallArg(std::string_view args, size_t idx) noexcept;

/// Scans non-typedef `class ... endclass` blocks in comment-masked source.
[[nodiscard]] std::vector<ClassSpan> ScanClasses(std::string_view masked,
                                                 const LintContext* ctx = nullptr);

/// Scans `function`/`task` definitions (and optionally `extern`/`pure` prototypes).
[[nodiscard]] std::vector<RoutineSpan> ScanRoutines(std::string_view masked,
                                                    bool include_extern_pure = false);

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
