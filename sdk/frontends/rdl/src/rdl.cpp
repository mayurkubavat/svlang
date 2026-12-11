#include "sv/ir_rdl/rdl.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "sv/base/format.hpp"
#include "sv/spine/overlay.hpp"

namespace sv::ir_rdl {

namespace {

enum class TokenKind : uint8_t {
  kEof = 0,
  kIdent,
  kInt,
  kString,
  kLBrace,
  kRBrace,
  kLBracket,
  kRBracket,
  kLParen,
  kRParen,
  kSemi,
  kColon,
  kEquals,
  kAt,
  kComma,
  kPlusEquals,
  kOther,
};

struct Token {
  TokenKind kind = TokenKind::kEof;
  std::string text;
  uint64_t int_val = 0;
  uint32_t line = 1;
  uint32_t col = 1;
};

std::string EscapeJsonString(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 8);
  out.push_back('"');
  for (const char ch : s) {
    const auto u = static_cast<unsigned char>(ch);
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
        if (u < 0x20u) {
          out.append("\\u00");
          out.append(sv::FormatHex2(u));
        } else {
          out.push_back(ch);
        }
        break;
    }
  }
  out.push_back('"');
  return out;
}

bool IsIdentStart(char ch) noexcept {
  const auto u = static_cast<unsigned char>(ch);
  return std::isalpha(u) != 0 || ch == '_';
}

bool IsIdentCont(char ch) noexcept {
  const auto u = static_cast<unsigned char>(ch);
  return std::isalnum(u) != 0 || ch == '_';
}

std::optional<uint64_t> ParseDigitsWithBase(std::string_view digits, uint64_t base) {
  uint64_t val = 0;
  bool any_digit = false;
  for (const char ch : digits) {
    if (ch == '_') {
      continue;
    }
    uint64_t d = 0;
    if (ch >= '0' && ch <= '9') {
      d = static_cast<uint64_t>(ch - '0');
    } else if (ch >= 'a' && ch <= 'f') {
      d = 10u + static_cast<uint64_t>(ch - 'a');
    } else if (ch >= 'A' && ch <= 'F') {
      d = 10u + static_cast<uint64_t>(ch - 'A');
    } else {
      return std::nullopt;
    }
    if (d >= base) {
      return std::nullopt;
    }
    if (val > (std::numeric_limits<uint64_t>::max() - d) / base) {
      return std::nullopt;
    }
    val = (val * base) + d;
    any_digit = true;
  }
  if (!any_digit) {
    return std::nullopt;
  }
  return val;
}

std::optional<uint64_t> ParseRdlIntLiteral(std::string_view lit) {
  if (lit.empty()) {
    return std::nullopt;
  }
  // C-style hex `0x...` / `0X...`
  if (lit.size() > 2 && lit[0] == '0' && (lit[1] == 'x' || lit[1] == 'X')) {
    return ParseDigitsWithBase(lit.substr(2), 16u);
  }
  // Verilog-style `[size]'[h|d|b|o]<digits>`
  if (const size_t tick = lit.find('\''); tick != std::string_view::npos) {
    if (tick + 2 >= lit.size()) {
      return std::nullopt;
    }
    const char radix_ch =
        static_cast<char>(std::tolower(static_cast<unsigned char>(lit[tick + 1])));
    uint64_t base = 10u;
    if (radix_ch == 'h') {
      base = 16u;
    } else if (radix_ch == 'd') {
      base = 10u;
    } else if (radix_ch == 'b') {
      base = 2u;
    } else if (radix_ch == 'o') {
      base = 8u;
    } else {
      return std::nullopt;
    }
    return ParseDigitsWithBase(lit.substr(tick + 2), base);
  }
  return ParseDigitsWithBase(lit, 10u);
}

Result<std::vector<Token>> LexRdl(std::string_view src) {
  std::vector<Token> tokens;
  size_t i = 0;
  uint32_t line = 1;
  uint32_t col = 1;

  auto advance = [&]() -> char {
    const char ch = src[i++];
    if (ch == '\n') {
      ++line;
      col = 1;
    } else {
      ++col;
    }
    return ch;
  };

  while (i < src.size()) {
    const char ch = src[i];
    if (std::isspace(static_cast<unsigned char>(ch)) != 0) {
      advance();
      continue;
    }
    // Line comment `// ...`
    if (ch == '/' && i + 1 < src.size() && src[i + 1] == '/') {
      while (i < src.size() && src[i] != '\n') {
        advance();
      }
      continue;
    }
    // Block comment `/* ... */`
    if (ch == '/' && i + 1 < src.size() && src[i + 1] == '*') {
      const uint32_t start_line = line;
      advance();
      advance();
      bool closed = false;
      while (i + 1 < src.size()) {
        if (src[i] == '*' && src[i + 1] == '/') {
          advance();
          advance();
          closed = true;
          break;
        }
        advance();
      }
      if (!closed) {
        return std::unexpected(
            Error::Make(ErrorCode::kCompile,
                        sv::Format("SystemRDL line {}: unterminated block comment", start_line)));
      }
      continue;
    }

    const uint32_t tok_line = line;
    const uint32_t tok_col = col;

    // String literal `"..."`
    if (ch == '"') {
      advance();
      std::string buf;
      bool closed = false;
      while (i < src.size()) {
        const char sc = advance();
        if (sc == '"') {
          closed = true;
          break;
        }
        if (sc == '\\' && i < src.size()) {
          const char esc = advance();
          switch (esc) {
            case 'n':
              buf.push_back('\n');
              break;
            case 't':
              buf.push_back('\t');
              break;
            case 'r':
              buf.push_back('\r');
              break;
            case '"':
              buf.push_back('"');
              break;
            case '\\':
              buf.push_back('\\');
              break;
            default:
              buf.push_back(esc);
              break;
          }
        } else {
          buf.push_back(sc);
        }
      }
      if (!closed) {
        return std::unexpected(
            Error::Make(ErrorCode::kCompile,
                        sv::Format("SystemRDL line {}: unterminated string literal", tok_line)));
      }
      tokens.push_back(Token{
          .kind = TokenKind::kString,
          .text = std::move(buf),
          .int_val = 0,
          .line = tok_line,
          .col = tok_col,
      });
      continue;
    }

    // Numeric literal (decimal, `0x...`, or Verilog-style `[width]'[hdbo]...`)
    if (std::isdigit(static_cast<unsigned char>(ch)) != 0 ||
        (ch == '\'' && i + 1 < src.size() &&
         std::isalpha(static_cast<unsigned char>(src[i + 1])) != 0)) {
      std::string raw;
      while (i < src.size()) {
        const char nc = src[i];
        if (std::isalnum(static_cast<unsigned char>(nc)) != 0 || nc == '_' || nc == '\'') {
          raw.push_back(advance());
        } else {
          break;
        }
      }
      const auto parsed = ParseRdlIntLiteral(raw);
      if (!parsed.has_value()) {
        return std::unexpected(Error::Make(
            ErrorCode::kCompile,
            sv::Format("SystemRDL line {}: invalid integer literal '{}'", tok_line, raw)));
      }
      tokens.push_back(Token{
          .kind = TokenKind::kInt,
          .text = std::move(raw),
          .int_val = *parsed,
          .line = tok_line,
          .col = tok_col,
      });
      continue;
    }

    // Identifier / keyword
    if (IsIdentStart(ch)) {
      std::string ident;
      while (i < src.size() && IsIdentCont(src[i])) {
        ident.push_back(advance());
      }
      tokens.push_back(Token{
          .kind = TokenKind::kIdent,
          .text = std::move(ident),
          .int_val = 0,
          .line = tok_line,
          .col = tok_col,
      });
      continue;
    }

    // Punctuation
    if (ch == '+' && i + 1 < src.size() && src[i + 1] == '=') {
      advance();
      advance();
      tokens.push_back(Token{
          .kind = TokenKind::kPlusEquals,
          .text = "+=",
          .int_val = 0,
          .line = tok_line,
          .col = tok_col,
      });
      continue;
    }

    advance();
    TokenKind kind = TokenKind::kOther;
    switch (ch) {
      case '{':
        kind = TokenKind::kLBrace;
        break;
      case '}':
        kind = TokenKind::kRBrace;
        break;
      case '[':
        kind = TokenKind::kLBracket;
        break;
      case ']':
        kind = TokenKind::kRBracket;
        break;
      case '(':
        kind = TokenKind::kLParen;
        break;
      case ')':
        kind = TokenKind::kRParen;
        break;
      case ';':
        kind = TokenKind::kSemi;
        break;
      case ':':
        kind = TokenKind::kColon;
        break;
      case '=':
        kind = TokenKind::kEquals;
        break;
      case '@':
        kind = TokenKind::kAt;
        break;
      case ',':
        kind = TokenKind::kComma;
        break;
      default:
        kind = TokenKind::kOther;
        break;
    }
    tokens.push_back(Token{
        .kind = kind,
        .text = std::string(1, ch),
        .int_val = 0,
        .line = tok_line,
        .col = tok_col,
    });
  }

  tokens.push_back(Token{
      .kind = TokenKind::kEof,
      .text = "",
      .int_val = 0,
      .line = line,
      .col = col,
  });
  return tokens;
}

