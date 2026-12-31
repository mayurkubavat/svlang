/// @file
/// @brief IEEE 1800-2023 §22 preprocessor driver handling directives, conditionals, and include
/// stacks.
///
/// Invariant: enforces `max_include_depth`, `max_macro_expansions`, and `max_expanded_bytes` caps.

#include "sv/syntax/preprocessor.hpp"

#include <algorithm>
#include <cctype>
#include <type_traits>
#include <utility>

#include "preprocessor_internal.hpp"
#include "sv/base/format.hpp"
#include "sv/syntax/lexer.hpp"

namespace sv::syntax {

using pp_detail::IsIdentCont;
using pp_detail::IsIdentStart;
using pp_detail::ReadLogicalLine;
using pp_detail::SkipSpacesNoNewline;
using pp_detail::Trim;

namespace {

inline Token MakePpToken(TokenKind kind, std::string text, SourceLoc loc, uint32_t expansion_id = 0,
                         bool at_line_start = false) noexcept {
  Token tok;
  tok.text = std::move(text);
  tok.loc = loc;
  tok.expansion_id = expansion_id;
  tok.kind = kind;
  tok.at_line_start = at_line_start;
  return tok;
}

bool ValidateLineDirective(std::string_view raw) noexcept {
  const std::string_view s = Trim(raw);
  if (s.empty()) {
    return false;
  }
  size_t i = 0;
  // Positive integer line number (digits only, >= 1).
  if (std::isdigit(static_cast<unsigned char>(s[i])) == 0) {
    return false;
  }
  uint64_t line_num = 0;
  while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i])) != 0) {
    line_num = line_num * 10u + static_cast<uint64_t>(s[i] - '0');
    ++i;
  }
  if (line_num == 0 || i >= s.size() || std::isspace(static_cast<unsigned char>(s[i])) == 0) {
    return false;
  }
  while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i])) != 0) {
    ++i;
  }
  // Filename must be a double-quoted string literal.
  if (i >= s.size() || s[i] != '"') {
    return false;
  }
  ++i;
  while (i < s.size() && s[i] != '"') {
    if (s[i] == '\\' && i + 1 < s.size()) {
      i += 2;
    } else {
      ++i;
    }
  }
  if (i >= s.size() || s[i] != '"') {
    return false;
  }
  ++i;
  if (i >= s.size() || std::isspace(static_cast<unsigned char>(s[i])) == 0) {
    return false;
  }
  while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i])) != 0) {
    ++i;
  }
  // Level must be exactly 0, 1, or 2.
  if (i >= s.size() || (s[i] != '0' && s[i] != '1' && s[i] != '2')) {
    return false;
  }
  ++i;
  return Trim(s.substr(i)).empty();
}

bool IsBaseSpecChar(char c) noexcept {
  return c == 'b' || c == 'B' || c == 'o' || c == 'O' || c == 'd' || c == 'D' || c == 'h' ||
         c == 'H';
}

bool IsBasedDigitStr(std::string_view s) noexcept {
  if (s.empty()) {
    return false;
  }
  for (const char c : s) {
    const bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F') ||
                    c == '_' || c == 'x' || c == 'X' || c == 'z' || c == 'Z' || c == '?';
    if (!ok) {
      return false;
    }
  }
  return true;
}

/// Detects a dangling sized/unsized based-literal prefix right before a macro invocation
/// (e.g. "32'h`BOOT_ADDR", "'h`MASK", or "16'h00`LOW_MASK", IEEE 1800-2023 §22.5.1).
/// Returns the start index within `text` of the prefix, or `pos` if none.
size_t FindDanglingBasedPrefix(std::string_view text, size_t chunk_start, size_t pos) noexcept {
  auto is_based_digit = [](char c) noexcept {
    const auto u = static_cast<unsigned char>(c);
    return std::isxdigit(u) != 0 || c == '_' || c == 'x' || c == 'X' || c == 'z' || c == 'Z' ||
           c == '?';
  };
  size_t p = pos;
  const bool had_ws = (p > chunk_start && (text[p - 1] == ' ' || text[p - 1] == '\t'));
  if (had_ws) {
    while (p > chunk_start && (text[p - 1] == ' ' || text[p - 1] == '\t')) {
      --p;
    }
  } else {
    // Allow partial literal digits immediately adjacent to `` `MACRO `` (e.g. `16'h00`LOW_MASK`).
    while (p > chunk_start && is_based_digit(text[p - 1])) {
      // Stop if we've reached the base specifier immediately after `'` or `'s`.
      if (IsBaseSpecChar(text[p - 1])) {
        size_t q = p - 1;
        if (q > chunk_start && (text[q - 1] == 's' || text[q - 1] == 'S')) {
          --q;
        }
        if (q > chunk_start && text[q - 1] == '\'') {
          break;
        }
      }
      --p;
    }
    while (p > chunk_start && (text[p - 1] == ' ' || text[p - 1] == '\t')) {
      --p;
    }
  }
  if (p <= chunk_start || !IsBaseSpecChar(text[p - 1])) {
    return pos;
  }
  --p;
  if (p > chunk_start && (text[p - 1] == 's' || text[p - 1] == 'S')) {
    --p;
  }
  if (p <= chunk_start || text[p - 1] != '\'') {
    return pos;
  }
  --p;
  // Optional whitespace and decimal width digits preceding `'`.
  size_t w = p;
  while (w > chunk_start && (text[w - 1] == ' ' || text[w - 1] == '\t')) {
    --w;
  }
  size_t d = w;
  while (d > chunk_start &&
         (std::isdigit(static_cast<unsigned char>(text[d - 1])) != 0 || text[d - 1] == '_')) {
    --d;
  }
  if (d < w && (d == chunk_start || !IsIdentCont(text[d - 1]))) {
    return d;
  }
  return p;
}

template <typename T>
class ScopedValueGuard {
 public:
  ScopedValueGuard(T& target, T next) noexcept(std::is_nothrow_move_constructible_v<T> &&
                                               std::is_nothrow_move_assignable_v<T>)
      : target_(target), prev_(std::move(target)) {
    target_ = std::move(next);
  }
  ~ScopedValueGuard() noexcept(std::is_nothrow_move_assignable_v<T>) { target_ = std::move(prev_); }
  ScopedValueGuard(const ScopedValueGuard&) = delete;
  ScopedValueGuard& operator=(const ScopedValueGuard&) = delete;
  ScopedValueGuard(ScopedValueGuard&&) = delete;
  ScopedValueGuard& operator=(ScopedValueGuard&&) = delete;

 private:
  T& target_;
  T prev_;
};

template <typename T>
class ScopedStackPush {
 public:
  ScopedStackPush(std::vector<T>& stack, T value) : stack_(stack), active_(true) {
    stack_.push_back(std::move(value));
  }
  ScopedStackPush(std::vector<T>& stack, bool enabled, const T& value)
      : stack_(stack), active_(enabled) {
    if (active_) {
      stack_.push_back(value);
    }
  }
  ~ScopedStackPush() noexcept {
    if (active_) {
      stack_.pop_back();
    }
  }
  ScopedStackPush(const ScopedStackPush&) = delete;
  ScopedStackPush& operator=(const ScopedStackPush&) = delete;
  ScopedStackPush(ScopedStackPush&&) = delete;
  ScopedStackPush& operator=(ScopedStackPush&&) = delete;

 private:
  std::vector<T>& stack_;
  bool active_;
};

bool HasProtectKeywordToken(std::string_view line, std::string_view kw) noexcept {
  size_t i = 0;
  while (i < line.size()) {
    while (i < line.size() && !IsIdentStart(line[i])) {
      ++i;
    }
    const size_t start = i;
    while (i < line.size() && IsIdentCont(line[i])) {
      ++i;
    }
    if (line.substr(start, i - start) == kw) {
      return true;
    }
  }
  return false;
}

bool HasProtectBlockKeyword(std::string_view rest) noexcept {
  // Check first identifier is `protect`, then check if any subsequent identifier token
  // on the line is `key_block`, `data_block`, or `digest_block` (IEEE 1800-2023 §34).
  size_t i = 0;
  auto next_ident = [&]() -> std::string_view {
    while (i < rest.size() && !IsIdentStart(rest[i])) {
      ++i;
    }
    const size_t start = i;
    while (i < rest.size() && IsIdentCont(rest[i])) {
      ++i;
    }
    return rest.substr(start, i - start);
  };
  if (next_ident() != "protect") {
    return false;
  }
  while (i < rest.size()) {
    const std::string_view tok = next_ident();
    if (tok == "key_block" || tok == "data_block" || tok == "digest_block") {
      return true;
    }
  }
  return false;
}

