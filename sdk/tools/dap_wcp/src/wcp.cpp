#include "sv/dap_wcp/wcp.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sv/base/error.hpp"
#include "sv/base/format.hpp"
#include "sv/base/ids.hpp"
#include "sv/spine/canonical_path.hpp"
#include "sv/spine/design_graph.hpp"
#include "sv/views/ui_bridge.hpp"

namespace sv::dap_wcp {

namespace {

constexpr uint32_t kMaxJsonDepth = 64u;

void AppendEscapedJsonString(std::string& out, std::string_view s) {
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
}

void AppendStringArray(std::string& out, const std::vector<std::string>& items) {
  out.push_back('[');
  for (size_t i = 0; i < items.size(); ++i) {
    if (i > 0) {
      out.push_back(',');
    }
    AppendEscapedJsonString(out, items[i]);
  }
  out.push_back(']');
}

std::string MakeErrorJson(std::string_view command, std::string_view code, std::string_view message,
                          const std::vector<std::string>& missing = {}) {
  std::string out;
  out.reserve(128u + message.size());
  out.append(R"({"type":"error","ok":false)");
  if (!command.empty()) {
    out.append(R"(,"command":)");
    AppendEscapedJsonString(out, command);
  }
  out.append(R"(,"error":)");
  AppendEscapedJsonString(out, code);
  out.append(R"(,"message":)");
  AppendEscapedJsonString(out, message);
  if (!missing.empty()) {
    out.append(R"(,"missing":)");
    AppendStringArray(out, missing);
  }
  out.push_back('}');
  return out;
}

views::AnnotationSeverity ParseSeverity(std::string_view s) noexcept {
  if (s == "warning") {
    return views::AnnotationSeverity::kWarning;
  }
  if (s == "error") {
    return views::AnnotationSeverity::kError;
  }
  return views::AnnotationSeverity::kInfo;
}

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

  [[nodiscard]] std::optional<std::string> GetString(std::string_view key) const {
    const JsonValue* v = Find(key);
    if (v == nullptr || v->kind != Kind::kString) {
      return std::nullopt;
    }
    return v->str_val;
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
    for (const JsonValue& elem : v->arr_val) {
      if (elem.kind != Kind::kString) {
        return std::nullopt;
      }
      out.push_back(elem.str_val);
    }
    return out;
  }
};

class JsonParser {
 public:
  explicit JsonParser(std::string_view input) noexcept : s_(input) {}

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
    double dval = 0.0;
    const auto res = std::from_chars(token.data(), token.data() + token.size(), dval);
    if (res.ec != std::errc{}) {
      return Fail("JSON number out of range");
    }
    v.kind = JsonValue::Kind::kDouble;
    v.double_val = dval;
    return v;
  }

  std::string_view s_;
  size_t pos_ = 0;
};

const JsonValue* PayloadObject(const JsonValue* root) noexcept {
  if (root == nullptr) {
    return nullptr;
  }
  if (const JsonValue* args = root->Find("arguments");
      args != nullptr && args->kind == JsonValue::Kind::kObject) {
    return args;
  }
  if (const JsonValue* params = root->Find("params");
      params != nullptr && params->kind == JsonValue::Kind::kObject) {
    return params;
  }
  return root;
}

std::optional<std::vector<std::string>> ReadStrArrayField(const JsonValue& root,
                                                          const JsonValue& payload,
                                                          std::string_view primary,
                                                          std::string_view alt1 = {},
                                                          std::string_view alt2 = {}) {
  for (const std::string_view key : {primary, alt1, alt2}) {
    if (key.empty()) {
      continue;
    }
    if (auto v = root.GetStringArray(key); v.has_value()) {
      return v;
    }
    if (&payload != &root) {
      if (auto v = payload.GetStringArray(key); v.has_value()) {
        return v;
      }
    }
  }
  return std::nullopt;
}

std::optional<uint64_t> ReadUintField(const JsonValue& root, const JsonValue& payload,
                                      std::string_view primary, std::string_view alt1 = {},
                                      std::string_view alt2 = {}) noexcept {
  for (const std::string_view key : {primary, alt1, alt2}) {
    if (key.empty()) {
      continue;
    }
    if (auto v = root.GetUint(key); v.has_value()) {
      return v;
    }
    if (&payload != &root) {
      if (auto v = payload.GetUint(key); v.has_value()) {
        return v;
      }
    }
  }
  return std::nullopt;
}