class RdlParser {
 public:
  explicit RdlParser(std::vector<Token> tokens) : tokens_(std::move(tokens)) {}

  Result<RdlAddrMap> ParseTop() {
    std::optional<RdlAddrMap> map;

    while (!AtEnd()) {
      if (Peek().kind == TokenKind::kSemi) {
        Consume();
        continue;
      }
      if (Peek().kind == TokenKind::kIdent && Peek().text == "reg") {
        SV_RETURN_IF_ERROR(ParseTopLevelRegType());
        continue;
      }
      if (Peek().kind == TokenKind::kIdent && Peek().text == "field") {
        SV_RETURN_IF_ERROR(ParseTopLevelFieldType());
        continue;
      }
      if (Peek().kind == TokenKind::kIdent && Peek().text == "addrmap") {
        SV_ASSIGN_OR_RETURN(RdlAddrMap parsed_map, ParseAddrMap());
        map = std::move(parsed_map);
        continue;
      }
      return Fail(sv::Format("unexpected top-level token '{}'", Peek().text));
    }

    if (!map.has_value()) {
      return std::unexpected(
          Error::Make(ErrorCode::kCompile, "SystemRDL input does not contain an 'addrmap'"));
    }
    return std::move(*map);
  }

 private:
  struct FieldDefaults {
    std::string sw_access = "rw";
    std::string hw_access = "r";
    std::optional<uint64_t> reset_value;
  };

  [[nodiscard]] const Token& Peek(size_t offset = 0) const noexcept {
    if (pos_ + offset < tokens_.size()) {
      return tokens_[pos_ + offset];
    }
    return tokens_.back();
  }

  [[nodiscard]] bool AtEnd() const noexcept { return Peek().kind == TokenKind::kEof; }

  const Token& Consume() noexcept {
    const Token& tok = Peek();
    if (pos_ + 1 < tokens_.size()) {
      ++pos_;
    }
    return tok;
  }

  bool Match(TokenKind kind) noexcept {
    if (Peek().kind == kind) {
      Consume();
      return true;
    }
    return false;
  }

  [[nodiscard]] std::unexpected<Error> Fail(std::string_view msg) const {
    const Token& tok = Peek();
    return std::unexpected(Error::Make(
        ErrorCode::kCompile, sv::Format("SystemRDL line {} col {}: {}", tok.line, tok.col, msg)));
  }

  Status Expect(TokenKind kind, std::string_view expected_desc) {
    if (Peek().kind != kind) {
      return Fail(sv::Format("expected {}, got '{}'", expected_desc, Peek().text));
    }
    Consume();
    return OkStatus();
  }

  void SkipUntilSemi() noexcept {
    int brace_depth = 0;
    while (!AtEnd()) {
      const TokenKind k = Peek().kind;
      if (k == TokenKind::kLBrace) {
        ++brace_depth;
        Consume();
      } else if (k == TokenKind::kRBrace) {
        if (brace_depth == 0) {
          break;
        }
        --brace_depth;
        Consume();
      } else if (k == TokenKind::kSemi && brace_depth == 0) {
        Consume();
        break;
      } else {
        Consume();
      }
    }
  }

  Status ParseTopLevelFieldType() {
    Consume();  // `field`
    if (Peek().kind != TokenKind::kIdent) {
      return Fail("expected type name after top-level 'field'");
    }
    const std::string type_name = Consume().text;
    SV_ASSIGN_OR_RETURN(RdlField tmpl, ParseFieldBody(FieldDefaults{}));
    field_types_[type_name] = std::move(tmpl);
    SV_RETURN_IF_ERROR(Expect(TokenKind::kSemi, "';' after field type definition"));
    return OkStatus();
  }

  Status ParseTopLevelRegType() {
    Consume();  // `reg`
    if (Peek().kind != TokenKind::kIdent) {
      return Fail("expected type name after top-level 'reg'");
    }
    const std::string type_name = Consume().text;
    SV_ASSIGN_OR_RETURN(RdlRegister tmpl, ParseRegBody(32u));
    reg_types_[type_name] = std::move(tmpl);
    SV_RETURN_IF_ERROR(Expect(TokenKind::kSemi, "';' after reg type definition"));
    return OkStatus();
  }

  Result<RdlAddrMap> ParseAddrMap() {
    Consume();  // `addrmap`
    RdlAddrMap map;
    if (Peek().kind == TokenKind::kIdent) {
      map.name = Consume().text;
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{' to start addrmap body"));

    uint32_t default_regwidth = 32u;
    uint64_t next_offset = 0u;

    while (!AtEnd() && Peek().kind != TokenKind::kRBrace) {
      if (Match(TokenKind::kSemi)) {
        continue;
      }

      if (Peek().kind == TokenKind::kIdent && Peek().text == "default") {
        Consume();
        if (Peek().kind == TokenKind::kIdent && Peek().text == "regwidth") {
          Consume();
          SV_RETURN_IF_ERROR(Expect(TokenKind::kEquals, "'=' after regwidth"));
          if (Peek().kind != TokenKind::kInt || Peek().int_val == 0 ||
              Peek().int_val > std::numeric_limits<uint32_t>::max()) {
            return Fail("expected positive integer for default regwidth");
          }
          default_regwidth = static_cast<uint32_t>(Consume().int_val);
          SV_RETURN_IF_ERROR(Expect(TokenKind::kSemi, "';' after default regwidth"));
        } else {
          SkipUntilSemi();
        }
        continue;
      }

      if (Peek().kind == TokenKind::kIdent && Peek().text == "reg") {
        SV_RETURN_IF_ERROR(ParseRegDeclInMap(default_regwidth, next_offset, map));
        continue;
      }

      if (Peek().kind == TokenKind::kIdent && Peek().text == "regfile") {
        SV_RETURN_IF_ERROR(ParseRegFileDeclInMap(default_regwidth, next_offset, map));
        continue;
      }

      if (Peek().kind == TokenKind::kIdent && Peek().text == "field") {
        SV_RETURN_IF_ERROR(ParseTopLevelFieldType());
        continue;
      }

      if (Peek().kind == TokenKind::kIdent && reg_types_.contains(Peek().text)) {
        const std::string type_name = Consume().text;
        const RdlRegister& tmpl = reg_types_.at(type_name);
        SV_RETURN_IF_ERROR(ParseRegInstances(tmpl, next_offset, map));
        continue;
      }

      // Property assignment inside addrmap (e.g., `base_addr = 0x1000;`, `regwidth = 64;`).
      if (Peek().kind == TokenKind::kIdent && Peek(1).kind == TokenKind::kEquals) {
        const std::string prop = Consume().text;
        Consume();  // `=`
        if (prop == "base_addr" && Peek().kind == TokenKind::kInt) {
          map.base_addr = Consume().int_val;
        } else if (prop == "regwidth" && Peek().kind == TokenKind::kInt && Peek().int_val > 0 &&
                   Peek().int_val <= std::numeric_limits<uint32_t>::max()) {
          default_regwidth = static_cast<uint32_t>(Consume().int_val);
        } else {
          SkipUntilSemi();
          continue;
        }
        SV_RETURN_IF_ERROR(Expect(TokenKind::kSemi, "';' after addrmap property"));
        continue;
      }

      // Unknown identifier in addrmap: report if it looks like an undefined reg type instantiation.
      if (Peek().kind == TokenKind::kIdent && Peek(1).kind == TokenKind::kIdent) {
        return Fail(sv::Format("unknown register type '{}'", Peek().text));
      }
      SkipUntilSemi();
    }

    SV_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}' to close addrmap body"));

    // Optional trailing instance name and `@ base_addr` on anonymous addrmap.
    if (Peek().kind == TokenKind::kIdent) {
      if (map.name.empty()) {
        map.name = Consume().text;
      } else {
        Consume();
      }
    }
    if (Match(TokenKind::kAt)) {
      if (Peek().kind != TokenKind::kInt) {
        return Fail("expected integer address after '@' on addrmap");
      }
      map.base_addr = Consume().int_val;
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kSemi, "';' after addrmap declaration"));

    if (map.name.empty()) {
      return std::unexpected(
          Error::Make(ErrorCode::kCompile, "SystemRDL addrmap is missing a name"));
    }
    return map;
  }