void SkipProtectedPayload(std::string_view text, size_t& pos, std::string_view stop_directive,
                          bool consume_stop) noexcept {
  while (pos < text.size()) {
    const size_t line_start = pos;
    size_t p = line_start;
    while (p < text.size() && (text[p] == ' ' || text[p] == '\t' || text[p] == '\r')) {
      ++p;
    }
    if (p < text.size() && text[p] == '`') {
      const size_t tick = p;
      ++p;
      const size_t id_start = p;
      while (p < text.size() && IsIdentCont(text[p])) {
        ++p;
      }
      if (text.substr(id_start, p - id_start) == stop_directive) {
        if (consume_stop) {
          while (p < text.size() && text[p] != '\n') {
            ++p;
          }
          if (p < text.size() && text[p] == '\n') {
            ++p;
          }
          pos = p;
        } else {
          pos = tick;
        }
        return;
      }
    }
    while (pos < text.size() && text[pos] != '\n') {
      ++pos;
    }
    if (pos < text.size() && text[pos] == '\n') {
      ++pos;
    }
  }
}

/// Scans the body of a `` `" ... `" `` macro-string starting immediately after the opening `` `" ``
/// until its matching closing `` `" `` (handling `` `\`" ``, `` `\" ``, `` `` ``,
/// `\<non-backtick>`, and embedded `"""..."""`). When `cur_out != nullptr`, appends every consumed
/// byte (including the closing `` `" ``) to `*cur_out`. When `stop_at_unescaped_newline` is true,
/// stops and returns `false` before crossing an unescaped `\n` (used when probing inactive
/// conditional branches so an unclosed `` `" `` in dead code never swallows a subsequent
/// `` `endif ``). Returns `true` if closed, `false` on EOF or unescaped newline.
bool ScanMacroStringBody(std::string_view text, size_t& pos, std::string* cur_out,
                         bool stop_at_unescaped_newline = false) {
  auto emit_char = [&](char c) {
    if (cur_out != nullptr) {
      cur_out->push_back(c);
    }
  };
  auto emit_slice = [&](size_t start, size_t len) {
    if (cur_out != nullptr) {
      cur_out->append(text.substr(start, len));
    }
  };
  while (pos < text.size()) {
    if (stop_at_unescaped_newline && text[pos] == '\n') {
      return false;
    }
    const char ch = text[pos++];
    emit_char(ch);
    if (ch == '`' && pos + 2 < text.size() && text[pos] == '\\' && text[pos + 1] == '`' &&
        text[pos + 2] == '"') {
      emit_slice(pos, 3);
      pos += 3;
    } else if (ch == '`' && pos + 1 < text.size() && text[pos] == '\\' && text[pos + 1] == '"') {
      emit_slice(pos, 2);
      pos += 2;
    } else if (ch == '`' && pos < text.size() && text[pos] == '`') {
      emit_char(text[pos++]);
    } else if (ch == '`' && pos < text.size() && text[pos] == '"') {
      emit_char(text[pos++]);
      return true;
    } else if (ch == '\\' && pos < text.size() && text[pos] != '`') {
      if (stop_at_unescaped_newline && text[pos] == '\r' && pos + 1 < text.size() &&
          text[pos + 1] == '\n') {
        emit_slice(pos, 2);
        pos += 2;
      } else {
        emit_char(text[pos++]);
      }
    } else if (ch == '"' && pos + 1 < text.size() && text[pos] == '"' && text[pos + 1] == '"') {
      emit_slice(pos, 2);
      pos += 2;
      while (pos < text.size()) {
        if (stop_at_unescaped_newline && text[pos] == '\n') {
          return false;
        }
        const char tq = text[pos++];
        emit_char(tq);
        if (tq == '"' && pos + 1 < text.size() && text[pos] == '"' && text[pos + 1] == '"') {
          emit_slice(pos, 2);
          pos += 2;
          break;
        }
        if (tq == '\\' && pos < text.size() && text[pos] != '`') {
          if (stop_at_unescaped_newline && text[pos] == '\r' && pos + 1 < text.size() &&
              text[pos + 1] == '\n') {
            emit_slice(pos, 2);
            pos += 2;
          } else {
            emit_char(text[pos++]);
          }
        } else if (tq == '`' && pos + 2 < text.size() && text[pos] == '\\' &&
                   text[pos + 1] == '`' && text[pos + 2] == '"') {
          emit_slice(pos, 3);
          pos += 3;
        } else if (tq == '`' && pos + 1 < text.size() && text[pos] == '\\' &&
                   text[pos + 1] == '"') {
          emit_slice(pos, 2);
          pos += 2;
        } else if (tq == '`' && pos < text.size() && (text[pos] == '`' || text[pos] == '"')) {
          emit_char(text[pos++]);
        }
      }
    }
  }
  return false;
}

}  // namespace

Preprocessor::Preprocessor(SourceManager& sources, PreprocessOptions options)
    : sources_(sources), options_(std::move(options)) {
  // IEEE 1800-2023 §20.14 predefined coverage control, scope, type, and return macros.
  Define("SV_COV_START", "0");
  Define("SV_COV_STOP", "1");
  Define("SV_COV_RESET", "2");
  Define("SV_COV_CHECK", "3");
  Define("SV_COV_MODULE", "10");
  Define("SV_COV_HIER", "11");
  Define("SV_COV_ASSERTION", "20");
  Define("SV_COV_FSM_STATE", "21");
  Define("SV_COV_STATEMENT", "22");
  Define("SV_COV_TOGGLE", "23");
  Define("SV_COV_OVERFLOW", "-2");
  Define("SV_COV_ERROR", "-1");
  Define("SV_COV_NOCOV", "0");
  Define("SV_COV_OK", "1");
  Define("SV_COV_PARTIAL", "2");

  for (const auto& [name, val] : options_.initial_defines) {
    Define(name, val);
  }
}

void Preprocessor::Define(std::string name, std::string body) {
  auto compiled = std::make_shared<CompiledMacro>();
  compiled->has_backtick = (body.find('`') != std::string::npos);
  compiled->self_referencing = true;
  compiled->def = MacroDef{
      .name = name,
      .function_like = false,
      .params = {},
      .defaults = {},
      .body = std::move(body),
      .def_loc = SourceLoc::Unknown(),
  };
  macros_.insert_or_assign(std::move(name), std::move(compiled));
}

bool Preprocessor::IsDefined(std::string_view name) const noexcept {
  return macros_.contains(name);
}

Status Preprocessor::EmitOrFail(DiagnosticCode code, std::string message, SourceLoc loc,
                                uint32_t span_len, std::vector<std::string> suggestions) const {
  if (options_.diagnostics == nullptr) {
    return std::unexpected(Error::Make(DiagnosticCodeToErrorCode(code), std::move(message), loc)
                               .WithSuggestions(std::move(suggestions)));
  }
  Diagnostic d = Diagnostic::MakeError(code, std::move(message), sources_.MakeSpan(loc, span_len));
  d.suggestions = std::move(suggestions);
  sources_.EnrichDiagnostic(d, loc, current_expansion_id_);
  options_.diagnostics->Emit(std::move(d));
  return OkStatus();
}

Result<PreprocessOutput> Preprocessor::PreprocessFiles(const std::vector<uint32_t>& file_ids) {
  struct ScopedVfsGuard {
    SourceManager& sm;
    std::shared_ptr<const sv::VfsSnapshot> prev;
    bool active = false;
    ScopedVfsGuard(SourceManager& sm_in, std::shared_ptr<const sv::VfsSnapshot> next) : sm(sm_in) {
      if (next != nullptr && next != sm.GetVfsSnapshot()) {
        prev = sm.GetVfsSnapshot();
        active = true;
        sm.SetVfsSnapshot(std::move(next));
      }
    }
    ~ScopedVfsGuard() {
      if (active) {
        sm.SetVfsSnapshot(std::move(prev));
      }
    }
    ScopedVfsGuard(const ScopedVfsGuard&) = delete;
    ScopedVfsGuard& operator=(const ScopedVfsGuard&) = delete;
    ScopedVfsGuard(ScopedVfsGuard&&) = delete;
    ScopedVfsGuard& operator=(ScopedVfsGuard&&) = delete;
  };
  ScopedVfsGuard vfs_guard(sources_, options_.vfs);

  PreprocessOutput out;
  cond_stack_.clear();
  current_expansion_id_ = 0;
  active_macros_.clear();
  keyword_edition_stack_.clear();
  macro_expansion_count_ = 0;
  macro_limit_reported_ = false;
  in_celldefine_ = false;
  recorded_celldefines_.clear();
  recorded_celldefines_.emplace_back(0u, false);
  recorded_timescales_.clear();
  recorded_timescales_.emplace_back(0u, active_timescale_);
  recorded_line_directives_.clear();
  recorded_protected_regions_.clear();
  protect_state_.reset();
  file_line_overrides_.clear();
  ResetMetadata();

  pp_detail::TokenChunkBuffer chunk_buf;
  for (uint32_t fid : file_ids) {
    SV_RETURN_IF_ERROR(ProcessFile(fid, 0, chunk_buf));
  }

  if (!cond_stack_.empty()) {
    SV_RETURN_IF_ERROR(EmitOrFail(DiagnosticCode::kPpConditionalMismatch,
                                  "unterminated `ifdef/`ifndef block (missing `endif)",
                                  cond_stack_.back().loc, 6));
  }

  chunk_buf.push_back(MakePpToken(TokenKind::kEof, {}, SourceLoc::Unknown(), 0, true));
  chunk_buf.MaterializeInto(out.tokens);
  out.timescale = timescale_;
  out.default_nettype = default_nettype_;
  out.celldefines = std::move(recorded_celldefines_);
  out.timescales = std::move(recorded_timescales_);
  out.line_directives = std::move(recorded_line_directives_);
  out.protected_regions = std::move(recorded_protected_regions_);
  FinalizeMetadata(out);
  if (options_.diagnostics != nullptr && !out.protected_regions.empty()) {
    RedactProtectedDiagnostics(*options_.diagnostics, out.protected_regions);
  }
  return out;
}

