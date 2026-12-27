/// @file
/// @brief IEEE 1800-2023 SystemVerilog lexer producing tokens with exact byte offsets and optional
/// trivia.
///
/// Invariant: never mutates source buffers; preserves exact UTF-8 byte offsets for refactoring/LSP.

#include "sv/syntax/lexer.hpp"

#include <algorithm>
#include <utility>

#include "preprocessor_internal.hpp"
#include "sv/base/format.hpp"

namespace sv::syntax {

namespace {

inline bool IsAsciiSpace(char c) noexcept {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v';
}

inline bool IsIdentStart(char c) noexcept {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

inline bool IsIdentCont(char c) noexcept {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
         c == '$';
}

inline bool IsDigit(char c) noexcept {
  return c >= '0' && c <= '9';
}

inline bool IsBasedDigit(char c) noexcept {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F') || c == 'x' ||
         c == 'X' || c == 'z' || c == 'Z' || c == '?' || c == '_';
}

inline bool IsBaseSpecifier(char c) noexcept {
  return c == 'b' || c == 'B' || c == 'o' || c == 'O' || c == 'd' || c == 'D' || c == 'h' ||
         c == 'H';
}

inline bool IsTimeUnitStart(std::string_view s) noexcept {
  return s == "s" || s == "ms" || s == "us" || s == "ns" || s == "ps" || s == "fs" || s == "step";
}

inline bool IsKeywordTokenKind(TokenKind k) noexcept {
  return static_cast<uint8_t>(k) >= static_cast<uint8_t>(TokenKind::kKwModule) &&
         static_cast<uint8_t>(k) <= static_cast<uint8_t>(TokenKind::kKwCross);
}

inline Token MakeToken(TokenKind kind, std::string text, SourceLoc loc, bool at_bol,
                       uint32_t expansion_id = 0) noexcept {
  Token tok;
  tok.text = std::move(text);
  tok.loc = loc;
  tok.expansion_id = expansion_id;
  tok.kind = kind;
  tok.at_line_start = at_bol;
  return tok;
}

class Scanner {
 public:
  Scanner(std::string_view src, const SourceManager* sources, uint32_t file_id,
          uint32_t expansion_file, uint32_t expansion_line, SourceLoc fixed_origin,
          DiagnosticBag* diags = nullptr, uint32_t expansion_id = 0, LexOptions options = {},
          uint32_t base_byte_offset = 0)
      : src_(src),
        sources_(sources),
        file_id_(file_id),
        expansion_file_(expansion_file),
        expansion_line_(expansion_line),
        fixed_origin_(fixed_origin),
        diags_(diags),
        expansion_id_(expansion_id),
        options_(options),
        base_byte_offset_(base_byte_offset),
        keyword_edition_(options.keyword_edition),
        cursor_line_(fixed_origin.line),
        cursor_col_(fixed_origin.column > 0 ? fixed_origin.column : 1u) {}

  template <typename Sink>
  Status RunInto(Sink& out, bool emit_eof) {
    // Skip leading UTF-8 BOM (0xEF 0xBB 0xBF) at offset 0; preserve as whitespace trivia
    // when lossless trivia capture is enabled.
    if (src_.size() >= 3 && static_cast<unsigned char>(src_[0]) == 0xEFu &&
        static_cast<unsigned char>(src_[1]) == 0xBBu &&
        static_cast<unsigned char>(src_[2]) == 0xBFu) {
      PushTrivia(TriviaKind::kWhitespace, 0, 3);
      pos_ = 3;
    }

    while (pos_ < src_.size()) {
      SkipWhitespaceAndComments();
      if (pos_ >= src_.size()) {
        break;
      }

      const size_t start = pos_;
      const size_t before_sz = out.size();
      const SourceLoc loc = MakeLoc(start);
      const bool at_bol = at_line_start_;
      at_line_start_ = false;
      SV_RETURN_IF_ERROR(ScanSingleToken(start, loc, at_bol, out));
      if (out.size() > before_sz) {
        AttachMeta(out.back(), start, pos_);
      }
    }

    if (emit_eof) {
      Token eof_tok = MakeToken(TokenKind::kEof, {}, MakeLoc(pos_), at_line_start_, expansion_id_);
      eof_tok.byte_offset = base_byte_offset_ + static_cast<uint32_t>(pos_);
      eof_tok.byte_length = 0;
      if (options_.capture_trivia && !pending_trivia_.empty()) {
        eof_tok.leading_trivia = std::move(pending_trivia_);
        pending_trivia_.clear();
      }
      out.push_back(std::move(eof_tok));
    }
    return OkStatus();
  }

  Result<std::vector<Token>> Run() {
    std::vector<Token> out;
    out.reserve(src_.size() / 4 + 16);
    SV_RETURN_IF_ERROR(RunInto(out, /*emit_eof=*/true));
    return out;
  }

 private:
  void AttachMeta(Token& tok, size_t start, size_t end) {
    tok.expansion_id = expansion_id_;
    tok.byte_offset = base_byte_offset_ + static_cast<uint32_t>(start);
    tok.byte_length = static_cast<uint32_t>(end - start);
    if (keyword_edition_ != LrmEdition::kSv2023 && IsKeywordTokenKind(tok.kind) &&
        !IsKeywordInEdition(keyword_edition_, tok.text)) {
      tok.kind = TokenKind::kIdent;
    }
    if (options_.capture_trivia) {
      if (!pending_trivia_.empty()) {
        tok.leading_trivia = std::move(pending_trivia_);
        pending_trivia_.clear();
      }
      const std::string_view raw = src_.substr(start, end - start);
      if (raw != tok.text) {
        tok.raw_text = raw;
      }
    }
  }

  template <typename Sink>
  Status ScanSingleToken(size_t start, SourceLoc loc, bool at_bol, Sink& out) {
    const char c = src_[pos_];

    // Identifier or keyword (hottest path).
    if (IsIdentStart(c)) {
      ++pos_;
      while (pos_ < src_.size() && IsIdentCont(src_[pos_])) {
        ++pos_;
      }
      const std::string_view word = src_.substr(start, pos_ - start);
      const TokenKind kw = LookupKeyword(word);
      out.push_back(MakeToken(kw, std::string(word), loc, at_bol, expansion_id_));
      return OkStatus();
    }

    // Numeric literal (integer, sized based literal, real, or time literal).
    if (IsDigit(c)) {
      auto num_tok = ScanNumber(loc, at_bol);
      if (!num_tok.has_value()) {
        if (diags_ == nullptr) {
          return std::unexpected(std::move(num_tok).error());
        }
        EmitLexDiag(DiagnosticCode::kLexInvalidNumber, num_tok.error().message, loc,
                    static_cast<uint32_t>(std::max<size_t>(1u, pos_ - start)));
        return OkStatus();
      }
      out.push_back(std::move(*num_tok));
      return OkStatus();
    }

    // Compiler directive (`define, `ifdef, `include, `MACRO, ...).
    if (c == '`') {
      ++pos_;
      if (pos_ < src_.size() && src_[pos_] == '"') {
        ++pos_;
        out.push_back(MakeToken(TokenKind::kDirective, "`\"", loc, at_bol, expansion_id_));
        return OkStatus();
      }
      if (pos_ < src_.size() && src_[pos_] == '`') {
        ++pos_;
        out.push_back(MakeToken(TokenKind::kDirective, "``", loc, at_bol, expansion_id_));
        return OkStatus();
      }
      while (pos_ < src_.size() && IsIdentCont(src_[pos_])) {
        ++pos_;
      }
      out.push_back(MakeToken(TokenKind::kDirective, std::string(src_.substr(start, pos_ - start)),
                              loc, at_bol, expansion_id_));
      return OkStatus();
    }

    // Escaped identifier (\foo.bar[0] ) — terminated by whitespace (IEEE 1800 §5.6.1).
    if (c == '\\') {
      ++pos_;
      const size_t id_start = pos_;
      while (pos_ < src_.size() && !IsAsciiSpace(src_[pos_])) {
        ++pos_;
      }
      out.push_back(MakeToken(TokenKind::kIdent,
                              std::string(src_.substr(id_start, pos_ - id_start)), loc, at_bol,
                              expansion_id_));
      return OkStatus();
    }

    // String literal.
    if (c == '"') {
      const bool is_triple = (pos_ + 2 < src_.size() && src_[pos_] == '"' &&
                              src_[pos_ + 1] == '"' && src_[pos_ + 2] == '"');
      auto lit = ScanString(loc);
      if (!lit.has_value()) {
        if (diags_ == nullptr) {
          return std::unexpected(std::move(lit).error());
        }
        EmitLexDiag(DiagnosticCode::kLexUnterminatedString, lit.error().message, loc, 1);
        return OkStatus();
      }
      Token tok = MakeToken(TokenKind::kStringLiteral, std::move(*lit), loc, at_bol, expansion_id_);
      tok.is_triple_quoted = is_triple;
      out.push_back(std::move(tok));
      return OkStatus();
    }

    // System identifier (`$display`, `$clog2`) or bare `$` (queue end).
    if (c == '$') {
      if (pos_ + 1 < src_.size() && IsIdentStart(src_[pos_ + 1])) {
        ++pos_;
        while (pos_ < src_.size() && IsIdentCont(src_[pos_])) {
          ++pos_;
        }
        out.push_back(MakeToken(TokenKind::kSystemIdent,
                                std::string(src_.substr(start, pos_ - start)), loc, at_bol,
                                expansion_id_));
      } else {
        ++pos_;
        out.push_back(MakeToken(TokenKind::kDollar, "$", loc, at_bol, expansion_id_));
      }
      return OkStatus();
    }

    // Tick-prefixed tokens: `'{`, `'0`, `'1`, `'x`, `'z`, `'hFF`, `'sd10`, or bare `'` (cast).
    if (c == '\'') {
      if (pos_ + 1 < src_.size() && src_[pos_ + 1] == '{') {
        pos_ += 2;
        out.push_back(MakeToken(TokenKind::kTickLBrace, "'{", loc, at_bol, expansion_id_));
        return OkStatus();
      }
      if (TryScanBasedOrFillLiteral(start, loc, at_bol, out)) {
        return OkStatus();
      }
      ++pos_;
      out.push_back(MakeToken(TokenKind::kTick, "'", loc, at_bol, expansion_id_));
      return OkStatus();
    }

    // Operators and punctuation (O(1) first-character dispatch).
    auto op_tok = ScanOperator(loc, at_bol);
    if (!op_tok.has_value()) {
      if (diags_ == nullptr) {
        return std::unexpected(std::move(op_tok).error());
      }
      EmitLexDiag(DiagnosticCode::kLexUnexpectedChar, op_tok.error().message, loc, 1);
      return OkStatus();
    }
    out.push_back(std::move(*op_tok));
    return OkStatus();
  }

  SourceLoc MakeLoc(size_t offset) noexcept {
    if (sources_ != nullptr && file_id_ != 0) {
      return sources_->LookupLoc(file_id_, static_cast<uint32_t>(offset), expansion_file_,
                                 expansion_line_);
    }
    if (!fixed_origin_.IsKnown() || offset == 0) {
      return fixed_origin_;
    }
    const size_t limit = std::min(offset, src_.size());
    if (limit < cursor_offset_) {
      cursor_offset_ = 0;
      cursor_line_ = fixed_origin_.line;
      cursor_col_ = fixed_origin_.column > 0 ? fixed_origin_.column : 1u;
    }
    while (cursor_offset_ < limit) {
      if (src_[cursor_offset_] == '\n') {
        ++cursor_line_;
        cursor_col_ = 1;
      } else {
        ++cursor_col_;
      }
      ++cursor_offset_;
    }
    return SourceLoc{
        .file = fixed_origin_.file,
        .line = cursor_line_,
        .column = cursor_col_,
        .expansion_file = fixed_origin_.expansion_file,
        .expansion_line = fixed_origin_.expansion_line,
    };
  }

  void PushTrivia(TriviaKind kind, size_t start, size_t end) {
    if (!options_.capture_trivia || end <= start) {
      return;
    }
    pending_trivia_.push_back(TriviaPiece{
        .text = std::string(src_.substr(start, end - start)),
        .byte_offset = base_byte_offset_ + static_cast<uint32_t>(start),
        .kind = kind,
    });
  }

  void SkipWhitespaceAndComments() {
    while (pos_ < src_.size()) {
      const char c = src_[pos_];
      if (c == '\n') {
        const size_t tstart = pos_;
        ++pos_;
        at_line_start_ = true;
        PushTrivia(TriviaKind::kNewline, tstart, pos_);
        continue;
      }
      if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v') {
        const size_t tstart = pos_;
        ++pos_;
        while (pos_ < src_.size()) {
          const char wc = src_[pos_];
          if (wc == ' ' || wc == '\t' || wc == '\r' || wc == '\f' || wc == '\v') {
            ++pos_;
          } else {
            break;
          }
        }
        PushTrivia(TriviaKind::kWhitespace, tstart, pos_);
        continue;
      }
      if (c == '/' && pos_ + 1 < src_.size()) {
        if (src_[pos_ + 1] == '/') {
          const size_t tstart = pos_;
          pos_ += 2;
          while (pos_ < src_.size() && src_[pos_] != '\n') {
            ++pos_;
          }
          PushTrivia(TriviaKind::kLineComment, tstart, pos_);
          continue;
        }
        if (src_[pos_ + 1] == '*') {
          const size_t tstart = pos_;
          pos_ += 2;
          while (pos_ + 1 < src_.size() && (src_[pos_] != '*' || src_[pos_ + 1] != '/')) {
            if (src_[pos_] == '\n') {
              at_line_start_ = true;
            }
            ++pos_;
          }
          if (pos_ + 1 < src_.size()) {
            pos_ += 2;
          } else {
            pos_ = src_.size();
          }
          PushTrivia(TriviaKind::kBlockComment, tstart, pos_);
          continue;
        }
      }
      // IEEE 1800-2023 §5.12 attribute instance `(* attr_spec, ... *)`.
      // Preserve `@(*)` combinational sensitivity lists where `(*` is followed directly by `)`.
      if (c == '(' && pos_ + 1 < src_.size() && src_[pos_ + 1] == '*') {
        size_t look = pos_ + 2;
        while (look < src_.size() && IsAsciiSpace(src_[look])) {
          ++look;
        }
        if (look < src_.size() && src_[look] != ')') {
          const size_t tstart = pos_;
          pos_ += 2;
          bool in_str = false;
          while (pos_ + 1 < src_.size()) {
            if (in_str) {
              if (src_[pos_] == '\\' && pos_ + 1 < src_.size()) {
                pos_ += 2;
                continue;
              }
              if (src_[pos_] == '"') {
                in_str = false;
              }
              ++pos_;
              continue;
            }
            if (src_[pos_] == '"') {
              in_str = true;
              ++pos_;
              continue;
            }
            if (src_[pos_] == '*' && src_[pos_ + 1] == ')') {
              pos_ += 2;
              break;
            }
            if (src_[pos_] == '\n') {
              at_line_start_ = true;
            }
            ++pos_;
          }
          PushTrivia(TriviaKind::kAttribute, tstart, pos_);
          continue;
        }
      }
      break;
    }
  }

  Result<std::string> ScanString(SourceLoc loc) {
    const size_t open_pos = pos_;
    // IEEE 1800-2023 §5.9 triple-quoted multiline string literal `"""..."""`.
    if (pos_ + 2 < src_.size() && src_[pos_] == '"' && src_[pos_ + 1] == '"' &&
        src_[pos_ + 2] == '"') {
      pos_ += 3;  // consume opening '"""'
      std::string val;
      while (pos_ < src_.size()) {
        if (pos_ + 2 < src_.size() && src_[pos_] == '"' && src_[pos_ + 1] == '"' &&
            src_[pos_ + 2] == '"') {
          pos_ += 3;  // consume closing '"""'
          return val;
        }
        const char c = src_[pos_++];
        if (c == '\\' && pos_ < src_.size()) {
          const char esc = src_[pos_++];
          switch (esc) {
            case 'n':
              val.push_back('\n');
              break;
            case 't':
              val.push_back('\t');
              break;
            case 'r':
              val.push_back('\r');
              break;
            case '\\':
              val.push_back('\\');
              break;
            case '"':
              val.push_back('"');
              break;
            case '\n':
              break;
            default:
              val.push_back(esc);
              break;
          }
        } else {
          val.push_back(c);
        }
      }
      if (pos_ <= open_pos) {
        pos_ = src_.size();
      }
      return std::unexpected(
          Error::Make(ErrorCode::kCompile, "unterminated triple-quoted string literal", loc));
    }

    ++pos_;  // consume opening '"'
    std::optional<size_t> first_nl;
    std::string val;
    while (pos_ < src_.size()) {
      const char c = src_[pos_++];
      if (c == '"') {
        return val;
      }
      if (c == '\n' && !first_nl.has_value()) {
        first_nl = pos_;
      }
      if (c == '\\' && pos_ < src_.size()) {
        const char esc = src_[pos_++];
        switch (esc) {
          case 'n':
            val.push_back('\n');
            break;
          case 't':
            val.push_back('\t');
            break;
          case 'r':
            val.push_back('\r');
            break;
          case '\\':
            val.push_back('\\');
            break;
          case '"':
            val.push_back('"');
            break;
          case '\n':
            // Line continuation inside string literal.
            break;
          default:
            val.push_back(esc);
            break;
        }
      } else {
        val.push_back(c);
      }
    }
    if (diags_ != nullptr && first_nl.has_value()) {
      pos_ = *first_nl;
      at_line_start_ = true;
    } else if (pos_ <= open_pos) {
      pos_ = src_.size();
    }
    return std::unexpected(Error::Make(ErrorCode::kCompile, "unterminated string literal", loc));
  }

  template <typename Sink>
  bool TryScanBasedOrFillLiteral(size_t start, SourceLoc loc, bool at_bol, Sink& out) {
    // Unbased unsized fill: `'0`, `'1`, `'x`, `'X`, `'z`, `'Z` (not followed by ident char).
    if (pos_ + 1 < src_.size()) {
      const char next = src_[pos_ + 1];
      if ((next == '0' || next == '1' || next == 'x' || next == 'X' || next == 'z' ||
           next == 'Z') &&
          (pos_ + 2 >= src_.size() || !IsIdentCont(src_[pos_ + 2]))) {
        pos_ += 2;
        out.push_back(MakeToken(TokenKind::kIntLiteral,
                                std::string(src_.substr(start, pos_ - start)), loc, at_bol,
                                expansion_id_));
        return true;
      }
    }

    // Unsized based literal: `'hFF`, `'sb1010`, `'d42`.
    size_t p = pos_ + 1;
    if (p < src_.size() && (src_[p] == 's' || src_[p] == 'S')) {
      ++p;
    }
    if (p < src_.size() && IsBaseSpecifier(src_[p])) {
      ++p;
      // Optional whitespace between base specifier and digits (IEEE 1800 §5.7.1).
      while (p < src_.size() && (src_[p] == ' ' || src_[p] == '\t')) {
        ++p;
      }
      const size_t digits_start = p;
      while (p < src_.size() && IsBasedDigit(src_[p])) {
        ++p;
      }
      if (p > digits_start) {
        pos_ = p;
        // Strip internal whitespace so downstream parsers see canonical `'hFF`.
        std::string canonical;
        canonical.reserve(pos_ - start);
        for (size_t i = start; i < pos_; ++i) {
          if (src_[i] != ' ' && src_[i] != '\t') {
            canonical.push_back(src_[i]);
          }
        }
        out.push_back(
            MakeToken(TokenKind::kIntLiteral, std::move(canonical), loc, at_bol, expansion_id_));
        return true;
      }
    }
    return false;
  }

  Result<Token> ScanNumber(SourceLoc loc, bool at_bol) {
    const size_t start = pos_;
    while (pos_ < src_.size() && (IsDigit(src_[pos_]) || src_[pos_] == '_')) {
      ++pos_;
    }

    // Check for sized based literal: `<width> ' [s|S] (b|o|d|h) <digits>` (allowing spaces).
    size_t look = pos_;
    while (look < src_.size() && (src_[look] == ' ' || src_[look] == '\t')) {
      ++look;
    }
    if (look < src_.size() && src_[look] == '\'') {
      size_t p = look + 1;
      if (p < src_.size() && (src_[p] == 's' || src_[p] == 'S')) {
        ++p;
      }
      if (p < src_.size() && IsBaseSpecifier(src_[p])) {
        ++p;
        while (p < src_.size() && (src_[p] == ' ' || src_[p] == '\t')) {
          ++p;
        }
        const size_t dstart = p;
        while (p < src_.size() && IsBasedDigit(src_[p])) {
          ++p;
        }
        if (p == dstart) {
          pos_ = p;
          return std::unexpected(
              Error::Make(ErrorCode::kCompile, "expected digits after base specifier", loc));
        }
        pos_ = p;
        std::string canonical;
        canonical.reserve(pos_ - start);
        for (size_t i = start; i < pos_; ++i) {
          if (src_[i] != ' ' && src_[i] != '\t') {
            canonical.push_back(src_[i]);
          }
        }
        return MakeToken(TokenKind::kIntLiteral, std::move(canonical), loc, at_bol, expansion_id_);
      }
    }

    // Check for real literal (decimal fraction or exponent).
    bool is_real = false;
    if (pos_ + 1 < src_.size() && src_[pos_] == '.' && IsDigit(src_[pos_ + 1])) {
      is_real = true;
      ++pos_;
      while (pos_ < src_.size() && (IsDigit(src_[pos_]) || src_[pos_] == '_')) {
        ++pos_;
      }
    }
    if (pos_ < src_.size() && (src_[pos_] == 'e' || src_[pos_] == 'E')) {
      size_t epos = pos_ + 1;
      if (epos < src_.size() && (src_[epos] == '+' || src_[epos] == '-')) {
        ++epos;
      }
      if (epos < src_.size() && IsDigit(src_[epos])) {
        is_real = true;
        pos_ = epos;
        while (pos_ < src_.size() && (IsDigit(src_[pos_]) || src_[pos_] == '_')) {
          ++pos_;
        }
      }
    }

    // Check for time unit suffix (`10ns`, `1step`, `2.5us`).
    if (pos_ < src_.size() && IsIdentStart(src_[pos_])) {
      const size_t ustart = pos_;
      while (pos_ < src_.size() && IsIdentCont(src_[pos_])) {
        ++pos_;
      }
      const std::string_view unit = src_.substr(ustart, pos_ - ustart);
      if (IsTimeUnitStart(unit)) {
        return MakeToken(TokenKind::kTimeLiteral, std::string(src_.substr(start, pos_ - start)),
                         loc, at_bol, expansion_id_);
      }
      // Not a valid time unit: rewind so it lexes as a separate identifier.
      pos_ = ustart;
    }

    return MakeToken(is_real ? TokenKind::kRealLiteral : TokenKind::kIntLiteral,
                     std::string(src_.substr(start, pos_ - start)), loc, at_bol, expansion_id_);
  }

  Result<Token> ScanOperator(SourceLoc loc, bool at_bol) {
    const std::string_view rem = src_.substr(pos_);
    auto emit = [&](size_t n, TokenKind k) {
      const std::string_view t = rem.substr(0, n);
      pos_ += n;
      return MakeToken(k, std::string(t), loc, at_bol, expansion_id_);
    };

    switch (rem[0]) {
      case '(':
        return emit(1, TokenKind::kLParen);
      case ')':
        return emit(1, TokenKind::kRParen);
      case '[':
        return emit(1, TokenKind::kLBracket);
      case ']':
        return emit(1, TokenKind::kRBracket);
      case '{':
        return emit(1, TokenKind::kLBrace);
      case '}':
        return emit(1, TokenKind::kRBrace);
      case ';':
        return emit(1, TokenKind::kSemicolon);
      case ',':
        return emit(1, TokenKind::kComma);
      case '?':
        return emit(1, TokenKind::kQuestion);
      case '@':
        return emit(1, TokenKind::kAt);
      case '.':
        if (rem.size() >= 2 && rem[1] == '*') {
          return emit(2, TokenKind::kDotStar);
        }
        return emit(1, TokenKind::kDot);
      case '#':
        if (rem.size() >= 2 && rem[1] == '#') {
          return emit(2, TokenKind::kDoubleHash);
        }
        return emit(1, TokenKind::kHash);
      case ':':
        if (rem.size() >= 2) {
          if (rem[1] == ':') {
            return emit(2, TokenKind::kDoubleColon);
          }
          if (rem[1] == '=') {
            return emit(2, TokenKind::kColonEq);
          }
          if (rem[1] == '/' && !(rem.size() >= 3 && (rem[2] == '/' || rem[2] == '*'))) {
            return emit(2, TokenKind::kColonSlash);
          }
        }
        return emit(1, TokenKind::kColon);
      case '=':
        if (rem.size() >= 3) {
          if (rem[1] == '=' && rem[2] == '=') {
            return emit(3, TokenKind::kEqEqEq);
          }
          if (rem[1] == '=' && rem[2] == '?') {
            return emit(3, TokenKind::kEqEqQ);
          }
          if (options_.vcs_compat_ops && rem[1] == '?' && rem[2] == '=') {
            return emit(3, TokenKind::kEqEqQ);
          }
        }
        if (rem.size() >= 2) {
          if (rem[1] == '=') {
            return emit(2, TokenKind::kEqEq);
          }
          if (rem[1] == '>') {
            return emit(2, TokenKind::kEqArrow);
          }
        }
        return emit(1, TokenKind::kAssign);
      case '!':
        if (rem.size() >= 3) {
          if (rem[1] == '=' && rem[2] == '=') {
            return emit(3, TokenKind::kBangEqEq);
          }
          if (rem[1] == '=' && rem[2] == '?') {
            return emit(3, TokenKind::kBangEqQ);
          }
          if (options_.vcs_compat_ops && rem[1] == '?' && rem[2] == '=') {
            return emit(3, TokenKind::kBangEqQ);
          }
        }
        if (rem.size() >= 2 && rem[1] == '=') {
          return emit(2, TokenKind::kBangEq);
        }
        return emit(1, TokenKind::kBang);
      case '<':
        if (rem.size() >= 4 && rem[1] == '<' && rem[2] == '<' && rem[3] == '=') {
          return emit(4, TokenKind::kAShlEq);
        }
        if (rem.size() >= 3) {
          if (rem[1] == '<' && rem[2] == '<') {
            return emit(3, TokenKind::kAShl);
          }
          if (rem[1] == '<' && rem[2] == '=') {
            return emit(3, TokenKind::kShlEq);
          }
          if (rem[1] == '-' && rem[2] == '>') {
            return emit(3, TokenKind::kEquiv);
          }
        }
        if (rem.size() >= 2) {
          if (rem[1] == '=') {
            return emit(2, TokenKind::kLe);
          }
          if (rem[1] == '<') {
            return emit(2, TokenKind::kShl);
          }
        }
        return emit(1, TokenKind::kLt);
      case '>':
        if (rem.size() >= 4 && rem[1] == '>' && rem[2] == '>' && rem[3] == '=') {
          return emit(4, TokenKind::kAShrEq);
        }
        if (rem.size() >= 3) {
          if (rem[1] == '>' && rem[2] == '>') {
            return emit(3, TokenKind::kAShr);
          }
          if (rem[1] == '>' && rem[2] == '=') {
            return emit(3, TokenKind::kShrEq);
          }
        }
        if (rem.size() >= 2) {
          if (rem[1] == '=') {
            return emit(2, TokenKind::kGe);
          }
          if (rem[1] == '>') {
            return emit(2, TokenKind::kShr);
          }
        }
        return emit(1, TokenKind::kGt);
      case '+':
        if (rem.size() >= 3) {
          if ((rem[1] == ':' && rem[2] == '-') || (rem[1] == '/' && rem[2] == '-')) {
            return emit(3, TokenKind::kPlusColonMinus);
          }
          if ((rem[1] == ':' && rem[2] == '%') || (rem[1] == '%' && rem[2] == '-')) {
            return emit(3, TokenKind::kPlusColonPct);
          }
        }
        if (rem.size() >= 2) {
          if (rem[1] == '+') {
            return emit(2, TokenKind::kPlusPlus);
          }
          if (rem[1] == '=') {
            return emit(2, TokenKind::kPlusEq);
          }
          if (rem[1] == ':') {
            return emit(2, TokenKind::kPlusColon);
          }
        }
        return emit(1, TokenKind::kPlus);
      case '-':
        if (rem.size() >= 3 && rem[1] == '>' && rem[2] == '>') {
          return emit(3, TokenKind::kDoubleArrow);
        }
        if (rem.size() >= 2) {
          if (rem[1] == '-') {
            return emit(2, TokenKind::kMinusMinus);
          }
          if (rem[1] == '=') {
            return emit(2, TokenKind::kMinusEq);
          }
          if (rem[1] == ':') {
            return emit(2, TokenKind::kMinusColon);
          }
          if (rem[1] == '>') {
            return emit(2, TokenKind::kArrow);
          }
        }
        return emit(1, TokenKind::kMinus);
      case '*':
        if (rem.size() >= 2) {
          if (rem[1] == '*') {
            return emit(2, TokenKind::kPower);
          }
          if (rem[1] == '=') {
            return emit(2, TokenKind::kStarEq);
          }
        }
        return emit(1, TokenKind::kStar);
      case '/':
        if (rem.size() >= 2 && rem[1] == '=') {
          return emit(2, TokenKind::kSlashEq);
        }
        return emit(1, TokenKind::kSlash);
      case '%':
        if (rem.size() >= 2 && rem[1] == '=') {
          return emit(2, TokenKind::kPercentEq);
        }
        return emit(1, TokenKind::kPercent);
      case '&':
        if (rem.size() >= 3 && rem[1] == '&' && rem[2] == '&') {
          return emit(3, TokenKind::kAmpAmp);
        }
        if (rem.size() >= 2) {
          if (rem[1] == '&') {
            return emit(2, TokenKind::kAmpAmp);
          }
          if (rem[1] == '=') {
            return emit(2, TokenKind::kAmpEq);
          }
        }
        return emit(1, TokenKind::kAmp);
      case '|':
        if (rem.size() >= 3) {
          if (rem[1] == '-' && rem[2] == '>') {
            return emit(3, TokenKind::kPipeArrow);
          }
          if (rem[1] == '=' && rem[2] == '>') {
            return emit(3, TokenKind::kPipeEqArrow);
          }
        }
        if (rem.size() >= 2) {
          if (rem[1] == '|') {
            return emit(2, TokenKind::kPipePipe);
          }
          if (rem[1] == '=') {
            return emit(2, TokenKind::kPipeEq);
          }
        }
        return emit(1, TokenKind::kPipe);
      case '^':
        if (rem.size() >= 2) {
          if (rem[1] == '=') {
            return emit(2, TokenKind::kCaretEq);
          }
          if (rem[1] == '~') {
            return emit(2, TokenKind::kTildeCaret);
          }
        }
        return emit(1, TokenKind::kCaret);
      case '~':
        if (rem.size() >= 2) {
          if (rem[1] == '&') {
            return emit(2, TokenKind::kTildeAmp);
          }
          if (rem[1] == '|') {
            return emit(2, TokenKind::kTildePipe);
          }
          if (rem[1] == '^') {
            return emit(2, TokenKind::kTildeCaret);
          }
        }
        return emit(1, TokenKind::kTilde);
      default:
        ++pos_;
        return std::unexpected(Error::Make(ErrorCode::kCompile,
                                           sv::Format("unexpected character '{}' (0x{})", rem[0],
                                                      sv::FormatHex2(static_cast<uint8_t>(rem[0]))),
                                           loc));
    }
  }

  void EmitLexDiag(DiagnosticCode code, std::string msg, SourceLoc loc, uint32_t len) const {
    if (diags_ == nullptr) {
      return;
    }
    Diagnostic d =
        Diagnostic::MakeError(code, std::move(msg),
                              sources_ != nullptr ? sources_->MakeSpan(loc, len)
                                                  : DiagnosticSpan::FromSourceLoc(loc, len));
    if (sources_ != nullptr) {
      sources_->EnrichDiagnostic(d, loc, expansion_id_);
    }
    diags_->Emit(std::move(d));
  }

  std::string_view src_;
  const SourceManager* sources_ = nullptr;
  uint32_t file_id_ = 0;
  uint32_t expansion_file_ = 0;
  uint32_t expansion_line_ = 0;
  SourceLoc fixed_origin_ = SourceLoc::Unknown();
  DiagnosticBag* diags_ = nullptr;
  uint32_t expansion_id_ = 0;
  LexOptions options_{};
  uint32_t base_byte_offset_ = 0;
  LrmEdition keyword_edition_ = LrmEdition::kSv2023;
  std::vector<TriviaPiece> pending_trivia_;
  size_t pos_ = 0;
  bool at_line_start_ = true;
  size_t cursor_offset_ = 0;
  uint32_t cursor_line_ = 1;
  uint32_t cursor_col_ = 1;
};

}  // namespace

TokenKind LookupKeyword(std::string_view text) noexcept {
  // O(1) length-and-prefix dispatch table (zero heap allocation, zero hash table buckets).
  switch (text.size()) {
    case 2:
      if (text == "if") {
        return TokenKind::kKwIf;
      }
      if (text == "do") {
        return TokenKind::kKwDo;
      }
      if (text == "or") {
        return TokenKind::kKwOr;
      }
      return TokenKind::kIdent;
    case 3:
      switch (text[0]) {
        case 'a':
          return text == "and" ? TokenKind::kKwAnd : TokenKind::kIdent;
        case 'b':
          if (text == "bit") {
            return TokenKind::kKwBit;
          }
          return text == "buf" ? TokenKind::kKwBuf : TokenKind::kIdent;
        case 'e':
          return text == "end" ? TokenKind::kKwEnd : TokenKind::kIdent;
        case 'f':
          return text == "for" ? TokenKind::kKwFor : TokenKind::kIdent;
        case 'i':
          if (text == "int") {
            return TokenKind::kKwInt;
          }
          return text == "iff" ? TokenKind::kKwIff : TokenKind::kIdent;
        case 'n':
          if (text == "new") {
            return TokenKind::kKwNew;
          }
          if (text == "not") {
            return TokenKind::kKwNot;
          }
          return text == "nor" ? TokenKind::kKwNor : TokenKind::kIdent;
        case 'r':
          if (text == "reg") {
            return TokenKind::kKwReg;
          }
          return text == "ref" ? TokenKind::kKwRef : TokenKind::kIdent;
        case 't':
          return text == "tri" ? TokenKind::kKwTri : TokenKind::kIdent;
        case 'v':
          return text == "var" ? TokenKind::kKwVar : TokenKind::kIdent;
        case 'w':
          return text == "wor" ? TokenKind::kKwWor : TokenKind::kIdent;
        case 'x':
          return text == "xor" ? TokenKind::kKwXor : TokenKind::kIdent;
        default:
          return TokenKind::kIdent;
      }
    case 4:
      switch (text[0]) {
        case 'b':
          return text == "byte" ? TokenKind::kKwByte : TokenKind::kIdent;
        case 'c':
          return text == "case" ? TokenKind::kKwCase : TokenKind::kIdent;
        case 'e':
          if (text == "else") {
            return TokenKind::kKwElse;
          }
          if (text == "enum") {
            return TokenKind::kKwEnum;
          }
          return text == "edge" ? TokenKind::kKwEdge : TokenKind::kIdent;
        case 'f':
          return text == "fork" ? TokenKind::kKwFork : TokenKind::kIdent;
        case 'j':
          return text == "join" ? TokenKind::kKwJoin : TokenKind::kIdent;
        case 'n':
          if (text == "null") {
            return TokenKind::kKwNull;
          }
          return text == "nand" ? TokenKind::kKwNand : TokenKind::kIdent;
        case 'p':
          return text == "pure" ? TokenKind::kKwPure : TokenKind::kIdent;
        case 'r':
          if (text == "real") {
            return TokenKind::kKwReal;
          }
          return text == "rand" ? TokenKind::kKwRand : TokenKind::kIdent;
        case 't':
          if (text == "this") {
            return TokenKind::kKwThis;
          }
          if (text == "task") {
            return TokenKind::kKwTask;
          }
          if (text == "type") {
            return TokenKind::kKwType;
          }
          if (text == "time") {
            return TokenKind::kKwTime;
          }
          if (text == "tri0") {
            return TokenKind::kKwTri0;
          }
          return text == "tri1" ? TokenKind::kKwTri1 : TokenKind::kIdent;
        case 'v':
          return text == "void" ? TokenKind::kKwVoid : TokenKind::kIdent;
        case 'w':
          if (text == "wire") {
            return TokenKind::kKwWire;
          }
          if (text == "with") {
            return TokenKind::kKwWith;
          }
          if (text == "wait") {
            return TokenKind::kKwWait;
          }
          return text == "wand" ? TokenKind::kKwWand : TokenKind::kIdent;
        case 'x':
          return text == "xnor" ? TokenKind::kKwXnor : TokenKind::kIdent;
        default:
          return TokenKind::kIdent;
      }
    case 5:
      switch (text[0]) {
        case 'b':
          if (text == "begin") {
            return TokenKind::kKwBegin;
          }
          return text == "break" ? TokenKind::kKwBreak : TokenKind::kIdent;
        case 'c':
          if (text == "class") {
            return TokenKind::kKwClass;
          }
          if (text == "const") {
            return TokenKind::kKwConst;
          }
          if (text == "cover") {
            return TokenKind::kKwCover;
          }
          if (text == "cross") {
            return TokenKind::kKwCross;
          }
          if (text == "casex") {
            return TokenKind::kKwCasex;
          }
          return text == "casez" ? TokenKind::kKwCasez : TokenKind::kIdent;
        case 'e':
          return text == "event" ? TokenKind::kKwEvent : TokenKind::kIdent;
        case 'f':
          if (text == "final") {
            return TokenKind::kKwFinal;
          }
          return text == "force" ? TokenKind::kKwForce : TokenKind::kIdent;
        case 'i':
          if (text == "input") {
            return TokenKind::kKwInput;
          }
          return text == "inout" ? TokenKind::kKwInout : TokenKind::kIdent;
        case 'l':
          if (text == "logic") {
            return TokenKind::kKwLogic;
          }
          return text == "local" ? TokenKind::kKwLocal : TokenKind::kIdent;
        case 'r':
          return text == "randc" ? TokenKind::kKwRandc : TokenKind::kIdent;
        case 's':
          return text == "super" ? TokenKind::kKwSuper : TokenKind::kIdent;
        case 't':
          return text == "trior" ? TokenKind::kKwTrior : TokenKind::kIdent;
        case 'u':
          if (text == "union") {
            return TokenKind::kKwUnion;
          }
          return text == "uwire" ? TokenKind::kKwUwire : TokenKind::kIdent;
        case 'w':
          return text == "while" ? TokenKind::kKwWhile : TokenKind::kIdent;
        default:
          return TokenKind::kIdent;
      }
    case 6:
      switch (text[0]) {
        case 'a':
          if (text == "assign") {
            return TokenKind::kKwAssign;
          }
          if (text == "always") {
            return TokenKind::kKwAlways;
          }
          if (text == "assert") {
            return TokenKind::kKwAssert;
          }
          return text == "assume" ? TokenKind::kKwAssume : TokenKind::kIdent;
        case 'b':
          if (text == "bufif0") {
            return TokenKind::kKwBufif0;
          }
          return text == "bufif1" ? TokenKind::kKwBufif1 : TokenKind::kIdent;
        case 'e':
          if (text == "extern") {
            return TokenKind::kKwExtern;
          }
          return text == "export" ? TokenKind::kKwExport : TokenKind::kIdent;
        case 'g':
          return text == "genvar" ? TokenKind::kKwGenvar : TokenKind::kIdent;
        case 'i':
          if (text == "import") {
            return TokenKind::kKwImport;
          }
          return text == "inside" ? TokenKind::kKwInside : TokenKind::kIdent;
        case 'm':
          return text == "module" ? TokenKind::kKwModule : TokenKind::kIdent;
        case 'n':
          if (text == "notif0") {
            return TokenKind::kKwNotif0;
          }
          return text == "notif1" ? TokenKind::kKwNotif1 : TokenKind::kIdent;
        case 'o':
          return text == "output" ? TokenKind::kKwOutput : TokenKind::kIdent;
        case 'p':
          return text == "packed" ? TokenKind::kKwPacked : TokenKind::kIdent;
        case 'r':
          if (text == "return") {
            return TokenKind::kKwReturn;
          }
          return text == "repeat" ? TokenKind::kKwRepeat : TokenKind::kIdent;
        case 's':
          if (text == "string") {
            return TokenKind::kKwString;
          }
          if (text == "static") {
            return TokenKind::kKwStatic;
          }
          if (text == "struct") {
            return TokenKind::kKwStruct;
          }
          return text == "signed" ? TokenKind::kKwSigned : TokenKind::kIdent;
        case 't':
          if (text == "tagged") {
            return TokenKind::kKwTagged;
          }
          if (text == "triand") {
            return TokenKind::kKwTriand;
          }
          return text == "trireg" ? TokenKind::kKwTrireg : TokenKind::kIdent;
        case 'u':
          return text == "unique" ? TokenKind::kKwUnique : TokenKind::kIdent;
        default:
          return TokenKind::kIdent;
      }
    case 7:
      switch (text[0]) {
        case 'c':
          if (text == "chandle") {
            return TokenKind::kKwChandle;
          }
          return text == "context" ? TokenKind::kKwContext : TokenKind::kIdent;
        case 'd':
          if (text == "default") {
            return TokenKind::kKwDefault;
          }
          return text == "disable" ? TokenKind::kKwDisable : TokenKind::kIdent;
        case 'e':
          if (text == "extends") {
            return TokenKind::kKwExtends;
          }
          if (text == "endcase") {
            return TokenKind::kKwEndcase;
          }
          return text == "endtask" ? TokenKind::kKwEndtask : TokenKind::kIdent;
        case 'f':
          if (text == "foreach") {
            return TokenKind::kKwForeach;
          }
          return text == "forever" ? TokenKind::kKwForever : TokenKind::kIdent;
        case 'i':
          if (text == "initial") {
            return TokenKind::kKwInitial;
          }
          return text == "integer" ? TokenKind::kKwInteger : TokenKind::kIdent;
        case 'l':
          return text == "longint" ? TokenKind::kKwLongint : TokenKind::kIdent;
        case 'm':
          if (text == "modport") {
            return TokenKind::kKwModport;
          }
          return text == "matches" ? TokenKind::kKwMatches : TokenKind::kIdent;
        case 'n':
          return text == "negedge" ? TokenKind::kKwNegedge : TokenKind::kIdent;
        case 'p':
          if (text == "package") {
            return TokenKind::kKwPackage;
          }
          if (text == "posedge") {
            return TokenKind::kKwPosedge;
          }
          return text == "program" ? TokenKind::kKwProgram : TokenKind::kIdent;
        case 'r':
          return text == "release" ? TokenKind::kKwRelease : TokenKind::kIdent;
        case 's':
          if (text == "supply0") {
            return TokenKind::kKwSupply0;
          }
          return text == "supply1" ? TokenKind::kKwSupply1 : TokenKind::kIdent;
        case 't':
          return text == "typedef" ? TokenKind::kKwTypedef : TokenKind::kIdent;
        case 'u':
          return text == "unique0" ? TokenKind::kKwUnique0 : TokenKind::kIdent;
        case 'v':
          return text == "virtual" ? TokenKind::kKwVirtual : TokenKind::kIdent;
        default:
          return TokenKind::kIdent;
      }
    case 8:
      switch (text[0]) {
        case 'c':
          if (text == "continue") {
            return TokenKind::kKwContinue;
          }
          return text == "clocking" ? TokenKind::kKwClocking : TokenKind::kIdent;
        case 'd':
          return text == "deassign" ? TokenKind::kKwDeassign : TokenKind::kIdent;
        case 'e':
          if (text == "endclass") {
            return TokenKind::kKwEndclass;
          }
          return text == "endgroup" ? TokenKind::kKwEndgroup : TokenKind::kIdent;
        case 'f':
          return text == "function" ? TokenKind::kKwFunction : TokenKind::kIdent;
        case 'g':
          return text == "generate" ? TokenKind::kKwGenerate : TokenKind::kIdent;
        case 'j':
          return text == "join_any" ? TokenKind::kKwJoinAny : TokenKind::kIdent;
        case 'p':
          if (text == "property") {
            return TokenKind::kKwProperty;
          }
          return text == "priority" ? TokenKind::kKwPriority : TokenKind::kIdent;
        case 'r':
          return text == "realtime" ? TokenKind::kKwRealtime : TokenKind::kIdent;
        case 's':
          if (text == "shortint") {
            return TokenKind::kKwShortint;
          }
          return text == "sequence" ? TokenKind::kKwSequence : TokenKind::kIdent;
        case 'u':
          return text == "unsigned" ? TokenKind::kKwUnsigned : TokenKind::kIdent;
        default:
          return TokenKind::kIdent;
      }
    case 9:
      switch (text[0]) {
        case 'a':
          if (text == "automatic") {
            return TokenKind::kKwAutomatic;
          }
          return text == "always_ff" ? TokenKind::kKwAlwaysFf : TokenKind::kIdent;
        case 'e':
          return text == "endmodule" ? TokenKind::kKwEndmodule : TokenKind::kIdent;
        case 'i':
          return text == "interface" ? TokenKind::kKwInterface : TokenKind::kIdent;
        case 'j':
          return text == "join_none" ? TokenKind::kKwJoinNone : TokenKind::kIdent;
        case 'p':
          if (text == "parameter") {
            return TokenKind::kKwParameter;
          }
          return text == "protected" ? TokenKind::kKwProtected : TokenKind::kIdent;
        case 's':
          return text == "shortreal" ? TokenKind::kKwShortreal : TokenKind::kIdent;
        default:
          return TokenKind::kIdent;
      }
    case 10:
      switch (text[0]) {
        case 'c':
          if (text == "covergroup") {
            return TokenKind::kKwCovergroup;
          }
          if (text == "coverpoint") {
            return TokenKind::kKwCoverpoint;
          }
          return text == "constraint" ? TokenKind::kKwConstraint : TokenKind::kIdent;
        case 'e':
          if (text == "endpackage") {
            return TokenKind::kKwEndpackage;
          }
          return text == "endprogram" ? TokenKind::kKwEndprogram : TokenKind::kIdent;
        case 'l':
          return text == "localparam" ? TokenKind::kKwLocalparam : TokenKind::kIdent;
        default:
          return TokenKind::kIdent;
      }
    case 11:
      switch (text[0]) {
        case 'a':
          return text == "always_comb" ? TokenKind::kKwAlwaysComb : TokenKind::kIdent;
        case 'e':
          if (text == "endfunction") {
            return TokenKind::kKwEndfunction;
          }
          if (text == "endgenerate") {
            return TokenKind::kKwEndgenerate;
          }
          if (text == "endclocking") {
            return TokenKind::kKwEndclocking;
          }
          if (text == "endproperty") {
            return TokenKind::kKwEndproperty;
          }
          return text == "endsequence" ? TokenKind::kKwEndsequence : TokenKind::kIdent;
        default:
          return TokenKind::kIdent;
      }
    case 12:
      if (text == "always_latch") {
        return TokenKind::kKwAlwaysLatch;
      }
      return text == "endinterface" ? TokenKind::kKwEndinterface : TokenKind::kIdent;
    default:
      return TokenKind::kIdent;
  }
}

std::string_view TokenKindName(TokenKind kind) noexcept {
  switch (kind) {
    case TokenKind::kEof:
      return "end of file";
    case TokenKind::kIdent:
      return "identifier";
    case TokenKind::kSystemIdent:
      return "system identifier";
    case TokenKind::kDirective:
      return "compiler directive";
    case TokenKind::kIntLiteral:
      return "integer literal";
    case TokenKind::kRealLiteral:
      return "real literal";
    case TokenKind::kTimeLiteral:
      return "time literal";
    case TokenKind::kStringLiteral:
      return "string literal";
    case TokenKind::kLParen:
      return "'('";
    case TokenKind::kRParen:
      return "')'";
    case TokenKind::kLBracket:
      return "'['";
    case TokenKind::kRBracket:
      return "']'";
    case TokenKind::kLBrace:
      return "'{'";
    case TokenKind::kRBrace:
      return "'}'";
    case TokenKind::kTickLBrace:
      return "\"'{\"";
    case TokenKind::kSemicolon:
      return "';'";
    case TokenKind::kColon:
      return "':'";
    case TokenKind::kDoubleColon:
      return "'::'";
    case TokenKind::kComma:
      return "','";
    case TokenKind::kDot:
      return "'.'";
    case TokenKind::kDotStar:
      return "'.*'";
    case TokenKind::kAssign:
      return "'='";
    case TokenKind::kLe:
      return "'<='";
    default:
      return "token";
  }
}

std::string ReconstructSource(std::span<const Token> tokens) {
  std::string out;
  for (const Token& tok : tokens) {
    for (const TriviaPiece& tr : tok.leading_trivia) {
      out.append(tr.text);
    }
    if (!tok.IsEof()) {
      out.append(tok.raw_text.empty() ? std::string_view(tok.text)
                                      : std::string_view(tok.raw_text));
    }
  }
  return out;
}

Result<std::vector<Token>> LexBuffer(const SourceManager& sources, uint32_t file_id,
                                     uint32_t expansion_file, uint32_t expansion_line,
                                     DiagnosticBag* diags, LexOptions options) {
  const SourceFile* f = sources.GetFile(file_id);
  if (f == nullptr) {
    return std::unexpected(
        Error::Make(ErrorCode::kInternal, sv::Format("invalid file_id {}", file_id)));
  }
  Scanner scanner(f->content, &sources, file_id, expansion_file, expansion_line,
                  SourceLoc::Unknown(), diags, 0, options);
  return scanner.Run();
}

Result<std::vector<Token>> LexSnippet(std::string_view text, SourceLoc origin, DiagnosticBag* diags,
                                      const SourceManager* sources, uint32_t expansion_id,
                                      LexOptions options) {
  Scanner scanner(text, sources, 0, origin.expansion_file, origin.expansion_line, origin, diags,
                  expansion_id, options);
  return scanner.Run();
}

namespace pp_detail {

Status LexSnippetInto(std::string_view text, SourceLoc origin, uint32_t base_byte_offset,
                      LrmEdition keyword_edition, DiagnosticBag* diags,
                      const SourceManager* sources, uint32_t expansion_id, LexOptions options,
                      TokenChunkBuffer& out) {
  options.keyword_edition = keyword_edition;
  Scanner scanner(text, sources, 0, origin.expansion_file, origin.expansion_line, origin, diags,
                  expansion_id, options, base_byte_offset);
  return scanner.RunInto(out, /*emit_eof=*/false);
}

Status LexSnippetInto(std::string_view text, SourceLoc origin, uint32_t base_byte_offset,
                      LrmEdition keyword_edition, DiagnosticBag* diags,
                      const SourceManager* sources, uint32_t expansion_id, LexOptions options,
                      std::vector<Token>& out) {
  options.keyword_edition = keyword_edition;
  Scanner scanner(text, sources, 0, origin.expansion_file, origin.expansion_line, origin, diags,
                  expansion_id, options, base_byte_offset);
  return scanner.RunInto(out, /*emit_eof=*/false);
}

}  // namespace pp_detail

}  // namespace sv::syntax
