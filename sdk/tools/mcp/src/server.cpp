#include "sv/mcp/server.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <istream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sv/base/cancel.hpp"
#include "sv/base/diagnostic.hpp"
#include "sv/base/error.hpp"
#include "sv/base/format.hpp"
#include "sv/base/ids.hpp"
#include "sv/base/vfs.hpp"
#include "sv/ir_power/upf.hpp"
#include "sv/ir_rtl/lower.hpp"
#include "sv/ir_rtl/netlist.hpp"
#include "sv/lint/linter.hpp"
#include "sv/mcp/task_store.hpp"
#include "sv/plugin/registry.hpp"
#include "sv/query/host.hpp"
#include "sv/refactor/atomic_change.hpp"
#include "sv/sema/elab.hpp"
#include "sv/spine/canonical_path.hpp"
#include "sv/spine/design_graph.hpp"
#include "sv/spine/overlay.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/preprocessor.hpp"
#include "sv/syntax/source.hpp"

namespace sv::mcp {

namespace {

constexpr std::string_view kProtocolVersion = "2026-07-28";
constexpr std::string_view kServerName = "svlang-sdk";
constexpr std::string_view kServerVersion = "0.7.1";
constexpr int32_t kJsonRpcParseError = -32700;
constexpr int32_t kJsonRpcInvalidRequest = -32600;
constexpr int32_t kJsonRpcMethodNotFound = -32601;
constexpr int32_t kJsonRpcInvalidParams = -32602;
constexpr uint32_t kMaxJsonDepth = 64u;
constexpr size_t kMinEffectiveBudget = 128u;

std::string EscapeJson(std::string_view s) {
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

bool IsBlankLine(std::string_view s) noexcept {
  for (const char ch : s) {
    if (std::isspace(static_cast<unsigned char>(ch)) == 0) {
      return false;
    }
  }
  return true;
}

std::string ToLowerAscii(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (const char ch : s) {
    out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
  }
  return out;
}

std::string ExtractLowerExtension(std::string_view path) {
  const size_t slash = path.find_last_of("/\\");
  const size_t dot = path.rfind('.');
  if (dot == std::string_view::npos || (slash != std::string_view::npos && dot < slash)) {
    return {};
  }
  return ToLowerAscii(path.substr(dot));
}

bool IsSvSourceExt(std::string_view ext) noexcept {
  return ext == ".sv" || ext == ".v";
}

bool IsSvHeaderExt(std::string_view ext) noexcept {
  return ext == ".svh" || ext == ".vh";
}

// =============================================================================
// Zero-Dependency Strict RFC 8259 JSON DOM & Parser (`-fno-exceptions -fno-rtti`)
// =============================================================================

struct JsonValue {
  enum class Kind : uint8_t {
    kNull = 0,
    kBool = 1,
    kInt = 2,
    kUint = 3,
    kDouble = 4,
    kString = 5,
    kArray = 6,
    kObject = 7,
  };

  Kind kind = Kind::kNull;
  bool bool_val = false;
  int64_t int_val = 0;
  uint64_t uint_val = 0;
  double double_val = 0.0;
  std::string str_val;
  std::vector<JsonValue> arr_val;
  std::map<std::string, JsonValue, std::less<>> obj_val;

  [[nodiscard]] bool IsNull() const noexcept { return kind == Kind::kNull; }
  [[nodiscard]] bool IsBool() const noexcept { return kind == Kind::kBool; }
  [[nodiscard]] bool IsString() const noexcept { return kind == Kind::kString; }
  [[nodiscard]] bool IsArray() const noexcept { return kind == Kind::kArray; }
  [[nodiscard]] bool IsObject() const noexcept { return kind == Kind::kObject; }
  [[nodiscard]] bool IsIntLike() const noexcept {
    return kind == Kind::kInt || kind == Kind::kUint;
  }

  [[nodiscard]] const JsonValue* Find(std::string_view key) const noexcept {
    if (kind != Kind::kObject) {
      return nullptr;
    }
    const auto it = obj_val.find(key);
    if (it == obj_val.end()) {
      return nullptr;
    }
    return &it->second;
  }

  [[nodiscard]] std::optional<std::string_view> GetString(std::string_view key) const noexcept {
    const JsonValue* v = Find(key);
    if (v == nullptr || v->kind != Kind::kString) {
      return std::nullopt;
    }
    return v->str_val;
  }

  [[nodiscard]] std::optional<bool> GetBool(std::string_view key) const noexcept {
    const JsonValue* v = Find(key);
    if (v == nullptr || v->kind != Kind::kBool) {
      return std::nullopt;
    }
    return v->bool_val;
  }

  [[nodiscard]] std::optional<int64_t> GetInt(std::string_view key) const noexcept {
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

  [[nodiscard]] std::optional<uint64_t> GetUint(std::string_view key) const noexcept {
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

  [[nodiscard]] std::optional<std::vector<std::string>> GetStringArray(std::string_view key) const {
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

  [[nodiscard]] std::string ToJson() const {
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
        return std::to_string(double_val);
      case Kind::kString:
        return EscapeJson(str_val);
      case Kind::kArray: {
        std::string out;
        out.push_back('[');
        for (size_t i = 0; i < arr_val.size(); ++i) {
          if (i > 0) {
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
          out.append(EscapeJson(k));
          out.push_back(':');
          out.append(v.ToJson());
        }
        out.push_back('}');
        return out;
      }
    }
    return "null";
  }
};

class JsonParser {
 public:
  explicit JsonParser(std::string_view input) : s_(input) {}

  Result<JsonValue> Parse() {
    SkipWs();
    SV_ASSIGN_OR_RETURN(JsonValue val, ParseValue(0));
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

  Result<JsonValue> ParseValue(uint32_t depth) {
    if (depth > kMaxJsonDepth) {
      return Fail("maximum JSON nesting depth exceeded");
    }
    SkipWs();
    if (pos_ >= s_.size()) {
      return Fail("unexpected end of JSON input");
    }
    const char c = s_[pos_];
    if (c == '{') {
      return ParseObject(depth + 1u);
    }
    if (c == '[') {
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
      pos_ += 4;
      JsonValue v;
      v.kind = JsonValue::Kind::kBool;
      v.bool_val = true;
      return v;
    }
    if (s_.substr(pos_).starts_with("false")) {
      pos_ += 5;
      JsonValue v;
      v.kind = JsonValue::Kind::kBool;
      v.bool_val = false;
      return v;
    }
    if (s_.substr(pos_).starts_with("null")) {
      pos_ += 4;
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
            if (pos_ + 4 > s_.size()) {
              return Fail("incomplete \\uXXXX escape");
            }
            uint32_t cp = 0;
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
            if (cp <= 0x7Fu) {
              out.push_back(static_cast<char>(cp));
            } else if (cp <= 0x7FFu) {
              out.push_back(static_cast<char>(0xC0u | (cp >> 6u)));
              out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
            } else {
              out.push_back(static_cast<char>(0xE0u | (cp >> 12u)));
              out.push_back(static_cast<char>(0x80u | ((cp >> 6u) & 0x3Fu)));
              out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
            }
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
    if (s_[pos_] == '0' && pos_ + 1 < s_.size() &&
        std::isdigit(static_cast<unsigned char>(s_[pos_ + 1])) != 0) {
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
    if (end_ptr != tmp.c_str() + tmp.size()) {
      return Fail("failed to parse floating-point JSON number");
    }
    v.kind = JsonValue::Kind::kDouble;
    v.double_val = dval;
    return v;
  }

  std::string_view s_;
  size_t pos_ = 0;
};

Result<JsonValue> ParseJson(std::string_view text) {
  JsonParser parser(text);
  return parser.Parse();
}

std::string MakeJsonRpcResult(std::string_view id_json, std::string_view result_json) {
  return sv::Format(R"({"jsonrpc":"2.0","id":{},"result":{}})", id_json, result_json);
}

std::string MakeJsonRpcError(std::string_view id_json, int32_t code, std::string_view message) {
  return sv::Format(R"({"jsonrpc":"2.0","id":{},"error":{"code":{},"message":{}}})", id_json, code,
                    EscapeJson(message));
}

bool LooksLikeJsonObjectOrValue(std::string_view s) noexcept {
  size_t i = 0;
  while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i])) != 0) {
    ++i;
  }
  if (i >= s.size()) {
    return false;
  }
  const char c = s[i];
  return c == '{' || c == '[' || c == '"' || c == '-' || (c >= '0' && c <= '9') ||
         s.substr(i).starts_with("true") || s.substr(i).starts_with("false") ||
         s.substr(i).starts_with("null");
}

std::optional<Durability> ParseDurability(std::string_view name) noexcept {
  if (name == "low" || name == "kLow") {
    return Durability::kLow;
  }
  if (name == "medium" || name == "kMedium") {
    return Durability::kMedium;
  }
  if (name == "high" || name == "kHigh") {
    return Durability::kHigh;
  }
  return std::nullopt;
}

std::string_view DurabilityName(Durability d) noexcept {
  switch (d) {
    case Durability::kLow:
      return "low";
    case Durability::kMedium:
      return "medium";
    case Durability::kHigh:
      return "high";
  }
  return "low";
}

std::optional<lint::FixSafety> ParseFixSafety(std::string_view name) noexcept {
  if (name == "safe" || name == "kSafe") {
    return lint::FixSafety::kSafe;
  }
  if (name == "unsafe" || name == "kUnsafe") {
    return lint::FixSafety::kUnsafe;
  }
  if (name == "display_only" || name == "kDisplayOnly") {
    return lint::FixSafety::kDisplayOnly;
  }
  return std::nullopt;
}

std::string_view FixSafetyName(lint::FixSafety safety) noexcept {
  switch (safety) {
    case lint::FixSafety::kSafe:
      return "safe";
    case lint::FixSafety::kUnsafe:
      return "unsafe";
    case lint::FixSafety::kDisplayOnly:
      return "display_only";
  }
  return "safe";
}

std::string_view LintSeverityName(lint::LintSeverity sev) noexcept {
  switch (sev) {
    case lint::LintSeverity::kInfo:
      return "info";
    case lint::LintSeverity::kWarning:
      return "warning";
    case lint::LintSeverity::kError:
      return "error";
  }
  return "warning";
}

std::optional<plugin::PluginCapability> ParseCapabilityFilter(std::string_view name) noexcept {
  if (name == "frontend") {
    return plugin::PluginCapability::kFrontend;
  }
  if (name == "overlay_schema" || name == "overlay") {
    return plugin::PluginCapability::kOverlaySchema;
  }
  if (name == "pass") {
    return plugin::PluginCapability::kPass;
  }
  if (name == "backend") {
    return plugin::PluginCapability::kBackend;
  }
  if (name == "sidecar") {
    return plugin::PluginCapability::kSidecar;
  }
  if (name == "projection") {
    return plugin::PluginCapability::kProjection;
  }
  return std::nullopt;
}

size_t EffectiveBudget(const JsonValue& args, size_t default_budget) noexcept {
  if (const auto b = args.GetUint("budget_bytes"); b.has_value()) {
    return static_cast<size_t>(std::max<uint64_t>(*b, kMinEffectiveBudget));
  }
  return std::max(default_budget, kMinEffectiveBudget);
}

std::optional<std::string> CheckRequiredFromSchema(std::string_view schema_json,
                                                   const JsonValue& args) {
  if (schema_json.empty()) {
    return std::nullopt;
  }
  const auto parsed = ParseJson(schema_json);
  if (!parsed.has_value() || !parsed->IsObject()) {
    return std::nullopt;
  }
  const auto req = parsed->GetStringArray("required");
  if (!req.has_value()) {
    return std::nullopt;
  }
  for (const std::string& field : *req) {
    const JsonValue* val = args.Find(field);
    if (val == nullptr || val->IsNull()) {
      return sv::Format("missing required argument '{}'", field);
    }
  }
  return std::nullopt;
}

uint64_t ComputePluginFingerprint(const plugin::PluginRegistry& registry) {
  uint64_t h = 14695981039346656037ULL;
  for (const plugin::PluginDescriptor* desc : registry.ListPlugins()) {
    if (desc == nullptr) {
      continue;
    }
    h = query::HashCombine(h, Fnv1a64(desc->manifest.id));
    h = query::HashCombine(h, Fnv1a64(desc->manifest.version));
    h = query::HashCombine(h, desc->manifest.capabilities);
  }
  return h;
}

uint64_t HashDesignGraph(const spine::DesignGraph& g) {
  uint64_t h = 14695981039346656037ULL;
  h = query::HashCombine(h, g.EntityCount());
  h = query::HashCombine(h, g.Edges().size());
  h = query::HashCombine(h, g.Overlays().LayerCount());
  for (uint32_t i = 0; i < static_cast<uint32_t>(g.EntityCount()); ++i) {
    const spine::EntityRecord* rec = g.GetEntity(EntityId(i));
    if (rec != nullptr) {
      h = query::HashCombine(h, Fnv1a64(rec->path.Str()));
      h = query::HashCombine(h, static_cast<uint64_t>(rec->kind));
      h = query::HashCombine(h, rec->width);
    }
  }
  return h;
}

std::optional<EntityId> ResolveTargetEntity(const spine::DesignGraph& graph, const JsonValue& args,
                                            bool& missing_target) {
  missing_target = false;
  if (const auto eid_opt = args.GetUint("entity_id"); eid_opt.has_value()) {
    if (*eid_opt > std::numeric_limits<uint32_t>::max()) {
      return std::nullopt;
    }
    const auto eid = EntityId(static_cast<uint32_t>(*eid_opt));
    if (graph.GetEntity(eid) == nullptr) {
      return std::nullopt;
    }
    return eid;
  }
  if (const auto path_opt = args.GetString("path"); path_opt.has_value() && !path_opt->empty()) {
    return graph.FindByPath(*path_opt);
  }
  missing_target = true;
  return std::nullopt;
}

std::string SerializeToolCallResult(const ToolCallResult& res, const TaskStore& tasks) {
  const std::string structured =
      LooksLikeJsonObjectOrValue(res.structured_json) ? res.structured_json : "{}";
  const std::string& text = res.text_summary.empty() ? structured : res.text_summary;

  std::string out;
  out.reserve(structured.size() + text.size() + 128);
  out.append("{\"isError\":");
  out.append(res.is_error ? "true" : "false");
  out.append(R"(,"content":[{"type":"text","text":)");
  out.append(EscapeJson(text));
  out.append("}],\"structuredContent\":");
  out.append(structured);
  if (res.task_id.has_value()) {
    if (const auto rec = tasks.GetTask(*res.task_id); rec.has_value()) {
      out.append(",\"task\":");
      out.append(TaskStore::DumpTaskJson(*rec));
    } else {
      out.append(",\"taskId\":");
      out.append(EscapeJson(*res.task_id));
    }
  }
  out.push_back('}');
  return out;
}

std::string BuildBoundedPreviewJson(std::string_view change_id, std::string_view workspace_id,
                                    Revision base_revision, const refactor::ChangePreview& preview,
                                    size_t budget_bytes) {
  std::string out;
  out.reserve(std::min(budget_bytes, size_t{4096}));
  out.append("{\"change_id\":");
  out.append(EscapeJson(change_id));
  out.append(",\"workspace_id\":");
  out.append(EscapeJson(workspace_id));
  out.append(",\"base_revision\":");
  out.append(std::to_string(base_revision));
  out.append(",\"ok\":");
  out.append(preview.ok ? "true" : "false");
  out.append(",\"title\":");
  out.append(EscapeJson(preview.title));
  out.append(",\"files\":[");

  bool truncated = false;
  for (size_t i = 0; i < preview.files.size(); ++i) {
    const refactor::FileChangePreview& fc = preview.files[i];
    std::string item;
    item.append("{\"path\":");
    item.append(EscapeJson(fc.path));
    item.append(",\"applied_edits\":");
    item.append(std::to_string(fc.applied_edits));
    item.append(",\"syntax_valid_before\":");
    item.append(fc.syntax_valid_before ? "true" : "false");
    item.append(",\"syntax_valid_after\":");
    item.append(fc.syntax_valid_after ? "true" : "false");
    item.append(",\"unified_diff\":");
    // Cap per-file diff to half remaining budget if large.
    std::string_view diff_view = fc.unified_diff;
    const size_t max_diff_chars = budget_bytes / 3u;
    if (diff_view.size() > max_diff_chars) {
      diff_view = diff_view.substr(0, max_diff_chars);
      truncated = true;
    }
    item.append(EscapeJson(diff_view));
    item.push_back('}');

    if (i > 0) {
      out.push_back(',');
    }
    out.append(item);
  }

  out.append("],\"conflicts\":[");
  for (size_t i = 0; i < preview.conflicts.size(); ++i) {
    const refactor::EditConflict& c = preview.conflicts[i];
    if (i > 0) {
      out.push_back(',');
    }
    out.append("{\"path\":");
    out.append(EscapeJson(c.path));
    out.append(",\"reason\":");
    out.append(EscapeJson(c.reason));
    out.append(",\"byte_offset\":");
    out.append(std::to_string(c.byte_offset));
    out.append(",\"byte_length\":");
    out.append(std::to_string(c.byte_length));
    out.append(",\"rule_id\":");
    out.append(EscapeJson(c.rule_id));
    out.push_back('}');
  }

  out.append("],\"combined_unified_diff\":");
  constexpr size_t kTailReserve = 32u;
  std::string_view comb = preview.combined_unified_diff;
  if (out.size() + comb.size() + kTailReserve > budget_bytes) {
    const size_t avail =
        (budget_bytes > out.size() + kTailReserve) ? (budget_bytes - out.size() - kTailReserve) : 0;
    comb = comb.substr(0, std::min(comb.size(), avail / 2u));
    truncated = true;
  }
  out.append(EscapeJson(comb));
  out.append(",\"truncated\":");
  out.append(truncated ? "true" : "false");
  out.push_back('}');
  return out;
}

}  // namespace

// =============================================================================
// ToolCallResult helpers
// =============================================================================

ToolCallResult ToolCallResult::Ok(std::string json, std::string summary) {
  return ToolCallResult{
      .is_error = false,
      .structured_json = std::move(json),
      .text_summary = std::move(summary),
      .task_id = std::nullopt,
  };
}

ToolCallResult ToolCallResult::Error(std::string_view code, std::string_view message) {
  const std::string json =
      sv::Format(R"({"error":{"code":{},"message":{}}})", EscapeJson(code), EscapeJson(message));
  return ToolCallResult{
      .is_error = true,
      .structured_json = json,
      .text_summary = sv::Format("{}: {}", code, message),
      .task_id = std::nullopt,
  };
}

// =============================================================================
// McpServer Implementation
// =============================================================================

McpServer::McpServer(size_t default_budget_bytes)
    : default_budget_bytes_(std::max(default_budget_bytes, kMinEffectiveBudget)) {
  const Status builtin_status = plugins_.RegisterCoreBuiltins();
  SV_CHECK(builtin_status.has_value(), "failed to register core builtin plugins");
  RegisterBuiltinTools();
}

Status McpServer::RegisterTool(ToolSpec spec, CustomToolHandler handler) {
  if (spec.name.empty()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "cannot register MCP tool with empty name"));
  }
  if (!handler) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption,
                    sv::Format("cannot register MCP tool '{}' with null handler", spec.name)));
  }
  if (tools_.contains(spec.name)) {
    return std::unexpected(Error::Make(ErrorCode::kInvalidOption,
                                       sv::Format("duplicate MCP tool name '{}'", spec.name)));
  }
  if (spec.input_schema_json.empty()) {
    spec.input_schema_json = R"({"type":"object","properties":{},"additionalProperties":false})";
  }
  if (spec.output_schema_json.empty()) {
    spec.output_schema_json = R"({"type":"object"})";
  }
  std::string key = spec.name;
  tools_.emplace(std::move(key), RegisteredTool{
                                     .spec = std::move(spec),
                                     .handler = std::move(handler),
                                     .is_builtin = false,
                                 });
  return OkStatus();
}

