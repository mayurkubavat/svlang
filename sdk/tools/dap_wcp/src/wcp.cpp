/// @file
/// @brief Waveform Control Protocol (WCP) live UI bridge server.
///
/// Invariant: validates signal paths against `DesignGraph` and parses requests via
/// `sv::base::ParseJson`.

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
#include "sv/base/json.hpp"
#include "sv/spine/canonical_path.hpp"
#include "sv/spine/design_graph.hpp"
#include "sv/views/ui_bridge.hpp"

namespace sv::dap_wcp {

namespace {

using sv::base::JsonValue;

void AppendEscapedJsonString(std::string& out, std::string_view s) {
  sv::base::AppendEscapedJson(out, s);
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
    if (auto v = root.GetStringCopy(key); v.has_value()) {
      return v;
    }
    if (&payload != &root) {
      if (auto v = payload.GetStringCopy(key); v.has_value()) {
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
  auto parsed = sv::base::ParseJson(json);
  if (!parsed.has_value()) {
    return MakeErrorJson({}, "parse_error", parsed.error().message);
  }
  const JsonValue& root = *parsed;
  if (root.kind != JsonValue::Kind::kObject) {
    return MakeErrorJson({}, "invalid_request", "WCP message must be a JSON object");
  }

  std::string cmd;
  if (auto c = root.GetString("command"); c.has_value()) {
    cmd = std::string(*c);
  } else if (auto t = root.GetString("type"); t.has_value()) {
    cmd = std::string(*t);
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
