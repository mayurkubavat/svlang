#include "sv/views/ui_bridge.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "sv/base/error.hpp"
#include "sv/base/format.hpp"

namespace sv::views {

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

void AppendOptString(std::string& out, const std::optional<std::string>& opt) {
  if (opt.has_value()) {
    AppendEscapedJsonString(out, *opt);
  } else {
    out.append("null");
  }
}

void AppendOptU64(std::string& out, const std::optional<uint64_t>& opt) {
  if (opt.has_value()) {
    out.append(std::to_string(*opt));
  } else {
    out.append("null");
  }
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

void AppendDecisionOptions(std::string& out, const std::vector<DecisionOption>& options) {
  out.push_back('[');
  for (size_t i = 0; i < options.size(); ++i) {
    if (i > 0) {
      out.push_back(',');
    }
    const DecisionOption& opt = options[i];
    out.append(R"({"id":)");
    AppendEscapedJsonString(out, opt.id);
    out.append(R"(,"label":)");
    AppendEscapedJsonString(out, opt.label);
    out.append(R"(,"description":)");
    AppendEscapedJsonString(out, opt.description);
    out.push_back('}');
  }
  out.push_back(']');
}

AnnotationSeverity ParseSeverity(std::string_view s) noexcept {
  if (s == "warning") {
    return AnnotationSeverity::kWarning;
  }
  if (s == "error") {
    return AnnotationSeverity::kError;
  }
  return AnnotationSeverity::kInfo;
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

  [[nodiscard]] std::vector<std::string> GetStringArray(std::string_view key) const {
    std::vector<std::string> out;
    const JsonValue* v = Find(key);
    if (v == nullptr || v->kind != Kind::kArray) {
      return out;
    }
    out.reserve(v->arr_val.size());
    for (const JsonValue& elem : v->arr_val) {
      if (elem.kind == Kind::kString) {
        out.push_back(elem.str_val);
      }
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

}  // namespace

std::string_view AnnotationSeverityName(AnnotationSeverity sev) noexcept {
  switch (sev) {
    case AnnotationSeverity::kInfo:
      return "info";
    case AnnotationSeverity::kWarning:
      return "warning";
    case AnnotationSeverity::kError:
      return "error";
  }
  return "info";
}

std::string_view DecisionStateKindName(DecisionStateKind kind) noexcept {
  switch (kind) {
    case DecisionStateKind::kPending:
      return "pending";
    case DecisionStateKind::kResolved:
      return "resolved";
    case DecisionStateKind::kDismissed:
      return "dismissed";
  }
  return "pending";
}

std::string UiState::ToJson() const {
  std::string out;
  out.reserve(512u);
  out.append(R"({"schema":)");
  AppendEscapedJsonString(out, kSchema);
  out.append(R"(,"revision":)");
  out.append(std::to_string(revision));
  out.append(R"(,"active_panel":)");
  AppendEscapedJsonString(out, active_panel);
  out.append(R"(,"session_id":)");
  AppendOptString(out, session_id);

  out.append(R"(,"viewport":{"t_start":)");
  out.append(std::to_string(viewport.t_start));
  out.append(R"(,"t_end":)");
  out.append(std::to_string(viewport.t_end));
  out.append(R"(,"cursor_primary":)");
  AppendOptU64(out, viewport.cursor_primary);
  out.append(R"(,"cursor_secondary":)");
  AppendOptU64(out, viewport.cursor_secondary);
  out.push_back('}');

  out.append(R"(,"watched_signals":)");
  AppendStringArray(out, watched_signals);
  out.append(R"(,"highlighted_cone":)");
  AppendStringArray(out, highlighted_cone);
  out.append(R"(,"selected_scope":)");
  AppendOptString(out, selected_scope);

  out.append(R"(,"annotations":[)");
  for (size_t i = 0; i < annotations.size(); ++i) {
    if (i > 0) {
      out.push_back(',');
    }
    const UiAnnotation& ann = annotations[i];
    out.append(R"({"id":)");
    out.append(std::to_string(ann.id));
    out.append(R"(,"time":)");
    out.append(std::to_string(ann.time));
    out.append(R"(,"signal_path":)");
    AppendOptString(out, ann.signal_path);
    out.append(R"(,"label":)");
    AppendEscapedJsonString(out, ann.label);
    out.append(R"(,"severity":)");
    AppendEscapedJsonString(out, AnnotationSeverityName(ann.severity));
    out.push_back('}');
  }
  out.push_back(']');

  out.append(R"(,"decisions":[)");
  for (size_t i = 0; i < decisions.size(); ++i) {
    if (i > 0) {
      out.push_back(',');
    }
    const UiDecision& dec = decisions[i];
    out.append(R"({"id":)");
    out.append(std::to_string(dec.id));
    out.append(R"(,"title":)");
    AppendEscapedJsonString(out, dec.title);
    out.append(R"(,"summary":)");
    AppendEscapedJsonString(out, dec.summary);
    out.append(R"(,"options":)");
    AppendDecisionOptions(out, dec.options);
    out.append(R"(,"status":{"state":)");
    AppendEscapedJsonString(out, DecisionStateKindName(dec.state));
    if (dec.state == DecisionStateKind::kResolved) {
      out.append(R"(,"option_id":)");
      AppendOptString(out, dec.resolved_option_id);
      out.append(R"(,"note":)");
      AppendOptString(out, dec.resolved_note);
    }
    out.append("}}");
  }
  out.append("]}");
  return out;
}

Result<UiState> UiState::FromJson(std::string_view json) {
  JsonParser parser(json);
  SV_ASSIGN_OR_RETURN(JsonValue root, parser.Parse());
  if (root.kind != JsonValue::Kind::kObject) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "UiState root must be a JSON object"));
  }

  UiState st;
  st.revision = root.GetUint("revision").value_or(0u);
  if (auto panel = root.GetString("active_panel"); panel.has_value()) {
    st.active_panel = std::move(*panel);
  }
  st.session_id = root.GetString("session_id");

  if (const JsonValue* vp = root.Find("viewport");
      vp != nullptr && vp->kind == JsonValue::Kind::kObject) {
    st.viewport.t_start = vp->GetUint("t_start").value_or(0u);
    st.viewport.t_end = vp->GetUint("t_end").value_or(100u);
    st.viewport.cursor_primary = vp->GetUint("cursor_primary");
    st.viewport.cursor_secondary = vp->GetUint("cursor_secondary");
  }

  st.watched_signals = root.GetStringArray("watched_signals");
  st.highlighted_cone = root.GetStringArray("highlighted_cone");
  st.selected_scope = root.GetString("selected_scope");

  if (const JsonValue* anns = root.Find("annotations");
      anns != nullptr && anns->kind == JsonValue::Kind::kArray) {
    for (const JsonValue& elem : anns->arr_val) {
      if (elem.kind != JsonValue::Kind::kObject) {
        continue;
      }
      UiAnnotation ann;
      ann.id = elem.GetUint("id").value_or(0u);
      ann.time = elem.GetUint("time").value_or(0u);
      ann.signal_path = elem.GetString("signal_path");
      ann.label = elem.GetString("label").value_or("");
      ann.severity = ParseSeverity(elem.GetString("severity").value_or("info"));
      st.annotations.push_back(std::move(ann));
    }
  }

  if (const JsonValue* decs = root.Find("decisions");
      decs != nullptr && decs->kind == JsonValue::Kind::kArray) {
    for (const JsonValue& elem : decs->arr_val) {
      if (elem.kind != JsonValue::Kind::kObject) {
        continue;
      }
      UiDecision dec;
      dec.id = elem.GetUint("id").value_or(0u);
      dec.title = elem.GetString("title").value_or("");
      dec.summary = elem.GetString("summary").value_or("");
      if (const JsonValue* opts = elem.Find("options");
          opts != nullptr && opts->kind == JsonValue::Kind::kArray) {
        for (const JsonValue& oe : opts->arr_val) {
          if (oe.kind != JsonValue::Kind::kObject) {
            continue;
          }
          dec.options.push_back(DecisionOption{
              .id = oe.GetString("id").value_or(""),
              .label = oe.GetString("label").value_or(""),
              .description = oe.GetString("description").value_or(""),
          });
        }
      }
      if (const JsonValue* status = elem.Find("status");
          status != nullptr && status->kind == JsonValue::Kind::kObject) {
        const std::string kind = status->GetString("state").value_or("pending");
        if (kind == "resolved") {
          dec.state = DecisionStateKind::kResolved;
          dec.resolved_option_id = status->GetString("option_id");
          dec.resolved_note = status->GetString("note");
        } else if (kind == "dismissed") {
          dec.state = DecisionStateKind::kDismissed;
        }
      }
      st.decisions.push_back(std::move(dec));
    }
  }

  return st;
}

std::string UiCommandToJson(const UiCommand& cmd) {
  std::string out;
  out.reserve(128u);
  out.push_back('{');
  std::visit(
      [&](const auto& c) {
        using T = std::decay_t<decltype(c)>;
        if constexpr (std::is_same_v<T, CmdSetPanel>) {
          out.append(R"("action":"set_panel","panel":)");
          AppendEscapedJsonString(out, c.panel);
        } else if constexpr (std::is_same_v<T, CmdFocusTime>) {
          out.append(R"("action":"focus_time","t_start":)");
          out.append(std::to_string(c.t_start));
          out.append(R"(,"t_end":)");
          out.append(std::to_string(c.t_end));
          out.append(R"(,"cursor_primary":)");
          AppendOptU64(out, c.cursor_primary);
          out.append(R"(,"cursor_secondary":)");
          AppendOptU64(out, c.cursor_secondary);
        } else if constexpr (std::is_same_v<T, CmdAddSignals>) {
          out.append(R"("action":"add_signals","signals":)");
          AppendStringArray(out, c.signals);
        } else if constexpr (std::is_same_v<T, CmdRemoveSignals>) {
          out.append(R"("action":"remove_signals","signals":)");
          AppendStringArray(out, c.signals);
        } else if constexpr (std::is_same_v<T, CmdSetWatchedSignals>) {
          out.append(R"("action":"set_watched_signals","signals":)");
          AppendStringArray(out, c.signals);
        } else if constexpr (std::is_same_v<T, CmdHighlightCone>) {
          out.append(R"("action":"highlight_cone","signals":)");
          AppendStringArray(out, c.signals);
        } else if constexpr (std::is_same_v<T, CmdSelectScope>) {
          out.append(R"("action":"select_scope","scope":)");
          AppendEscapedJsonString(out, c.scope);
        } else if constexpr (std::is_same_v<T, CmdAddAnnotation>) {
          out.append(R"("action":"add_annotation","time":)");
          out.append(std::to_string(c.time));
          out.append(R"(,"signal_path":)");
          AppendOptString(out, c.signal_path);
          out.append(R"(,"label":)");
          AppendEscapedJsonString(out, c.label);
          out.append(R"(,"severity":)");
          AppendEscapedJsonString(out, AnnotationSeverityName(c.severity));
        } else if constexpr (std::is_same_v<T, CmdClearAnnotations>) {
          out.append(R"("action":"clear_annotations")");
        } else if constexpr (std::is_same_v<T, CmdProposeDecision>) {
          out.append(R"("action":"propose_decision","title":)");
          AppendEscapedJsonString(out, c.title);
          out.append(R"(,"summary":)");
          AppendEscapedJsonString(out, c.summary);
          out.append(R"(,"options":)");
          AppendDecisionOptions(out, c.options);
        } else if constexpr (std::is_same_v<T, CmdResolveDecision>) {
          out.append(R"("action":"resolve_decision","decision_id":)");
          out.append(std::to_string(c.decision_id));
          out.append(R"(,"option_id":)");
          AppendEscapedJsonString(out, c.option_id);
          out.append(R"(,"note":)");
          AppendOptString(out, c.note);
        } else if constexpr (std::is_same_v<T, CmdDismissDecision>) {
          out.append(R"("action":"dismiss_decision","decision_id":)");
          out.append(std::to_string(c.decision_id));
        }
      },
      cmd);
  out.push_back('}');
  return out;
}

Result<UiCommand> UiCommandFromJson(std::string_view json) {
  JsonParser parser(json);
  SV_ASSIGN_OR_RETURN(JsonValue root, parser.Parse());
  if (root.kind != JsonValue::Kind::kObject) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "UiCommand root must be a JSON object"));
  }
  const auto action = root.GetString("action");
  if (!action.has_value()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "UiCommand missing string field 'action'"));
  }

  if (*action == "set_panel") {
    return UiCommand{CmdSetPanel{.panel = root.GetString("panel").value_or("waveform")}};
  }
  if (*action == "focus_time") {
    return UiCommand{CmdFocusTime{
        .t_start = root.GetUint("t_start").value_or(0u),
        .t_end = root.GetUint("t_end").value_or(100u),
        .cursor_primary = root.GetUint("cursor_primary"),
        .cursor_secondary = root.GetUint("cursor_secondary"),
    }};
  }
  if (*action == "add_signals") {
    return UiCommand{CmdAddSignals{.signals = root.GetStringArray("signals")}};
  }
  if (*action == "remove_signals") {
    return UiCommand{CmdRemoveSignals{.signals = root.GetStringArray("signals")}};
  }
  if (*action == "set_watched_signals") {
    return UiCommand{CmdSetWatchedSignals{.signals = root.GetStringArray("signals")}};
  }
  if (*action == "highlight_cone") {
    return UiCommand{CmdHighlightCone{.signals = root.GetStringArray("signals")}};
  }
  if (*action == "select_scope") {
    return UiCommand{CmdSelectScope{.scope = root.GetString("scope").value_or("")}};
  }
  if (*action == "add_annotation") {
    return UiCommand{CmdAddAnnotation{
        .time = root.GetUint("time").value_or(0u),
        .signal_path = root.GetString("signal_path"),
        .label = root.GetString("label").value_or(""),
        .severity = ParseSeverity(root.GetString("severity").value_or("info")),
    }};
  }
  if (*action == "clear_annotations") {
    return UiCommand{CmdClearAnnotations{}};
  }
  if (*action == "propose_decision") {
    CmdProposeDecision c;
    c.title = root.GetString("title").value_or("");
    c.summary = root.GetString("summary").value_or("");
    if (const JsonValue* opts = root.Find("options");
        opts != nullptr && opts->kind == JsonValue::Kind::kArray) {
      for (const JsonValue& oe : opts->arr_val) {
        if (oe.kind != JsonValue::Kind::kObject) {
          continue;
        }
        c.options.push_back(DecisionOption{
            .id = oe.GetString("id").value_or(""),
            .label = oe.GetString("label").value_or(""),
            .description = oe.GetString("description").value_or(""),
        });
      }
    }
    return UiCommand{std::move(c)};
  }
  if (*action == "resolve_decision") {
    return UiCommand{CmdResolveDecision{
        .decision_id = root.GetUint("decision_id").value_or(0u),
        .option_id = root.GetString("option_id").value_or(""),
        .note = root.GetString("note"),
    }};
  }
  if (*action == "dismiss_decision") {
    return UiCommand{CmdDismissDecision{
        .decision_id = root.GetUint("decision_id").value_or(0u),
    }};
  }
  return std::unexpected(
      Error::Make(ErrorCode::kInvalidOption, sv::Format("unknown UiCommand action '{}'", *action)));
}

