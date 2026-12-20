/// @file
/// @brief Implementation of the Layer-0 RFC 8259 JSON DOM, parser, and string escaper.

#include "sv/base/json.hpp"

#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <system_error>

#include "sv/base/format.hpp"

namespace sv::base {

void AppendEscapedJson(std::string& out, std::string_view text) {
  out.push_back('"');
  for (const char ch : text) {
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
}

std::string EscapeJson(std::string_view text) {
  std::string out;
  out.reserve(text.size() + 8u);
  AppendEscapedJson(out, text);
  return out;
}

const JsonValue* JsonValue::Find(std::string_view key) const noexcept {
  if (kind != Kind::kObject) {
    return nullptr;
  }
  const auto it = obj_val.find(key);
  if (it == obj_val.end()) {
    return nullptr;
  }
  return &it->second;
}

std::optional<std::string_view> JsonValue::GetString(std::string_view key) const noexcept {
  const JsonValue* v = Find(key);
  if (v == nullptr || v->kind != Kind::kString) {
    return std::nullopt;
  }
  return std::string_view{v->str_val};
}

std::optional<std::string> JsonValue::GetStringCopy(std::string_view key) const {
  const JsonValue* v = Find(key);
  if (v == nullptr || v->kind != Kind::kString) {
    return std::nullopt;
  }
  return v->str_val;
}

std::optional<bool> JsonValue::GetBool(std::string_view key) const noexcept {
  const JsonValue* v = Find(key);
  if (v == nullptr || v->kind != Kind::kBool) {
    return std::nullopt;
  }
  return v->bool_val;
}

std::optional<int64_t> JsonValue::GetInt(std::string_view key) const noexcept {
  const JsonValue* v = Find(key);
  if (v == nullptr) {
    return std::nullopt;
  }
  if (v->kind == Kind::kInt) {
    return v->int_val;
  }
  if (v->kind == Kind::kUint &&
      v->uint_val <= static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
    return static_cast<int64_t>(v->uint_val);
  }
  return std::nullopt;
}

std::optional<uint64_t> JsonValue::GetUint(std::string_view key) const noexcept {
  const JsonValue* v = Find(key);
  if (v == nullptr) {
    return std::nullopt;
  }
  if (v->kind == Kind::kUint) {
    return v->uint_val;
  }
  if (v->kind == Kind::kInt && v->int_val >= 0) {
    return static_cast<uint64_t>(v->int_val);
  }
  return std::nullopt;
}

std::optional<double> JsonValue::GetDouble(std::string_view key) const noexcept {
  const JsonValue* v = Find(key);
  if (v == nullptr) {
    return std::nullopt;
  }
  if (v->kind == Kind::kDouble) {
    return v->double_val;
  }
  if (v->kind == Kind::kInt) {
    return static_cast<double>(v->int_val);
  }
  if (v->kind == Kind::kUint) {
    return static_cast<double>(v->uint_val);
  }
  return std::nullopt;
}

std::optional<std::vector<std::string>> JsonValue::GetStringArray(std::string_view key) const {
  const JsonValue* v = Find(key);
  if (v == nullptr || v->kind != Kind::kArray) {
    return std::nullopt;
  }
  std::vector<std::string> out;
  out.reserve(v->arr_val.size());
  for (const JsonValue& item : v->arr_val) {
    if (item.kind != Kind::kString) {
      return std::nullopt;
    }
    out.push_back(item.str_val);
  }
  return out;
}

std::string JsonValue::ToJson() const {
  switch (kind) {
    case Kind::kNull:
      return "null";
    case Kind::kBool:
      return bool_val ? "true" : "false";
    case Kind::kInt:
      return std::to_string(int_val);
    case Kind::kUint:
      return std::to_string(uint_val);
    case Kind::kDouble:
      if (!std::isfinite(double_val)) {
        return "null";
      }
      return std::to_string(double_val);
    case Kind::kString:
      return EscapeJson(str_val);
    case Kind::kArray: {
      std::string out;
      out.push_back('[');
      for (size_t i = 0; i < arr_val.size(); ++i) {
        if (i > 0u) {
          out.push_back(',');
        }
        out.append(arr_val[i].ToJson());
      }
      out.push_back(']');
      return out;
    }
    case Kind::kObject: {
      std::string out;
      out.push_back('{');
      bool first = true;
      for (const auto& [k, v] : obj_val) {
        if (!first) {
          out.push_back(',');
        }
        first = false;
        AppendEscapedJson(out, k);
        out.push_back(':');
        out.append(v.ToJson());
      }
      out.push_back('}');
      return out;
    }
  }
  return "null";
}

namespace {

void AppendUtf8CodePoint(std::string& out, uint32_t cp) {
  if (cp <= 0x7Fu) {
    out.push_back(static_cast<char>(cp));
  } else if (cp <= 0x7FFu) {
    out.push_back(static_cast<char>(0xC0u | (cp >> 6u)));
    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
  } else if (cp <= 0xFFFFu) {
    out.push_back(static_cast<char>(0xE0u | (cp >> 12u)));
    out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
  } else {
    out.push_back(static_cast<char>(0xF0u | (cp >> 18u)));
    out.push_back(static_cast<char>(0x80u | ((cp >> 12u) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
    out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
  }
}

class JsonParser {
 public:
  explicit JsonParser(std::string_view input, uint32_t max_depth) noexcept
      : s_(input), max_depth_(max_depth) {}

  Result<JsonValue> Parse() {
    SkipWs();
    SV_ASSIGN_OR_RETURN(JsonValue val, ParseValue(0u));
    SkipWs();
    if (pos_ != s_.size()) {
      return Fail("unexpected trailing characters after JSON value");
    }
    return val;
  }

 private:
  std::unexpected<Error> Fail(std::string_view msg) const {
    return std::unexpected(Error::Make(ErrorCode::kInvalidOption,
                                       sv::Format("JSON error at offset {}: {}", pos_, msg)));
  }

  void SkipWs() noexcept {
    while (pos_ < s_.size()) {
      const char c = s_[pos_];
      if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
        ++pos_;
      } else {
        break;
      }
    }
  }

  bool Consume(char expected) noexcept {
    if (pos_ < s_.size() && s_[pos_] == expected) {
      ++pos_;
      return true;
    }
    return false;
  }

  Result<uint32_t> ParseHex4() {
    if (pos_ + 4u > s_.size()) {
      return Fail("incomplete \\uXXXX escape");
    }
    uint32_t cp = 0u;
    for (int i = 0; i < 4; ++i) {
      const char h = s_[pos_++];
      cp <<= 4u;
      if (h >= '0' && h <= '9') {
        cp |= static_cast<uint32_t>(h - '0');
      } else if (h >= 'a' && h <= 'f') {
        cp |= static_cast<uint32_t>(10 + (h - 'a'));
      } else if (h >= 'A' && h <= 'F') {
        cp |= static_cast<uint32_t>(10 + (h - 'A'));
      } else {
        return Fail("invalid hex digit in \\uXXXX escape");
      }
    }
    return cp;
  }

  Result<JsonValue> ParseValue(uint32_t depth) {
    if (depth > max_depth_) {
      return Fail("maximum JSON nesting depth exceeded");
    }
    SkipWs();
    if (pos_ >= s_.size()) {
      return Fail("unexpected end of JSON input");
    }
    const char c = s_[pos_];
    if (c == '{') {
      if (depth >= max_depth_) {
        return Fail("maximum JSON nesting depth exceeded");
      }
      return ParseObject(depth + 1u);
    }
    if (c == '[') {
      if (depth >= max_depth_) {
        return Fail("maximum JSON nesting depth exceeded");
      }
      return ParseArray(depth + 1u);
    }
    if (c == '"') {
      SV_ASSIGN_OR_RETURN(std::string str, ParseString());
      JsonValue v;
      v.kind = JsonValue::Kind::kString;
      v.str_val = std::move(str);
      return v;
    }
    if (s_.substr(pos_).starts_with("true")) {
      pos_ += 4u;
      JsonValue v;
      v.kind = JsonValue::Kind::kBool;
      v.bool_val = true;
      return v;
    }
    if (s_.substr(pos_).starts_with("false")) {
      pos_ += 5u;
      JsonValue v;
      v.kind = JsonValue::Kind::kBool;
      v.bool_val = false;
      return v;
    }
    if (s_.substr(pos_).starts_with("null")) {
      pos_ += 4u;
      return JsonValue{};
    }
    if (c == '-' || std::isdigit(static_cast<unsigned char>(c)) != 0) {
      return ParseNumber();
    }
    return Fail("unexpected JSON token");
  }

  Result<JsonValue> ParseObject(uint32_t depth) {
    if (!Consume('{')) {
      return Fail("expected '{'");
    }
    JsonValue obj;
    obj.kind = JsonValue::Kind::kObject;
    SkipWs();
    if (Consume('}')) {
      return obj;
    }
    while (true) {
      SkipWs();
      SV_ASSIGN_OR_RETURN(std::string key, ParseString());
      SkipWs();
      if (!Consume(':')) {
        return Fail("expected ':' after object key");
      }
      SV_ASSIGN_OR_RETURN(JsonValue val, ParseValue(depth));
      obj.obj_val.insert_or_assign(std::move(key), std::move(val));
      SkipWs();
      if (Consume('}')) {
        return obj;
      }
      if (!Consume(',')) {
        return Fail("expected ',' or '}' in object");
      }
    }
  }

  Result<JsonValue> ParseArray(uint32_t depth) {
    if (!Consume('[')) {
      return Fail("expected '['");
    }
    JsonValue arr;
    arr.kind = JsonValue::Kind::kArray;
    SkipWs();
    if (Consume(']')) {
      return arr;
    }
    while (true) {
      SV_ASSIGN_OR_RETURN(JsonValue item, ParseValue(depth));
      arr.arr_val.push_back(std::move(item));
      SkipWs();
      if (Consume(']')) {
        return arr;
      }
      if (!Consume(',')) {
        return Fail("expected ',' or ']' in array");
      }
    }
  }

  Result<std::string> ParseString() {
    if (!Consume('"')) {
      return Fail("expected '\"'");
    }
    std::string out;
    while (pos_ < s_.size()) {
      const char ch = s_[pos_++];
      if (ch == '"') {
        return out;
      }
      if (static_cast<unsigned char>(ch) < 0x20u) {
        return Fail("unescaped control character in JSON string");
      }
      if (ch == '\\') {
        if (pos_ >= s_.size()) {
          return Fail("unterminated escape sequence in JSON string");
        }
        const char esc = s_[pos_++];
        switch (esc) {
          case '"':
            out.push_back('"');
            break;
          case '\\':
            out.push_back('\\');
            break;
          case '/':
            out.push_back('/');
            break;
          case 'b':
            out.push_back('\b');
            break;
          case 'f':
            out.push_back('\f');
            break;
          case 'n':
            out.push_back('\n');
            break;
          case 'r':
            out.push_back('\r');
            break;
          case 't':
            out.push_back('\t');
            break;
          case 'u': {
            SV_ASSIGN_OR_RETURN(uint32_t cp, ParseHex4());
            if (cp >= 0xD800u && cp <= 0xDBFFu) {
              // High surrogate must be followed by a paired low surrogate.
              if (pos_ + 2u > s_.size() || s_[pos_] != '\\' || s_[pos_ + 1u] != 'u') {
                return Fail("unpaired high surrogate in \\uXXXX escape");
              }
              pos_ += 2u;
              SV_ASSIGN_OR_RETURN(const uint32_t low, ParseHex4());
              if (low >= 0xDC00u && low <= 0xDFFFu) {
                cp = 0x10000u + (((cp - 0xD800u) << 10u) | (low - 0xDC00u));
              } else {
                return Fail("invalid low surrogate in \\uXXXX escape pair");
              }
            } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
              return Fail("unpaired low surrogate in \\uXXXX escape");
            }
            AppendUtf8CodePoint(out, cp);
            break;
          }
          default:
            return Fail("invalid escape character in JSON string");
        }
      } else {
        out.push_back(ch);
      }
    }
    return Fail("unterminated JSON string");
  }

  Result<JsonValue> ParseNumber() {
    const size_t start = pos_;
    const bool negative = Consume('-');
    if (pos_ >= s_.size() || std::isdigit(static_cast<unsigned char>(s_[pos_])) == 0) {
      return Fail("malformed JSON number");
    }
    if (s_[pos_] == '0' && pos_ + 1u < s_.size() &&
        std::isdigit(static_cast<unsigned char>(s_[pos_ + 1u])) != 0) {
      return Fail("leading zero not permitted in JSON number");
    }
    while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_])) != 0) {
      ++pos_;
    }
    bool is_float = false;
    if (pos_ < s_.size() && s_[pos_] == '.') {
      is_float = true;
      ++pos_;
      if (pos_ >= s_.size() || std::isdigit(static_cast<unsigned char>(s_[pos_])) == 0) {
        return Fail("malformed fractional JSON number");
      }
      while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_])) != 0) {
        ++pos_;
      }
    }
    if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
      is_float = true;
      ++pos_;
      if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) {
        ++pos_;
      }
      if (pos_ >= s_.size() || std::isdigit(static_cast<unsigned char>(s_[pos_])) == 0) {
        return Fail("malformed exponent in JSON number");
      }
      while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_])) != 0) {
        ++pos_;
      }
    }

    const std::string_view token = s_.substr(start, pos_ - start);
    JsonValue v;
    if (!is_float) {
      if (negative) {
        int64_t ival = 0;
        const auto res = std::from_chars(token.data(), token.data() + token.size(), ival);
        if (res.ec == std::errc{} && res.ptr == token.data() + token.size()) {
          v.kind = JsonValue::Kind::kInt;
          v.int_val = ival;
          return v;
        }
      } else {
        uint64_t uval = 0;
        const auto res = std::from_chars(token.data(), token.data() + token.size(), uval);
        if (res.ec == std::errc{} && res.ptr == token.data() + token.size()) {
          v.kind = JsonValue::Kind::kUint;
          v.uint_val = uval;
          return v;
        }
      }
    }

    const std::string tmp(token);
    char* end_ptr = nullptr;
    const double dval = std::strtod(tmp.c_str(), &end_ptr);
    if (end_ptr != tmp.c_str() + tmp.size() || !std::isfinite(dval)) {
      return Fail("failed to parse floating-point JSON number");
    }
    v.kind = JsonValue::Kind::kDouble;
    v.double_val = dval;
    return v;
  }

  std::string_view s_;
  uint32_t max_depth_ = kDefaultMaxJsonDepth;
  size_t pos_ = 0u;
};

}  // namespace

Result<JsonValue> ParseJson(std::string_view text, uint32_t max_depth) {
  JsonParser parser(text, max_depth);
  return parser.Parse();
}

}  // namespace sv::base