std::optional<std::string> ReadStrField(const JsonValue& root, const JsonValue& payload,
                                        std::string_view primary, std::string_view alt1 = {}) {
  for (const std::string_view key : {primary, alt1}) {
    if (key.empty()) {
      continue;
    }
    if (auto v = root.GetString(key); v.has_value()) {
      return v;
    }
    if (&payload != &root) {
      if (auto v = payload.GetString(key); v.has_value()) {
        return v;
      }
    }
  }
  return std::nullopt;
}

}  // namespace

WcpServer::WcpServer(views::UiBridge& bridge, const spine::DesignGraph* graph) noexcept
    : bridge_(bridge), graph_(graph) {}

std::string WcpServer::HandleMessage(std::string_view json) {
  JsonParser parser(json);
  auto parsed = parser.Parse();
  if (!parsed.has_value()) {
    return MakeErrorJson({}, "parse_error", parsed.error().message);
  }
  const JsonValue& root = *parsed;
  if (root.kind != JsonValue::Kind::kObject) {
    return MakeErrorJson({}, "invalid_request", "WCP message must be a JSON object");
  }

  std::string cmd;
  if (auto c = root.GetString("command"); c.has_value()) {
    cmd = std::move(*c);
  } else if (auto t = root.GetString("type"); t.has_value()) {
    cmd = std::move(*t);
  } else {
    return MakeErrorJson({}, "invalid_request", "WCP message missing 'command' or 'type' field");
  }

  const JsonValue& payload = *PayloadObject(&root);

  if (cmd == "greeting") {
    return R"({"type":"greeting","version":"0","server":"svlang-sdk","commands":["greeting","get_item_list","add_variables","remove_items","set_cursor","focus_time","highlight_cone","add_annotation","get_state"]})";
  }

  if (cmd == "get_item_list") {
    const views::UiState st = bridge_.Snapshot();
    std::string out;
    out.reserve(128u);
    out.append(R"({"type":"response","command":"get_item_list","ok":true,"ids":)");
    AppendStringArray(out, st.watched_signals);
    out.append(R"(,"items":)");
    AppendStringArray(out, st.watched_signals);
    out.append(R"(,"revision":)");
    out.append(std::to_string(st.revision));
    out.push_back('}');
    return out;
  }

  if (cmd == "add_variables") {
    auto vars = ReadStrArrayField(root, payload, "variables", "signals", "items");
    if (!vars.has_value()) {
      return MakeErrorJson(cmd, "invalid_params",
                           "add_variables requires string array 'variables'");
    }
    std::vector<std::string> validated;
    validated.reserve(vars->size());
    std::vector<std::string> missing;
    if (graph_ != nullptr) {
      for (const std::string& raw : *vars) {
        const auto eid = graph_->FindByPath(raw);
        if (!eid.has_value()) {
          missing.push_back(raw);
          continue;
        }
        const spine::EntityRecord* rec = graph_->GetEntity(*eid);
        if (rec == nullptr) {
          missing.push_back(raw);
          continue;
        }
        validated.emplace_back(rec->path.Str());
      }
      if (!missing.empty()) {
        return MakeErrorJson(cmd, "variable_not_found",
                             "one or more variables were not found in DesignGraph", missing);
      }
    } else {
      validated = std::move(*vars);
    }

    const views::UiState st = bridge_.Apply(views::CmdAddSignals{.signals = validated});
    std::string out;
    out.reserve(128u);
    out.append(R"({"type":"response","command":"add_variables","ok":true,"ids":)");
    AppendStringArray(out, validated);
    out.append(R"(,"watched_signals":)");
    AppendStringArray(out, st.watched_signals);
    out.append(R"(,"revision":)");
    out.append(std::to_string(st.revision));
    out.push_back('}');
    return out;
  }

  if (cmd == "remove_items") {
    auto items = ReadStrArrayField(root, payload, "items", "variables", "signals");
    if (!items.has_value()) {
      items = ReadStrArrayField(root, payload, "ids");
    }
    if (!items.has_value()) {
      return MakeErrorJson(cmd, "invalid_params", "remove_items requires string array 'items'");
    }
    std::vector<std::string> expanded;
    expanded.reserve(items->size() * 2u);
    for (const std::string& raw : *items) {
      expanded.push_back(raw);
      const spine::CanonicalPath canonical = spine::CanonicalPath::Parse(raw);
      const std::string canon_str(canonical.Str());
      if (canon_str != raw) {
        expanded.push_back(canon_str);
      }
    }

    const views::UiState st = bridge_.Apply(views::CmdRemoveSignals{.signals = expanded});
    std::string out;
    out.reserve(128u);
    out.append(R"({"type":"response","command":"remove_items","ok":true,"removed":)");
    AppendStringArray(out, *items);
    out.append(R"(,"remaining":)");
    AppendStringArray(out, st.watched_signals);
    out.append(R"(,"revision":)");
    out.append(std::to_string(st.revision));
    out.push_back('}');
    return out;
  }

  if (cmd == "set_cursor") {
    const auto ts = ReadUintField(root, payload, "timestamp", "time", "cursor_primary");
    if (!ts.has_value()) {
      return MakeErrorJson(cmd, "invalid_params",
                           "set_cursor requires unsigned integer 'timestamp'");
    }
    const views::UiState prev = bridge_.Snapshot();
    const uint64_t next_start = std::min(prev.viewport.t_start, *ts);
    const uint64_t next_end = std::max(prev.viewport.t_end, *ts);
    const views::UiState st = bridge_.Apply(views::CmdFocusTime{
        .t_start = next_start,
        .t_end = next_end,
        .cursor_primary = ts,
        .cursor_secondary = prev.viewport.cursor_secondary,
    });
    std::string out;
    out.reserve(128u);
    out.append(R"({"type":"response","command":"set_cursor","ok":true,"timestamp":)");
    out.append(std::to_string(*ts));
    out.append(R"(,"revision":)");
    out.append(std::to_string(st.revision));
    out.push_back('}');
    return out;
  }

  if (cmd == "focus_time") {
    const auto t_start = ReadUintField(root, payload, "t_start", "start");
    const auto t_end = ReadUintField(root, payload, "t_end", "end");
    if (!t_start.has_value() || !t_end.has_value()) {
      return MakeErrorJson(cmd, "invalid_params", "focus_time requires 't_start' and 't_end'");
    }
    const auto cursor_primary = ReadUintField(root, payload, "cursor_primary", "timestamp");
    const auto cursor_secondary = ReadUintField(root, payload, "cursor_secondary");
    const views::UiState st = bridge_.Apply(views::CmdFocusTime{
        .t_start = *t_start,
        .t_end = *t_end,
        .cursor_primary = cursor_primary,
        .cursor_secondary = cursor_secondary,
    });
    std::string out;
    out.reserve(128u);
    out.append(R"({"type":"response","command":"focus_time","ok":true,"t_start":)");
    out.append(std::to_string(st.viewport.t_start));
    out.append(R"(,"t_end":)");
    out.append(std::to_string(st.viewport.t_end));
    out.append(R"(,"revision":)");
    out.append(std::to_string(st.revision));
    out.push_back('}');
    return out;
  }

  if (cmd == "highlight_cone") {
    const auto sigs = ReadStrArrayField(root, payload, "signals", "variables", "items");
    if (!sigs.has_value()) {
      return MakeErrorJson(cmd, "invalid_params", "highlight_cone requires string array 'signals'");
    }
    const views::UiState st = bridge_.Apply(views::CmdHighlightCone{.signals = *sigs});
    std::string out;
    out.reserve(128u);
    out.append(R"({"type":"response","command":"highlight_cone","ok":true,"signals":)");
    AppendStringArray(out, st.highlighted_cone);
    out.append(R"(,"revision":)");
    out.append(std::to_string(st.revision));
    out.push_back('}');
    return out;
  }

  if (cmd == "add_annotation") {
    const auto time = ReadUintField(root, payload, "time", "timestamp");
    const auto label = ReadStrField(root, payload, "label", "message");
    if (!time.has_value() || !label.has_value()) {
      return MakeErrorJson(cmd, "invalid_params", "add_annotation requires 'time' and 'label'");
    }
    const auto sig_path = ReadStrField(root, payload, "signal_path", "signal");
    const auto sev_str = ReadStrField(root, payload, "severity");
    const views::AnnotationSeverity sev =
        sev_str.has_value() ? ParseSeverity(*sev_str) : views::AnnotationSeverity::kInfo;
    const views::UiState st = bridge_.Apply(views::CmdAddAnnotation{
        .time = *time,
        .signal_path = sig_path,
        .label = *label,
        .severity = sev,
    });
    const uint64_t ann_id = st.annotations.empty() ? 0u : st.annotations.back().id;
    std::string out;
    out.reserve(128u);
    out.append(R"({"type":"response","command":"add_annotation","ok":true,"id":)");
    out.append(std::to_string(ann_id));
    out.append(R"(,"revision":)");
    out.append(std::to_string(st.revision));
    out.push_back('}');
    return out;
  }

  if (cmd == "get_state") {
    return bridge_.Snapshot().ToJson();
  }

  return MakeErrorJson(cmd, "unknown_command", sv::Format("unsupported WCP command '{}'", cmd));
}

}  // namespace sv::dap_wcp