McpServer::WorkspaceEntry* McpServer::FindWorkspace(std::string_view workspace_id) {
  const auto it = workspaces_.find(std::string(workspace_id));
  if (it == workspaces_.end()) {
    return nullptr;
  }
  return &it->second;
}

const McpServer::WorkspaceEntry* McpServer::FindWorkspace(std::string_view workspace_id) const {
  const auto it = workspaces_.find(std::string(workspace_id));
  if (it == workspaces_.end()) {
    return nullptr;
  }
  return &it->second;
}

const McpServer::CachedGraphEntry* McpServer::FindGraph(std::string_view graph_id) const {
  const auto it = graphs_.find(std::string(graph_id));
  if (it == graphs_.end()) {
    return nullptr;
  }
  return &it->second;
}

std::string McpServer::ResolveDefaultWorkspaceId() const {
  if (!last_workspace_id_.empty() && workspaces_.contains(last_workspace_id_)) {
    return last_workspace_id_;
  }
  if (workspaces_.size() == 1u) {
    return workspaces_.begin()->first;
  }
  return {};
}

void McpServer::RegisterBuiltinTools() {
  auto add_builtin = [&](ToolSpec spec, CustomToolHandler handler) {
    std::string key = spec.name;
    tools_.emplace(std::move(key), RegisteredTool{
                                       .spec = std::move(spec),
                                       .handler = std::move(handler),
                                       .is_builtin = true,
                                   });
  };

  // 1. workspace_open
  add_builtin(
      ToolSpec{
          .name = "workspace_open",
          .description =
              "Open a new in-memory incremental AnalysisHost workspace (zero disk I/O) and return "
              "an opaque workspace_id handle. Session-scoped with configurable TTL (default "
              "300000 ms); release explicitly with workspace_close.",
          .input_schema_json =
              R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","properties":{"ttl_ms":{"type":"integer","minimum":1000},"arena_chunk_bytes":{"type":"integer","minimum":4096}},"additionalProperties":false})",
          .output_schema_json =
              R"({"type":"object","properties":{"workspace_id":{"type":"string"},"revision":{"type":"integer"},"ttl_ms":{"type":"integer"}},"required":["workspace_id","revision","ttl_ms"]})",
          .read_only = false,
          .supports_async_task = false,
      },
      [this](std::string_view args_json, WorkspaceContext& /*ctx*/,
             const CancellationToken& /*cancel*/) -> ToolCallResult {
        const auto args_res = ParseJson(args_json);
        if (!args_res.has_value() || !args_res->IsObject()) {
          return ToolCallResult::Error("E_INVALID_OPTION", "arguments must be a JSON object");
        }
        const uint32_t ttl_ms =
            static_cast<uint32_t>(args_res->GetUint("ttl_ms").value_or(300000u));
        const size_t chunk_bytes = static_cast<size_t>(
            args_res->GetUint("arena_chunk_bytes").value_or(Arena::kDefaultChunkBytes));

        std::string ws_id = GenerateOpaqueId("ws");
        while (workspaces_.contains(ws_id)) {
          ws_id = GenerateOpaqueId("ws");
        }
        WorkspaceEntry entry;
        entry.id = ws_id;
        entry.ttl_ms = ttl_ms;
        entry.host = std::make_unique<query::AnalysisHost>(chunk_bytes);
        const Revision rev = entry.host->CurrentRevision();
        workspaces_.emplace(ws_id, std::move(entry));
        last_workspace_id_ = ws_id;

        return ToolCallResult::Ok(sv::Format(R"({"workspace_id":{},"revision":{},"ttl_ms":{}})",
                                             EscapeJson(ws_id), rev, ttl_ms));
      });

  // 2. workspace_set_file
  add_builtin(
      ToolSpec{
          .name = "workspace_set_file",
          .description =
              "Insert or update an in-memory source buffer (SV/SVH/V/UPF/etc.) inside an open "
              "workspace with durability tier (low|medium|high). Performs zero disk I/O.",
          .input_schema_json =
              R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","properties":{"workspace_id":{"type":"string"},"path":{"type":"string"},"content":{"type":"string"},"durability":{"type":"string","enum":["low","medium","high"]}},"required":["workspace_id","path","content"],"additionalProperties":false})",
          .output_schema_json =
              R"({"type":"object","properties":{"workspace_id":{"type":"string"},"path":{"type":"string"},"revision":{"type":"integer"},"durability":{"type":"string"},"bytes":{"type":"integer"}},"required":["workspace_id","path","revision","durability","bytes"]})",
          .read_only = false,
          .supports_async_task = false,
      },
      [this](std::string_view args_json, WorkspaceContext& /*ctx*/,
             const CancellationToken& /*cancel*/) -> ToolCallResult {
        const auto args_res = ParseJson(args_json);
        if (!args_res.has_value() || !args_res->IsObject()) {
          return ToolCallResult::Error("E_INVALID_OPTION", "arguments must be a JSON object");
        }
        const std::string_view ws_id = args_res->GetString("workspace_id").value_or("");
        const std::string_view path = args_res->GetString("path").value_or("");
        const std::string_view content = args_res->GetString("content").value_or("");
        const std::string_view dur_str = args_res->GetString("durability").value_or("low");

        WorkspaceEntry* ws = FindWorkspace(ws_id);
        if (ws == nullptr) {
          return ToolCallResult::Error("E_WORKSPACE_NOT_FOUND",
                                       sv::Format("unknown workspace_id '{}'", ws_id));
        }
        const auto dur = ParseDurability(dur_str);
        if (!dur.has_value()) {
          return ToolCallResult::Error(
              "E_INVALID_OPTION",
              sv::Format("invalid durability '{}' (expected low|medium|high)", dur_str));
        }
        const std::string norm_path = NormalizeVfsPath(path);
        const Revision rev = ws->host->SetFile(norm_path, std::string(content), *dur);
        last_workspace_id_ = ws->id;

        return ToolCallResult::Ok(
            sv::Format(R"({"workspace_id":{},"path":{},"revision":{},"durability":{},"bytes":{}})",
                       EscapeJson(ws->id), EscapeJson(norm_path), rev,
                       EscapeJson(DurabilityName(*dur)), content.size()));
      });

  // 3. workspace_remove_file
  add_builtin(
      ToolSpec{
          .name = "workspace_remove_file",
          .description = "Remove a virtual file from an open workspace's AnalysisHost.",
          .input_schema_json =
              R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","properties":{"workspace_id":{"type":"string"},"path":{"type":"string"}},"required":["workspace_id","path"],"additionalProperties":false})",
          .output_schema_json =
              R"({"type":"object","properties":{"workspace_id":{"type":"string"},"path":{"type":"string"},"removed":{"type":"boolean"},"revision":{"type":"integer"}},"required":["workspace_id","path","removed","revision"]})",
          .read_only = false,
          .supports_async_task = false,
      },
      [this](std::string_view args_json, WorkspaceContext& /*ctx*/,
             const CancellationToken& /*cancel*/) -> ToolCallResult {
        const auto args_res = ParseJson(args_json);
        if (!args_res.has_value() || !args_res->IsObject()) {
          return ToolCallResult::Error("E_INVALID_OPTION", "arguments must be a JSON object");
        }
        const std::string_view ws_id = args_res->GetString("workspace_id").value_or("");
        const std::string_view path = args_res->GetString("path").value_or("");
        WorkspaceEntry* ws = FindWorkspace(ws_id);
        if (ws == nullptr) {
          return ToolCallResult::Error("E_WORKSPACE_NOT_FOUND",
                                       sv::Format("unknown workspace_id '{}'", ws_id));
        }
        const std::string norm_path = NormalizeVfsPath(path);
        const bool existed = ws->host->Snapshot().Vfs().Exists(norm_path);
        const Revision rev = ws->host->RemoveFile(norm_path);
        return ToolCallResult::Ok(
            sv::Format(R"({"workspace_id":{},"path":{},"removed":{},"revision":{}})",
                       EscapeJson(ws->id), EscapeJson(norm_path), existed, rev));
      });

  // 4. workspace_status
  add_builtin(
      ToolSpec{
          .name = "workspace_status",
          .description =
              "Inspect revision, virtual file count, durability watermarks, and Salsa query "
              "telemetry for an open workspace over an immutable AnalysisSnapshot.",
          .input_schema_json =
              R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","properties":{"workspace_id":{"type":"string"},"budget_bytes":{"type":"integer","minimum":128}},"required":["workspace_id"],"additionalProperties":false})",
          .output_schema_json =
              R"({"type":"object","properties":{"workspace_id":{"type":"string"},"revision":{"type":"integer"},"file_count":{"type":"integer"},"files":{"type":"array","items":{"type":"string"}},"truncated":{"type":"boolean"},"durability_changed_at":{"type":"object"},"query_stats":{"type":"object"}},"required":["workspace_id","revision","file_count","files","truncated","durability_changed_at","query_stats"]})",
          .read_only = true,
          .supports_async_task = false,
      },
      [this](std::string_view args_json, WorkspaceContext& /*ctx*/,
             const CancellationToken& /*cancel*/) -> ToolCallResult {
        const auto args_res = ParseJson(args_json);
        if (!args_res.has_value() || !args_res->IsObject()) {
          return ToolCallResult::Error("E_INVALID_OPTION", "arguments must be a JSON object");
        }
        const std::string_view ws_id = args_res->GetString("workspace_id").value_or("");
        const WorkspaceEntry* ws = FindWorkspace(ws_id);
        if (ws == nullptr) {
          return ToolCallResult::Error("E_WORKSPACE_NOT_FOUND",
                                       sv::Format("unknown workspace_id '{}'", ws_id));
        }
        const size_t budget = EffectiveBudget(*args_res, default_budget_bytes_);
        const query::AnalysisSnapshot snap = ws->host->Snapshot();
        const std::vector<std::string> paths = snap.Vfs().ListPaths();
        const query::QueryStats stats = ws->host->Stats();
        const size_t cache_size = ws->host->CacheSize();

        auto make_footer = [&](bool is_truncated) {
          return sv::Format(
              R"(],"truncated":{},"durability_changed_at":{"low":{},"medium":{},"high":{}},"query_stats":{"total_queries":{},"cache_hits":{},"early_cutoffs":{},"recomputations":{},"cancelled_queries":{},"revisions_committed":{},"cache_size":{}}})",
              is_truncated, ws->host->DurabilityChangedAt(Durability::kLow),
              ws->host->DurabilityChangedAt(Durability::kMedium),
              ws->host->DurabilityChangedAt(Durability::kHigh), stats.total_queries,
              stats.cache_hits, stats.early_cutoffs, stats.recomputations, stats.cancelled_queries,
              stats.revisions_committed, cache_size);
        };
        const size_t footer_reserve = make_footer(false).size();

        std::string out =
            sv::Format(R"({"workspace_id":{},"revision":{},"file_count":{},"files":[)",
                       EscapeJson(ws->id), snap.GetRevision(), paths.size());
        bool truncated = false;
        bool first = true;
        for (const std::string& p : paths) {
          const std::string item = EscapeJson(p);
          const size_t extra = (first ? 0u : 1u) + item.size();
          if (out.size() + extra + footer_reserve > budget) {
            truncated = true;
            break;
          }
          if (!first) {
            out.push_back(',');
          }
          first = false;
          out.append(item);
        }
        out.append(make_footer(truncated));
        return ToolCallResult::Ok(std::move(out));
      });

  // 5. workspace_close
  add_builtin(
      ToolSpec{
          .name = "workspace_close",
          .description =
              "Close an open workspace and release all cached DesignGraphs and pending refactor "
              "previews owned by that workspace.",
          .input_schema_json =
              R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","properties":{"workspace_id":{"type":"string"}},"required":["workspace_id"],"additionalProperties":false})",
          .output_schema_json =
              R"({"type":"object","properties":{"workspace_id":{"type":"string"},"closed":{"type":"boolean"}},"required":["workspace_id","closed"]})",
          .read_only = false,
          .supports_async_task = false,
      },
      [this](std::string_view args_json, WorkspaceContext& /*ctx*/,
             const CancellationToken& /*cancel*/) -> ToolCallResult {
        const auto args_res = ParseJson(args_json);
        if (!args_res.has_value() || !args_res->IsObject()) {
          return ToolCallResult::Error("E_INVALID_OPTION", "arguments must be a JSON object");
        }
        const std::string ws_id(args_res->GetString("workspace_id").value_or(""));
        const auto it = workspaces_.find(ws_id);
        if (it == workspaces_.end()) {
          return ToolCallResult::Error("E_WORKSPACE_NOT_FOUND",
                                       sv::Format("unknown workspace_id '{}'", ws_id));
        }
        workspaces_.erase(it);
        if (last_workspace_id_ == ws_id) {
          last_workspace_id_.clear();
        }
        std::erase_if(graphs_,
                      [&ws_id](const auto& kv) { return kv.second.workspace_id == ws_id; });
        std::erase_if(pending_changes_,
                      [&ws_id](const auto& kv) { return kv.second.workspace_id == ws_id; });
        return ToolCallResult::Ok(
            sv::Format(R"({"workspace_id":{},"closed":true})", EscapeJson(ws_id)));
      });

  // 6. design_build_graph
  add_builtin(
      ToolSpec{
          .name = "design_build_graph",
          .description =
              "Build and cache an immutable multi-domain DesignGraph from the workspace's current "
              "AnalysisSnapshot (elaborating SystemVerilog, lowering RTL netlist, applying UPF "
              "and registered frontend plugins/passes), returning an opaque graph_id handle.",
          .input_schema_json =
              R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","properties":{"workspace_id":{"type":"string"},"top_module":{"type":"string"},"run_passes":{"type":"boolean"}},"required":["workspace_id"],"additionalProperties":false})",
          .output_schema_json =
              R"({"type":"object","properties":{"graph_id":{"type":"string"},"workspace_id":{"type":"string"},"revision":{"type":"integer"},"entity_count":{"type":"integer"},"edge_count":{"type":"integer"},"power_crossing_count":{"type":"integer"},"layer_count":{"type":"integer"},"files_processed":{"type":"integer"}},"required":["graph_id","workspace_id","revision","entity_count","edge_count","power_crossing_count","layer_count","files_processed"]})",
          .read_only = true,
          .supports_async_task = true,
      },
      [this](std::string_view args_json, WorkspaceContext& /*ctx*/,
             const CancellationToken& cancel) -> ToolCallResult {
        if (auto st = cancel.Check("design_build_graph"); !st.has_value()) {
          return ToolCallResult::Error(ErrorCodeName(st.error().code), st.error().message);
        }
        const auto args_res = ParseJson(args_json);
        if (!args_res.has_value() || !args_res->IsObject()) {
          return ToolCallResult::Error("E_INVALID_OPTION", "arguments must be a JSON object");
        }
        const std::string_view ws_id = args_res->GetString("workspace_id").value_or("");
        const WorkspaceEntry* ws = FindWorkspace(ws_id);
        if (ws == nullptr) {
          return ToolCallResult::Error("E_WORKSPACE_NOT_FOUND",
                                       sv::Format("unknown workspace_id '{}'", ws_id));
        }

        const std::optional<std::string_view> top_opt = args_res->GetString("top_module");
        const std::string top_module =
            (top_opt.has_value() && !top_opt->empty()) ? std::string(*top_opt) : std::string{};
        const bool run_passes = args_res->GetBool("run_passes").value_or(true);

        const query::AnalysisSnapshot snap = ws->host->Snapshot();
        const std::vector<std::string> all_paths = snap.Vfs().ListPaths();
        if (all_paths.empty()) {
          return ToolCallResult::Error("E_COMPILE",
                                       "workspace has no virtual files; call workspace_set_file");
        }

        uint64_t input_hash = snap.Vfs().TreeHash();
        input_hash = query::HashCombine(input_hash, Fnv1a64(top_module));
        input_hash = query::HashCombine(input_hash, run_passes ? 1ULL : 0ULL);
        input_hash = query::HashCombine(input_hash, ComputePluginFingerprint(plugins_));
        const std::string memo_key = sv::Format("top={};passes={}", top_module, run_passes ? 1 : 0);

        auto build_res = snap.Memoize<spine::DesignGraph>(
            "mcp.design_graph", memo_key, Durability::kLow, input_hash,
            [&](const query::AnalysisSnapshot& s) -> Result<spine::DesignGraph> {
              SV_RETURN_IF_ERROR(cancel.Check("design_build_graph"));
              SV_RETURN_IF_ERROR(s.CheckCancelled("design_build_graph"));

              spine::DesignGraph graph;
              std::vector<std::string> sv_primary;
              std::vector<std::string> sv_headers;
              std::vector<std::string> upf_files;
              std::vector<std::pair<std::string, std::string>> other_files;

              for (const std::string& p : all_paths) {
                const std::string ext = ExtractLowerExtension(p);
                if (IsSvSourceExt(ext)) {
                  sv_primary.push_back(p);
                } else if (IsSvHeaderExt(ext)) {
                  sv_headers.push_back(p);
                } else if (ext == ".upf") {
                  upf_files.push_back(p);
                } else if (!ext.empty() && plugins_.FindFrontendForExtension(ext) != nullptr) {
                  other_files.emplace_back(ext, p);
                }
              }

              // 1. Ingest all SystemVerilog sources together so cross-file hierarchy resolves.
              if (!sv_primary.empty() || !sv_headers.empty()) {
                syntax::SourceManager sm;
                std::vector<uint32_t> fids;
                for (const std::string& p : sv_headers) {
                  if (const auto text = s.Vfs().ReadFile(p); text.has_value()) {
                    const uint32_t fid = sm.AddBuffer(p, std::string(*text));
                    if (sv_primary.empty()) {
                      fids.push_back(fid);
                    }
                  }
                }
                for (const std::string& p : sv_primary) {
                  if (const auto text = s.Vfs().ReadFile(p); text.has_value()) {
                    fids.push_back(sm.AddBuffer(p, std::string(*text)));
                  }
                }

                DiagnosticBag diags;
                syntax::PreprocessOptions pp_opts;
                pp_opts.diagnostics = &diags;
                syntax::Preprocessor pp(sm, pp_opts);
                SV_ASSIGN_OR_RETURN(const syntax::PreprocessOutput pp_out,
                                    pp.PreprocessFiles(fids));
                SV_RETURN_IF_ERROR(cancel.Check("design_build_graph"));

                syntax::FeatureFlags flags{.enable_crv = true, .enable_coverage = true};
                SV_ASSIGN_OR_RETURN(const syntax::CompilationUnit unit,
                                    syntax::ParseTokens(pp_out, flags, &sm, &diags));
                SV_RETURN_IF_ERROR(cancel.Check("design_build_graph"));

                sema::ElaborateOptions elab_opts;
                if (!top_module.empty()) {
                  elab_opts.top_module = top_module;
                }
                elab_opts.allow_no_modules = true;
                elab_opts.sources = &sm;
                elab_opts.diagnostics = &diags;
                SV_ASSIGN_OR_RETURN(const sema::ElaboratedDesign elab,
                                    sema::Elaborate(unit, elab_opts));
                SV_RETURN_IF_ERROR(cancel.Check("design_build_graph"));

                const auto nl_res = ir_rtl::LowerToNetlist(elab);
                const ir_rtl::Netlist* nl_ptr = nl_res.has_value() ? &*nl_res : nullptr;
                SV_RETURN_IF_ERROR(graph.MergeDesign(&elab, nl_ptr, cancel));
              }

              // 2. Apply UPF overlays after SV hierarchy exists so scopes/elements resolve.
              for (const std::string& p : upf_files) {
                SV_RETURN_IF_ERROR(cancel.Check("design_build_graph"));
                if (const auto text = s.Vfs().ReadFile(p); text.has_value()) {
                  SV_RETURN_IF_ERROR(plugins_.RunFrontend(".upf", graph, p, *text, cancel));
                }
              }

              // 3. Apply any other domain frontend plugins registered in `PluginRegistry`.
              for (const auto& [ext, p] : other_files) {
                SV_RETURN_IF_ERROR(cancel.Check("design_build_graph"));
                if (const auto text = s.Vfs().ReadFile(p); text.has_value()) {
                  SV_RETURN_IF_ERROR(plugins_.RunFrontend(ext, graph, p, *text, cancel));
                }
              }

              // 4. Execute registered analysis/annotation passes deterministically.
              if (run_passes) {
                SV_RETURN_IF_ERROR(plugins_.RunPasses(graph, cancel));
              }
              return graph;
            },
            HashDesignGraph);

        if (!build_res.has_value()) {
          return ToolCallResult::Error(ErrorCodeName(build_res.error().code),
                                       build_res.error().message);
        }

        std::shared_ptr<const spine::DesignGraph> graph_ptr = std::move(*build_res);
        std::string graph_id = GenerateOpaqueId("graph");
        while (graphs_.contains(graph_id)) {
          graph_id = GenerateOpaqueId("graph");
        }

        const size_t entity_count = graph_ptr->EntityCount();
        const size_t edge_count = graph_ptr->Edges().size();
        const size_t crossing_count = graph_ptr->FindPowerCrossings().size();
        const size_t layer_count = graph_ptr->Overlays().LayerCount();

        graphs_.emplace(graph_id, CachedGraphEntry{
                                      .graph_id = graph_id,
                                      .workspace_id = ws->id,
                                      .revision = snap.GetRevision(),
                                      .graph = std::move(graph_ptr),
                                  });

        return ToolCallResult::Ok(sv::Format(
            R"({"graph_id":{},"workspace_id":{},"revision":{},"entity_count":{},"edge_count":{},"power_crossing_count":{},"layer_count":{},"files_processed":{}})",
            EscapeJson(graph_id), EscapeJson(ws->id), snap.GetRevision(), entity_count, edge_count,
            crossing_count, layer_count, all_paths.size()));
      });

  // 7. design_entities
  add_builtin(
      ToolSpec{
          .name = "design_entities",
          .description =
              "Paginated, byte-budgeted entity listing from an immutable cached DesignGraph with "
              "optional cursor, limit, kind, and path_glob filters.",
          .input_schema_json =
              R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","properties":{"graph_id":{"type":"string"},"cursor":{"type":"integer","minimum":0},"limit":{"type":"integer","minimum":1},"kind":{"type":"string"},"path_glob":{"type":"string"},"budget_bytes":{"type":"integer","minimum":128}},"required":["graph_id"],"additionalProperties":false})",
          .output_schema_json =
              R"({"type":"object","properties":{"graph_id":{"type":"string"},"total":{"type":"integer"},"matched":{"type":"integer"},"cursor":{"type":"integer"},"next_cursor":{"type":["integer","null"]},"truncated":{"type":"boolean"},"entities":{"type":"array"}},"required":["graph_id","total","matched","cursor","next_cursor","truncated","entities"]})",
          .read_only = true,
          .supports_async_task = false,
      },
      [this](std::string_view args_json, WorkspaceContext& /*ctx*/,
             const CancellationToken& cancel) -> ToolCallResult {
        if (auto st = cancel.Check("design_entities"); !st.has_value()) {
          return ToolCallResult::Error(ErrorCodeName(st.error().code), st.error().message);
        }
        const auto args_res = ParseJson(args_json);
        if (!args_res.has_value() || !args_res->IsObject()) {
          return ToolCallResult::Error("E_INVALID_OPTION", "arguments must be a JSON object");
        }
        const std::string_view graph_id = args_res->GetString("graph_id").value_or("");
        const CachedGraphEntry* entry = FindGraph(graph_id);
        if (entry == nullptr || entry->graph == nullptr) {
          return ToolCallResult::Error("E_GRAPH_NOT_FOUND",
                                       sv::Format("unknown graph_id '{}'", graph_id));
        }

        const spine::DesignGraph& g = *entry->graph;
        const size_t cursor = static_cast<size_t>(args_res->GetUint("cursor").value_or(0u));
        const size_t limit =
            static_cast<size_t>(std::max<uint64_t>(args_res->GetUint("limit").value_or(100u), 1u));
        const std::optional<std::string_view> kind_filter = args_res->GetString("kind");
        const std::optional<std::string_view> glob_filter = args_res->GetString("path_glob");
        const size_t budget = EffectiveBudget(*args_res, default_budget_bytes_);

        std::vector<uint32_t> matched_ids;
        matched_ids.reserve(g.EntityCount());
        for (uint32_t i = 0; i < static_cast<uint32_t>(g.EntityCount()); ++i) {
          const spine::EntityRecord* rec = g.GetEntity(EntityId(i));
          if (rec == nullptr) {
            continue;
          }
          if (kind_filter.has_value() && !kind_filter->empty() &&
              spine::EntityKindName(rec->kind) != *kind_filter) {
            continue;
          }
          if (glob_filter.has_value() && !glob_filter->empty() &&
              !rec->path.MatchesGlob(*glob_filter)) {
            continue;
          }
          matched_ids.push_back(i);
        }

        constexpr size_t kMaxFooterReserve = 64u;
        std::string out =
            sv::Format(R"({"graph_id":{},"total":{},"matched":{},"cursor":{},"entities":[)",
                       EscapeJson(entry->graph_id), g.EntityCount(), matched_ids.size(), cursor);

        size_t emitted = 0;
        bool budget_truncated = false;
        const size_t start_idx = std::min(cursor, matched_ids.size());
        const size_t end_idx = std::min(start_idx + limit, matched_ids.size());

        for (size_t idx = start_idx; idx < end_idx; ++idx) {
          const spine::EntityRecord* rec = g.GetEntity(EntityId(matched_ids[idx]));
          if (rec == nullptr) {
            continue;
          }
          std::string item;
          item.reserve(128);
          item.append("{\"id\":");
          item.append(std::to_string(rec->id.raw));
          item.append(",\"parent\":");
          if (rec->parent.IsValid()) {
            item.append(std::to_string(rec->parent.raw));
          } else {
            item.append("null");
          }
          item.append(",\"kind\":");
          item.append(EscapeJson(spine::EntityKindName(rec->kind)));
          item.append(",\"name\":");
          item.append(EscapeJson(rec->name));
          item.append(",\"path\":");
          item.append(EscapeJson(rec->path.Str()));
          item.append(",\"width\":");
          item.append(std::to_string(rec->width));
          item.append(",\"is_signed\":");
          item.append(rec->is_signed ? "true" : "false");
          item.append(",\"domain\":");
          item.append(EscapeJson(g.ResolvePowerDomain(rec->id)));
          item.push_back('}');

          const size_t extra = (emitted == 0u ? 0u : 1u) + item.size();
          if (out.size() + extra + kMaxFooterReserve > budget) {
            budget_truncated = true;
            break;
          }
          if (emitted > 0u) {
            out.push_back(',');
          }
          out.append(item);
          ++emitted;
        }

        const size_t next_pos = start_idx + emitted;
        const bool has_more = next_pos < matched_ids.size();
        const bool truncated = budget_truncated || has_more;
        out.append("],\"next_cursor\":");
        if (has_more) {
          out.append(std::to_string(next_pos));
        } else {
          out.append("null");
        }
        out.append(",\"truncated\":");
        out.append(truncated ? "true" : "false");
        out.push_back('}');
        return ToolCallResult::Ok(std::move(out));
      });

  // 8. design_fanin_cone
  add_builtin(
      ToolSpec{
          .name = "design_fanin_cone",
          .description =
              "Compute a bounded BFS fanin cone following incoming 'drives' edges from entity_id "
              "or hierarchical path, bounded by max_depth, max_nodes, and budget_bytes.",
          .input_schema_json =
              R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","properties":{"graph_id":{"type":"string"},"entity_id":{"type":"integer","minimum":0},"path":{"type":"string"},"max_depth":{"type":"integer","minimum":0},"max_nodes":{"type":"integer","minimum":1},"budget_bytes":{"type":"integer","minimum":128}},"required":["graph_id"],"additionalProperties":false})",
          .output_schema_json =
              R"({"type":"object","properties":{"root":{"type":"integer"},"root_path":{"type":"string"},"nodes":{"type":"array"},"edges":{"type":"array"},"truncated":{"type":"boolean"}},"required":["root","root_path","nodes","edges","truncated"]})",
          .read_only = true,
          .supports_async_task = false,
      },
      [this](std::string_view args_json, WorkspaceContext& /*ctx*/,
             const CancellationToken& cancel) -> ToolCallResult {
        const auto args_res = ParseJson(args_json);
        if (!args_res.has_value() || !args_res->IsObject()) {
          return ToolCallResult::Error("E_INVALID_OPTION", "arguments must be a JSON object");
        }
        const std::string_view graph_id = args_res->GetString("graph_id").value_or("");
        const CachedGraphEntry* entry = FindGraph(graph_id);
        if (entry == nullptr || entry->graph == nullptr) {
          return ToolCallResult::Error("E_GRAPH_NOT_FOUND",
                                       sv::Format("unknown graph_id '{}'", graph_id));
        }

        bool missing_target = false;
        const auto target = ResolveTargetEntity(*entry->graph, *args_res, missing_target);
        if (!target.has_value()) {
          return ToolCallResult::Error("E_SIGNAL_NOT_FOUND",
                                       "target entity not found in DesignGraph");
        }
        const uint32_t max_depth =
            static_cast<uint32_t>(args_res->GetUint("max_depth").value_or(8u));
        const size_t max_nodes = static_cast<size_t>(args_res->GetUint("max_nodes").value_or(256u));
        const size_t budget = EffectiveBudget(*args_res, default_budget_bytes_);

        const auto cone_res = entry->graph->FaninCone(*target, max_depth, max_nodes, cancel);
        if (!cone_res.has_value()) {
          return ToolCallResult::Error(ErrorCodeName(cone_res.error().code),
                                       cone_res.error().message);
        }
        return ToolCallResult::Ok(entry->graph->ExportConeJson(*cone_res, budget));
      });

  // 9. design_fanout_cone
  add_builtin(
      ToolSpec{
          .name = "design_fanout_cone",
          .description =
              "Compute a bounded BFS fanout cone following outgoing 'drives' edges from entity_id "
              "or hierarchical path, bounded by max_depth, max_nodes, and budget_bytes.",
          .input_schema_json =
              R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","properties":{"graph_id":{"type":"string"},"entity_id":{"type":"integer","minimum":0},"path":{"type":"string"},"max_depth":{"type":"integer","minimum":0},"max_nodes":{"type":"integer","minimum":1},"budget_bytes":{"type":"integer","minimum":128}},"required":["graph_id"],"additionalProperties":false})",
          .output_schema_json =
              R"({"type":"object","properties":{"root":{"type":"integer"},"root_path":{"type":"string"},"nodes":{"type":"array"},"edges":{"type":"array"},"truncated":{"type":"boolean"}},"required":["root","root_path","nodes","edges","truncated"]})",
          .read_only = true,
          .supports_async_task = false,
      },
      [this](std::string_view args_json, WorkspaceContext& /*ctx*/,
             const CancellationToken& cancel) -> ToolCallResult {
        const auto args_res = ParseJson(args_json);
        if (!args_res.has_value() || !args_res->IsObject()) {
          return ToolCallResult::Error("E_INVALID_OPTION", "arguments must be a JSON object");
        }
        const std::string_view graph_id = args_res->GetString("graph_id").value_or("");
        const CachedGraphEntry* entry = FindGraph(graph_id);
        if (entry == nullptr || entry->graph == nullptr) {
          return ToolCallResult::Error("E_GRAPH_NOT_FOUND",
                                       sv::Format("unknown graph_id '{}'", graph_id));
        }

        bool missing_target = false;
        const auto target = ResolveTargetEntity(*entry->graph, *args_res, missing_target);
        if (!target.has_value()) {
          return ToolCallResult::Error("E_SIGNAL_NOT_FOUND",
                                       "target entity not found in DesignGraph");
        }
        const uint32_t max_depth =
            static_cast<uint32_t>(args_res->GetUint("max_depth").value_or(8u));
        const size_t max_nodes = static_cast<size_t>(args_res->GetUint("max_nodes").value_or(256u));
        const size_t budget = EffectiveBudget(*args_res, default_budget_bytes_);

        const auto cone_res = entry->graph->FanoutCone(*target, max_depth, max_nodes, cancel);
        if (!cone_res.has_value()) {
          return ToolCallResult::Error(ErrorCodeName(cone_res.error().code),
                                       cone_res.error().message);
        }
        return ToolCallResult::Ok(entry->graph->ExportConeJson(*cone_res, budget));
      });

  // 10. overlay_explain
  add_builtin(
      ToolSpec{
          .name = "overlay_explain",
          .description =
              "Explain OpenUSD-style layered overlay value provenance (winning opinion and "
              "shadowed opinions) for (entity_id | path, schema, property).",
          .input_schema_json =
              R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","properties":{"graph_id":{"type":"string"},"entity_id":{"type":"integer","minimum":0},"path":{"type":"string"},"schema":{"type":"string"},"property":{"type":"string"}},"required":["graph_id","schema","property"],"additionalProperties":false})",
          .output_schema_json =
              R"({"type":"object","properties":{"entity":{"type":"integer"},"schema":{"type":"string"},"property":{"type":"string"},"winner":{"type":["object","null"]},"shadowed":{"type":"array"}},"required":["entity","schema","property","winner","shadowed"]})",
          .read_only = true,
          .supports_async_task = false,
      },
      [this](std::string_view args_json, WorkspaceContext& /*ctx*/,
             const CancellationToken& /*cancel*/) -> ToolCallResult {
        const auto args_res = ParseJson(args_json);
        if (!args_res.has_value() || !args_res->IsObject()) {
          return ToolCallResult::Error("E_INVALID_OPTION", "arguments must be a JSON object");
        }
        const std::string_view graph_id = args_res->GetString("graph_id").value_or("");
        const CachedGraphEntry* entry = FindGraph(graph_id);
        if (entry == nullptr || entry->graph == nullptr) {
          return ToolCallResult::Error("E_GRAPH_NOT_FOUND",
                                       sv::Format("unknown graph_id '{}'", graph_id));
        }

        bool missing_target = false;
        const auto target = ResolveTargetEntity(*entry->graph, *args_res, missing_target);
        if (!target.has_value()) {
          return ToolCallResult::Error("E_SIGNAL_NOT_FOUND",
                                       "target entity not found in DesignGraph");
        }
        const std::string_view schema = args_res->GetString("schema").value_or("");
        const std::string_view prop = args_res->GetString("property").value_or("");
        const spine::ValueExplanation expl =
            entry->graph->Overlays().ExplainValueSource(*target, schema, prop);
        return ToolCallResult::Ok(entry->graph->Overlays().DumpExplanationJson(expl));
      });

  // 11. power_crossings
  add_builtin(
      ToolSpec{
          .name = "power_crossings",
          .description =
              "List all UPF cross-power-domain 'drives' edges in an immutable DesignGraph along "
              "with isolation status and covering isolation rule names, bounded by budget_bytes.",
          .input_schema_json =
              R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","properties":{"graph_id":{"type":"string"},"only_unisolated":{"type":"boolean"},"budget_bytes":{"type":"integer","minimum":128}},"required":["graph_id"],"additionalProperties":false})",
          .output_schema_json =
              R"({"type":"object","properties":{"graph_id":{"type":"string"},"total":{"type":"integer"},"unisolated_count":{"type":"integer"},"truncated":{"type":"boolean"},"crossings":{"type":"array"}},"required":["graph_id","total","unisolated_count","truncated","crossings"]})",
          .read_only = true,
          .supports_async_task = false,
      },
      [this](std::string_view args_json, WorkspaceContext& /*ctx*/,
             const CancellationToken& /*cancel*/) -> ToolCallResult {
        const auto args_res = ParseJson(args_json);
        if (!args_res.has_value() || !args_res->IsObject()) {
          return ToolCallResult::Error("E_INVALID_OPTION", "arguments must be a JSON object");
        }
        const std::string_view graph_id = args_res->GetString("graph_id").value_or("");
        const CachedGraphEntry* entry = FindGraph(graph_id);
        if (entry == nullptr || entry->graph == nullptr) {
          return ToolCallResult::Error("E_GRAPH_NOT_FOUND",
                                       sv::Format("unknown graph_id '{}'", graph_id));
        }

        const bool only_unisolated = args_res->GetBool("only_unisolated").value_or(false);
        const size_t budget = EffectiveBudget(*args_res, default_budget_bytes_);
        const spine::DesignGraph& g = *entry->graph;
        const std::vector<spine::PowerCrossing> all = g.FindPowerCrossings();

        size_t unisolated_count = 0;
        for (const spine::PowerCrossing& cx : all) {
          if (!cx.has_isolation) {
            ++unisolated_count;
          }
        }

        constexpr std::string_view kFooterFalse = "],\"truncated\":false}";
        constexpr std::string_view kFooterTrue = "],\"truncated\":true}";
        std::string out =
            sv::Format(R"({"graph_id":{},"total":{},"unisolated_count":{},"crossings":[)",
                       EscapeJson(entry->graph_id), all.size(), unisolated_count);

        bool truncated = false;
        bool first = true;
        for (const spine::PowerCrossing& cx : all) {
          if (only_unisolated && cx.has_isolation) {
            continue;
          }
          const spine::EntityRecord* src_rec = g.GetEntity(cx.src);
          const spine::EntityRecord* dst_rec = g.GetEntity(cx.dst);
          const std::string_view src_path = (src_rec != nullptr) ? src_rec->path.Str() : "";
          const std::string_view dst_path = (dst_rec != nullptr) ? dst_rec->path.Str() : "";

          std::string item = sv::Format(
              R"({"src":{},"src_path":{},"dst":{},"dst_path":{},"src_domain":{},"dst_domain":{},"has_isolation":{},"isolation_rule":{}})",
              cx.src.raw, EscapeJson(src_path), cx.dst.raw, EscapeJson(dst_path),
              EscapeJson(cx.src_domain), EscapeJson(cx.dst_domain), cx.has_isolation,
              EscapeJson(cx.isolation_rule));

          const size_t extra = (first ? 0u : 1u) + item.size();
          if (out.size() + extra + kFooterFalse.size() > budget) {
            truncated = true;
            break;
          }
          if (!first) {
            out.push_back(',');
          }
          first = false;
          out.append(item);
        }
        out.append(truncated ? kFooterTrue : kFooterFalse);
        return ToolCallResult::Ok(std::move(out));
      });

  // 12. lint_file
  add_builtin(
      ToolSpec{
          .name = "lint_file",
          .description =
              "Run the pure-C++23 sv::lint static linter on a virtual file from the workspace's "
              "immutable AnalysisSnapshot (zero disk I/O), bounded by budget_bytes.",
          .input_schema_json =
              R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","properties":{"workspace_id":{"type":"string"},"path":{"type":"string"},"select":{"type":"array","items":{"type":"string"}},"ignore":{"type":"array","items":{"type":"string"}},"respect_waivers":{"type":"boolean"},"budget_bytes":{"type":"integer","minimum":128}},"required":["workspace_id","path"],"additionalProperties":false})",
          .output_schema_json =
              R"({"type":"object","properties":{"workspace_id":{"type":"string"},"path":{"type":"string"},"revision":{"type":"integer"},"total_findings":{"type":"integer"},"error_count":{"type":"integer"},"warning_count":{"type":"integer"},"waived_count":{"type":"integer"},"truncated":{"type":"boolean"},"findings":{"type":"array"}},"required":["workspace_id","path","revision","total_findings","error_count","warning_count","waived_count","truncated","findings"]})",
          .read_only = true,
          .supports_async_task = false,
      },
      [this](std::string_view args_json, WorkspaceContext& /*ctx*/,
             const CancellationToken& cancel) -> ToolCallResult {
        if (auto st = cancel.Check("lint_file"); !st.has_value()) {
          return ToolCallResult::Error(ErrorCodeName(st.error().code), st.error().message);
        }
        const auto args_res = ParseJson(args_json);
        if (!args_res.has_value() || !args_res->IsObject()) {
          return ToolCallResult::Error("E_INVALID_OPTION", "arguments must be a JSON object");
        }
        const std::string_view ws_id = args_res->GetString("workspace_id").value_or("");
        const std::string_view path = args_res->GetString("path").value_or("");
        const WorkspaceEntry* ws = FindWorkspace(ws_id);
        if (ws == nullptr) {
          return ToolCallResult::Error("E_WORKSPACE_NOT_FOUND",
                                       sv::Format("unknown workspace_id '{}'", ws_id));
        }

        const query::AnalysisSnapshot snap = ws->host->Snapshot();
        const std::string norm_path = NormalizeVfsPath(path);
        const auto content = snap.Vfs().ReadFile(norm_path);
        if (!content.has_value()) {
          return ToolCallResult::Error("E_FILE_NOT_FOUND",
                                       sv::Format("virtual file '{}' not found", norm_path));
        }

        lint::LintOptions opts;
        if (auto sel = args_res->GetStringArray("select"); sel.has_value()) {
          opts.select = std::move(*sel);
        }
        if (auto ign = args_res->GetStringArray("ignore"); ign.has_value()) {
          opts.ignore = std::move(*ign);
        }
        opts.respect_waivers = args_res->GetBool("respect_waivers").value_or(true);

        const lint::LintResult res = lint::LintBuffer(norm_path, *content, opts);
        const size_t budget = EffectiveBudget(*args_res, default_budget_bytes_);
        constexpr std::string_view kFooterFalse = "],\"truncated\":false}";
        constexpr std::string_view kFooterTrue = "],\"truncated\":true}";

        std::string out = sv::Format(
            R"({"workspace_id":{},"path":{},"revision":{},"total_findings":{},"error_count":{},"warning_count":{},"waived_count":{},"findings":[)",
            EscapeJson(ws->id), EscapeJson(norm_path), snap.GetRevision(), res.findings.size(),
            res.error_count, res.warning_count, res.waived_count);

        bool truncated = false;
        bool first = true;
        for (const lint::LintFinding& f : res.findings) {
          const bool has_fix = f.fix.has_value() && !f.fix->edits.empty();
          const std::string_view safety_name =
              has_fix ? FixSafetyName(f.fix->EffectiveSafety()) : std::string_view{"none"};
          std::string item = sv::Format(
              R"({"rule_id":{},"severity":{},"file":{},"line":{},"column":{},"length":{},"message":{},"has_fix":{},"fix_safety":{}})",
              EscapeJson(f.rule_id), EscapeJson(LintSeverityName(f.severity)), EscapeJson(f.file),
              f.line, f.column, f.length, EscapeJson(f.message), has_fix, EscapeJson(safety_name));
          const size_t extra = (first ? 0u : 1u) + item.size();
          if (out.size() + extra + kFooterFalse.size() > budget) {
            truncated = true;
            break;
          }
          if (!first) {
            out.push_back(',');
          }
          first = false;
          out.append(item);
        }
        out.append(truncated ? kFooterTrue : kFooterFalse);
        return ToolCallResult::Ok(std::move(out));
      });

  // 13. refactor_preview (architecturally read-only — NEVER mutates AnalysisHost!)
  add_builtin(
      ToolSpec{
          .name = "refactor_preview",
          .description =
              "Two-phase transactional AtomicChange dry-run preview over an immutable "
              "AnalysisSnapshot (NEVER mutates the workspace). Accepts explicit edits or "
              "from_lint_file, checks overlaps, macro-call drops, and speculative SystemVerilog "
              "re-parse, and caches an opaque change_id for refactor_apply.",
          .input_schema_json =
              R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","properties":{"workspace_id":{"type":"string"},"title":{"type":"string"},"edits":{"type":"array","items":{"type":"object","properties":{"path":{"type":"string"},"byte_offset":{"type":"integer","minimum":0},"byte_length":{"type":"integer","minimum":0},"replacement":{"type":"string"},"safety":{"type":"string","enum":["safe","unsafe","display_only"]},"rule_id":{"type":"string"},"rationale":{"type":"string"}},"required":["path","byte_offset","byte_length","replacement"],"additionalProperties":false}},"from_lint_file":{"type":"string"},"select":{"type":"array","items":{"type":"string"}},"only_rules":{"type":"array","items":{"type":"string"}},"allow_unsafe":{"type":"boolean"},"reject_macro_drops":{"type":"boolean"},"verify_parse":{"type":"boolean"},"atomic_all_or_nothing":{"type":"boolean"},"budget_bytes":{"type":"integer","minimum":128}},"required":["workspace_id"],"additionalProperties":false})",
          .output_schema_json =
              R"({"type":"object","properties":{"change_id":{"type":"string"},"workspace_id":{"type":"string"},"base_revision":{"type":"integer"},"ok":{"type":"boolean"},"title":{"type":"string"},"files":{"type":"array"},"conflicts":{"type":"array"},"combined_unified_diff":{"type":"string"},"truncated":{"type":"boolean"}},"required":["change_id","workspace_id","base_revision","ok","title","files","conflicts","combined_unified_diff","truncated"]})",
          .read_only = true,
          .supports_async_task = false,
      },
      [this](std::string_view args_json, WorkspaceContext& /*ctx*/,
             const CancellationToken& cancel) -> ToolCallResult {
        const auto args_res = ParseJson(args_json);
        if (!args_res.has_value() || !args_res->IsObject()) {
          return ToolCallResult::Error("E_INVALID_OPTION", "arguments must be a JSON object");
        }
        const std::string_view ws_id = args_res->GetString("workspace_id").value_or("");
        const WorkspaceEntry* ws = FindWorkspace(ws_id);
        if (ws == nullptr) {
          return ToolCallResult::Error("E_WORKSPACE_NOT_FOUND",
                                       sv::Format("unknown workspace_id '{}'", ws_id));
        }

        const query::AnalysisSnapshot snap = ws->host->Snapshot();
        const std::string title(args_res->GetString("title").value_or("mcp-refactor"));

        refactor::PreviewOptions opts;
        opts.allow_unsafe = args_res->GetBool("allow_unsafe").value_or(false);
        opts.reject_macro_drops = args_res->GetBool("reject_macro_drops").value_or(true);
        opts.verify_parse = args_res->GetBool("verify_parse").value_or(true);
        opts.atomic_all_or_nothing = args_res->GetBool("atomic_all_or_nothing").value_or(true);

        refactor::AtomicChange change(title);
        const JsonValue* edits_val = args_res->Find("edits");
        const auto from_lint = args_res->GetString("from_lint_file");

        if (from_lint.has_value() && !from_lint->empty()) {
          const std::string norm_path = NormalizeVfsPath(*from_lint);
          const auto content = snap.Vfs().ReadFile(norm_path);
          if (!content.has_value()) {
            return ToolCallResult::Error("E_FILE_NOT_FOUND",
                                         sv::Format("virtual file '{}' not found", norm_path));
          }
          lint::LintOptions lint_opts;
          if (auto sel = args_res->GetStringArray("select"); sel.has_value()) {
            lint_opts.select = std::move(*sel);
          }
          const lint::LintResult lint_res = lint::LintBuffer(norm_path, *content, lint_opts);

          lint::FixApplyOptions fix_opts;
          fix_opts.unsafe_ok = opts.allow_unsafe;
          if (auto only = args_res->GetStringArray("only_rules"); only.has_value()) {
            fix_opts.only_rules = std::move(*only);
          }
          change = refactor::AtomicChange::FromLintFindings(norm_path, lint_res.findings, fix_opts,
                                                            title);
        }

        if (edits_val != nullptr) {
          if (!edits_val->IsArray()) {
            return ToolCallResult::Error("E_INVALID_OPTION", "'edits' must be a JSON array");
          }
          for (const JsonValue& item : edits_val->arr_val) {
            if (!item.IsObject()) {
              return ToolCallResult::Error("E_INVALID_OPTION",
                                           "each entry in 'edits' must be a JSON object");
            }
            const auto path_opt = item.GetString("path");
            const auto off_opt = item.GetUint("byte_offset");
            const auto len_opt = item.GetUint("byte_length");
            const auto rep_opt = item.GetString("replacement");
            if (!path_opt.has_value() || !off_opt.has_value() || !len_opt.has_value() ||
                !rep_opt.has_value()) {
              return ToolCallResult::Error(
                  "E_INVALID_OPTION",
                  "each edit requires path, byte_offset, byte_length, and replacement");
            }
            if (*off_opt > std::numeric_limits<uint32_t>::max() ||
                *len_opt > std::numeric_limits<uint32_t>::max()) {
              return ToolCallResult::Error("E_INVALID_OPTION",
                                           "edit byte_offset/byte_length exceeds uint32_t");
            }
            lint::FixSafety safety = lint::FixSafety::kSafe;
            if (const auto s_opt = item.GetString("safety"); s_opt.has_value()) {
              const auto parsed_safety = ParseFixSafety(*s_opt);
              if (!parsed_safety.has_value()) {
                return ToolCallResult::Error(
                    "E_INVALID_OPTION",
                    sv::Format("invalid edit safety '{}' (expected safe|unsafe|display_only)",
                               *s_opt));
              }
              safety = *parsed_safety;
            }
            change.AddEdit(refactor::FileEdit{
                .path = std::string(*path_opt),
                .byte_offset = static_cast<uint32_t>(*off_opt),
                .byte_length = static_cast<uint32_t>(*len_opt),
                .replacement = std::string(*rep_opt),
                .safety = safety,
                .rule_id = std::string(item.GetString("rule_id").value_or("")),
                .rationale = std::string(item.GetString("rationale").value_or("")),
            });
          }
        }

        const auto preview_res = change.Preview(snap.Vfs(), opts, cancel);
        if (!preview_res.has_value()) {
          return ToolCallResult::Error(ErrorCodeName(preview_res.error().code),
                                       preview_res.error().message);
        }

        std::string change_id = GenerateOpaqueId("chg");
        while (pending_changes_.contains(change_id)) {
          change_id = GenerateOpaqueId("chg");
        }
        const Revision base_rev = snap.GetRevision();
        pending_changes_.emplace(change_id, PendingChangeEntry{
                                                .change_id = change_id,
                                                .workspace_id = ws->id,
                                                .base_revision = base_rev,
                                                .base_tree_hash = snap.Vfs().TreeHash(),
                                                .change = std::move(change),
                                                .options = opts,
                                                .ok = preview_res->ok,
                                                .applied = false,
                                            });

        const size_t budget = EffectiveBudget(*args_res, default_budget_bytes_);
        return ToolCallResult::Ok(
            BuildBoundedPreviewJson(change_id, ws->id, base_rev, *preview_res, budget));
      });

  // 14. refactor_apply (two-phase transactional commit)
  add_builtin(
      ToolSpec{
          .name = "refactor_apply",
          .description =
              "Commit a previously previewed ok==true change_id atomically into the workspace's "
              "AnalysisHost, returning the new revision. Rejects invalid, already-applied, "
              "failed (ok==false), or stale change_ids without mutating the workspace.",
          .input_schema_json =
              R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","properties":{"workspace_id":{"type":"string"},"change_id":{"type":"string"}},"required":["workspace_id","change_id"],"additionalProperties":false})",
          .output_schema_json =
              R"({"type":"object","properties":{"change_id":{"type":"string"},"workspace_id":{"type":"string"},"applied":{"type":"boolean"},"previous_revision":{"type":"integer"},"revision":{"type":"integer"},"files_modified":{"type":"array","items":{"type":"string"}},"total_edits_applied":{"type":"integer"}},"required":["change_id","workspace_id","applied","previous_revision","revision","files_modified","total_edits_applied"]})",
          .read_only = false,
          .supports_async_task = false,
      },
      [this](std::string_view args_json, WorkspaceContext& /*ctx*/,
             const CancellationToken& cancel) -> ToolCallResult {
        const auto args_res = ParseJson(args_json);
        if (!args_res.has_value() || !args_res->IsObject()) {
          return ToolCallResult::Error("E_INVALID_OPTION", "arguments must be a JSON object");
        }
        const std::string_view ws_id = args_res->GetString("workspace_id").value_or("");
        const std::string change_id(args_res->GetString("change_id").value_or(""));

        WorkspaceEntry* ws = FindWorkspace(ws_id);
        if (ws == nullptr) {
          return ToolCallResult::Error("E_WORKSPACE_NOT_FOUND",
                                       sv::Format("unknown workspace_id '{}'", ws_id));
        }
        const auto ch_it = pending_changes_.find(change_id);
        if (ch_it == pending_changes_.end() || ch_it->second.workspace_id != ws->id) {
          return ToolCallResult::Error(
              "E_CHANGE_NOT_FOUND",
              sv::Format("unknown change_id '{}' for workspace '{}'", change_id, ws->id));
        }
        PendingChangeEntry& pending = ch_it->second;
        if (pending.applied) {
          return ToolCallResult::Error("E_CHANGE_ALREADY_APPLIED",
                                       sv::Format("change_id '{}' was already applied", change_id));
        }
        if (!pending.ok) {
          return ToolCallResult::Error(
              "E_CHANGE_PREVIEW_FAILED",
              sv::Format("change_id '{}' failed preview validation (ok==false) and cannot be "
                         "applied",
                         change_id));
        }

        const query::AnalysisSnapshot cur_snap = ws->host->Snapshot();
        const Revision prev_rev = cur_snap.GetRevision();
        if (prev_rev != pending.base_revision ||
            cur_snap.Vfs().TreeHash() != pending.base_tree_hash) {
          return ToolCallResult::Error(
              "E_CHANGE_STALE",
              sv::Format("change_id '{}' is stale (previewed at revision {}, workspace is now at "
                         "revision {})",
                         change_id, pending.base_revision, prev_rev));
        }

        const auto recheck = pending.change.Preview(cur_snap.Vfs(), pending.options, cancel);
        if (!recheck.has_value()) {
          return ToolCallResult::Error(ErrorCodeName(recheck.error().code),
                                       recheck.error().message);
        }
        if (!recheck->ok) {
          return ToolCallResult::Error(
              "E_CHANGE_PREVIEW_FAILED",
              sv::Format("change_id '{}' failed re-verification before commit", change_id));
        }

        std::vector<query::FileDelta> deltas;
        std::vector<std::string> modified_paths;
        uint32_t total_edits = 0;
        for (const refactor::FileChangePreview& fc : recheck->files) {
          total_edits += fc.applied_edits;
          if (fc.updated_content == fc.original_content) {
            continue;
          }
          Durability dur = Durability::kLow;
          if (const auto existing = cur_snap.Vfs().GetEntry(fc.path); existing.has_value()) {
            dur = existing->durability;
          }
          deltas.push_back(query::FileDelta{
              .path = fc.path,
              .content = fc.updated_content,
              .durability = dur,
          });
          modified_paths.push_back(fc.path);
        }

        const Revision new_rev = deltas.empty() ? prev_rev : ws->host->ApplyChange(deltas);
        pending.applied = true;

        std::string files_json = "[";
        for (size_t i = 0; i < modified_paths.size(); ++i) {
          if (i > 0) {
            files_json.push_back(',');
          }
          files_json.append(EscapeJson(modified_paths[i]));
        }
        files_json.push_back(']');

        return ToolCallResult::Ok(sv::Format(
            R"({"change_id":{},"workspace_id":{},"applied":true,"previous_revision":{},"revision":{},"files_modified":{},"total_edits_applied":{}})",
            EscapeJson(change_id), EscapeJson(ws->id), prev_rev, new_rev, files_json, total_edits));
      });

  // 15. plugins_list
  add_builtin(
      ToolSpec{
          .name = "plugins_list",
          .description =
              "List all registered 6-SPI plugins in PluginRegistry in deterministic sorted id "
              "order, optionally filtered by capability.",
          .input_schema_json =
              R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","properties":{"capability":{"type":"string","enum":["frontend","overlay_schema","pass","backend","sidecar","projection"]}},"additionalProperties":false})",
          .output_schema_json =
              R"({"type":"object","properties":{"count":{"type":"integer"},"plugins":{"type":"array"}},"required":["count","plugins"]})",
          .read_only = true,
          .supports_async_task = false,
      },
      [this](std::string_view args_json, WorkspaceContext& /*ctx*/,
             const CancellationToken& /*cancel*/) -> ToolCallResult {
        const auto args_res = ParseJson(args_json);
        if (!args_res.has_value() || !args_res->IsObject()) {
          return ToolCallResult::Error("E_INVALID_OPTION", "arguments must be a JSON object");
        }
        std::vector<const plugin::PluginDescriptor*> list;
        if (const auto cap_str = args_res->GetString("capability");
            cap_str.has_value() && !cap_str->empty()) {
          const auto cap = ParseCapabilityFilter(*cap_str);
          if (!cap.has_value()) {
            return ToolCallResult::Error("E_INVALID_OPTION",
                                         sv::Format("unknown capability filter '{}'", *cap_str));
          }
          list = plugins_.FindByCapability(*cap);
        } else {
          list = plugins_.ListPlugins();
        }

        auto str_array_json = [](const std::vector<std::string>& items) {
          std::string out = "[";
          for (size_t i = 0; i < items.size(); ++i) {
            if (i > 0) {
              out.push_back(',');
            }
            out.append(EscapeJson(items[i]));
          }
          out.push_back(']');
          return out;
        };

        auto caps_json = [](uint32_t mask) {
          static constexpr std::array<plugin::PluginCapability, 6> kAllCaps = {
              plugin::PluginCapability::kFrontend, plugin::PluginCapability::kOverlaySchema,
              plugin::PluginCapability::kPass,     plugin::PluginCapability::kBackend,
              plugin::PluginCapability::kSidecar,  plugin::PluginCapability::kProjection,
          };
          std::string out = "[";
          bool first = true;
          for (const plugin::PluginCapability c : kAllCaps) {
            if (plugin::HasCapability(mask, c)) {
              if (!first) {
                out.push_back(',');
              }
              first = false;
              out.append(EscapeJson(plugin::PluginCapabilityName(c)));
            }
          }
          out.push_back(']');
          return out;
        };

        std::string out = sv::Format(R"({"count":{},"plugins":[)", list.size());
        for (size_t i = 0; i < list.size(); ++i) {
          const plugin::PluginDescriptor* desc = list[i];
          if (desc == nullptr) {
            continue;
          }
          if (i > 0) {
            out.push_back(',');
          }
          out.append(sv::Format(
              R"({"id":{},"name":{},"version":{},"abi_version":{},"is_builtin":{},"capabilities":{},"extensions":{},"overlay_schemas":{},"mcp_tools":{}})",
              EscapeJson(desc->manifest.id), EscapeJson(desc->manifest.name),
              EscapeJson(desc->manifest.version), desc->manifest.abi_version, desc->is_builtin,
              caps_json(desc->manifest.capabilities), str_array_json(desc->manifest.extensions),
              str_array_json(desc->manifest.overlay_schemas),
              str_array_json(desc->manifest.mcp_tools)));
        }
        out.append("]}");
        return ToolCallResult::Ok(std::move(out));
      });
}