Status Preprocessor::ProcessFile(uint32_t file_id, uint32_t include_depth,
                                 pp_detail::TokenChunkBuffer& out) {
  if (include_depth > options_.max_include_depth) {
    return EmitOrFail(DiagnosticCode::kPpIncludeDepth,
                      "`include nesting depth exceeded (possible include cycle)",
                      SourceLoc::Unknown(), 8);
  }
  const SourceFile* f = sources_.GetFile(file_id);
  if (f == nullptr) {
    return std::unexpected(
        Error::Make(ErrorCode::kInternal, sv::Format("unknown file_id {}", file_id)));
  }
  // `SourceManager` stores files in a pointer-stable `std::deque`, so `f->content` remains valid
  // across recursive `` `include `` appends without copying the file buffer.
  const std::string_view content = f->content;
  Status st = OkStatus();
  {
    ScopedStackPush<std::optional<LineOverrideState>> line_override_guard(file_line_overrides_,
                                                                          std::nullopt);
    st = ExpandText(content, file_id, 0, include_depth, 0, 0, 0, SourceLoc::Unknown(), out);
  }
  ClosePendingInactiveRange(file_id, content.size());
  if (include_depth == 0 && protect_state_.has_value()) {
    const bool unclosed_encrypted = protect_state_->has_encrypted_envelope;
    const SourceLoc env_loc{
        .file = protect_state_->file_id,
        .line = protect_state_->envelope_line,
        .column = 0,
    };
    protect_state_.reset();
    if (unclosed_encrypted && st.has_value()) {
      st = EmitOrFail(DiagnosticCode::kPpDirectiveSyntax,
                      "unterminated `pragma protect envelope (missing end_protected)", env_loc, 1);
    }
  }
  return st;
}

Status Preprocessor::ExpandText(std::string_view text, uint32_t file_id, uint32_t base_offset,
                                uint32_t include_depth, uint32_t macro_depth, uint32_t exp_file,
                                uint32_t exp_line, SourceLoc macro_def_loc,
                                pp_detail::TokenChunkBuffer& out) {
  size_t pos = 0;
  size_t chunk_start = 0;
  if (base_offset == 0 && macro_depth == 0 && text.size() >= 3 &&
      static_cast<unsigned char>(text[0]) == 0xEFu &&
      static_cast<unsigned char>(text[1]) == 0xBBu &&
      static_cast<unsigned char>(text[2]) == 0xBFu) {
    pos = 3;
    chunk_start = 3;
  }

  auto flush_chunk = [&](size_t end) -> Status {
    if (!IsActive() || end <= chunk_start) {
      return OkStatus();
    }
    const std::string_view slice = text.substr(chunk_start, end - chunk_start);
    const bool in_macro = (macro_depth > 0);
    const uint32_t chunk_byte_offset =
        (!in_macro && file_id != 0) ? (base_offset + static_cast<uint32_t>(chunk_start)) : 0u;
    const SourceLoc loc =
        (!in_macro && file_id != 0)
            ? sources_.LookupLoc(file_id, chunk_byte_offset, exp_file, exp_line)
            : SourceLoc{.file = macro_def_loc.file != 0 ? macro_def_loc.file : exp_file,
                        .line = macro_def_loc.line != 0 ? macro_def_loc.line : exp_line,
                        .column = macro_def_loc.column != 0 ? macro_def_loc.column : 1u,
                        .expansion_file = exp_file,
                        .expansion_line = exp_line};

    LexOptions lex_opts{};
    lex_opts.vcs_compat_ops = options_.vcs_compat_ops;
    const LrmEdition kw_edition = keyword_edition_stack_.empty()
                                      ? options_.edition_policy.default_edition
                                      : keyword_edition_stack_.back();
    return pp_detail::LexSnippetInto(slice, loc, chunk_byte_offset, kw_edition,
                                     options_.diagnostics, &sources_, current_expansion_id_,
                                     lex_opts, out);
  };

  while (pos < text.size()) {
    const char c = text[pos];
    // Skip comments and string literals without scanning directives inside them.
    if (c == '/' && pos + 1 < text.size() && text[pos + 1] == '/') {
      pos += 2;
      while (pos < text.size() && text[pos] != '\n') {
        ++pos;
      }
      continue;
    }
    if (c == '/' && pos + 1 < text.size() && text[pos + 1] == '*') {
      pos += 2;
      while (pos + 1 < text.size() && (text[pos] != '*' || text[pos + 1] != '/')) {
        ++pos;
      }
      pos = (pos + 1 < text.size()) ? (pos + 2) : text.size();
      continue;
    }
    if (c == '"') {
      if (pos + 2 < text.size() && text[pos + 1] == '"' && text[pos + 2] == '"') {
        pos += 3;
        while (pos < text.size()) {
          if (pos + 2 < text.size() && text[pos] == '"' && text[pos + 1] == '"' &&
              text[pos + 2] == '"') {
            pos += 3;
            break;
          }
          if (text[pos] == '\\' && pos + 1 < text.size()) {
            pos += 2;
          } else {
            ++pos;
          }
        }
        continue;
      }
      ++pos;
      while (pos < text.size() && text[pos] != '"') {
        if (text[pos] == '\\' && pos + 1 < text.size()) {
          pos += 2;
        } else {
          ++pos;
        }
      }
      if (pos < text.size()) {
        ++pos;
      }
      continue;
    }
    if (c == '`') {
      const size_t prefix_start =
          IsActive() ? FindDanglingBasedPrefix(text, chunk_start, pos) : pos;
      if (prefix_start < pos) {
        SV_RETURN_IF_ERROR(flush_chunk(prefix_start));
        const std::string_view raw_prefix = text.substr(prefix_start, pos - prefix_start);
        const SourceLoc prefix_loc =
            (macro_depth == 0 && file_id != 0)
                ? sources_.LookupLoc(file_id, base_offset + static_cast<uint32_t>(prefix_start),
                                     exp_file, exp_line)
                : macro_def_loc;
        pp_detail::TokenChunkBuffer macro_buf(16);
        SV_RETURN_IF_ERROR(HandleDirective(text, pos, file_id, base_offset, include_depth,
                                           macro_depth, exp_file, exp_line, macro_def_loc,
                                           macro_buf));
        std::vector<Token> macro_toks;
        macro_buf.MaterializeInto(macro_toks);
        size_t consumed = 0;
        std::string digits;
        while (consumed < macro_toks.size() &&
               (macro_toks[consumed].Is(TokenKind::kIntLiteral) ||
                macro_toks[consumed].Is(TokenKind::kIdent)) &&
               IsBasedDigitStr(macro_toks[consumed].text)) {
          digits += macro_toks[consumed].text;
          ++consumed;
        }
        if (consumed > 0) {
          std::string combined;
          combined.reserve(raw_prefix.size() + digits.size());
          for (const char pc : raw_prefix) {
            if (pc != ' ' && pc != '\t') {
              combined.push_back(pc);
            }
          }
          combined += digits;
          out.push_back(MakePpToken(TokenKind::kIntLiteral, std::move(combined), prefix_loc,
                                    current_expansion_id_));
          for (size_t k = consumed; k < macro_toks.size(); ++k) {
            out.push_back(std::move(macro_toks[k]));
          }
        } else {
          // Fallback: lex the prefix normally so diagnostics report cleanly.
          chunk_start = prefix_start;
          SV_RETURN_IF_ERROR(flush_chunk(prefix_start + raw_prefix.size()));
          for (Token& mt : macro_toks) {
            out.push_back(std::move(mt));
          }
        }
      } else {
        SV_RETURN_IF_ERROR(flush_chunk(pos));
        SV_RETURN_IF_ERROR(HandleDirective(text, pos, file_id, base_offset, include_depth,
                                           macro_depth, exp_file, exp_line, macro_def_loc, out));
      }
      chunk_start = pos;
      continue;
    }
    ++pos;
  }

  return flush_chunk(pos);
}