  Status ParseRegDeclInMap(uint32_t default_regwidth, uint64_t& next_offset, RdlAddrMap& map) {
    Consume();  // `reg`
    std::string type_name;
    if (Peek().kind == TokenKind::kIdent) {
      type_name = Consume().text;
    }
    SV_ASSIGN_OR_RETURN(RdlRegister tmpl, ParseRegBody(default_regwidth));
    if (!type_name.empty()) {
      reg_types_[type_name] = tmpl;
    }

    // Definition-only named reg (`reg Type { ... };`).
    if (Match(TokenKind::kSemi)) {
      return OkStatus();
    }

    return ParseRegInstances(tmpl, next_offset, map);
  }

  Status ParseRegFileDeclInMap(uint32_t default_regwidth, uint64_t& next_offset, RdlAddrMap& map) {
    Consume();  // `regfile`
    if (Peek().kind == TokenKind::kIdent) {
      Consume();  // Optional regfile type name
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{' to start regfile body"));
    RdlAddrMap sub_map;
    uint64_t sub_next = 0u;
    uint32_t rf_regwidth = default_regwidth;
    while (!AtEnd() && Peek().kind != TokenKind::kRBrace) {
      if (Match(TokenKind::kSemi)) {
        continue;
      }
      if (Peek().kind == TokenKind::kIdent && Peek().text == "reg") {
        SV_RETURN_IF_ERROR(ParseRegDeclInMap(rf_regwidth, sub_next, sub_map));
        continue;
      }
      if (Peek().kind == TokenKind::kIdent && Peek().text == "regfile") {
        SV_RETURN_IF_ERROR(ParseRegFileDeclInMap(rf_regwidth, sub_next, sub_map));
        continue;
      }
      if (Peek().kind == TokenKind::kIdent && reg_types_.contains(Peek().text)) {
        const std::string type_name = Consume().text;
        const RdlRegister& tmpl = reg_types_.at(type_name);
        SV_RETURN_IF_ERROR(ParseRegInstances(tmpl, sub_next, sub_map));
        continue;
      }
      SkipUntilSemi();
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}' to close regfile body"));
    if (Match(TokenKind::kSemi)) {
      return OkStatus();
    }
    while (true) {
      if (Peek().kind != TokenKind::kIdent) {
        return Fail("expected regfile instance name");
      }
      const std::string rf_inst = Consume().text;
      uint64_t rf_base = next_offset;
      bool has_explicit_offset = false;
      while (!AtEnd() && Peek().kind != TokenKind::kSemi && Peek().kind != TokenKind::kComma) {
        if (Match(TokenKind::kAt)) {
          if (Peek().kind != TokenKind::kInt) {
            return Fail("expected integer offset after '@' on regfile");
          }
          rf_base = Consume().int_val;
          has_explicit_offset = true;
        } else {
          Consume();
        }
      }
      uint64_t max_end = rf_base;
      for (const RdlRegister& r : sub_map.registers) {
        RdlRegister copy = r;
        copy.name = sv::Format("{}_{}", rf_inst, r.name);
        copy.offset = rf_base + r.offset;
        const uint64_t rbytes =
            std::max<uint64_t>(1u, (static_cast<uint64_t>(copy.width_bits) + 7u) / 8u);
        max_end = std::max(max_end, copy.offset + rbytes);
        map.registers.push_back(std::move(copy));
      }
      if (!has_explicit_offset || max_end > next_offset) {
        next_offset = max_end;
      }
      if (Match(TokenKind::kComma)) {
        continue;
      }
      break;
    }
    SV_RETURN_IF_ERROR(Expect(TokenKind::kSemi, "';' after regfile instantiation"));
    return OkStatus();
  }

  Status ParseRegInstances(const RdlRegister& tmpl, uint64_t& next_offset, RdlAddrMap& map) {
    while (true) {
      if (Peek().kind != TokenKind::kIdent) {
        return Fail("expected register instance name");
      }
      RdlRegister inst = tmpl;
      inst.name = Consume().text;

      // Optional array dimension `[count]` (ignored for scalar offset or skipped cleanly).
      if (Match(TokenKind::kLBracket)) {
        while (!AtEnd() && Peek().kind != TokenKind::kRBracket) {
          Consume();
        }
        SV_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']' after register array dimension"));
      }

      const uint64_t byte_size =
          std::max<uint64_t>(1u, (static_cast<uint64_t>(inst.width_bits) + 7u) / 8u);
      bool has_explicit_offset = false;

      // Optional `@ offset`, `+= stride`, `= reset`.
      while (!AtEnd() && Peek().kind != TokenKind::kSemi && Peek().kind != TokenKind::kComma) {
        if (Match(TokenKind::kAt)) {
          if (Peek().kind != TokenKind::kInt) {
            return Fail("expected integer register offset after '@'");
          }
          inst.offset = Consume().int_val;
          has_explicit_offset = true;
        } else if (Match(TokenKind::kPlusEquals)) {
          if (Peek().kind != TokenKind::kInt) {
            return Fail("expected integer stride after '+='");
          }
          Consume();
        } else if (Match(TokenKind::kEquals)) {
          if (Peek().kind != TokenKind::kInt) {
            return Fail("expected integer reset after '='");
          }
          Consume();
        } else {
          return Fail(sv::Format("unexpected token '{}' in register instantiation", Peek().text));
        }
      }

      if (!has_explicit_offset) {
        inst.offset = next_offset;
      }
      next_offset = inst.offset + byte_size;
      map.registers.push_back(std::move(inst));

      if (Match(TokenKind::kComma)) {
        continue;
      }
      break;
    }

    SV_RETURN_IF_ERROR(Expect(TokenKind::kSemi, "';' after register instantiation"));
    return OkStatus();
  }

  Result<RdlRegister> ParseRegBody(uint32_t default_regwidth) {
    SV_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{' to start reg body"));
    RdlRegister reg;
    reg.width_bits = default_regwidth;
    FieldDefaults defaults;
    uint32_t next_bit = 0u;

    while (!AtEnd() && Peek().kind != TokenKind::kRBrace) {
      if (Match(TokenKind::kSemi)) {
        continue;
      }

      if (Peek().kind == TokenKind::kIdent && Peek().text == "default") {
        Consume();
        if (Peek().kind == TokenKind::kIdent && Peek(1).kind == TokenKind::kEquals) {
          const std::string prop = Consume().text;
          Consume();  // `=`
          if (prop == "sw" && Peek().kind == TokenKind::kIdent) {
            defaults.sw_access = Consume().text;
          } else if (prop == "hw" && Peek().kind == TokenKind::kIdent) {
            defaults.hw_access = Consume().text;
          } else if (prop == "reset" && Peek().kind == TokenKind::kInt) {
            defaults.reset_value = Consume().int_val;
          } else {
            SkipUntilSemi();
            continue;
          }
          SV_RETURN_IF_ERROR(Expect(TokenKind::kSemi, "';' after default field property"));
        } else {
          SkipUntilSemi();
        }
        continue;
      }

      if (Peek().kind == TokenKind::kIdent && Peek().text == "field") {
        Consume();  // `field`
        std::string ftype_name;
        if (Peek().kind == TokenKind::kIdent) {
          ftype_name = Consume().text;
        }
        SV_ASSIGN_OR_RETURN(RdlField ftmpl, ParseFieldBody(defaults));
        if (!ftype_name.empty()) {
          field_types_[ftype_name] = ftmpl;
        }
        if (Match(TokenKind::kSemi)) {
          continue;
        }
        SV_RETURN_IF_ERROR(ParseFieldInstances(ftmpl, next_bit, reg));
        continue;
      }

      if (Peek().kind == TokenKind::kIdent && field_types_.contains(Peek().text)) {
        const std::string ftype_name = Consume().text;
        const RdlField& ftmpl = field_types_.at(ftype_name);
        SV_RETURN_IF_ERROR(ParseFieldInstances(ftmpl, next_bit, reg));
        continue;
      }

      // Register properties (`regwidth`, `desc`, `name`, etc.).
      if (Peek().kind == TokenKind::kIdent && Peek(1).kind == TokenKind::kEquals) {
        const std::string prop = Consume().text;
        Consume();  // `=`
        if (prop == "regwidth") {
          if (Peek().kind != TokenKind::kInt || Peek().int_val == 0 ||
              Peek().int_val > std::numeric_limits<uint32_t>::max()) {
            return Fail("expected positive integer for regwidth");
          }
          reg.width_bits = static_cast<uint32_t>(Consume().int_val);
        } else if (prop == "desc" && Peek().kind == TokenKind::kString) {
          reg.desc = Consume().text;
        } else {
          SkipUntilSemi();
          continue;
        }
        SV_RETURN_IF_ERROR(Expect(TokenKind::kSemi, "';' after reg property"));
        continue;
      }

      SkipUntilSemi();
    }

    SV_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}' to close reg body"));
    return reg;
  }

  Result<RdlField> ParseFieldBody(const FieldDefaults& defaults) {
    SV_RETURN_IF_ERROR(Expect(TokenKind::kLBrace, "'{' to start field body"));
    RdlField fld;
    fld.sw_access = defaults.sw_access;
    fld.hw_access = defaults.hw_access;
    fld.reset_value = defaults.reset_value;

    while (!AtEnd() && Peek().kind != TokenKind::kRBrace) {
      if (Match(TokenKind::kSemi)) {
        continue;
      }
      if (Peek().kind == TokenKind::kIdent && Peek(1).kind == TokenKind::kEquals) {
        const std::string prop = Consume().text;
        Consume();  // `=`
        if (prop == "sw" && Peek().kind == TokenKind::kIdent) {
          fld.sw_access = Consume().text;
        } else if (prop == "hw" && Peek().kind == TokenKind::kIdent) {
          fld.hw_access = Consume().text;
        } else if (prop == "reset" && Peek().kind == TokenKind::kInt) {
          fld.reset_value = Consume().int_val;
        } else if (prop == "desc" && Peek().kind == TokenKind::kString) {
          fld.desc = Consume().text;
        } else {
          SkipUntilSemi();
          continue;
        }
        SV_RETURN_IF_ERROR(Expect(TokenKind::kSemi, "';' after field property"));
        continue;
      }
      // Bare boolean property flag (e.g., `swmod;`, `singlepulse;`).
      SkipUntilSemi();
    }

    SV_RETURN_IF_ERROR(Expect(TokenKind::kRBrace, "'}' to close field body"));
    return fld;
  }

  Status ParseFieldInstances(const RdlField& tmpl, uint32_t& next_bit, RdlRegister& reg) {
    while (true) {
      if (Peek().kind != TokenKind::kIdent) {
        return Fail("expected field instance name");
      }
      RdlField inst = tmpl;
      inst.name = Consume().text;

      if (Match(TokenKind::kLBracket)) {
        if (Peek().kind != TokenKind::kInt ||
            Peek().int_val > std::numeric_limits<uint32_t>::max()) {
          return Fail("expected bit index inside '[...]'");
        }
        const auto first_bit = static_cast<uint32_t>(Consume().int_val);
        if (Match(TokenKind::kColon)) {
          if (Peek().kind != TokenKind::kInt ||
              Peek().int_val > std::numeric_limits<uint32_t>::max()) {
            return Fail("expected second bit index after ':'");
          }
          const auto second_bit = static_cast<uint32_t>(Consume().int_val);
          inst.msb = std::max(first_bit, second_bit);
          inst.lsb = std::min(first_bit, second_bit);
        } else {
          // Single-bit slice `[bit]`.
          inst.msb = first_bit;
          inst.lsb = first_bit;
        }
        SV_RETURN_IF_ERROR(Expect(TokenKind::kRBracket, "']' after field bit slice"));
        next_bit = inst.msb + 1u;
      } else {
        inst.msb = next_bit;
        inst.lsb = next_bit;
        ++next_bit;
      }

      // Optional shorthand reset `= <int>`.
      if (Match(TokenKind::kEquals)) {
        if (Peek().kind != TokenKind::kInt) {
          return Fail("expected integer reset value after '=' on field");
        }
        inst.reset_value = Consume().int_val;
      }

      reg.fields.push_back(std::move(inst));

      if (Match(TokenKind::kComma)) {
        continue;
      }
      break;
    }

    SV_RETURN_IF_ERROR(Expect(TokenKind::kSemi, "';' after field instantiation"));
    return OkStatus();
  }

  std::vector<Token> tokens_;
  size_t pos_ = 0;
  std::unordered_map<std::string, RdlRegister> reg_types_;
  std::unordered_map<std::string, RdlField> field_types_;
};

std::string_view TrimAscii(std::string_view s) noexcept {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())) != 0) {
    s.remove_prefix(1);
  }
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())) != 0) {
    s.remove_suffix(1);
  }
  return s;
}