std::optional<std::string> McpServer::HandleLine(std::string_view json_rpc_line) {
  if (IsBlankLine(json_rpc_line)) {
    return std::nullopt;
  }

  const auto parsed = ParseJson(json_rpc_line);
  if (!parsed.has_value()) {
    return MakeJsonRpcError("null", kJsonRpcParseError, parsed.error().message);
  }
  if (!parsed->IsObject()) {
    return MakeJsonRpcError("null", kJsonRpcInvalidRequest,
                            "JSON-RPC message must be a JSON object");
  }

  const JsonValue& req = *parsed;
  const JsonValue* id_val = req.Find("id");
  const bool is_notification = (id_val == nullptr);
  const std::string id_json = is_notification ? std::string{"null"} : id_val->ToJson();

  const auto method_opt = req.GetString("method");
  if (!method_opt.has_value() || method_opt->empty()) {
    if (is_notification) {
      return std::nullopt;
    }
    return MakeJsonRpcError(id_json, kJsonRpcInvalidRequest, "missing required string 'method'");
  }
  const std::string_view method = *method_opt;
  const JsonValue* params = req.Find("params");

  // --- Notifications ---
  if (method == "notifications/initialized" || method == "initialized") {
    initialized_ = true;
    if (is_notification) {
      return std::nullopt;
    }
    return MakeJsonRpcResult(id_json, "{}");
  }

  if (method == "notifications/cancelled") {
    if (params != nullptr && params->IsObject()) {
      const std::string reason(params->GetString("reason").value_or("cancelled by client"));
      if (const auto tid = params->GetString("taskId"); tid.has_value() && !tid->empty()) {
        (void)tasks_.CancelTask(*tid, reason);
      }
      if (const JsonValue* req_id = params->Find("requestId"); req_id != nullptr) {
        if (req_id->IsString() && !req_id->str_val.empty()) {
          (void)tasks_.CancelTask(req_id->str_val, reason);
        } else if (req_id->IsIntLike()) {
          (void)tasks_.CancelTask(req_id->ToJson(), reason);
        }
      }
    }
    if (is_notification) {
      return std::nullopt;
    }
    return MakeJsonRpcResult(id_json, "{}");
  }

  // --- Standard MCP Lifecycle ---
  if (method == "initialize") {
    initialized_ = true;
    const std::string res = sv::Format(
        R"({"protocolVersion":{},"serverInfo":{"name":{},"version":{}},"capabilities":{"tools":{},"experimental":{"io.modelcontextprotocol/tasks":{}}}})",
        EscapeJson(kProtocolVersion), EscapeJson(kServerName), EscapeJson(kServerVersion));
    return MakeJsonRpcResult(id_json, res);
  }

  if (method == "ping") {
    return MakeJsonRpcResult(id_json, "{}");
  }

  // --- Deterministic Sorted Tool Discovery ---
  if (method == "tools/list") {
    std::string out = R"({"tools":[)";
    bool first = true;
    for (const auto& [name, entry] : tools_) {
      if (!first) {
        out.push_back(',');
      }
      first = false;
      out.append("{\"name\":");
      out.append(EscapeJson(entry.spec.name));
      out.append(",\"description\":");
      out.append(EscapeJson(entry.spec.description));
      out.append(",\"inputSchema\":");
      out.append(entry.spec.input_schema_json);
      out.append(",\"outputSchema\":");
      out.append(entry.spec.output_schema_json);
      out.append(R"(,"annotations":{"readOnlyHint":)");
      out.append(entry.spec.read_only ? "true" : "false");
      out.append("}}");
    }
    out.append("]}");
    return MakeJsonRpcResult(id_json, out);
  }

  // --- Tool Invocation ---
  if (method == "tools/call") {
    if (params == nullptr || !params->IsObject()) {
      return MakeJsonRpcError(id_json, kJsonRpcInvalidParams,
                              "tools/call requires a 'params' JSON object");
    }
    const auto tool_name_opt = params->GetString("name");
    if (!tool_name_opt.has_value() || tool_name_opt->empty()) {
      return MakeJsonRpcError(id_json, kJsonRpcInvalidParams,
                              "tools/call requires non-empty string 'params.name'");
    }
    const auto tool_it = tools_.find(*tool_name_opt);
    if (tool_it == tools_.end()) {
      return MakeJsonRpcError(id_json, kJsonRpcInvalidParams,
                              sv::Format("unknown tool '{}'", *tool_name_opt));
    }

    JsonValue empty_args;
    empty_args.kind = JsonValue::Kind::kObject;
    const JsonValue* args_ptr = params->Find("arguments");
    if (args_ptr == nullptr) {
      args_ptr = &empty_args;
    } else if (!args_ptr->IsObject()) {
      return MakeJsonRpcError(id_json, kJsonRpcInvalidParams,
                              "tools/call 'params.arguments' must be a JSON object");
    }

    const RegisteredTool& reg = tool_it->second;
    if (const auto missing = CheckRequiredFromSchema(reg.spec.input_schema_json, *args_ptr);
        missing.has_value()) {
      return MakeJsonRpcError(id_json, kJsonRpcInvalidParams, *missing);
    }

    // Polymorphic required-argument checks for built-ins accepting one-of targets.
    if (reg.is_builtin) {
      if (reg.spec.name == "design_fanin_cone" || reg.spec.name == "design_fanout_cone" ||
          reg.spec.name == "overlay_explain") {
        const bool has_eid = args_ptr->GetUint("entity_id").has_value();
        const auto path_opt = args_ptr->GetString("path");
        const bool has_path = path_opt.has_value() && !path_opt->empty();
        if (!has_eid && !has_path) {
          return MakeJsonRpcError(
              id_json, kJsonRpcInvalidParams,
              sv::Format("tool '{}' requires either 'entity_id' or 'path'", reg.spec.name));
        }
      } else if (reg.spec.name == "refactor_preview") {
        const bool has_edits = args_ptr->Find("edits") != nullptr;
        const auto from_lint = args_ptr->GetString("from_lint_file");
        const bool has_lint = from_lint.has_value() && !from_lint->empty();
        if (!has_edits && !has_lint) {
          return MakeJsonRpcError(
              id_json, kJsonRpcInvalidParams,
              "tool 'refactor_preview' requires either 'edits' or 'from_lint_file'");
        }
      }
    }

    // Build WorkspaceContext with architectural read-only snapshot enforcement.
    WorkspaceContext ctx;
    ctx.read_only = reg.spec.read_only;
    ctx.plugins = &plugins_;
    ctx.mutable_plugins = reg.spec.read_only ? nullptr : &plugins_;
    ctx.default_budget_bytes = default_budget_bytes_;

    std::string target_ws_id;
    if (const auto explicit_ws = args_ptr->GetString("workspace_id");
        explicit_ws.has_value() && !explicit_ws->empty()) {
      target_ws_id = std::string(*explicit_ws);
    } else if (!reg.is_builtin) {
      target_ws_id = ResolveDefaultWorkspaceId();
    }

    std::optional<query::AnalysisSnapshot> pinned_snapshot;
    if (!target_ws_id.empty()) {
      if (WorkspaceEntry* ws = FindWorkspace(target_ws_id); ws != nullptr) {
        ctx.workspace_id = ws->id;
        pinned_snapshot.emplace(ws->host->Snapshot());
        ctx.snapshot = &*pinned_snapshot;
        if (!reg.spec.read_only) {
          ctx.host = ws->host.get();
        }
      }
    }

    // Support 2026-07-28 MCP Task upgrade when `params.task` is provided on async-capable tools.
    const JsonValue* task_param = params->Find("task");
    std::optional<std::string> active_task_id;
    CancellationToken cancel_token = CancellationToken::None();
    if (task_param != nullptr && task_param->IsObject() && reg.spec.supports_async_task) {
      const uint32_t ttl_ms = static_cast<uint32_t>(task_param->GetUint("ttl").value_or(300000u));
      const uint32_t poll_ms =
          static_cast<uint32_t>(task_param->GetUint("pollInterval").value_or(500u));
      auto [tid, tok] = tasks_.CreateTask(reg.spec.name, ttl_ms, poll_ms);
      active_task_id = std::move(tid);
      cancel_token = std::move(tok);
    }

    const std::string args_serialized = args_ptr->ToJson();
    ToolCallResult call_res = reg.handler(args_serialized, ctx, cancel_token);

    if (active_task_id.has_value()) {
      if (call_res.is_error) {
        (void)tasks_.FailTask(*active_task_id, call_res.text_summary.empty()
                                                   ? call_res.structured_json
                                                   : call_res.text_summary);
      } else {
        (void)tasks_.CompleteTask(*active_task_id, call_res.structured_json);
      }
      call_res.task_id = std::move(active_task_id);
    }

    if (is_notification) {
      return std::nullopt;
    }
    return MakeJsonRpcResult(id_json, SerializeToolCallResult(call_res, tasks_));
  }

  // --- 2026-07-28 `io.modelcontextprotocol/tasks` ---
  if (method == "tasks/get") {
    if (params == nullptr || !params->IsObject()) {
      return MakeJsonRpcError(id_json, kJsonRpcInvalidParams,
                              "tasks/get requires a 'params' object with 'taskId'");
    }
    const auto tid = params->GetString("taskId");
    if (!tid.has_value() || tid->empty()) {
      return MakeJsonRpcError(id_json, kJsonRpcInvalidParams,
                              "tasks/get requires non-empty string 'params.taskId'");
    }
    const auto rec = tasks_.GetTask(*tid);
    if (!rec.has_value()) {
      return MakeJsonRpcError(id_json, kJsonRpcInvalidParams,
                              sv::Format("unknown taskId '{}'", *tid));
    }
    return MakeJsonRpcResult(id_json, TaskStore::DumpTaskJson(*rec));
  }

  if (method == "tasks/cancel") {
    if (params == nullptr || !params->IsObject()) {
      return MakeJsonRpcError(id_json, kJsonRpcInvalidParams,
                              "tasks/cancel requires a 'params' object with 'taskId'");
    }
    const auto tid = params->GetString("taskId");
    if (!tid.has_value() || tid->empty()) {
      return MakeJsonRpcError(id_json, kJsonRpcInvalidParams,
                              "tasks/cancel requires non-empty string 'params.taskId'");
    }
    if (!tasks_.GetTask(*tid).has_value()) {
      return MakeJsonRpcError(id_json, kJsonRpcInvalidParams,
                              sv::Format("unknown taskId '{}'", *tid));
    }
    const std::string reason(params->GetString("reason").value_or("cancelled by client"));
    (void)tasks_.CancelTask(*tid, reason);
    const auto updated = tasks_.GetTask(*tid);
    if (!updated.has_value()) {
      return MakeJsonRpcError(id_json, kJsonRpcInvalidParams,
                              sv::Format("unknown taskId '{}'", *tid));
    }
    return MakeJsonRpcResult(id_json, TaskStore::DumpTaskJson(*updated));
  }

  if (method == "tasks/list") {
    const std::vector<TaskRecord> list = tasks_.ListTasks();
    std::string out = R"({"tasks":[)";
    for (size_t i = 0; i < list.size(); ++i) {
      if (i > 0) {
        out.push_back(',');
      }
      out.append(TaskStore::DumpTaskJson(list[i]));
    }
    out.append("]}");
    return MakeJsonRpcResult(id_json, out);
  }

  if (is_notification) {
    return std::nullopt;
  }
  return MakeJsonRpcError(id_json, kJsonRpcMethodNotFound,
                          sv::Format("unknown JSON-RPC method '{}'", method));
}

int McpServer::RunStdio(std::istream& in, std::ostream& out) {
  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (IsBlankLine(line)) {
      continue;
    }
    const std::optional<std::string> reply = HandleLine(line);
    if (reply.has_value()) {
      out << *reply << '\n';
      out.flush();
    }
  }
  return 0;
}

}  // namespace sv::mcp