Status Preprocessor::HandleDirective(std::string_view text, size_t& pos, uint32_t file_id,
                                     uint32_t base_offset, uint32_t include_depth,
                                     uint32_t macro_depth, uint32_t exp_file, uint32_t exp_line,
                                     SourceLoc macro_def_loc, pp_detail::TokenChunkBuffer& out) {
  const bool in_macro = (macro_depth > 0);
  const SourceLoc loc =
      (!in_macro && file_id != 0)
          ? sources_.LookupLoc(file_id, base_offset + static_cast<uint32_t>(pos), exp_file,
                               exp_line)
          : SourceLoc{.file = macro_def_loc.file != 0 ? macro_def_loc.file : exp_file,
                      .line = macro_def_loc.line != 0 ? macro_def_loc.line : exp_line,
                      .column = macro_def_loc.column != 0 ? macro_def_loc.column : 1u,
                      .expansion_file = exp_file,
                      .expansion_line = exp_line};

  const size_t directive_pos = pos;
  ++pos;  // consume '`'
  const size_t name_start = pos;
  while (pos < text.size() && IsIdentCont(text[pos])) {
    ++pos;
  }
  const std::string_view name = text.substr(name_start, pos - name_start);

  // Conditional compilation directives execute even in inactive branches.
  // Supports IEEE 1800-2023 §22.6 boolean expressions: `!`, `&&`, `||`, `->`, `<->`, `(...)`.
  auto eval_ifdef_cond = [&]() -> bool {
    SkipSpacesNoNewline(text, pos);
    auto skip_ws = [&]() {
      while (pos < text.size() && (text[pos] == ' ' || text[pos] == '\t' || text[pos] == '\r')) {
        ++pos;
      }
    };
    auto peek_op2 = [&](const char* op) -> bool {
      return pos + 1 < text.size() && text[pos] == op[0] && text[pos + 1] == op[1];
    };
    auto peek_op3 = [&](const char* op) -> bool {
      return pos + 2 < text.size() && text[pos] == op[0] && text[pos + 1] == op[1] &&
             text[pos + 2] == op[2];
    };
    auto eval_equiv = [&](const auto& self_equiv) -> bool {
      auto eval_impl = [&](const auto& self_impl) -> bool {
        auto eval_or = [&](const auto& self_or) -> bool {
          auto eval_and = [&](const auto& self_and) -> bool {
            auto eval_atom = [&](const auto& self_atom) -> bool {
              skip_ws();
              if (pos < text.size() && text[pos] == '!') {
                ++pos;
                return !self_atom(self_atom);
              }
              if (pos < text.size() && text[pos] == '(') {
                ++pos;
                const bool inner = self_equiv(self_equiv);
                skip_ws();
                if (pos < text.size() && text[pos] == ')') {
                  ++pos;
                }
                return inner;
              }
              const size_t id_start = pos;
              while (pos < text.size() && IsIdentCont(text[pos])) {
                ++pos;
              }
              return IsDefined(text.substr(id_start, pos - id_start));
            };
            bool lhs = eval_atom(eval_atom);
            while (true) {
              const size_t saved = pos;
              skip_ws();
              if (peek_op2("&&")) {
                pos += 2;
                const bool rhs = eval_atom(eval_atom);
                lhs = lhs && rhs;
              } else {
                pos = saved;
                break;
              }
            }
            (void)self_and;
            return lhs;
          };
          bool lhs = eval_and(eval_and);
          while (true) {
            const size_t saved = pos;
            skip_ws();
            if (peek_op2("||")) {
              pos += 2;
              const bool rhs = eval_and(eval_and);
              lhs = lhs || rhs;
            } else {
              pos = saved;
              break;
            }
          }
          (void)self_or;
          return lhs;
        };
        bool lhs = eval_or(eval_or);
        const size_t saved = pos;
        skip_ws();
        if (peek_op2("->")) {
          pos += 2;
          const bool rhs = self_impl(self_impl);
          return !lhs || rhs;
        }
        pos = saved;
        return lhs;
      };
      bool lhs = eval_impl(eval_impl);
      while (true) {
        const size_t saved = pos;
        skip_ws();
        if (peek_op3("<->")) {
          pos += 3;
          const bool rhs = eval_impl(eval_impl);
          lhs = (lhs == rhs);
        } else {
          pos = saved;
          break;
        }
      }
      return lhs;
    };
    return eval_equiv(eval_equiv);
  };

  if (name == "ifdef" || name == "ifndef") {
    const bool raw_cond = eval_ifdef_cond();
    const bool parent_active = IsActive();
    const bool cond = (name == "ifdef") ? raw_cond : !raw_cond;
    cond_stack_.push_back(CondFrame{
        .parent_active = parent_active,
        .any_branch_taken = cond,
        .current_active = parent_active && cond,
        .seen_else = false,
        .loc = loc,
    });
    if (!in_macro) {
      OnCondStateTransition(parent_active, IsActive(), file_id, base_offset, text, directive_pos,
                            pos);
    }
    return OkStatus();
  }
  if (name == "elsif") {
    if (cond_stack_.empty() || cond_stack_.back().seen_else) {
      return EmitOrFail(DiagnosticCode::kPpConditionalMismatch,
                        "misplaced `elsif without matching `ifdef", loc, 6);
    }
    const bool was_active = IsActive();
    const bool raw_cond = eval_ifdef_cond();
    CondFrame& top = cond_stack_.back();
    const bool take = top.parent_active && !top.any_branch_taken && raw_cond;
    top.current_active = take;
    top.any_branch_taken = top.any_branch_taken || take;
    if (!in_macro) {
      OnCondStateTransition(was_active, IsActive(), file_id, base_offset, text, directive_pos, pos);
    }
    return OkStatus();
  }
  if (name == "else") {
    if (cond_stack_.empty() || cond_stack_.back().seen_else) {
      return EmitOrFail(DiagnosticCode::kPpConditionalMismatch,
                        "misplaced `else without matching `ifdef", loc, 5);
    }
    const bool was_active = IsActive();
    CondFrame& top = cond_stack_.back();
    top.seen_else = true;
    top.current_active = top.parent_active && !top.any_branch_taken;
    top.any_branch_taken = true;
    if (!in_macro) {
      OnCondStateTransition(was_active, IsActive(), file_id, base_offset, text, directive_pos, pos);
    }
    return OkStatus();
  }
  if (name == "endif") {
    if (cond_stack_.empty()) {
      return EmitOrFail(DiagnosticCode::kPpConditionalMismatch,
                        "misplaced `endif without matching `ifdef", loc, 6);
    }
    const bool was_active = IsActive();
    cond_stack_.pop_back();
    if (!in_macro) {
      OnCondStateTransition(was_active, IsActive(), file_id, base_offset, text, directive_pos, pos);
    }
    return OkStatus();
  }

  // Inactive branch: ignore all remaining directives.
  if (!IsActive()) {
    if (name == "define" || name == "include" || name == "timescale" || name == "undef" ||
        name == "default_nettype" || name == "line" || name == "pragma" || name == "uselib" ||
        name == "default_decay_time" || name == "default_trireg_strength") {
      (void)ReadLogicalLine(text, pos);
    } else if (name.empty() && pos < text.size() && text[pos] == '"') {
      ++pos;  // consume opening '"'
      size_t probe = pos;
      if (ScanMacroStringBody(text, probe, nullptr, /*stop_at_unescaped_newline=*/true)) {
        pos = probe;
      }
    } else if (name.empty() && pos + 1 < text.size() && text[pos] == '\\' && text[pos + 1] == '"') {
      pos += 2;
    }
    return OkStatus();
  }

  // Standalone `` `" ... `" `` macro stringification outside macro bodies:
  // scan to the matching closing `` `" ``, expand escapes/pasting/nested macros via
  // `SubstituteMacro`, and emit the resulting string literal token(s) at `loc`.
  if (name.empty() && pos < text.size() && text[pos] == '"') {
    ++pos;  // consume '"'
    std::string raw_macro_str = "`\"";
    if (!ScanMacroStringBody(text, pos, &raw_macro_str)) {
      return EmitOrFail(DiagnosticCode::kPpDirectiveSyntax,
                        "unterminated macro string literal (`\")", loc, 2);
    }
    if (macro_depth >= options_.max_macro_depth) {
      return EmitOrFail(DiagnosticCode::kPpMacroDepth,
                        "macro expansion depth exceeded at macro string literal (`\")", loc, 2);
    }
    CompiledMacro synthetic;
    synthetic.has_backtick = true;
    synthetic.self_referencing = false;
    synthetic.def.name = "<macro_string>";
    synthetic.def.body = std::move(raw_macro_str);
    synthetic.def.def_loc = loc;
    DiagnosticCode sub_err_code = DiagnosticCode::kPpMacroArgs;
    auto expanded = SubstituteMacro(synthetic, {}, loc, macro_depth, &sub_err_code);
    if (!expanded.has_value()) {
      if (sub_err_code == DiagnosticCode::kPpMacroDepth &&
          expanded.error().message.find("limit") != std::string::npos) {
        if (!macro_limit_reported_) {
          macro_limit_reported_ = true;
          return EmitOrFail(DiagnosticCode::kPpMacroDepth, expanded.error().message, loc, 2);
        }
        return OkStatus();
      }
      return EmitOrFail(sub_err_code, expanded.error().message, loc, 2);
    }
    if (macro_depth == 0) {
      invocation_expanded_bytes_ = 0;
    }
    invocation_expanded_bytes_ += expanded->size();
    if (options_.max_expanded_bytes > 0 &&
        invocation_expanded_bytes_ > options_.max_expanded_bytes) {
      if (!macro_limit_reported_) {
        macro_limit_reported_ = true;
        return EmitOrFail(DiagnosticCode::kPpMacroDepth,
                          sv::Format("expanded macro string literal exceeds {} byte limit",
                                     options_.max_expanded_bytes),
                          loc, 2);
      }
      return OkStatus();
    }
    // Guard a literal trailing backslash immediately before closing `` `" `` (odd backslash
    // count right before the closing `"`) so the lexer decodes it as a literal `\` rather than
    // escaping the closing quote.
    if (expanded->size() >= 2 && expanded->back() == '"') {
      size_t bs = 0;
      for (size_t k = expanded->size() - 1; k > 1 && (*expanded)[k - 1] == '\\'; --k) {
        ++bs;
      }
      if ((bs % 2u) == 1u) {
        expanded->insert(expanded->size() - 1, 1, '\\');
      }
    }
    const uint32_t tok_byte_offset =
        (!in_macro && file_id != 0) ? (base_offset + static_cast<uint32_t>(directive_pos)) : 0u;
    LexOptions lex_opts{};
    lex_opts.vcs_compat_ops = options_.vcs_compat_ops;
    const LrmEdition kw_edition = keyword_edition_stack_.empty()
                                      ? options_.edition_policy.default_edition
                                      : keyword_edition_stack_.back();
    return pp_detail::LexSnippetInto(*expanded, loc, tok_byte_offset, kw_edition,
                                     options_.diagnostics, &sources_, current_expansion_id_,
                                     lex_opts, out);
  }

  if (name == "define") {
    return ParseDefine(text, pos, loc);
  }
  if (name == "undef") {
    SkipSpacesNoNewline(text, pos);
    const size_t id_start = pos;
    while (pos < text.size() && IsIdentCont(text[pos])) {
      ++pos;
    }
    if (const auto it = macros_.find(text.substr(id_start, pos - id_start)); it != macros_.end()) {
      macros_.erase(it);
    }
    return OkStatus();
  }
  if (name == "undefineall") {
    macros_.clear();
    return OkStatus();
  }
  if (name == "timescale") {
    return ParseTimescale(text, pos, loc, out.size());
  }
  if (name == "default_nettype") {
    const std::string rest = ReadLogicalLine(text, pos);
    default_nettype_ = std::string(Trim(rest));
    return OkStatus();
  }
  if (name == "resetall") {
    default_nettype_ = "wire";
    if (active_timescale_.has_value()) {
      active_timescale_.reset();
      timescale_ = Timescale{};
      recorded_timescales_.emplace_back(out.size(), std::nullopt);
    }
    if (in_celldefine_) {
      in_celldefine_ = false;
      recorded_celldefines_.emplace_back(out.size(), false);
    }
    return OkStatus();
  }
  if (name == "celldefine") {
    in_celldefine_ = true;
    recorded_celldefines_.emplace_back(out.size(), true);
    return OkStatus();
  }
  if (name == "endcelldefine") {
    in_celldefine_ = false;
    recorded_celldefines_.emplace_back(out.size(), false);
    return OkStatus();
  }
  if (name == "delay_mode_distributed" || name == "delay_mode_path" || name == "delay_mode_unit" ||
      name == "delay_mode_zero" || name == "suppress_faults" || name == "nosuppress_faults" ||
      name == "enable_portfaults" || name == "disable_portfaults" || name == "accelerate" ||
      name == "noaccelerate" || name == "expand_vectornets" || name == "noexpand_vectornets" ||
      name == "autoexpand_vectornets") {
    return OkStatus();
  }
  if (name == "uselib" || name == "default_decay_time" || name == "default_trireg_strength") {
    (void)ReadLogicalLine(text, pos);
    return OkStatus();
  }
  if (name == "protect") {
    (void)ReadLogicalLine(text, pos);
    SkipProtectedPayload(text, pos, "endprotect", /*consume_stop=*/true);
    return OkStatus();
  }
  if (name == "protected") {
    (void)ReadLogicalLine(text, pos);
    SkipProtectedPayload(text, pos, "endprotected", /*consume_stop=*/true);
    return OkStatus();
  }
  if (name == "endprotect" || name == "endprotected") {
    (void)ReadLogicalLine(text, pos);
    return OkStatus();
  }
  if (name == "line") {
    const std::string rest = ReadLogicalLine(text, pos);
    if (!ValidateLineDirective(rest)) {
      return EmitOrFail(DiagnosticCode::kPpDirectiveSyntax,
                        "invalid `line directive (expected `line <pos_int> \"<file>\" <0|1|2>)",
                        loc, 5);
    }
    const std::string_view s = Trim(rest);
    size_t i = 0;
    uint32_t line_num = 0;
    while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i])) != 0) {
      line_num = line_num * 10u + static_cast<uint32_t>(s[i++] - '0');
    }
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i])) != 0) {
      ++i;
    }
    std::string fname;
    if (i < s.size() && s[i] == '"') {
      ++i;
      const size_t fstart = i;
      while (i < s.size() && s[i] != '"') {
        if (s[i] == '\\' && i + 1 < s.size()) {
          ++i;
        }
        ++i;
      }
      fname = std::string(s.substr(fstart, i - fstart));
      if (i < s.size() && s[i] == '"') {
        ++i;
      }
    }
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i])) != 0) {
      ++i;
    }
    const uint8_t level = (i < s.size() && s[i] >= '0' && s[i] <= '2')
                              ? static_cast<uint8_t>(s[i] - '0')
                              : uint8_t{0};
    if (!file_line_overrides_.empty()) {
      file_line_overrides_.back() = LineOverrideState{
          .directive_phys_line = loc.line,
          .target_line = line_num,
          .logical_file = fname,
      };
    }
    recorded_line_directives_.push_back(LineDirectiveRecord{
        .token_index = out.size(),
        .line = line_num,
        .file = std::move(fname),
        .level = level,
    });
    return OkStatus();
  }
  if (name == "pragma") {
    const std::string rest = ReadLogicalLine(text, pos);
    const std::string_view trimmed = Trim(rest);
    if (trimmed.empty() || !IsIdentStart(trimmed[0])) {
      return EmitOrFail(DiagnosticCode::kPpDirectiveSyntax,
                        "expected pragma_name identifier after `pragma", loc, 7);
    }
    if (trimmed.starts_with("protect") && (trimmed.size() == 7 || !IsIdentCont(trimmed[7]))) {
      const std::string_view protect_rest = Trim(trimmed.substr(7));
      if (options_.protect_key_store != nullptr) {
        return HandlePragmaProtect(protect_rest, text, pos, loc, include_depth, macro_depth, out);
      }
      if (HasProtectKeywordToken(protect_rest, "reset")) {
        protect_state_.reset();
        return OkStatus();
      }
      if (HasProtectKeywordToken(protect_rest, "begin_protected")) {
        protect_state_.emplace(ActiveProtectEnvelope{
            .file_id = loc.file, .envelope_line = loc.line, .has_encrypted_envelope = true});
      }
      if (HasProtectBlockKeyword(trimmed)) {
        SkipProtectedPayload(text, pos, "pragma", /*consume_stop=*/false);
      }
      if (HasProtectKeywordToken(protect_rest, "end_protected")) {
        protect_state_.reset();
      }
      return OkStatus();
    }
    return OkStatus();
  }
  if (name == "unconnected_drive") {
    const std::string rest = ReadLogicalLine(text, pos);
    const std::string_view trimmed = Trim(rest);
    if (trimmed != "pull0" && trimmed != "pull1") {
      return EmitOrFail(DiagnosticCode::kPpDirectiveSyntax,
                        "invalid `unconnected_drive argument (expected pull0 or pull1)", loc, 18);
    }
    return OkStatus();
  }
  if (name == "nounconnected_drive") {
    const std::string rest = ReadLogicalLine(text, pos);
    if (!Trim(rest).empty()) {
      return EmitOrFail(DiagnosticCode::kPpDirectiveSyntax,
                        "`nounconnected_drive takes no arguments", loc, 20);
    }
    return OkStatus();
  }
  if (name == "begin_keywords") {
    const std::string rest = ReadLogicalLine(text, pos);
    const std::string_view trimmed = Trim(rest);
    if (trimmed.size() < 2 || trimmed.front() != '"' || trimmed.back() != '"') {
      return EmitOrFail(DiagnosticCode::kPpDirectiveSyntax,
                        "expected quoted version string after `begin_keywords", loc, 15);
    }
    const std::string_view ver = trimmed.substr(1, trimmed.size() - 2);
    const std::optional<LrmEdition> parsed_ed = ParseLrmEdition(ver);
    if (!parsed_ed.has_value() || LrmEditionSpecifier(*parsed_ed) != ver) {
      return EmitOrFail(DiagnosticCode::kPpDirectiveSyntax,
                        sv::Format("unsupported `begin_keywords version \"{}\"", ver), loc, 15);
    }
    if (!options_.edition_policy.IsEditionEnabled(*parsed_ed)) {
      return EmitOrFail(
          DiagnosticCode::kElabDisabledEdition,
          sv::Format("{} is disabled by the active EditionPolicy (minimum enabled: {})",
                     LrmEditionName(*parsed_ed),
                     LrmEditionName(EditionPolicy::CompileTimeMinEdition())),
          loc, 15);
    }
    keyword_edition_stack_.push_back(*parsed_ed);
    return OkStatus();
  }
  if (name == "end_keywords") {
    (void)ReadLogicalLine(text, pos);
    if (keyword_edition_stack_.empty()) {
      return EmitOrFail(DiagnosticCode::kPpDirectiveSyntax,
                        "misplaced `end_keywords without matching `begin_keywords", loc, 13);
    }
    keyword_edition_stack_.pop_back();
    return OkStatus();
  }
  if (name == "include") {
    SkipSpacesNoNewline(text, pos);
    std::string fname_owned;
    if (pos < text.size() && text[pos] == '`') {
      // IEEE 1800-2023 §22.4 / §22.5.1: `include `MACRO(...) expands macro to string filename.
      pp_detail::TokenChunkBuffer inc_buf(16);
      SV_RETURN_IF_ERROR(HandleDirective(text, pos, file_id, base_offset, include_depth,
                                         macro_depth, exp_file, exp_line, macro_def_loc, inc_buf));
      std::vector<Token> inc_toks;
      inc_buf.MaterializeInto(inc_toks);
      if (inc_toks.size() == 1 && inc_toks[0].Is(TokenKind::kStringLiteral)) {
        fname_owned = inc_toks[0].text;
      } else {
        return EmitOrFail(DiagnosticCode::kPpDirectiveSyntax,
                          "expected \"filename\" after `include", loc, 8);
      }
    } else if (pos < text.size() && (text[pos] == '"' || text[pos] == '<')) {
      const char close = (text[pos] == '"') ? '"' : '>';
      ++pos;
      const size_t fstart = pos;
      while (pos < text.size() && text[pos] != close && text[pos] != '\n') {
        ++pos;
      }
      fname_owned = std::string(text.substr(fstart, pos - fstart));
      if (pos < text.size() && text[pos] == close) {
        ++pos;
      }
    } else {
      return EmitOrFail(DiagnosticCode::kPpDirectiveSyntax, "expected \"filename\" after `include",
                        loc, 8);
    }
    auto inc_fid = sources_.LoadInclude(fname_owned, file_id, loc);
    if (!inc_fid.has_value()) {
      return EmitOrFail(DiagnosticCode::kPpIncludeNotFound, inc_fid.error().message, loc,
                        static_cast<uint32_t>(8 + fname_owned.size()));
    }
    return ProcessFile(*inc_fid, include_depth + 1, out);
  }

  if (name == "__FILE__") {
    std::string fpath;
    if (!file_line_overrides_.empty() && file_line_overrides_.back().has_value()) {
      fpath = file_line_overrides_.back()->logical_file;
    } else {
      const uint32_t eff_fid = (exp_file != 0) ? exp_file : loc.file;
      if (const SourceFile* sf = sources_.GetFile(eff_fid); sf != nullptr) {
        fpath = sf->path;
      }
    }
    out.push_back(
        MakePpToken(TokenKind::kStringLiteral, std::move(fpath), loc, current_expansion_id_));
    return OkStatus();
  }
  if (name == "__LINE__") {
    uint32_t eff_line = (exp_line != 0) ? exp_line : loc.line;
    if (!file_line_overrides_.empty() && file_line_overrides_.back().has_value()) {
      const LineOverrideState& ov = *file_line_overrides_.back();
      if (eff_line > ov.directive_phys_line) {
        eff_line = ov.target_line + (eff_line - ov.directive_phys_line - 1u);
      }
    }
    out.push_back(
        MakePpToken(TokenKind::kIntLiteral, std::to_string(eff_line), loc, current_expansion_id_));
    return OkStatus();
  }

  // Macro invocation (`NAME or `NAME(arg1, arg2)).
  const auto it = macros_.find(name);
  if (it == macros_.end()) {
    std::vector<std::string_view> defined;
    defined.reserve(macros_.size());
    for (const auto& [mname, _] : macros_) {
      defined.push_back(mname);
    }
    return EmitOrFail(DiagnosticCode::kPpUndefinedMacro,
                      sv::Format("undefined preprocessor macro or directive '`{}'", name), loc,
                      static_cast<uint32_t>(1 + name.size()), DidYouMean(name, defined));
  }
  const std::shared_ptr<const CompiledMacro> compiled = it->second;
  const MacroDef& def = compiled->def;
  // IEEE 1800-2023 §22.5.1: A function-like macro invoked inside its own argument
  // (`MAX_OF(3, `MAX_OF(5, 4))) is NOT recursive when its body does not reference itself;
  // direct/indirect recursion is guarded by `active_macros_` (for self-referencing bodies
  // and object-like macros) plus `max_macro_depth`.
  const bool self_ref_body = compiled->self_referencing;
  if (self_ref_body && std::ranges::find(active_macros_, name) != active_macros_.end()) {
    return EmitOrFail(DiagnosticCode::kPpMacroDepth,
                      sv::Format("recursive macro expansion detected for '`{}'", name), loc,
                      static_cast<uint32_t>(1 + name.size()));
  }
  if (macro_depth >= options_.max_macro_depth) {
    return EmitOrFail(DiagnosticCode::kPpMacroDepth,
                      sv::Format("macro expansion depth exceeded for '`{}'", name), loc,
                      static_cast<uint32_t>(1 + name.size()));
  }
  if (options_.max_macro_expansions > 0 &&
      macro_expansion_count_ >= options_.max_macro_expansions) {
    if (!macro_limit_reported_) {
      macro_limit_reported_ = true;
      return EmitOrFail(DiagnosticCode::kPpMacroDepth,
                        sv::Format("macro expansion limit ({}) exceeded at '`{}'",
                                   options_.max_macro_expansions, name),
                        loc, static_cast<uint32_t>(1 + name.size()));
    }
    return OkStatus();
  }
  ++macro_expansion_count_;

  std::vector<std::string> args;
  if (def.function_like) {
    while (pos < text.size()) {
      if (std::isspace(static_cast<unsigned char>(text[pos])) != 0) {
        ++pos;
      } else if (text[pos] == '/' && pos + 1 < text.size() && text[pos + 1] == '/') {
        while (pos < text.size() && text[pos] != '\n') {
          ++pos;
        }
      } else if (text[pos] == '/' && pos + 1 < text.size() && text[pos + 1] == '*') {
        pos += 2;
        while (pos + 1 < text.size() && (text[pos] != '*' || text[pos + 1] != '/')) {
          ++pos;
        }
        pos = (pos + 1 < text.size()) ? (pos + 2) : text.size();
      } else {
        break;
      }
    }
    if (pos >= text.size() || text[pos] != '(') {
      return EmitOrFail(DiagnosticCode::kPpMacroArgs,
                        sv::Format("expected '(' after function-like macro '`{}'", name), loc,
                        static_cast<uint32_t>(1 + name.size()));
    }
    ++pos;  // consume '('
    int paren_depth = 1;
    int brace_depth = 0;
    int bracket_depth = 0;
    std::string cur;
    bool in_str = false;
    bool in_triple_str = false;
    while (pos < text.size() && paren_depth > 0) {
      const char ch = text[pos++];
      if (in_triple_str) {
        cur.push_back(ch);
        if (ch == '\\' && pos < text.size()) {
          cur.push_back(text[pos++]);
        } else if (ch == '"' && pos + 1 < text.size() && text[pos] == '"' && text[pos + 1] == '"') {
          cur.push_back(text[pos++]);
          cur.push_back(text[pos++]);
          in_triple_str = false;
        }
        continue;
      }
      if (in_str) {
        cur.push_back(ch);
        if (ch == '\\' && pos < text.size()) {
          cur.push_back(text[pos++]);
        } else if (ch == '"') {
          in_str = false;
        }
        continue;
      }
      if (ch == '/' && pos < text.size() && text[pos] == '/') {
        ++pos;
        while (pos < text.size() && text[pos] != '\n') {
          ++pos;
        }
        cur.push_back(' ');
        continue;
      }
      if (ch == '/' && pos < text.size() && text[pos] == '*') {
        ++pos;
        while (pos + 1 < text.size() && (text[pos] != '*' || text[pos + 1] != '/')) {
          ++pos;
        }
        pos = (pos + 1 < text.size()) ? (pos + 2) : text.size();
        cur.push_back(' ');
        continue;
      }
      if (ch == '`' && pos < text.size() && text[pos] == '"') {
        const size_t macro_str_start = pos - 1;
        cur.push_back(ch);
        cur.push_back(text[pos++]);
        if (!ScanMacroStringBody(text, pos, &cur)) {
          const SourceLoc macro_str_loc =
              (!in_macro && file_id != 0)
                  ? sources_.LookupLoc(file_id,
                                       base_offset + static_cast<uint32_t>(macro_str_start),
                                       exp_file, exp_line)
                  : loc;
          return EmitOrFail(DiagnosticCode::kPpDirectiveSyntax,
                            "unterminated macro string literal (`\")", macro_str_loc, 2);
        }
      } else if (ch == '"' && pos + 1 < text.size() && text[pos] == '"' && text[pos + 1] == '"') {
        in_triple_str = true;
        cur.push_back(ch);
        cur.push_back(text[pos++]);
        cur.push_back(text[pos++]);
      } else if (ch == '"') {
        in_str = true;
        cur.push_back(ch);
      } else if (ch == '(') {
        ++paren_depth;
        cur.push_back(ch);
      } else if (ch == ')') {
        --paren_depth;
        if (paren_depth == 0) {
          if (!(def.params.empty() && args.empty() && Trim(cur).empty())) {
            args.emplace_back(Trim(cur));
          }
          break;
        }
        cur.push_back(ch);
      } else if (ch == '{') {
        ++brace_depth;
        cur.push_back(ch);
      } else if (ch == '}') {
        if (brace_depth > 0) {
          --brace_depth;
        }
        cur.push_back(ch);
      } else if (ch == '[') {
        ++bracket_depth;
        cur.push_back(ch);
      } else if (ch == ']') {
        if (bracket_depth > 0) {
          --bracket_depth;
        }
        cur.push_back(ch);
      } else if (ch == ',' && paren_depth == 1 && brace_depth == 0 && bracket_depth == 0) {
        args.emplace_back(Trim(cur));
        cur.clear();
      } else {
        cur.push_back(ch);
      }
    }
    if (paren_depth != 0) {
      return EmitOrFail(DiagnosticCode::kPpMacroArgs,
                        sv::Format("unterminated argument list for macro '`{}'", name), loc,
                        static_cast<uint32_t>(1 + name.size()));
    }
  }

  if (options_.record_metadata) {
    const SourceLoc call_end_loc =
        (!in_macro && file_id != 0)
            ? sources_.LookupLoc(file_id, base_offset + static_cast<uint32_t>(pos), exp_file,
                                 exp_line)
            : loc;
    RecordMacroRef(def.name, loc, call_end_loc, def.def_loc, args);
  }

  auto expanded = SubstituteMacro(*compiled, args, loc);
  if (!expanded.has_value()) {
    return EmitOrFail(DiagnosticCode::kPpMacroArgs, expanded.error().message, loc,
                      static_cast<uint32_t>(1 + name.size()));
  }
  if (macro_depth == 0) {
    invocation_expanded_bytes_ = 0;
  }
  invocation_expanded_bytes_ += expanded->size();
  if (options_.max_expanded_bytes > 0 && invocation_expanded_bytes_ > options_.max_expanded_bytes) {
    if (!macro_limit_reported_) {
      macro_limit_reported_ = true;
      return EmitOrFail(DiagnosticCode::kPpMacroDepth,
                        sv::Format("macro '`{}' expansion exceeded {} byte limit", def.name,
                                   options_.max_expanded_bytes),
                        loc, static_cast<uint32_t>(1 + name.size()));
    }
    return OkStatus();
  }
  const uint32_t next_exp_file = (exp_file != 0) ? exp_file : loc.file;
  const uint32_t next_exp_line = (exp_line != 0) ? exp_line : loc.line;
  const uint32_t next_exp_id =
      sources_.AddMacroExpansion(def.name, loc, def.def_loc, current_expansion_id_);
  ScopedValueGuard<uint32_t> exp_id_guard(current_expansion_id_, next_exp_id);
  ScopedStackPush<std::string> active_macro_guard(active_macros_, self_ref_body, def.name);
  return ExpandText(*expanded, def.def_loc.file, 0, include_depth, macro_depth + 1, next_exp_file,
                    next_exp_line, def.def_loc, out);
}