std::string_view StripXmlPrefix(std::string_view tag) noexcept {
  const size_t colon = tag.rfind(':');
  if (colon == std::string_view::npos) {
    return tag;
  }
  return tag.substr(colon + 1);
}

bool IsXmlNameChar(char ch) noexcept {
  const auto u = static_cast<unsigned char>(ch);
  return std::isalnum(u) != 0 || ch == '_' || ch == '-' || ch == '.' || ch == ':';
}

std::string DecodeXmlEntities(std::string_view raw) {
  std::string out;
  out.reserve(raw.size());
  size_t i = 0;
  while (i < raw.size()) {
    if (raw[i] == '&') {
      const size_t semi = raw.find(';', i + 1);
      if (semi != std::string_view::npos && semi - i <= 12u) {
        const std::string_view ent = raw.substr(i + 1, semi - i - 1);
        if (ent == "lt") {
          out.push_back('<');
          i = semi + 1;
          continue;
        }
        if (ent == "gt") {
          out.push_back('>');
          i = semi + 1;
          continue;
        }
        if (ent == "amp") {
          out.push_back('&');
          i = semi + 1;
          continue;
        }
        if (ent == "quot") {
          out.push_back('"');
          i = semi + 1;
          continue;
        }
        if (ent == "apos") {
          out.push_back('\'');
          i = semi + 1;
          continue;
        }
        if (ent.size() >= 2 && ent[0] == '#') {
          std::optional<uint64_t> cp;
          if (ent.size() >= 3 && (ent[1] == 'x' || ent[1] == 'X')) {
            cp = ParseDigitsWithBase(ent.substr(2), 16u);
          } else {
            cp = ParseDigitsWithBase(ent.substr(1), 10u);
          }
          if (cp.has_value() && *cp > 0u && *cp <= 0x7Fu) {
            out.push_back(static_cast<char>(*cp));
            i = semi + 1;
            continue;
          }
        }
      }
    }
    out.push_back(raw[i++]);
  }
  return out;
}