HeadlessUiBridge::HeadlessUiBridge(std::optional<std::string> session_id) {
  state_.session_id = std::move(session_id);
}

void HeadlessUiBridge::BindSession(std::optional<std::string> session_id) {
  std::scoped_lock lock(mu_);
  state_.session_id = std::move(session_id);
  ++state_.revision;
}

void HeadlessUiBridge::SyncFrom(UiState state) {
  std::scoped_lock lock(mu_);
  for (const UiAnnotation& ann : state.annotations) {
    next_annotation_id_ = std::max(next_annotation_id_, ann.id);
  }
  for (const UiDecision& dec : state.decisions) {
    next_decision_id_ = std::max(next_decision_id_, dec.id);
  }
  state_ = std::move(state);
}

UiState HeadlessUiBridge::Snapshot() const {
  std::scoped_lock lock(mu_);
  return state_;
}

UiState HeadlessUiBridge::Apply(const UiCommand& cmd) {
  std::scoped_lock lock(mu_);
  std::visit(
      [&](const auto& c) {
        using T = std::decay_t<decltype(c)>;
        if constexpr (std::is_same_v<T, CmdSetPanel>) {
          state_.active_panel = c.panel;
        } else if constexpr (std::is_same_v<T, CmdFocusTime>) {
          state_.viewport = UiViewport{
              .t_start = c.t_start,
              .t_end = std::max(c.t_start, c.t_end),
              .cursor_primary = c.cursor_primary,
              .cursor_secondary = c.cursor_secondary,
          };
        } else if constexpr (std::is_same_v<T, CmdAddSignals>) {
          for (const std::string& p : c.signals) {
            if (std::ranges::find(state_.watched_signals, p) == state_.watched_signals.end()) {
              state_.watched_signals.push_back(p);
            }
          }
        } else if constexpr (std::is_same_v<T, CmdRemoveSignals>) {
          std::erase_if(state_.watched_signals, [&](const std::string& existing) {
            return std::ranges::find(c.signals, existing) != c.signals.end();
          });
        } else if constexpr (std::is_same_v<T, CmdSetWatchedSignals>) {
          state_.watched_signals.clear();
          for (const std::string& p : c.signals) {
            if (std::ranges::find(state_.watched_signals, p) == state_.watched_signals.end()) {
              state_.watched_signals.push_back(p);
            }
          }
        } else if constexpr (std::is_same_v<T, CmdHighlightCone>) {
          state_.highlighted_cone = c.signals;
        } else if constexpr (std::is_same_v<T, CmdSelectScope>) {
          state_.selected_scope = c.scope;
        } else if constexpr (std::is_same_v<T, CmdAddAnnotation>) {
          ++next_annotation_id_;
          state_.annotations.push_back(UiAnnotation{
              .id = next_annotation_id_,
              .time = c.time,
              .signal_path = c.signal_path,
              .label = c.label,
              .severity = c.severity,
          });
        } else if constexpr (std::is_same_v<T, CmdClearAnnotations>) {
          state_.annotations.clear();
        } else if constexpr (std::is_same_v<T, CmdProposeDecision>) {
          ++next_decision_id_;
          state_.decisions.push_back(UiDecision{
              .id = next_decision_id_,
              .title = c.title,
              .summary = c.summary,
              .options = c.options,
              .state = DecisionStateKind::kPending,
              .resolved_option_id = std::nullopt,
              .resolved_note = std::nullopt,
          });
        } else if constexpr (std::is_same_v<T, CmdResolveDecision>) {
          for (UiDecision& dec : state_.decisions) {
            if (dec.id == c.decision_id) {
              dec.state = DecisionStateKind::kResolved;
              dec.resolved_option_id = c.option_id;
              dec.resolved_note = c.note;
              break;
            }
          }
        } else if constexpr (std::is_same_v<T, CmdDismissDecision>) {
          for (UiDecision& dec : state_.decisions) {
            if (dec.id == c.decision_id) {
              dec.state = DecisionStateKind::kDismissed;
              break;
            }
          }
        }
      },
      cmd);

  ++state_.revision;
  return state_;
}

}  // namespace sv::views
