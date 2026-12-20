/// @file
/// @brief Trivia-preserving source rewriter applying non-overlapping byte edits and unified diff
/// generation.
///
/// Invariant: rejects overlapping or out-of-bounds edits without mutating the input buffer.

#include "sv/syntax/rewriter.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "sv/base/format.hpp"
#include "sv/syntax/lexer.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/preprocessor.hpp"

namespace sv::syntax {

namespace {

constexpr bool IsAsciiSpace(char c) noexcept {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

constexpr bool IsIdentStart(char c) noexcept {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

constexpr bool IsIdentCont(char c) noexcept {
  return IsIdentStart(c) || (c >= '0' && c <= '9') || c == '$';
}

bool IsValidSvIdentifier(std::string_view name) noexcept {
  if (name.empty()) {
    return false;
  }
  if (name.front() == '\\') {
    if (name.size() < 2) {
      return false;
    }
    for (size_t i = 1; i < name.size(); ++i) {
      if (IsAsciiSpace(name[i])) {
        return false;
      }
    }
    return true;
  }
  if (!IsIdentStart(name.front())) {
    return false;
  }
  for (size_t i = 1; i < name.size(); ++i) {
    if (!IsIdentCont(name[i])) {
      return false;
    }
  }
  return LookupKeyword(name) == TokenKind::kIdent;
}

bool IsBuiltinDirective(std::string_view directive) noexcept {
  if (directive.size() < 2 || directive.front() != '`') {
    return false;
  }
  const std::string_view name = directive.substr(1);
  return name == "define" || name == "undef" || name == "undefineall" || name == "ifdef" ||
         name == "ifndef" || name == "elsif" || name == "else" || name == "endif" ||
         name == "include" || name == "timescale" || name == "default_nettype" || name == "line" ||
         name == "pragma" || name == "begin_keywords" || name == "end_keywords" ||
         name == "unconnected_drive" || name == "nounconnected_drive" || name == "celldefine" ||
         name == "endcelldefine" || name == "resetall" || name == "default_decay_time" ||
         name == "default_trireg_strength" || name == "delay_mode_distributed" ||
         name == "delay_mode_path" || name == "delay_mode_unit" || name == "delay_mode_zero";
}

size_t FindDirectiveLineEnd(std::string_view src, size_t start_pos) noexcept {
  size_t pos = start_pos;
  bool in_string = false;
  while (pos < src.size()) {
    const char c = src[pos];
    if (in_string) {
      if (c == '\\' && pos + 1 < src.size()) {
        pos += 2;
        continue;
      }
      if (c == '"') {
        in_string = false;
      }
      ++pos;
      continue;
    }
    if (c == '"') {
      in_string = true;
      ++pos;
      continue;
    }
    if (c == '/' && pos + 1 < src.size()) {
      if (src[pos + 1] == '/') {
        pos += 2;
        while (pos < src.size() && src[pos] != '\n') {
          ++pos;
        }
        continue;
      }
      if (src[pos + 1] == '*') {
        pos += 2;
        while (pos + 1 < src.size() && (src[pos] != '*' || src[pos + 1] != '/')) {
          ++pos;
        }
        pos = (pos + 1 < src.size()) ? (pos + 2) : src.size();
        continue;
      }
    }
    if (c == '\n') {
      // Check for backslash line continuation (`\` immediately before optional `\r` + `\n`).
      size_t check = pos;
      if (check > start_pos && src[check - 1] == '\r') {
        --check;
      }
      if (check > start_pos && src[check - 1] == '\\') {
        ++pos;
        continue;
      }
      return pos + 1;
    }
    ++pos;
  }
  return src.size();
}

std::vector<std::string_view> ExtractMacroCalls(std::string_view text) {
  std::vector<std::string_view> macros;
  size_t pos = 0;
  while (pos < text.size()) {
    const char c = text[pos];
    if (c == '/' && pos + 1 < text.size()) {
      if (text[pos + 1] == '/') {
        pos += 2;
        while (pos < text.size() && text[pos] != '\n') {
          ++pos;
        }
        continue;
      }
      if (text[pos + 1] == '*') {
        pos += 2;
        while (pos + 1 < text.size() && (text[pos] != '*' || text[pos + 1] != '/')) {
          ++pos;
        }
        pos = (pos + 1 < text.size()) ? (pos + 2) : text.size();
        continue;
      }
    }
    if (c == '"') {
      ++pos;
      while (pos < text.size()) {
        if (text[pos] == '\\' && pos + 1 < text.size()) {
          pos += 2;
          continue;
        }
        if (text[pos] == '"') {
          ++pos;
          break;
        }
        ++pos;
      }
      continue;
    }
    if (c == '`') {
      const size_t start = pos;
      ++pos;
      if (pos < text.size() && IsIdentStart(text[pos])) {
        ++pos;
        while (pos < text.size() && IsIdentCont(text[pos])) {
          ++pos;
        }
        const std::string_view tok = text.substr(start, pos - start);
        if (!IsBuiltinDirective(tok)) {
          macros.push_back(tok);
        }
      }
      continue;
    }
    ++pos;
  }
  return macros;
}

std::string_view FindDroppedMacroCall(std::string_view original_slice,
                                      std::string_view replacement) {
  const std::vector<std::string_view> orig_macros = ExtractMacroCalls(original_slice);
  if (orig_macros.empty()) {
    return {};
  }
  const std::vector<std::string_view> repl_macros = ExtractMacroCalls(replacement);
  for (std::string_view m : orig_macros) {
    const bool kept = std::ranges::any_of(repl_macros, [m](std::string_view r) { return r == m; });
    if (!kept) {
      return m;
    }
  }
  return {};
}

std::string_view TrimWhitespace(std::string_view s) noexcept {
  while (!s.empty() && IsAsciiSpace(s.front())) {
    s.remove_prefix(1);
  }
  while (!s.empty() && IsAsciiSpace(s.back())) {
    s.remove_suffix(1);
  }
  return s;
}

std::string LineIndentAt(std::string_view src, uint32_t byte_offset) {
  const size_t clamped = std::min<size_t>(byte_offset, src.size());
  size_t line_start = clamped;
  while (line_start > 0 && src[line_start - 1] != '\n') {
    --line_start;
  }
  size_t indent_end = line_start;
  while (indent_end < clamped && (src[indent_end] == ' ' || src[indent_end] == '\t')) {
    ++indent_end;
  }
  return std::string(src.substr(line_start, indent_end - line_start));
}

const ModuleDecl* FindModule(const CompilationUnit& unit, std::string_view module_name) noexcept {
  for (const ModuleDecl& mod : unit.modules) {
    if (mod.name == module_name) {
      return &mod;
    }
  }
  return nullptr;
}

bool HasParamInItems(const std::vector<ModuleItem>& items, std::string_view param_name) noexcept {
  for (const ModuleItem& item : items) {
    if (const auto* p = std::get_if<ParamDecl>(&item.node); p != nullptr) {
      if (p->name == param_name) {
        return true;
      }
    } else if (const auto* gif = std::get_if<GenerateIfDecl>(&item.node); gif != nullptr) {
      if (HasParamInItems(gif->then_items, param_name) ||
          HasParamInItems(gif->else_items, param_name)) {
        return true;
      }
    } else if (const auto* gfor = std::get_if<GenerateForDecl>(&item.node); gfor != nullptr) {
      if (HasParamInItems(gfor->body_items, param_name)) {
        return true;
      }
    }
  }
  return false;
}

bool HasModuleParam(const ModuleDecl& mod, std::string_view param_name) noexcept {
  for (const ParamDecl& p : mod.params) {
    if (p.name == param_name) {
      return true;
    }
  }
  return HasParamInItems(mod.items, param_name);
}

bool TokenMatchesIdent(const Token& tok, std::string_view name) noexcept {
  if (!tok.Is(TokenKind::kIdent)) {
    return false;
  }
  if (!name.empty() && name.front() == '\\') {
    return !tok.raw_text.empty() && tok.raw_text == name;
  }
  return tok.raw_text.empty() && tok.text == name;
}

bool ParsesAsValidSv(std::string_view content, std::string* first_error = nullptr) {
  SourceManager sm;
  DiagnosticBag diags;
  PreprocessOptions pp_opts;
  FeatureFlags features{.enable_crv = true, .enable_coverage = true};
  auto parsed = ParseSourceString(sm, "<rewrite>.sv", std::string(content), std::move(pp_opts),
                                  features, &diags);
  if (parsed.has_value() && !diags.HasErrors()) {
    return true;
  }
  if (first_error != nullptr) {
    if (diags.HasErrors()) {
      *first_error = diags.FirstError().message;
    } else if (!parsed.has_value()) {
      *first_error = parsed.error().message;
    }
  }
  return false;
}

}  // namespace

std::string PrintTokensLossless(const std::vector<Token>& tokens,
                                std::string_view trailing_trivia) {
  size_t total_bytes = trailing_trivia.size();
  for (const Token& tok : tokens) {
    for (const TriviaPiece& tr : tok.leading_trivia) {
      total_bytes += tr.text.size();
    }
    if (!tok.IsEof()) {
      total_bytes += tok.raw_text.empty() ? tok.text.size() : tok.raw_text.size();
    }
  }

  std::string out;
  out.reserve(total_bytes);
  for (const Token& tok : tokens) {
    for (const TriviaPiece& tr : tok.leading_trivia) {
      out.append(tr.text);
    }
    if (!tok.IsEof()) {
      out.append(tok.raw_text.empty() ? std::string_view(tok.text)
                                      : std::string_view(tok.raw_text));
    }
  }
  out.append(trailing_trivia);
  return out;
}

Result<LosslessSource> LexLossless(const SourceManager& sm, uint32_t file_id) {
  SV_ASSIGN_OR_RETURN(std::vector<Token> tokens,
                      LexBuffer(sm, file_id, 0, 0, nullptr, LexOptions{.capture_trivia = true}));

  LosslessSource out;
  if (!tokens.empty() && tokens.back().IsEof()) {
    const Token& eof_tok = tokens.back();
    size_t trailing_bytes = 0;
    for (const TriviaPiece& tr : eof_tok.leading_trivia) {
      trailing_bytes += tr.text.size();
    }
    out.trailing_trivia.reserve(trailing_bytes);
    for (const TriviaPiece& tr : eof_tok.leading_trivia) {
      out.trailing_trivia.append(tr.text);
    }
    tokens.pop_back();
  }
  out.tokens = std::move(tokens);
  return out;
}

Result<LosslessSource> LexLossless(std::string_view text) {
  SourceManager sm;
  const uint32_t fid = sm.AddBuffer("<memory>", std::string(text));
  return LexLossless(sm, fid);
}

std::string PrintLossless(const LosslessSource& src) {
  return PrintTokensLossless(src.tokens, src.trailing_trivia);
}

SyntaxRewriter::SyntaxRewriter(const CompilationUnit& unit, std::string_view source)
    : unit_(&unit), source_(source) {}

Status SyntaxRewriter::EnsureTokens() const {
  if (tokens_lexed_) {
    return OkStatus();
  }
  SV_ASSIGN_OR_RETURN(LosslessSource lexed, LexLossless(source_));
  tokens_ = std::move(lexed.tokens);
  tokens_lexed_ = true;
  return OkStatus();
}

Status SyntaxRewriter::RenameIdentifier(std::string_view old_name, std::string_view new_name) {
  if (old_name.empty()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "RenameIdentifier: old_name must not be empty"));
  }
  if (!IsValidSvIdentifier(new_name)) {
    return std::unexpected(Error::Make(
        ErrorCode::kInvalidOption,
        sv::Format("RenameIdentifier: '{}' is not a valid SystemVerilog identifier", new_name)));
  }
  if (old_name == new_name) {
    return OkStatus();
  }