std::optional<uint64_t> ParseIpXactInt(std::string_view raw) {
  const std::string_view trimmed = TrimAscii(raw);
  if (trimmed.empty()) {
    return std::nullopt;
  }
  // IEEE 1685-2009 `#<hex>` literal.
  if (trimmed.size() > 1 && trimmed[0] == '#') {
    return ParseDigitsWithBase(trimmed.substr(1), 16u);
  }
  // Binary `0b...` / `0B...`.
  if (trimmed.size() > 2 && trimmed[0] == '0' && (trimmed[1] == 'b' || trimmed[1] == 'B')) {
    return ParseDigitsWithBase(trimmed.substr(2), 2u);
  }
  return ParseRdlIntLiteral(trimmed);
}

std::string NormalizeIpXactAccess(std::string_view raw, std::string_view fallback) {
  const std::string_view trimmed = TrimAscii(raw);
  if (trimmed.empty()) {
    return std::string(fallback);
  }
  std::string lower;
  lower.reserve(trimmed.size());
  for (const char ch : trimmed) {
    lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
  }
  if (lower == "read-write" || lower == "rw") {
    return "rw";
  }
  if (lower == "read-only" || lower == "r") {
    return "r";
  }
  if (lower == "write-only" || lower == "w") {
    return "w";
  }
  if (lower == "read-writeonce" || lower == "rw1") {
    return "rw1";
  }
  if (lower == "writeonce" || lower == "w1") {
    return "w1";
  }
  return lower;
}

struct XmlNode {
  std::string local_name;
  std::string text;
  std::vector<XmlNode> children;
};

class XmlParser {
 public:
  explicit XmlParser(std::string_view src) : src_(src) {
    // Strip optional UTF-8 BOM.
    if (src_.size() >= 3 && static_cast<unsigned char>(src_[0]) == 0xEFu &&
        static_cast<unsigned char>(src_[1]) == 0xBBu &&
        static_cast<unsigned char>(src_[2]) == 0xBFu) {
      pos_ = 3;
    }
  }

  Result<XmlNode> ParseDocument() {
    SV_RETURN_IF_ERROR(SkipProlog());
    if (pos_ >= src_.size() || src_[pos_] != '<') {
      return Fail("expected root XML element");
    }
    SV_ASSIGN_OR_RETURN(XmlNode root, ParseElement(0u));
    SV_RETURN_IF_ERROR(SkipTrailing());
    if (pos_ < src_.size()) {
      return Fail("unexpected trailing content after root XML element");
    }
    return root;
  }

 private:
  static constexpr uint32_t kMaxDepth = 64u;

  [[nodiscard]] std::unexpected<Error> Fail(std::string_view msg) const {
    return std::unexpected(
        Error::Make(ErrorCode::kCompile, sv::Format("IP-XACT XML line {}: {}", line_, msg)));
  }

  char Advance() noexcept {
    const char ch = src_[pos_++];
    if (ch == '\n') {
      ++line_;
    }
    return ch;
  }

  [[nodiscard]] bool StartsWith(std::string_view prefix) const noexcept {
    return src_.substr(pos_).starts_with(prefix);
  }

  void SkipWs() noexcept {
    while (pos_ < src_.size() && std::isspace(static_cast<unsigned char>(src_[pos_])) != 0) {
      Advance();
    }
  }

  Status SkipComment() {
    const uint32_t start_line = line_;
    pos_ += 4u;  // `<!--`
    while (pos_ < src_.size()) {
      if (StartsWith("-->")) {
        pos_ += 3u;
        return OkStatus();
      }
      Advance();
    }
    return std::unexpected(Error::Make(
        ErrorCode::kCompile, sv::Format("IP-XACT XML line {}: unterminated comment", start_line)));
  }

  Status SkipProcessingInstruction() {
    const uint32_t start_line = line_;
    pos_ += 2u;  // `<?`
    while (pos_ < src_.size()) {
      if (StartsWith("?>")) {
        pos_ += 2u;
        return OkStatus();
      }
      Advance();
    }
    return std::unexpected(Error::Make(
        ErrorCode::kCompile,
        sv::Format("IP-XACT XML line {}: unterminated processing instruction", start_line)));
  }

  Status SkipDoctype() {
    const uint32_t start_line = line_;
    pos_ += 9u;  // `<!DOCTYPE`
    int bracket_depth = 0;
    while (pos_ < src_.size()) {
      const char ch = Advance();
      if (ch == '[') {
        ++bracket_depth;
      } else if (ch == ']' && bracket_depth > 0) {
        --bracket_depth;
      } else if (ch == '>' && bracket_depth == 0) {
        return OkStatus();
      }
    }
    return std::unexpected(Error::Make(
        ErrorCode::kCompile, sv::Format("IP-XACT XML line {}: unterminated DOCTYPE", start_line)));
  }

  Status SkipProlog() {
    while (pos_ < src_.size()) {
      SkipWs();
      if (StartsWith("<!--")) {
        SV_RETURN_IF_ERROR(SkipComment());
      } else if (StartsWith("<?")) {
        SV_RETURN_IF_ERROR(SkipProcessingInstruction());
      } else if (StartsWith("<!DOCTYPE")) {
        SV_RETURN_IF_ERROR(SkipDoctype());
      } else {
        break;
      }
    }
    return OkStatus();
  }

  Status SkipTrailing() {
    while (pos_ < src_.size()) {
      SkipWs();
      if (StartsWith("<!--")) {
        SV_RETURN_IF_ERROR(SkipComment());
      } else if (StartsWith("<?")) {
        SV_RETURN_IF_ERROR(SkipProcessingInstruction());
      } else {
        break;
      }
    }
    return OkStatus();
  }

  std::string_view ParseTagName() noexcept {
    const size_t start = pos_;
    while (pos_ < src_.size() && IsXmlNameChar(src_[pos_])) {
      Advance();
    }
    return src_.substr(start, pos_ - start);
  }

  Result<XmlNode> ParseElement(uint32_t depth) {
    if (depth > kMaxDepth) {
      return Fail("XML nesting exceeds maximum supported depth");
    }
    if (pos_ >= src_.size() || src_[pos_] != '<') {
      return Fail("expected '<' to start XML element");
    }
    const uint32_t open_line = line_;
    Advance();  // `<`

    const std::string_view full_name = ParseTagName();
    if (full_name.empty()) {
      return Fail("expected element tag name after '<'");
    }

    XmlNode node;
    node.local_name = std::string(StripXmlPrefix(full_name));

    // Skip attributes until `>` or `/>`.
    bool self_closing = false;
    while (true) {
      SkipWs();
      if (pos_ >= src_.size()) {
        return std::unexpected(Error::Make(
            ErrorCode::kCompile,
            sv::Format("IP-XACT XML line {}: unterminated start tag '<{}'", open_line, full_name)));
      }
      if (StartsWith("/>")) {
        pos_ += 2u;
        self_closing = true;
        break;
      }
      if (src_[pos_] == '>') {
        Advance();
        break;
      }
      const std::string_view attr_name = ParseTagName();
      if (attr_name.empty()) {
        return Fail("expected attribute name in start tag");
      }
      SkipWs();
      if (pos_ >= src_.size() || src_[pos_] != '=') {
        return Fail(sv::Format("expected '=' after attribute '{}'", attr_name));
      }
      Advance();  // `=`
      SkipWs();
      if (pos_ >= src_.size() || (src_[pos_] != '"' && src_[pos_] != '\'')) {
        return Fail(sv::Format("expected quoted value for attribute '{}'", attr_name));
      }
      const char quote = Advance();
      bool closed = false;
      while (pos_ < src_.size()) {
        if (Advance() == quote) {
          closed = true;
          break;
        }
      }
      if (!closed) {
        return Fail(sv::Format("unterminated attribute value for '{}'", attr_name));
      }
    }

    if (self_closing) {
      return node;
    }

    // Parse children and character data until `</full_name>`.
    while (pos_ < src_.size()) {
      if (StartsWith("<!--")) {
        SV_RETURN_IF_ERROR(SkipComment());
      } else if (StartsWith("<![CDATA[")) {
        const uint32_t cdata_line = line_;
        pos_ += 9u;
        const size_t cdata_start = pos_;
        bool closed = false;
        while (pos_ < src_.size()) {
          if (StartsWith("]]>")) {
            node.text.append(src_.substr(cdata_start, pos_ - cdata_start));
            pos_ += 3u;
            closed = true;
            break;
          }
          Advance();
        }
        if (!closed) {
          return std::unexpected(Error::Make(
              ErrorCode::kCompile,
              sv::Format("IP-XACT XML line {}: unterminated CDATA section", cdata_line)));
        }
      } else if (StartsWith("<?")) {
        SV_RETURN_IF_ERROR(SkipProcessingInstruction());
      } else if (StartsWith("</")) {
        pos_ += 2u;
        const std::string_view close_name = ParseTagName();
        SkipWs();
        if (pos_ >= src_.size() || src_[pos_] != '>') {
          return Fail(sv::Format("expected '>' in closing tag '</{}'", close_name));
        }
        Advance();  // `>`
        if (close_name != full_name) {
          return Fail(
              sv::Format("mismatched closing tag '</{}>' for '<{}>'", close_name, full_name));
        }
        return node;
      } else if (src_[pos_] == '<') {
        SV_ASSIGN_OR_RETURN(XmlNode child, ParseElement(depth + 1u));
        node.children.push_back(std::move(child));
      } else {
        const size_t text_start = pos_;
        while (pos_ < src_.size() && src_[pos_] != '<') {
          Advance();
        }
        node.text.append(DecodeXmlEntities(src_.substr(text_start, pos_ - text_start)));
      }
    }

    return std::unexpected(Error::Make(
        ErrorCode::kCompile,
        sv::Format("IP-XACT XML line {}: unclosed element '<{}>'", open_line, full_name)));
  }