namespace {

std::optional<std::string> ExtractProtectAttr(std::string_view line, std::string_view key) {
  size_t i = 0;
  while (i + key.size() <= line.size()) {
    if (line.substr(i, key.size()) == key) {
      const bool left_ok = (i == 0) || !IsIdentCont(line[i - 1]);
      size_t j = i + key.size();
      const bool right_ok = (j == line.size()) || !IsIdentCont(line[j]);
      if (left_ok && right_ok) {
        while (j < line.size() && (line[j] == ' ' || line[j] == '\t')) {
          ++j;
        }
        if (j < line.size() && line[j] == '=') {
          ++j;
          while (j < line.size() && (line[j] == ' ' || line[j] == '\t')) {
            ++j;
          }
          if (j < line.size() && line[j] == '"') {
            ++j;
            const size_t start = j;
            while (j < line.size() && line[j] != '"') {
              ++j;
            }
            return std::string(line.substr(start, j - start));
          }
          const size_t start = j;
          while (j < line.size() && line[j] != ' ' && line[j] != '\t' && line[j] != ',' &&
                 line[j] != ')' && line[j] != '\r' && line[j] != '\n') {
            ++j;
          }
          if (j > start) {
            return std::string(line.substr(start, j - start));
          }
        }
      }
    }
    ++i;
  }
  return std::nullopt;
}

std::string ReadProtectedBlockUntilPragma(std::string_view text, size_t& pos) {
  const size_t start = pos;
  SkipProtectedPayload(text, pos, "pragma", /*consume_stop=*/false);
  return std::string(text.substr(start, pos - start));
}

Result<std::vector<uint8_t>> DecodeProtectBlock(ProtectEncoding enc, std::string_view raw) {
  if (enc == ProtectEncoding::kBase64) {
    return Base64Decode(raw);
  }
  const std::string_view trimmed = Trim(raw);
  bool all_hex = (trimmed.size() >= 64u && trimmed.size() % 2u == 0u);
  for (size_t i = 0; all_hex && i < trimmed.size(); ++i) {
    if (std::isxdigit(static_cast<unsigned char>(trimmed[i])) == 0) {
      all_hex = false;
    }
  }
  if (all_hex) {
    std::vector<uint8_t> out;
    out.reserve(trimmed.size() / 2u);
    auto hex_nibble = [](char c) -> uint8_t {
      if (c >= '0' && c <= '9')
        return static_cast<uint8_t>(c - '0');
      if (c >= 'a' && c <= 'f')
        return static_cast<uint8_t>(c - 'a' + 10);
      return static_cast<uint8_t>(c - 'A' + 10);
    };
    for (size_t i = 0; i < trimmed.size(); i += 2u) {
      out.push_back(
          static_cast<uint8_t>((hex_nibble(trimmed[i]) << 4u) | hex_nibble(trimmed[i + 1u])));
    }
    return out;
  }
  return std::vector<uint8_t>(trimmed.begin(), trimmed.end());
}

}  // namespace