  SV_RETURN_IF_ERROR(EnsureTokens());

  const std::string reason = sv::Format("rename identifier '{}' -> '{}'", old_name, new_name);
  size_t skip_until_offset = 0;
  for (const Token& tok : tokens_) {
    if (tok.byte_offset < skip_until_offset) {
      continue;
    }
    if (tok.Is(TokenKind::kDirective) && IsBuiltinDirective(tok.text)) {
      skip_until_offset = FindDirectiveLineEnd(source_, tok.byte_offset + tok.byte_length);
      continue;
    }
    if (TokenMatchesIdent(tok, old_name)) {
      edits_.push_back(TextReplacement{
          .byte_offset = tok.byte_offset,
          .byte_length = tok.byte_length,
          .replacement = std::string(new_name),
          .reason = reason,
      });
    }
  }
  return OkStatus();
}

Status SyntaxRewriter::InsertModulePort(std::string_view module_name, std::string_view port_decl) {
  if (unit_ == nullptr) {
    return std::unexpected(
        Error::Make(ErrorCode::kInternal, "InsertModulePort: null CompilationUnit"));
  }
  const std::string_view trimmed_port = TrimWhitespace(port_decl);
  if (trimmed_port.empty()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "InsertModulePort: port_decl must not be empty"));
  }
  const ModuleDecl* mod = FindModule(*unit_, module_name);
  if (mod == nullptr) {
    return std::unexpected(
        Error::Make(ErrorCode::kScopeNotFound,
                    sv::Format("InsertModulePort: module '{}' not found", module_name)));
  }

  SV_RETURN_IF_ERROR(EnsureTokens());

  const uint32_t mod_start = mod->span.start_offset;
  const uint32_t mod_end = mod->span.end_offset > mod_start ? mod->span.end_offset
                                                            : static_cast<uint32_t>(source_.size());

  // Locate the module header keyword token at or after `mod_start`.
  size_t idx = 0;
  while (idx < tokens_.size() && tokens_[idx].byte_offset < mod_start) {
    ++idx;
  }
  while (idx < tokens_.size() && tokens_[idx].byte_offset < mod_end) {
    const TokenKind k = tokens_[idx].kind;
    if (k == TokenKind::kKwModule || k == TokenKind::kKwInterface || k == TokenKind::kKwProgram) {
      ++idx;
      break;
    }
    ++idx;
  }

  // Skip optional lifetime qualifier (`automatic` / `static`).
  if (idx < tokens_.size() &&
      (tokens_[idx].Is(TokenKind::kKwAutomatic) || tokens_[idx].Is(TokenKind::kKwStatic))) {
    ++idx;
  }

  // Expect module name identifier.
  if (idx >= tokens_.size() || !tokens_[idx].Is(TokenKind::kIdent) ||
      tokens_[idx].text != module_name) {
    return std::unexpected(Error::Make(
        ErrorCode::kCompile,
        sv::Format("InsertModulePort: unable to locate header for module '{}'", module_name)));
  }
  ++idx;

  // Skip optional IEEE 1800-2023 §23.2.1 header `import pkg::*;` declarations.
  while (idx < tokens_.size() && tokens_[idx].Is(TokenKind::kKwImport)) {
    while (idx < tokens_.size() && !tokens_[idx].Is(TokenKind::kSemicolon)) {
      ++idx;
    }
    if (idx < tokens_.size()) {
      ++idx;
    }
  }

  // Skip optional ANSI `#(...)` parameter port list.
  if (idx + 1 < tokens_.size() && tokens_[idx].Is(TokenKind::kHash) &&
      tokens_[idx + 1].Is(TokenKind::kLParen)) {
    idx += 2;
    int depth = 1;
    while (idx < tokens_.size() && depth > 0) {
      if (tokens_[idx].Is(TokenKind::kLParen)) {
        ++depth;
      } else if (tokens_[idx].Is(TokenKind::kRParen)) {
        --depth;
      }
      ++idx;
    }
  }

  const std::string reason = sv::Format("insert port into module '{}'", module_name);

  // Case 1: Module has no port list (`module foo;`).
  if (idx < tokens_.size() && tokens_[idx].Is(TokenKind::kSemicolon)) {
    edits_.push_back(TextReplacement{
        .byte_offset = tokens_[idx].byte_offset,
        .byte_length = 0,
        .replacement = sv::Format("({})", trimmed_port),
        .reason = reason,
    });
    return OkStatus();
  }

  // Case 2: Module has an ANSI `(...)` port header.
  if (idx >= tokens_.size() || !tokens_[idx].Is(TokenKind::kLParen)) {
    return std::unexpected(Error::Make(
        ErrorCode::kCompile,
        sv::Format("InsertModulePort: module '{}' has no ANSI port list", module_name)));
  }

  const size_t lparen_idx = idx;
  ++idx;
  int paren_depth = 1;
  int bracket_depth = 0;
  int brace_depth = 0;
  size_t last_port_start_idx = lparen_idx + 1;
  while (idx < tokens_.size() && paren_depth > 0) {
    const TokenKind k = tokens_[idx].kind;
    if (k == TokenKind::kLParen) {
      ++paren_depth;
    } else if (k == TokenKind::kRParen) {
      --paren_depth;
      if (paren_depth == 0) {
        break;
      }
    } else if (k == TokenKind::kLBracket) {
      ++bracket_depth;
    } else if (k == TokenKind::kRBracket) {
      if (bracket_depth > 0) {
        --bracket_depth;
      }
    } else if (k == TokenKind::kLBrace || k == TokenKind::kTickLBrace) {
      ++brace_depth;
    } else if (k == TokenKind::kRBrace) {
      if (brace_depth > 0) {
        --brace_depth;
      }
    } else if (k == TokenKind::kComma && paren_depth == 1 && bracket_depth == 0 &&
               brace_depth == 0) {
      if (idx + 1 < tokens_.size()) {
        last_port_start_idx = idx + 1;
      }
    }
    ++idx;
  }

  if (idx >= tokens_.size() || paren_depth != 0) {
    return std::unexpected(Error::Make(
        ErrorCode::kCompile,
        sv::Format("InsertModulePort: unterminated port list in module '{}'", module_name)));
  }

  const size_t rparen_idx = idx;
  const Token& lparen = tokens_[lparen_idx];
  const Token& rparen = tokens_[rparen_idx];

  // Empty ANSI port list: `module m();` or `module m(\n);`
  if (rparen_idx == lparen_idx + 1) {
    const uint32_t insert_start = lparen.byte_offset + lparen.byte_length;
    const uint32_t between_len = rparen.byte_offset - insert_start;
    const std::string_view between = std::string_view(source_).substr(insert_start, between_len);
    const size_t first_nl = between.find('\n');
    if (first_nl == std::string_view::npos) {
      edits_.push_back(TextReplacement{
          .byte_offset = insert_start,
          .byte_length = between_len,
          .replacement = std::string(trimmed_port),
          .reason = reason,
      });
    } else {
      const bool crlf = first_nl > 0 && between[first_nl - 1] == '\r';
      const std::string_view nl = crlf ? "\r\n" : "\n";
      const size_t line_break = crlf ? (first_nl - 1) : first_nl;
      const std::string_view same_line_tail = between.substr(0, line_break);
      const std::string_view after_nl = between.substr(line_break);
      const std::string port_indent = LineIndentAt(source_, mod_start) + "  ";
      std::string repl;
      repl.reserve(same_line_tail.size() + nl.size() + port_indent.size() + trimmed_port.size() +
                   after_nl.size());
      repl.append(same_line_tail);
      repl.append(nl);
      repl.append(port_indent);
      repl.append(trimmed_port);
      repl.append(after_nl);
      edits_.push_back(TextReplacement{
          .byte_offset = insert_start,
          .byte_length = between_len,
          .replacement = std::move(repl),
          .reason = reason,
      });
    }
    return OkStatus();
  }

  // Non-empty ANSI port list: preserve inline comments on last port and surrounding indentation.
  const Token& last_tok = tokens_[rparen_idx - 1];
  const uint32_t last_tok_end = last_tok.byte_offset + last_tok.byte_length;
  const uint32_t between_len = rparen.byte_offset - last_tok_end;
  const std::string_view between = std::string_view(source_).substr(last_tok_end, between_len);
  const std::string_view header_slice =
      std::string_view(source_).substr(lparen.byte_offset, rparen.byte_offset - lparen.byte_offset);
  const bool multiline = header_slice.find('\n') != std::string_view::npos;
  const bool needs_comma = !last_tok.Is(TokenKind::kComma);

  std::string repl;
  if (multiline) {
    const size_t indent_tok_idx =
        (last_port_start_idx < rparen_idx) ? last_port_start_idx : (lparen_idx + 1);
    const std::string port_indent = LineIndentAt(source_, tokens_[indent_tok_idx].byte_offset);
    const size_t first_nl = between.find('\n');
    if (first_nl != std::string_view::npos) {
      const bool crlf = first_nl > 0 && between[first_nl - 1] == '\r';
      const std::string_view nl = crlf ? "\r\n" : "\n";
      const size_t line_break = crlf ? (first_nl - 1) : first_nl;
      const std::string_view same_line_tail = between.substr(0, line_break);
      const std::string_view after_nl = between.substr(line_break);
      if (needs_comma) {
        repl.push_back(',');
      }
      repl.append(same_line_tail);
      repl.append(nl);
      repl.append(port_indent);
      repl.append(trimmed_port);
      repl.append(after_nl);
    } else {
      const bool crlf = header_slice.find("\r\n") != std::string_view::npos;
      const std::string_view nl = crlf ? "\r\n" : "\n";
      if (needs_comma) {
        repl.push_back(',');
      }
      repl.append(nl);
      repl.append(port_indent);
      repl.append(trimmed_port);
      repl.append(between);
    }
  } else {
    repl.append(needs_comma ? ", " : " ");
    repl.append(trimmed_port);
    repl.append(between);
  }

  edits_.push_back(TextReplacement{
      .byte_offset = last_tok_end,
      .byte_length = between_len,
      .replacement = std::move(repl),
      .reason = reason,
  });
  return OkStatus();
}