  std::string_view src_;
  size_t pos_ = 0;
  uint32_t line_ = 1;
};

const XmlNode* FindXmlChild(const XmlNode& parent, std::string_view local_name) noexcept {
  for (const XmlNode& child : parent.children) {
    if (child.local_name == local_name) {
      return &child;
    }
  }
  return nullptr;
}

std::string GetXmlChildText(const XmlNode& parent, std::string_view local_name) {
  const XmlNode* child = FindXmlChild(parent, local_name);
  if (child == nullptr) {
    return {};
  }
  return std::string(TrimAscii(child->text));
}

void CollectXmlByLocalName(const XmlNode& node, std::string_view target,
                           std::vector<const XmlNode*>& out) {
  if (node.local_name == target) {
    out.push_back(&node);
  }
  for (const XmlNode& child : node.children) {
    CollectXmlByLocalName(child, target, out);
  }
}

Result<std::optional<uint64_t>> ExtractXmlResetValue(const XmlNode& node) {
  const XmlNode* reset_node = nullptr;
  if (const XmlNode* resets = FindXmlChild(node, "resets"); resets != nullptr) {
    reset_node = FindXmlChild(*resets, "reset");
  }
  if (reset_node == nullptr) {
    reset_node = FindXmlChild(node, "reset");
  }
  if (reset_node == nullptr) {
    return std::optional<uint64_t>{std::nullopt};
  }
  const std::string val_text = GetXmlChildText(*reset_node, "value");
  if (val_text.empty()) {
    return std::optional<uint64_t>{std::nullopt};
  }
  const auto parsed = ParseIpXactInt(val_text);
  if (!parsed.has_value()) {
    return std::unexpected(Error::Make(
        ErrorCode::kCompile, sv::Format("IP-XACT XML: invalid reset value '{}'", val_text)));
  }
  return parsed;
}

Status ParseIpXactRegisterNode(const XmlNode& reg_node, uint64_t offset_bias,
                               uint32_t default_width, uint64_t& next_offset, RdlAddrMap& out_map) {
  RdlRegister reg;
  reg.name = GetXmlChildText(reg_node, "name");
  if (reg.name.empty()) {
    return std::unexpected(
        Error::Make(ErrorCode::kCompile, "IP-XACT XML: <register> is missing <name>"));
  }
  reg.desc = GetXmlChildText(reg_node, "description");
  reg.width_bits = default_width;

  const std::string size_text = GetXmlChildText(reg_node, "size");
  if (!size_text.empty()) {
    const auto sz = ParseIpXactInt(size_text);
    if (!sz.has_value() || *sz == 0u || *sz > std::numeric_limits<uint32_t>::max()) {
      return std::unexpected(Error::Make(
          ErrorCode::kCompile,
          sv::Format("IP-XACT XML: invalid register size '{}' on '{}'", size_text, reg.name)));
    }
    reg.width_bits = static_cast<uint32_t>(*sz);
  }

  const std::string off_text = GetXmlChildText(reg_node, "addressOffset");
  if (!off_text.empty()) {
    const auto off = ParseIpXactInt(off_text);
    if (!off.has_value()) {
      return std::unexpected(Error::Make(
          ErrorCode::kCompile,
          sv::Format("IP-XACT XML: invalid addressOffset '{}' on '{}'", off_text, reg.name)));
    }
    reg.offset = offset_bias + *off;
  } else {
    reg.offset = next_offset;
  }
  const uint64_t byte_size =
      std::max<uint64_t>(1u, (static_cast<uint64_t>(reg.width_bits) + 7u) / 8u);
  next_offset = reg.offset + byte_size;

  const std::string reg_sw_default =
      NormalizeIpXactAccess(GetXmlChildText(reg_node, "access"), "rw");
  SV_ASSIGN_OR_RETURN(const std::optional<uint64_t> reg_reset, ExtractXmlResetValue(reg_node));

  uint32_t next_bit = 0u;
  for (const XmlNode& child : reg_node.children) {
    if (child.local_name != "field") {
      continue;
    }
    RdlField fld;
    fld.name = GetXmlChildText(child, "name");
    if (fld.name.empty()) {
      return std::unexpected(Error::Make(
          ErrorCode::kCompile,
          sv::Format("IP-XACT XML: <field> in register '{}' is missing <name>", reg.name)));
    }
    fld.desc = GetXmlChildText(child, "description");

    uint32_t bit_offset = next_bit;
    const std::string bo_text = GetXmlChildText(child, "bitOffset");
    if (!bo_text.empty()) {
      const auto bo = ParseIpXactInt(bo_text);
      if (!bo.has_value() || *bo > std::numeric_limits<uint32_t>::max()) {
        return std::unexpected(Error::Make(
            ErrorCode::kCompile,
            sv::Format("IP-XACT XML: invalid bitOffset '{}' on field '{}'", bo_text, fld.name)));
      }
      bit_offset = static_cast<uint32_t>(*bo);
    }

    uint32_t bit_width = 1u;
    const std::string bw_text = GetXmlChildText(child, "bitWidth");
    if (!bw_text.empty()) {
      const auto bw = ParseIpXactInt(bw_text);
      if (!bw.has_value() || *bw == 0u || *bw > std::numeric_limits<uint32_t>::max()) {
        return std::unexpected(Error::Make(
            ErrorCode::kCompile,
            sv::Format("IP-XACT XML: invalid bitWidth '{}' on field '{}'", bw_text, fld.name)));
      }
      bit_width = static_cast<uint32_t>(*bw);
    }

    fld.lsb = bit_offset;
    fld.msb = bit_offset + bit_width - 1u;
    next_bit = fld.msb + 1u;
    fld.sw_access = NormalizeIpXactAccess(GetXmlChildText(child, "access"), reg_sw_default);
    fld.hw_access = "r";

    SV_ASSIGN_OR_RETURN(std::optional<uint64_t> fld_reset, ExtractXmlResetValue(child));
    if (fld_reset.has_value()) {
      fld.reset_value = fld_reset;
    } else if (reg_reset.has_value() && fld.lsb < 64u) {
      const uint64_t shifted = (*reg_reset) >> fld.lsb;
      if (bit_width >= 64u) {
        fld.reset_value = shifted;
      } else {
        const uint64_t mask = (uint64_t{1u} << bit_width) - 1u;
        fld.reset_value = shifted & mask;
      }
    }

    reg.fields.push_back(std::move(fld));
  }

  out_map.registers.push_back(std::move(reg));
  return OkStatus();
}