Status Preprocessor::HandlePragmaProtect(std::string_view rest, std::string_view text, size_t& pos,
                                         SourceLoc loc, uint32_t include_depth,
                                         uint32_t macro_depth, pp_detail::TokenChunkBuffer& out) {
  if (HasProtectKeywordToken(rest, "reset")) {
    protect_state_.reset();
    return OkStatus();
  }
  if (HasProtectKeywordToken(rest, "begin_protected")) {
    protect_state_.emplace(ActiveProtectEnvelope{
        .file_id = loc.file, .envelope_line = loc.line, .has_encrypted_envelope = true});
  } else if (!protect_state_.has_value()) {
    if (HasProtectKeywordToken(rest, "end_protected")) {
      if (!recorded_protected_regions_.empty() &&
          recorded_protected_regions_.back().file_id == loc.file) {
        recorded_protected_regions_.back().envelope_end_line = loc.line;
      }
      return OkStatus();
    }
    protect_state_.emplace(ActiveProtectEnvelope{.file_id = loc.file, .envelope_line = loc.line});
  }
  ActiveProtectEnvelope& env = *protect_state_;

  // Parse `viewport = (object = "...", access = "...")`.
  if (const size_t vp_pos = rest.find("viewport"); vp_pos != std::string_view::npos) {
    const std::string_view after = rest.substr(vp_pos + 8u);
    const size_t lp = after.find('(');
    const size_t rp = after.rfind(')');
    if (lp != std::string_view::npos && rp != std::string_view::npos && rp > lp) {
      const std::string_view inner = after.substr(lp + 1u, rp - lp - 1u);
      auto obj = ExtractProtectAttr(inner, "object");
      auto acc = ExtractProtectAttr(inner, "access");
      if (obj.has_value() && acc.has_value()) {
        env.rights.viewports.emplace_back(std::move(*obj), std::move(*acc));
      }
    }
  }
  if (auto v = ExtractProtectAttr(rest, "key_keyowner"); v.has_value()) {
    env.key_owner = std::move(*v);
  }
  if (auto v = ExtractProtectAttr(rest, "key_keyname"); v.has_value()) {
    env.key_name = std::move(*v);
  }
  if (auto v = ExtractProtectAttr(rest, "key_method"); v.has_value()) {
    env.key_method = std::move(*v);
  }
  if (auto v = ExtractProtectAttr(rest, "data_method"); v.has_value()) {
    env.data_method = std::move(*v);
  }
  if (auto v = ExtractProtectAttr(rest, "enctype"); v.has_value()) {
    std::string low = *v;
    std::transform(low.begin(), low.end(), low.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    if (low == "raw") {
      env.encoding = ProtectEncoding::kRaw;
    } else if (low == "base64") {
      env.encoding = ProtectEncoding::kBase64;
    }
  }
  if (auto v = ExtractProtectAttr(rest, "error_handling"); v.has_value()) {
    std::string low = *v;
    std::transform(low.begin(), low.end(), low.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    if (low == "silent") {
      env.rights.error_handling = ProtectErrorHandling::kSilent;
    } else if (low == "delegated") {
      env.rights.error_handling = ProtectErrorHandling::kDelegated;
    } else if (low == "plain" || low == "verbose") {
      env.rights.error_handling = ProtectErrorHandling::kPlain;
    } else {
      env.rights.error_handling = ProtectErrorHandling::kRedacted;
    }
  }
  if (auto v = ExtractProtectAttr(rest, "debug"); v.has_value()) {
    std::string low = *v;
    std::transform(low.begin(), low.end(), low.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    env.rights.debug_allowed = (low == "true" || low == "1" || low == "on" || low == "yes");
  }
  if (auto v = ExtractProtectAttr(rest, "decrypt_license"); v.has_value()) {
    env.rights.decrypt_license = std::move(*v);
  }

  if (HasProtectKeywordToken(rest, "key_block")) {
    env.has_encrypted_envelope = true;
    const std::string raw_kb = ReadProtectedBlockUntilPragma(text, pos);
    if (auto dec = DecodeProtectBlock(env.encoding, raw_kb); dec.has_value()) {
      env.encrypted_key_block = std::move(*dec);
    }
    return OkStatus();
  }
  if (HasProtectKeywordToken(rest, "digest_block")) {
    env.has_encrypted_envelope = true;
    SkipProtectedPayload(text, pos, "pragma", /*consume_stop=*/false);
    return OkStatus();
  }
  if (HasProtectKeywordToken(rest, "data_block")) {
    env.has_encrypted_envelope = true;
    // Snapshot the active envelope by value before recursive `ExpandText()` so nested
    // `pragma protect` / `end_protected` inside the decrypted payload cannot invalidate `env`.
    const ActiveProtectEnvelope env_snapshot = env;
    const std::string raw_payload = ReadProtectedBlockUntilPragma(text, pos);
    const SourceLoc env_loc{
        .file = env_snapshot.file_id,
        .line = env_snapshot.envelope_line,
        .column = 0,
    };
    const ProtectRights& rights = env_snapshot.rights;

    auto record_region = [&](bool decrypted, size_t tok_start, size_t tok_end) {
      recorded_protected_regions_.push_back(ProtectedRegionInfo{
          .file_id = env_snapshot.file_id,
          .envelope_line = env_snapshot.envelope_line,
          .envelope_end_line = loc.line,
          .token_start = tok_start,
          .token_end = tok_end,
          .key_owner = env_snapshot.key_owner,
          .key_name = env_snapshot.key_name,
          .key_method = env_snapshot.key_method,
          .data_method = env_snapshot.data_method,
          .encoding = env_snapshot.encoding,
          .rights = rights,
          .decrypted = decrypted,
      });
    };

    if (!rights.decrypt_license.empty() && options_.protect_key_store->check_license &&
        !options_.protect_key_store->check_license(rights.decrypt_license)) {
      record_region(false, 0, 0);
      const std::string msg = RedactProtectedMessage(
          rights, sv::Format("missing decrypt_license '{}' for protected envelope",
                             rights.decrypt_license));
      return EmitOrFail(DiagnosticCode::kPpDirectiveSyntax, msg, env_loc, 1);
    }

    std::optional<std::vector<uint8_t>> key;
    if (options_.protect_key_store->resolve_key) {
      ProtectKeyRequest req{
          .key_owner = env_snapshot.key_owner,
          .key_name = env_snapshot.key_name,
          .key_method = env_snapshot.key_method,
          .data_method = env_snapshot.data_method,
          .encrypted_key_block = env_snapshot.encrypted_key_block,
      };
      key = options_.protect_key_store->resolve_key(req);
    }
    if (!key.has_value()) {
      record_region(false, 0, 0);
      const std::string msg = RedactProtectedMessage(
          rights, "failed to resolve decryption key for IEEE 1735 protected envelope");
      return EmitOrFail(DiagnosticCode::kPpDirectiveSyntax, msg, env_loc, 1);
    }

    auto decoded = DecodeProtectBlock(env_snapshot.encoding, raw_payload);
    if (!decoded.has_value()) {
      WipeBuffer(*key);
      record_region(false, 0, 0);
      return EmitOrFail(DiagnosticCode::kPpDirectiveSyntax,
                        RedactProtectedMessage(rights, decoded.error().message), env_loc, 1);
    }
    const std::string_view method = env_snapshot.data_method.empty()
                                        ? std::string_view{"xor-cbc"}
                                        : std::string_view{env_snapshot.data_method};
    auto decrypted = DecryptProtectPayload(method, *key, *decoded);
    WipeBuffer(*key);
    if (!decrypted.has_value()) {
      record_region(false, 0, 0);
      return EmitOrFail(DiagnosticCode::kPpDirectiveSyntax,
                        RedactProtectedMessage(rights, decrypted.error().message), env_loc, 1);
    }

    std::string plaintext(reinterpret_cast<const char*>(decrypted->data()), decrypted->size());
    WipeBuffer(*decrypted);
    const size_t tok_start = out.size();
    Status st = OkStatus();
    {
      ScopedValueGuard<std::optional<ActiveProtectEnvelope>> inner_protect_guard(protect_state_,
                                                                                 std::nullopt);
      st = ExpandText(plaintext, /*file_id=*/0, /*base_offset=*/0, include_depth,
                      /*macro_depth=*/macro_depth + 1, env_loc.file, env_loc.line, env_loc, out);
      if (protect_state_.has_value()) {
        const bool inner_unclosed = protect_state_->has_encrypted_envelope;
        const SourceLoc inner_loc{
            .file = protect_state_->file_id != 0 ? protect_state_->file_id : env_loc.file,
            .line =
                protect_state_->envelope_line != 0 ? protect_state_->envelope_line : env_loc.line,
            .column = 0,
        };
        protect_state_.reset();
        if (inner_unclosed && st.has_value()) {
          st = EmitOrFail(
              DiagnosticCode::kPpDirectiveSyntax,
              RedactProtectedMessage(
                  rights, "unterminated `pragma protect envelope (missing end_protected)"),
              inner_loc, 1);
        }
      }
    }
    WipeString(plaintext);
    const size_t tok_end = out.size();
    record_region(true, tok_start, tok_end);
    if (!st.has_value()) {
      return std::unexpected(RedactProtectedError(st.error(), recorded_protected_regions_));
    }
    return OkStatus();
  }
  if (HasProtectKeywordToken(rest, "end_protected")) {
    if (!recorded_protected_regions_.empty() &&
        recorded_protected_regions_.back().file_id == loc.file) {
      recorded_protected_regions_.back().envelope_end_line = loc.line;
    }
    protect_state_.reset();
  }
  return OkStatus();
}

}  // namespace sv::syntax