Status SyntaxRewriter::RenameModuleParam(std::string_view module_name, std::string_view old_param,
                                         std::string_view new_param) {
  if (unit_ == nullptr) {
    return std::unexpected(
        Error::Make(ErrorCode::kInternal, "RenameModuleParam: null CompilationUnit"));
  }
  if (old_param.empty()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "RenameModuleParam: old_param must not be empty"));
  }
  if (!IsValidSvIdentifier(new_param)) {
    return std::unexpected(Error::Make(
        ErrorCode::kInvalidOption,
        sv::Format("RenameModuleParam: '{}' is not a valid SystemVerilog identifier", new_param)));
  }

  const ModuleDecl* mod = FindModule(*unit_, module_name);
  if (mod == nullptr) {
    return std::unexpected(
        Error::Make(ErrorCode::kScopeNotFound,
                    sv::Format("RenameModuleParam: module '{}' not found", module_name)));
  }
  if (!HasModuleParam(*mod, old_param)) {
    return std::unexpected(
        Error::Make(ErrorCode::kCompile,
                    sv::Format("RenameModuleParam: parameter '{}' not found in module '{}'",
                               old_param, module_name)));
  }
  if (old_param == new_param) {
    return OkStatus();
  }

  SV_RETURN_IF_ERROR(EnsureTokens());

  const uint32_t mod_start = mod->span.start_offset;
  const uint32_t mod_end = mod->span.end_offset > mod_start ? mod->span.end_offset
                                                            : static_cast<uint32_t>(source_.size());
  const std::string reason =
      sv::Format("rename parameter '{}' -> '{}' in module '{}'", old_param, new_param, module_name);

  size_t skip_until_offset = 0;
  for (size_t i = 0; i < tokens_.size(); ++i) {
    const Token& tok = tokens_[i];
    if (tok.byte_offset < skip_until_offset) {
      continue;
    }
    if (tok.Is(TokenKind::kDirective) && IsBuiltinDirective(tok.text)) {
      skip_until_offset = FindDirectiveLineEnd(source_, tok.byte_offset + tok.byte_length);
      continue;
    }
    if (tok.byte_offset < mod_start) {
      continue;
    }
    if (tok.byte_offset >= mod_end) {
      break;
    }
    if (!TokenMatchesIdent(tok, old_param)) {
      continue;
    }

    // Do not rename member accesses (`.PARAM`), child named overrides (`#(.PARAM(...))`),
    // package-qualified names (`pkg::PARAM`), or the module declaration/end-label name itself.
    if (i > 0) {
      const Token& prev = tokens_[i - 1];
      if (prev.Is(TokenKind::kDot) || prev.Is(TokenKind::kDoubleColon) ||
          prev.Is(TokenKind::kKwModule) || prev.Is(TokenKind::kKwInterface) ||
          prev.Is(TokenKind::kKwProgram)) {
        continue;
      }
      if (i > 1 && prev.Is(TokenKind::kColon) &&
          (tokens_[i - 2].Is(TokenKind::kKwEndmodule) ||
           tokens_[i - 2].Is(TokenKind::kKwEndinterface) ||
           tokens_[i - 2].Is(TokenKind::kKwEndprogram))) {
        continue;
      }
    }

    edits_.push_back(TextReplacement{
        .byte_offset = tok.byte_offset,
        .byte_length = tok.byte_length,
        .replacement = std::string(new_param),
        .reason = reason,
    });
  }
  return OkStatus();
}