Status ParseIpXactRegisterContainer(const XmlNode& container, uint64_t offset_bias,
                                    uint32_t default_width, uint64_t& next_offset,
                                    RdlAddrMap& out_map) {
  for (const XmlNode& child : container.children) {
    if (child.local_name == "register") {
      SV_RETURN_IF_ERROR(
          ParseIpXactRegisterNode(child, offset_bias, default_width, next_offset, out_map));
    } else if (child.local_name == "registerFile") {
      uint64_t rf_offset = 0u;
      const std::string rf_off_text = GetXmlChildText(child, "addressOffset");
      if (!rf_off_text.empty()) {
        const auto parsed = ParseIpXactInt(rf_off_text);
        if (!parsed.has_value()) {
          return std::unexpected(Error::Make(
              ErrorCode::kCompile,
              sv::Format("IP-XACT XML: invalid registerFile addressOffset '{}'", rf_off_text)));
        }
        rf_offset = *parsed;
      }
      uint64_t rf_next = offset_bias + rf_offset;
      SV_RETURN_IF_ERROR(ParseIpXactRegisterContainer(child, offset_bias + rf_offset, default_width,
                                                      rf_next, out_map));
      next_offset = std::max(next_offset, rf_next);
    }
  }
  return OkStatus();
}

bool EndsWithCaseInsensitive(std::string_view s, std::string_view suffix) noexcept {
  if (s.size() < suffix.size()) {
    return false;
  }
  const std::string_view tail = s.substr(s.size() - suffix.size());
  for (size_t i = 0; i < suffix.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(tail[i])) !=
        std::tolower(static_cast<unsigned char>(suffix[i]))) {
      return false;
    }
  }
  return true;
}

bool IsXmlSource(std::string_view source_uri, std::string_view content) noexcept {
  if (EndsWithCaseInsensitive(source_uri, ".xml")) {
    return true;
  }
  if (EndsWithCaseInsensitive(source_uri, ".rdl")) {
    return false;
  }
  const std::string_view trimmed = TrimAscii(content);
  return !trimmed.empty() && trimmed.front() == '<';
}

}  // namespace

Status ValidateRdlAddrMap(const RdlAddrMap& map) {
  for (const RdlRegister& reg : map.registers) {
    if (reg.width_bits == 0u) {
      return std::unexpected(
          Error::Make(ErrorCode::kCompile,
                      sv::Format("register '{}' in '{}' has zero bit width", reg.name, map.name)));
    }
    for (size_t i = 0; i < reg.fields.size(); ++i) {
      const RdlField& fi = reg.fields[i];
      if (fi.lsb > fi.msb) {
        return std::unexpected(
            Error::Make(ErrorCode::kCompile,
                        sv::Format("field '{}' in register '{}' has inverted bit slice [{}:{}]",
                                   fi.name, reg.name, fi.msb, fi.lsb)));
      }
      if (fi.msb >= reg.width_bits) {
        return std::unexpected(
            Error::Make(ErrorCode::kCompile,
                        sv::Format("field '{}' [{}:{}] exceeds register '{}' width ({} bits)",
                                   fi.name, fi.msb, fi.lsb, reg.name, reg.width_bits)));
      }
      for (size_t j = i + 1u; j < reg.fields.size(); ++j) {
        const RdlField& fj = reg.fields[j];
        if (fi.lsb <= fj.msb && fj.lsb <= fi.msb) {
          return std::unexpected(Error::Make(
              ErrorCode::kCompile,
              sv::Format("register '{}' has overlapping fields '{}' [{}:{}] and '{}' [{}:{}]",
                         reg.name, fi.name, fi.msb, fi.lsb, fj.name, fj.msb, fj.lsb)));
        }
      }
    }
  }

  for (size_t i = 0; i < map.registers.size(); ++i) {
    const RdlRegister& ri = map.registers[i];
    const uint64_t bytes_i =
        std::max<uint64_t>(1u, (static_cast<uint64_t>(ri.width_bits) + 7u) / 8u);
    const uint64_t span_i = bytes_i - 1u;
    const uint64_t end_i = (ri.offset <= std::numeric_limits<uint64_t>::max() - span_i)
                               ? (ri.offset + span_i)
                               : std::numeric_limits<uint64_t>::max();
    for (size_t j = i + 1u; j < map.registers.size(); ++j) {
      const RdlRegister& rj = map.registers[j];
      const uint64_t bytes_j =
          std::max<uint64_t>(1u, (static_cast<uint64_t>(rj.width_bits) + 7u) / 8u);
      const uint64_t span_j = bytes_j - 1u;
      const uint64_t end_j = (rj.offset <= std::numeric_limits<uint64_t>::max() - span_j)
                                 ? (rj.offset + span_j)
                                 : std::numeric_limits<uint64_t>::max();
      if (ri.offset <= end_j && rj.offset <= end_i) {
        return std::unexpected(Error::Make(
            ErrorCode::kCompile,
            sv::Format("address map '{}' has overlapping register offsets: '{}' @ {} ({}B) "
                       "collides with '{}' @ {} ({}B)",
                       map.name, ri.name, ri.offset, bytes_i, rj.name, rj.offset, bytes_j)));
      }
    }
  }

  return OkStatus();
}

Result<RdlAddrMap> ParseSystemRdl(std::string_view source) {
  SV_ASSIGN_OR_RETURN(std::vector<Token> tokens, LexRdl(source));
  RdlParser parser(std::move(tokens));
  SV_ASSIGN_OR_RETURN(RdlAddrMap map, parser.ParseTop());
  SV_RETURN_IF_ERROR(ValidateRdlAddrMap(map));
  return map;
}

Result<RdlAddrMap> ParseIpXactXml(std::string_view xml_source) {
  XmlParser parser(xml_source);
  SV_ASSIGN_OR_RETURN(const XmlNode root, parser.ParseDocument());

  std::vector<const XmlNode*> mem_maps;
  CollectXmlByLocalName(root, "memoryMap", mem_maps);
  const XmlNode* search_scope = mem_maps.empty() ? &root : mem_maps.front();

  std::vector<const XmlNode*> addr_blocks;
  CollectXmlByLocalName(*search_scope, "addressBlock", addr_blocks);

  if (mem_maps.empty() && addr_blocks.empty()) {
    return std::unexpected(Error::Make(
        ErrorCode::kCompile, "IP-XACT XML does not contain a <memoryMap> or <addressBlock>"));
  }

  RdlAddrMap map;
  if (!mem_maps.empty()) {
    map.name = GetXmlChildText(*mem_maps.front(), "name");
  }
  if (map.name.empty() && !addr_blocks.empty()) {
    map.name = GetXmlChildText(*addr_blocks.front(), "name");
  }
  if (map.name.empty()) {
    map.name = GetXmlChildText(root, "name");
  }
  if (map.name.empty()) {
    return std::unexpected(
        Error::Make(ErrorCode::kCompile,
                    "IP-XACT XML is missing a <name> on memoryMap/addressBlock/component"));
  }

  const bool single_block = (addr_blocks.size() == 1u);
  uint64_t next_offset = 0u;
  for (const XmlNode* block : addr_blocks) {
    uint64_t block_base = 0u;
    const std::string base_text = GetXmlChildText(*block, "baseAddress");
    if (!base_text.empty()) {
      const auto parsed_base = ParseIpXactInt(base_text);
      if (!parsed_base.has_value()) {
        return std::unexpected(Error::Make(
            ErrorCode::kCompile, sv::Format("IP-XACT XML: invalid baseAddress '{}'", base_text)));
      }
      block_base = *parsed_base;
    }

    uint32_t block_width = 32u;
    const std::string width_text = GetXmlChildText(*block, "width");
    if (!width_text.empty()) {
      const auto parsed_w = ParseIpXactInt(width_text);
      if (!parsed_w.has_value() || *parsed_w == 0u ||
          *parsed_w > std::numeric_limits<uint32_t>::max()) {
        return std::unexpected(
            Error::Make(ErrorCode::kCompile,
                        sv::Format("IP-XACT XML: invalid addressBlock width '{}'", width_text)));
      }
      block_width = static_cast<uint32_t>(*parsed_w);
    }

    uint64_t offset_bias = 0u;
    if (single_block) {
      map.base_addr = block_base;
    } else {
      offset_bias = block_base;
      next_offset = block_base;
    }

    SV_RETURN_IF_ERROR(
        ParseIpXactRegisterContainer(*block, offset_bias, block_width, next_offset, map));
  }

  SV_RETURN_IF_ERROR(ValidateRdlAddrMap(map));
  return map;
}

