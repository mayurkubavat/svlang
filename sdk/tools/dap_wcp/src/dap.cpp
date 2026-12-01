#include "sv/dap_wcp/dap.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sv/base/error.hpp"
#include "sv/base/format.hpp"
#include "sv/base/ids.hpp"
#include "sv/db/svdb.hpp"
#include "sv/spine/canonical_path.hpp"
#include "sv/spine/design_graph.hpp"
#include "sv/views/merging_view.hpp"
#include "sv/views/ui_bridge.hpp"

namespace sv::dap_wcp {

namespace {

constexpr uint32_t kMaxJsonDepth = 64u;
constexpr uint32_t kScopeSignalsRef = 1u;
constexpr uint32_t kScopeOverlaysRef = 2u;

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

std::string_view TrimAscii(std::string_view s) noexcept {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())) != 0) {
    s.remove_prefix(1u);
  }
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())) != 0) {
    s.remove_suffix(1u);
  }
  return s;
}

std::string MakeDapResponse(uint64_t seq, uint64_t request_seq, std::string_view command,
                            bool success, std::string_view body_json,
                            std::string_view error_message = {}) {
  std::string out;
  out.reserve(128u + body_json.size() + error_message.size());
  out.append(R"({"seq":)");
  out.append(std::to_string(seq));
  out.append(R"(,"type":"response","request_seq":)");
  out.append(std::to_string(request_seq));
  out.append(R"(,"success":)");
  out.append(success ? "true" : "false");
  out.append(R"(,"command":)");
  AppendEscapedJsonString(out, command);
  if (!success && !error_message.empty()) {
    out.append(R"(,"message":)");
    AppendEscapedJsonString(out, error_message);
  }
  if (!body_json.empty()) {
    out.append(R"(,"body":)");
    out.append(body_json);
  }
  out.push_back('}');
  return out;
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

DapServer::DapServer(const db::CausalTrace* trace, const spine::DesignGraph* graph,
                     views::UiBridge* bridge)
    : trace_(trace), graph_(graph), bridge_(bridge) {
  RebuildIndicesLocked();
}

void DapServer::AttachTrace(const db::CausalTrace* trace) {
  std::scoped_lock lock(mu_);
  trace_ = trace;
  step_index_ = 0u;
  RebuildIndicesLocked();
}

void DapServer::SetDesignGraph(const spine::DesignGraph* graph) {
  std::scoped_lock lock(mu_);
  graph_ = graph;
  RebuildIndicesLocked();
}

void DapServer::SetUiBridge(views::UiBridge* bridge) noexcept {
  std::scoped_lock lock(mu_);
  bridge_ = bridge;
}

void DapServer::AddBreakpointTime(uint64_t time) {
  std::scoped_lock lock(mu_);
  breakpoint_times_.insert(time);
}

void DapServer::ClearBreakpoints() {
  std::scoped_lock lock(mu_);
  breakpoint_times_.clear();
}

size_t DapServer::CurrentStepIndex() const noexcept {
  std::scoped_lock lock(mu_);
  return step_index_;
}

std::optional<uint64_t> DapServer::CurrentTime() const noexcept {
  std::scoped_lock lock(mu_);
  if (timeline_.empty() || step_index_ >= timeline_.size()) {
    return std::nullopt;
  }
  return timeline_[step_index_];
}

size_t DapServer::TotalSteps() const noexcept {
  std::scoped_lock lock(mu_);
  return timeline_.size();
}

bool DapServer::IsDisconnected() const noexcept {
  std::scoped_lock lock(mu_);
  return disconnected_;
}

void DapServer::RebuildIndicesLocked() {
  timeline_.clear();
  trace_entities_.clear();
  merging_index_.reset();

  if (trace_ != nullptr) {
    std::set<uint64_t> unique_times;
    std::set<uint32_t> unique_entities;
    for (const db::CausalEvent& ev : trace_->events) {
      unique_times.insert(ev.time_or_cycle);
      if (ev.entity.IsValid()) {
        unique_entities.insert(ev.entity.raw);
      }
    }
    timeline_.assign(unique_times.begin(), unique_times.end());
    trace_entities_.reserve(unique_entities.size());
    for (const uint32_t raw : unique_entities) {
      trace_entities_.emplace_back(raw);
    }
  }

  if (graph_ != nullptr) {
    merging_index_ = std::make_unique<views::MergingViewIndex>(*graph_);
    if (trace_ != nullptr) {
      merging_index_->AttachTrace(trace_);
    }
  }

  if (!timeline_.empty() && step_index_ >= timeline_.size()) {
    step_index_ = timeline_.size() - 1u;
  } else if (timeline_.empty()) {
    step_index_ = 0u;
  }
}

void DapServer::SyncUiLocked() {
  if (bridge_ == nullptr || timeline_.empty() || step_index_ >= timeline_.size()) {
    return;
  }
  const uint64_t cur_t = timeline_[step_index_];
  const views::UiState prev = bridge_->Snapshot();
  (void)bridge_->Apply(views::CmdFocusTime{
      .t_start = timeline_.front(),
      .t_end = timeline_.back(),
      .cursor_primary = cur_t,
      .cursor_secondary = prev.viewport.cursor_secondary,
  });

  // Highlight entities active at `cur_t` along with their causal drivers.
  std::vector<std::string> cone;
  if (trace_ != nullptr) {
    auto push_unique = [&](const std::string& p) {
      if (std::ranges::find(cone, p) == cone.end()) {
        cone.push_back(p);
      }
    };
    for (const db::CausalEvent& ev : trace_->events) {
      if (ev.time_or_cycle != cur_t) {
        continue;
      }
      if (ev.entity.IsValid()) {
        push_unique(FormatEntityPathLocked(ev.entity));
      }
      if (ev.driver_entity.IsValid()) {
        push_unique(FormatEntityPathLocked(ev.driver_entity));
      }
    }
  }
  (void)bridge_->Apply(views::CmdHighlightCone{.signals = std::move(cone)});
}

std::optional<db::CausalEvent> DapServer::ResolveEntityAtTimeLocked(EntityId entity,
                                                                    uint64_t time) const {
  if (merging_index_ != nullptr) {
    return merging_index_->ResolveValueAtTime(entity, time);
  }
  if (trace_ == nullptr || !entity.IsValid()) {
    return std::nullopt;
  }
  std::optional<db::CausalEvent> best;
  for (const db::CausalEvent& ev : trace_->events) {
    if (ev.entity == entity && ev.time_or_cycle <= time) {
      if (!best.has_value() || ev.time_or_cycle >= best->time_or_cycle) {
        best = ev;
      }
    }
  }
  return best;
}

std::string DapServer::FormatEntityPathLocked(EntityId entity) const {
  if (graph_ != nullptr) {
    if (const spine::EntityRecord* rec = graph_->GetEntity(entity); rec != nullptr) {
      return std::string(rec->path.Str());
    }
  }
  return sv::Format("entity#{}", entity.raw);
}

std::string DapServer::FormatEntityTypeLocked(EntityId entity) const {
  if (graph_ != nullptr) {
    if (const spine::EntityRecord* rec = graph_->GetEntity(entity); rec != nullptr) {
      std::string out(spine::EntityKindName(rec->kind));
      if (rec->width > 0u) {
        out.push_back('[');
        out.append(std::to_string(rec->width));
        out.push_back(']');
      }
      return out;
    }
  }
  return "signal";
}

std::optional<EntityId> DapServer::LookupEntityLocked(std::string_view expr) const {
  const std::string_view trimmed = TrimAscii(expr);
  if (trimmed.empty()) {
    return std::nullopt;
  }
  if (graph_ != nullptr) {
    if (auto eid = graph_->FindByPath(trimmed); eid.has_value()) {
      return eid;
    }
    const spine::CanonicalPath canon = spine::CanonicalPath::Parse(trimmed);
    if (auto eid = graph_->FindByPath(canon.Str()); eid.has_value()) {
      return eid;
    }
  }
  constexpr std::string_view kPrefix = "entity#";
  if (trimmed.starts_with(kPrefix)) {
    const std::string_view digits = trimmed.substr(kPrefix.size());
    uint32_t raw = 0u;
    const auto res = std::from_chars(digits.data(), digits.data() + digits.size(), raw);
    if (res.ec == std::errc{} && res.ptr == digits.data() + digits.size()) {
      return EntityId(raw);
    }
  }
  return std::nullopt;
}

std::string DapServer::ThreadNameLocked() const {
  if (trace_ == nullptr) {
    return "sim";
  }
  if (trace_->origin == "formal") {
    std::string out("formal:");
    out.append(trace_->name.empty() ? "witness" : trace_->name);
    return out;
  }
  if (trace_->origin == "sim" || trace_->origin.empty()) {
    return "sim";
  }
  std::string out(trace_->origin);
  if (!trace_->name.empty()) {
    out.push_back(':');
    out.append(trace_->name);
  }
  return out;
}

uint64_t DapServer::NextSeqLocked() noexcept {
  return next_seq_++;
}

std::string DapServer::HandleRequest(std::string_view json) {
  std::scoped_lock lock(mu_);

  JsonParser parser(json);
  auto parsed = parser.Parse();
  if (!parsed.has_value()) {
    return MakeDapResponse(NextSeqLocked(), 0u, "", false, {}, parsed.error().message);
  }
  const JsonValue& root = *parsed;
  if (root.kind != JsonValue::Kind::kObject) {
    return MakeDapResponse(NextSeqLocked(), 0u, "", false, {}, "DAP request must be a JSON object");
  }

  const uint64_t req_seq = root.GetUint("seq").value_or(0u);
  const auto command_opt = root.GetString("command");
  if (!command_opt.has_value()) {
    return MakeDapResponse(NextSeqLocked(), req_seq, "", false, {},
                           "DAP request missing 'command' string");
  }
  const std::string& command = *command_opt;
  const JsonValue* args = root.Find("arguments");
  if (args != nullptr && args->kind != JsonValue::Kind::kObject) {
    args = nullptr;
  }

  if (command == "initialize") {
    initialized_ = true;
    return MakeDapResponse(
        NextSeqLocked(), req_seq, command, true,
        R"({"supportsConfigurationDoneRequest":true,"supportsStepBack":true,"supportsEvaluateForHovers":true,"supportsSetVariable":false,"supportsSingleThreadExecutionRequests":true,"svsdkProtocol":"dap/1.71"})");
  }

  if (command == "launch") {
    launched_ = true;
    disconnected_ = false;
    step_index_ = 0u;
    if (args != nullptr) {
      if (const auto bp = args->GetUint("breakpointTime"); bp.has_value()) {
        breakpoint_times_.insert(*bp);
      }
      if (const auto bp2 = args->GetUint("stopTime"); bp2.has_value()) {
        breakpoint_times_.insert(*bp2);
      }
    }
    SyncUiLocked();
    std::string body;
    body.reserve(128u);
    body.append(R"({"origin":)");
    AppendEscapedJsonString(body, trace_ != nullptr ? std::string_view(trace_->origin) : "sim");
    body.append(R"(,"trace":)");
    AppendEscapedJsonString(body, trace_ != nullptr ? std::string_view(trace_->name) : "");
    body.append(R"(,"steps":)");
    body.append(std::to_string(timeline_.size()));
    body.append(R"(,"currentTime":)");
    if (!timeline_.empty()) {
      body.append(std::to_string(timeline_[step_index_]));
    } else {
      body.append("null");
    }
    body.push_back('}');
    return MakeDapResponse(NextSeqLocked(), req_seq, command, true, body);
  }

  if (command == "configurationDone") {
    configured_ = true;
    SyncUiLocked();
    return MakeDapResponse(NextSeqLocked(), req_seq, command, true, "{}");
  }

  if (command == "setBreakpoints") {
    breakpoint_times_.clear();
    if (args != nullptr) {
      if (const JsonValue* bps = args->Find("breakpoints");
          bps != nullptr && bps->kind == JsonValue::Kind::kArray) {
        for (const JsonValue& bp : bps->arr_val) {
          if (const auto t = bp.GetUint("time"); t.has_value()) {
            breakpoint_times_.insert(*t);
          } else if (const auto l = bp.GetUint("line"); l.has_value()) {
            breakpoint_times_.insert(*l);
          }
        }
      }
      if (const JsonValue* times = args->Find("times");
          times != nullptr && times->kind == JsonValue::Kind::kArray) {
        for (const JsonValue& tv : times->arr_val) {
          if (tv.kind == JsonValue::Kind::kUint) {
            breakpoint_times_.insert(tv.uint_val);
          } else if (tv.kind == JsonValue::Kind::kInt && tv.int_val >= 0) {
            breakpoint_times_.insert(static_cast<uint64_t>(tv.int_val));
          }
        }
      }
    }
    std::string body = R"({"breakpoints":[)";
    bool first = true;
    for (const uint64_t t : breakpoint_times_) {
      if (!first) {
        body.push_back(',');
      }
      first = false;
      body.append(R"({"verified":true,"time":)");
      body.append(std::to_string(t));
      body.push_back('}');
    }
    body.append("]}");
    return MakeDapResponse(NextSeqLocked(), req_seq, command, true, body);
  }

  if (command == "threads") {
    std::string body;
    body.append(R"({"threads":[{"id":1,"name":)");
    AppendEscapedJsonString(body, ThreadNameLocked());
    body.append("}]}");
    return MakeDapResponse(NextSeqLocked(), req_seq, command, true, body);
  }

  if (command == "stackTrace") {
    if (timeline_.empty()) {
      return MakeDapResponse(NextSeqLocked(), req_seq, command, true,
                             R"({"stackFrames":[],"totalFrames":0})");
    }
    const uint64_t cur_t = timeline_[step_index_];
    uint32_t line = 1u;
    uint32_t col = 1u;
    std::string src_name = (trace_ != nullptr && !trace_->name.empty()) ? trace_->name : "trace";
    std::string src_path = src_name;

    if (trace_ != nullptr && graph_ != nullptr) {
      for (const db::CausalEvent& ev : trace_->events) {
        if (ev.time_or_cycle != cur_t || !ev.entity.IsValid()) {
          continue;
        }
        const spine::EntityRecord* rec = graph_->GetEntity(ev.entity);
        if (rec != nullptr) {
          src_path = std::string(rec->path.Str());
          src_name = rec->name.empty() ? src_path : rec->name;
          if (rec->loc.IsKnown()) {
            line = rec->loc.line;
            col = rec->loc.column > 0u ? rec->loc.column : 1u;
          }
          break;
        }
      }
    }

    const bool is_formal = (trace_ != nullptr && trace_->origin == "formal");
    const std::string frame_name =
        sv::Format("{} @ {} {}", ThreadNameLocked(), is_formal ? "cycle" : "t=", cur_t);

    std::string body;
    body.reserve(256u);
    body.append(R"({"stackFrames":[{"id":)");
    body.append(std::to_string(step_index_ + 1u));
    body.append(R"(,"name":)");
    AppendEscapedJsonString(body, frame_name);
    body.append(R"(,"source":{"name":)");
    AppendEscapedJsonString(body, src_name);
    body.append(R"(,"path":)");
    AppendEscapedJsonString(body, src_path);
    body.append(R"(},"line":)");
    body.append(std::to_string(line));
    body.append(R"(,"column":)");
    body.append(std::to_string(col));
    body.append(R"(,"time":)");
    body.append(std::to_string(cur_t));
    body.append(R"(,"stepIndex":)");
    body.append(std::to_string(step_index_));
    body.append(R"(}],"totalFrames":1})");
    return MakeDapResponse(NextSeqLocked(), req_seq, command, true, body);
  }

  if (command == "scopes") {
    return MakeDapResponse(
        NextSeqLocked(), req_seq, command, true,
        R"({"scopes":[{"name":"Signals","variablesReference":1,"expensive":false},{"name":"Overlays","variablesReference":2,"expensive":false}]})");
  }

  if (command == "variables") {
    const uint64_t ref = (args != nullptr)
                             ? args->GetUint("variablesReference").value_or(kScopeSignalsRef)
                             : kScopeSignalsRef;
    std::string body;
    body.reserve(256u);
    body.append(R"({"variables":[)");
    bool first = true;

    if (ref == kScopeSignalsRef) {
      if (!timeline_.empty()) {
        const uint64_t cur_t = timeline_[step_index_];
        for (const EntityId eid : trace_entities_) {
          auto ev = ResolveEntityAtTimeLocked(eid, cur_t);
          if (!ev.has_value()) {
            continue;
          }
          if (!first) {
            body.push_back(',');
          }
          first = false;
          const std::string path = FormatEntityPathLocked(eid);
          const std::string type = FormatEntityTypeLocked(eid);
          body.append(R"({"name":)");
          AppendEscapedJsonString(body, path);
          body.append(R"(,"value":)");
          AppendEscapedJsonString(body, ev->value);
          body.append(R"(,"type":)");
          AppendEscapedJsonString(body, type);
          body.append(R"(,"variablesReference":0,"evaluateName":)");
          AppendEscapedJsonString(body, path);
          body.append(R"(,"driver":)");
          if (ev->driver_entity.IsValid()) {
            AppendEscapedJsonString(body, FormatEntityPathLocked(ev->driver_entity));
          } else {
            body.append("null");
          }
          body.push_back('}');
        }
      }
    } else if (ref == kScopeOverlaysRef) {
      if (graph_ != nullptr) {
        const size_t n = graph_->EntityCount();
        for (size_t i = 0; i < n; ++i) {
          const EntityId eid(static_cast<uint32_t>(i));
          const spine::EntityRecord* rec = graph_->GetEntity(eid);
          if (rec == nullptr) {
            continue;
          }
          const std::vector<std::string> schemas = graph_->Overlays().SchemasForEntity(eid);
          const std::string pd = graph_->ResolvePowerDomain(eid);
          if (schemas.empty() && pd.empty()) {
            continue;
          }
          if (!schemas.empty()) {
            for (const std::string& schema : schemas) {
              if (!first) {
                body.push_back(',');
              }
              first = false;
              std::string var_name(rec->path.Str());
              var_name.append(" [");
              var_name.append(schema);
              var_name.push_back(']');
              const std::string val = (schema == "upf.power_domain" && !pd.empty())
                                          ? pd
                                          : graph_->Overlays().DumpEntityOverlaysJson(eid);
              body.append(R"({"name":)");
              AppendEscapedJsonString(body, var_name);
              body.append(R"(,"value":)");
              AppendEscapedJsonString(body, val);
              body.append(R"(,"type":"overlay","variablesReference":0})");
            }
          } else {
            if (!first) {
              body.push_back(',');
            }
            first = false;
            std::string var_name(rec->path.Str());
            var_name.append(" [power_domain]");
            body.append(R"({"name":)");
            AppendEscapedJsonString(body, var_name);
            body.append(R"(,"value":)");
            AppendEscapedJsonString(body, pd);
            body.append(R"(,"type":"overlay","variablesReference":0})");
          }
        }
      }
    } else {
      return MakeDapResponse(NextSeqLocked(), req_seq, command, false, {},
                             sv::Format("unknown variablesReference {}", ref));
    }

    body.append("]}");
    return MakeDapResponse(NextSeqLocked(), req_seq, command, true, body);
  }

  if (command == "next" || command == "stepIn") {
    if (timeline_.empty()) {
      return MakeDapResponse(NextSeqLocked(), req_seq, command, true,
                             R"({"time":null,"stepIndex":0,"atEnd":true})");
    }
    if (step_index_ + 1u < timeline_.size()) {
      ++step_index_;
    }
    SyncUiLocked();
    const bool at_end = (step_index_ + 1u >= timeline_.size());
    std::string body;
    body.append(R"({"time":)");
    body.append(std::to_string(timeline_[step_index_]));
    body.append(R"(,"stepIndex":)");
    body.append(std::to_string(step_index_));
    body.append(R"(,"atEnd":)");
    body.append(at_end ? "true" : "false");
    body.push_back('}');
    return MakeDapResponse(NextSeqLocked(), req_seq, command, true, body);
  }

  if (command == "stepBack") {
    if (timeline_.empty()) {
      return MakeDapResponse(NextSeqLocked(), req_seq, command, true,
                             R"({"time":null,"stepIndex":0,"atStart":true})");
    }
    if (step_index_ > 0u) {
      --step_index_;
    }
    SyncUiLocked();
    const bool at_start = (step_index_ == 0u);
    std::string body;
    body.append(R"({"time":)");
    body.append(std::to_string(timeline_[step_index_]));
    body.append(R"(,"stepIndex":)");
    body.append(std::to_string(step_index_));
    body.append(R"(,"atStart":)");
    body.append(at_start ? "true" : "false");
    body.push_back('}');
    return MakeDapResponse(NextSeqLocked(), req_seq, command, true, body);
  }

  if (command == "continue") {
    if (timeline_.empty()) {
      return MakeDapResponse(
          NextSeqLocked(), req_seq, command, true,
          R"({"allThreadsContinued":true,"time":null,"stepIndex":0,"hitBreakpoint":false})");
    }
    std::optional<uint64_t> arg_stop_time;
    if (args != nullptr) {
      arg_stop_time = args->GetUint("stopTime");
      if (!arg_stop_time.has_value()) {
        arg_stop_time = args->GetUint("breakpointTime");
      }
      if (!arg_stop_time.has_value()) {
        arg_stop_time = args->GetUint("untilTime");
      }
    }

    bool hit_bp = false;
    size_t target = timeline_.size() - 1u;
    for (size_t i = step_index_ + 1u; i < timeline_.size(); ++i) {
      const uint64_t t = timeline_[i];
      if (breakpoint_times_.contains(t) || (arg_stop_time.has_value() && t >= *arg_stop_time)) {
        target = i;
        hit_bp = true;
        break;
      }
    }
    step_index_ = target;
    SyncUiLocked();

    std::string body;
    body.append(R"({"allThreadsContinued":true,"time":)");
    body.append(std::to_string(timeline_[step_index_]));
    body.append(R"(,"stepIndex":)");
    body.append(std::to_string(step_index_));
    body.append(R"(,"hitBreakpoint":)");
    body.append(hit_bp ? "true" : "false");
    body.push_back('}');
    return MakeDapResponse(NextSeqLocked(), req_seq, command, true, body);
  }

  if (command == "evaluate") {
    const auto expr_opt = (args != nullptr) ? args->GetString("expression") : std::nullopt;
    if (!expr_opt.has_value()) {
      return MakeDapResponse(NextSeqLocked(), req_seq, command, false, {},
                             "evaluate requires string argument 'expression'");
    }
    if (timeline_.empty()) {
      return MakeDapResponse(NextSeqLocked(), req_seq, command, false, {},
                             "no active trace loaded");
    }

    std::string_view expr = TrimAscii(*expr_opt);
    bool want_driver = false;
    if (expr.starts_with("driver(") && expr.ends_with(')')) {
      want_driver = true;
      expr.remove_prefix(7u);
      expr.remove_suffix(1u);
      expr = TrimAscii(expr);
    } else if (expr.ends_with(".driver") && expr.size() > 7u) {
      want_driver = true;
      expr.remove_suffix(7u);
      expr = TrimAscii(expr);
    }

    const auto eid_opt = LookupEntityLocked(expr);
    if (!eid_opt.has_value()) {
      return MakeDapResponse(NextSeqLocked(), req_seq, command, false, {},
                             sv::Format("signal not found: {}", expr));
    }

    const uint64_t cur_t = timeline_[step_index_];
    const auto ev = ResolveEntityAtTimeLocked(*eid_opt, cur_t);
    const std::string path = FormatEntityPathLocked(*eid_opt);
    const std::string type = FormatEntityTypeLocked(*eid_opt);

    if (!ev.has_value()) {
      return MakeDapResponse(NextSeqLocked(), req_seq, command, false, {},
                             sv::Format("no causal value for '{}' at time {}", path, cur_t));
    }

    std::optional<std::string> driver_path;
    if (ev->driver_entity.IsValid()) {
      driver_path = FormatEntityPathLocked(ev->driver_entity);
    }
    const std::string& result_str =
        want_driver ? (driver_path.has_value() ? *driver_path : std::string("none")) : ev->value;

    std::string body;
    body.reserve(256u);
    body.append(R"({"result":)");
    AppendEscapedJsonString(body, result_str);
    body.append(R"(,"value":)");
    AppendEscapedJsonString(body, ev->value);
    body.append(R"(,"type":)");
    AppendEscapedJsonString(body, type);
    body.append(R"(,"variablesReference":0,"path":)");
    AppendEscapedJsonString(body, path);
    body.append(R"(,"time":)");
    body.append(std::to_string(cur_t));
    body.append(R"(,"driver":)");
    if (driver_path.has_value()) {
      AppendEscapedJsonString(body, *driver_path);
    } else {
      body.append("null");
    }
    body.append(R"(,"note":)");
    AppendEscapedJsonString(body, ev->note);
    body.push_back('}');
    return MakeDapResponse(NextSeqLocked(), req_seq, command, true, body);
  }

  if (command == "disconnect") {
    disconnected_ = true;
    return MakeDapResponse(NextSeqLocked(), req_seq, command, true, "{}");
  }

  return MakeDapResponse(NextSeqLocked(), req_seq, command, false, {},
                         sv::Format("unsupported DAP command '{}'", command));
}

}  // namespace sv::dap_wcp