Status SyntaxRewriter::ReplaceSpan(SourceSpan span, std::string replacement, std::string reason) {
  if (span.end_offset < span.start_offset) {
    return std::unexpected(Error::Make(
        ErrorCode::kInvalidOption,
        sv::Format("ReplaceSpan: invalid span [{}, {})", span.start_offset, span.end_offset)));
  }
  edits_.push_back(TextReplacement{
      .byte_offset = span.start_offset,
      .byte_length = span.ByteLength(),
      .replacement = std::move(replacement),
      .reason = std::move(reason),
  });
  return OkStatus();
}

Result<std::string> SyntaxRewriter::ApplyToString(std::string_view original_source) const {
  if (edits_.empty()) {
    return std::string(original_source);
  }

  std::vector<const TextReplacement*> sorted;
  sorted.reserve(edits_.size());

  // 1. Validate byte bounds and macro-call preservation on every edit.
  for (const TextReplacement& edit : edits_) {
    const auto start = static_cast<uint64_t>(edit.byte_offset);
    const uint64_t end = start + static_cast<uint64_t>(edit.byte_length);
    if (start > original_source.size() || end > original_source.size()) {
      return std::unexpected(
          Error::Make(ErrorCode::kCompile,
                      sv::Format("ApplyToString: edit [{}, {}) out of bounds for source length {}",
                                 start, end, original_source.size())));
    }
    const std::string_view orig_slice = original_source.substr(edit.byte_offset, edit.byte_length);
    const std::string_view dropped = FindDroppedMacroCall(orig_slice, edit.replacement);
    if (!dropped.empty()) {
      return std::unexpected(
          Error::Make(ErrorCode::kCompile,
                      sv::Format("ApplyToString: edit at offset {} drops macro invocation '{}'",
                                 edit.byte_offset, dropped)));
    }
    sorted.push_back(&edit);
  }

  // 2. Sort deterministically and validate strict disjointness.
  std::ranges::sort(sorted, [](const TextReplacement* a, const TextReplacement* b) {
    if (a->byte_offset != b->byte_offset) {
      return a->byte_offset < b->byte_offset;
    }
    if (a->byte_length != b->byte_length) {
      return a->byte_length < b->byte_length;
    }
    return a->replacement < b->replacement;
  });

  std::vector<const TextReplacement*> accepted;
  accepted.reserve(sorted.size());
  uint64_t prev_start = 0;
  uint64_t prev_end = 0;
  bool has_prev = false;
  for (const TextReplacement* edit : sorted) {
    if (has_prev && edit->byte_offset == accepted.back()->byte_offset &&
        edit->byte_length == accepted.back()->byte_length &&
        edit->replacement == accepted.back()->replacement) {
      continue;  // Idempotent duplicate edit.
    }
    const auto cur_start = static_cast<uint64_t>(edit->byte_offset);
    const uint64_t cur_end = cur_start + static_cast<uint64_t>(edit->byte_length);
    if (has_prev && (cur_start < prev_end || cur_start == prev_start)) {
      return std::unexpected(
          Error::Make(ErrorCode::kCompile,
                      sv::Format("ApplyToString: overlapping edits at byte offsets {} and {}",
                                 accepted.back()->byte_offset, edit->byte_offset)));
    }
    accepted.push_back(edit);
    prev_start = cur_start;
    prev_end = cur_end;
    has_prev = true;
  }

  // 3. Apply edits back-to-front so earlier offsets remain exact.
  std::string updated(original_source);
  for (size_t i = accepted.size(); i > 0; --i) {
    const TextReplacement* edit = accepted[i - 1];
    updated.replace(edit->byte_offset, edit->byte_length, edit->replacement);
  }

  // 4. Verify parse cleanliness (reject edits that introduce syntax errors).
  const bool valid_before = ParsesAsValidSv(original_source);
  if (valid_before) {
    std::string parse_err;
    if (!ParsesAsValidSv(updated, &parse_err)) {
      return std::unexpected(
          Error::Make(ErrorCode::kCompile,
                      sv::Format("ApplyToString: rewrite introduced syntax error: {}", parse_err)));
    }
  } else {
    // Even when standalone preprocessing cannot resolve external macros, verify lexical integrity.
    SV_RETURN_IF_ERROR(LexLossless(updated));
  }

  return updated;
}

}  // namespace sv::syntax