Status IngestRdlToGraph(spine::DesignGraph& graph, const RdlAddrMap& map,
                        std::string_view source_uri, const CancellationToken& cancel) {
  SV_RETURN_IF_ERROR(cancel.Check("IngestRdlToGraph"));
  if (map.name.empty()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "cannot ingest RdlAddrMap with empty name"));
  }
  SV_RETURN_IF_ERROR(ValidateRdlAddrMap(map));

  EntityId root = graph.FindByPath("/").value_or(EntityId::Invalid());
  if (!root.IsValid()) {
    root = graph.AddEntity(EntityId::Invalid(), spine::EntityKind::kRoot, "");
  }

  const std::string uri_str(source_uri);
  const std::string layer_name = source_uri.empty()
                                     ? sv::Format("svlang.frontend.rdl:{}", map.name)
                                     : sv::Format("svlang.frontend.rdl:{}", source_uri);
  const LayerId rdl_layer =
      graph.Overlays().AddLayer(layer_name, spine::LayerPrecedence::kFunctionalDefault, uri_str);

  const EntityId map_id = graph.AddEntity(root, spine::EntityKind::kModule, map.name);
  graph.Overlays().ApplyOpinion(rdl_layer, map_id, "rdl.addrmap", "base_addr", map.base_addr);
  graph.Overlays().ApplyOpinion(rdl_layer, map_id, "rdl.addrmap", "register_count",
                                static_cast<uint64_t>(map.registers.size()));
  if (!uri_str.empty()) {
    graph.Overlays().ApplyOpinion(rdl_layer, map_id, "rdl.addrmap", "source_uri", uri_str);
  }

  for (const RdlRegister& reg : map.registers) {
    SV_RETURN_IF_ERROR(cancel.Check("IngestRdlToGraph"));
    const EntityId reg_id =
        graph.AddEntity(map_id, spine::EntityKind::kCustom, reg.name, reg.width_bits);
    graph.Overlays().ApplyOpinion(rdl_layer, reg_id, "rdl.register", "offset", reg.offset);
    graph.Overlays().ApplyOpinion(rdl_layer, reg_id, "rdl.register", "width_bits",
                                  static_cast<uint64_t>(reg.width_bits));
    graph.Overlays().ApplyOpinion(rdl_layer, reg_id, "rdl.register", "abs_addr",
                                  map.base_addr + reg.offset);
    if (!reg.desc.empty()) {
      graph.Overlays().ApplyOpinion(rdl_layer, reg_id, "rdl.register", "desc", reg.desc);
    }
    if (!uri_str.empty()) {
      graph.Overlays().ApplyOpinion(rdl_layer, reg_id, "rdl.register", "source_uri", uri_str);
    }

    for (const RdlField& fld : reg.fields) {
      const uint32_t field_width = (fld.msb >= fld.lsb) ? (fld.msb - fld.lsb + 1u) : 1u;
      const EntityId fld_id =
          graph.AddEntity(reg_id, spine::EntityKind::kCustom, fld.name, field_width);
      graph.Overlays().ApplyOpinion(rdl_layer, fld_id, "rdl.field", "msb",
                                    static_cast<uint64_t>(fld.msb));
      graph.Overlays().ApplyOpinion(rdl_layer, fld_id, "rdl.field", "lsb",
                                    static_cast<uint64_t>(fld.lsb));
      graph.Overlays().ApplyOpinion(rdl_layer, fld_id, "rdl.field", "sw_access", fld.sw_access);
      graph.Overlays().ApplyOpinion(rdl_layer, fld_id, "rdl.field", "hw_access", fld.hw_access);
      if (fld.reset_value.has_value()) {
        graph.Overlays().ApplyOpinion(rdl_layer, fld_id, "rdl.field", "reset", *fld.reset_value);
      }
      if (!fld.desc.empty()) {
        graph.Overlays().ApplyOpinion(rdl_layer, fld_id, "rdl.field", "desc", fld.desc);
      }
      if (!uri_str.empty()) {
        graph.Overlays().ApplyOpinion(rdl_layer, fld_id, "rdl.field", "source_uri", uri_str);
      }
    }
  }

  return OkStatus();
}

std::string DumpRdlJson(const RdlAddrMap& map) {
  std::string out;
  out.reserve(512);
  out.append("{\"name\":");
  out.append(EscapeJsonString(map.name));
  out.append(",\"base_addr\":");
  out.append(std::to_string(map.base_addr));
  out.append(",\"registers\":[");
  for (size_t i = 0; i < map.registers.size(); ++i) {
    if (i > 0) {
      out.push_back(',');
    }
    const RdlRegister& reg = map.registers[i];
    out.append("{\"name\":");
    out.append(EscapeJsonString(reg.name));
    out.append(",\"offset\":");
    out.append(std::to_string(reg.offset));
    out.append(",\"width_bits\":");
    out.append(std::to_string(reg.width_bits));
    out.append(",\"desc\":");
    out.append(EscapeJsonString(reg.desc));
    out.append(",\"fields\":[");
    for (size_t j = 0; j < reg.fields.size(); ++j) {
      if (j > 0) {
        out.push_back(',');
      }
      const RdlField& fld = reg.fields[j];
      out.append("{\"name\":");
      out.append(EscapeJsonString(fld.name));
      out.append(",\"msb\":");
      out.append(std::to_string(fld.msb));
      out.append(",\"lsb\":");
      out.append(std::to_string(fld.lsb));
      out.append(",\"sw_access\":");
      out.append(EscapeJsonString(fld.sw_access));
      out.append(",\"hw_access\":");
      out.append(EscapeJsonString(fld.hw_access));
      out.append(",\"reset_value\":");
      if (fld.reset_value.has_value()) {
        out.append(std::to_string(*fld.reset_value));
      } else {
        out.append("null");
      }
      out.append(",\"desc\":");
      out.append(EscapeJsonString(fld.desc));
      out.push_back('}');
    }
    out.append("]}");
  }
  out.append("]}");
  return out;
}

Status RegisterRdlPlugin(plugin::PluginRegistry& registry) {
  plugin::PluginDescriptor desc;
  desc.manifest = plugin::PluginManifest{
      .id = "svlang.frontend.rdl",
      .name = "SystemRDL 2.0 & IP-XACT Register Map Frontend",
      .version = "0.8.0",
      .abi_version = plugin::kPluginAbiVersion,
      .capabilities =
          plugin::PluginCapability::kFrontend | plugin::PluginCapability::kOverlaySchema,
      .extensions = {".rdl", ".xml"},
      .overlay_schemas = {"rdl.register", "rdl.field"},
      .mcp_tools = {},
      .library_path = "",
  };
  desc.is_builtin = true;
  desc.on_frontend = [](spine::DesignGraph& graph, std::string_view source_uri,
                        std::string_view content, const CancellationToken& cancel) -> Status {
    SV_RETURN_IF_ERROR(cancel.Check("svlang.frontend.rdl"));
    if (IsXmlSource(source_uri, content)) {
      SV_ASSIGN_OR_RETURN(const RdlAddrMap map, ParseIpXactXml(content));
      return IngestRdlToGraph(graph, map, source_uri, cancel);
    }
    SV_ASSIGN_OR_RETURN(const RdlAddrMap map, ParseSystemRdl(content));
    return IngestRdlToGraph(graph, map, source_uri, cancel);
  };
  return registry.RegisterPlugin(std::move(desc));
}

}  // namespace sv::ir_rdl
