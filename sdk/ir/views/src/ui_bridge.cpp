/// @file
/// @brief Thread-safe `HeadlessUiBridge` and RFC 8259 JSON serialization for `UiState` and
/// `UiCommand`.
///
/// Invariant: uses Layer-0 `sv::base::ParseJson` and `sv::base::AppendEscapedJson`.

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
#include "sv/base/json.hpp"

namespace sv::views {

namespace {

using sv::base::JsonValue;

void AppendEscapedJsonString(std::string& out, std::string_view s) {
  sv::base::AppendEscapedJson(out, s);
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

std::vector<std::string> ReadStringArrayLossy(const JsonValue& obj, std::string_view key) {
  std::vector<std::string> out;
  const JsonValue* v = obj.Find(key);
  if (v == nullptr || v->kind != JsonValue::Kind::kArray) {
    return out;
  }
  out.reserve(v->arr_val.size());
  for (const JsonValue& elem : v->arr_val) {
    if (elem.kind == JsonValue::Kind::kString) {
      out.push_back(elem.str_val);
    }
  }
  return out;
}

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
  SV_ASSIGN_OR_RETURN(JsonValue root, sv::base::ParseJson(json));
  if (root.kind != JsonValue::Kind::kObject) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "UiState root must be a JSON object"));
  }

  UiState st;
  st.revision = root.GetUint("revision").value_or(0u);
  if (auto panel = root.GetStringCopy("active_panel"); panel.has_value()) {
    st.active_panel = std::move(*panel);
  }
  st.session_id = root.GetStringCopy("session_id");

  if (const JsonValue* vp = root.Find("viewport");
      vp != nullptr && vp->kind == JsonValue::Kind::kObject) {
    st.viewport.t_start = vp->GetUint("t_start").value_or(0u);
    st.viewport.t_end = vp->GetUint("t_end").value_or(100u);
    st.viewport.cursor_primary = vp->GetUint("cursor_primary");
    st.viewport.cursor_secondary = vp->GetUint("cursor_secondary");
  }

  st.watched_signals = ReadStringArrayLossy(root, "watched_signals");
  st.highlighted_cone = ReadStringArrayLossy(root, "highlighted_cone");
  st.selected_scope = root.GetStringCopy("selected_scope");

  if (const JsonValue* anns = root.Find("annotations");
      anns != nullptr && anns->kind == JsonValue::Kind::kArray) {
    for (const JsonValue& elem : anns->arr_val) {
      if (elem.kind != JsonValue::Kind::kObject) {
        continue;
      }
      UiAnnotation ann;
      ann.id = elem.GetUint("id").value_or(0u);
      ann.time = elem.GetUint("time").value_or(0u);
      ann.signal_path = elem.GetStringCopy("signal_path");
      ann.label = elem.GetStringCopy("label").value_or("");
      ann.severity = ParseSeverity(elem.GetStringCopy("severity").value_or("info"));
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
      dec.title = elem.GetStringCopy("title").value_or("");
      dec.summary = elem.GetStringCopy("summary").value_or("");
      if (const JsonValue* opts = elem.Find("options");
          opts != nullptr && opts->kind == JsonValue::Kind::kArray) {
        for (const JsonValue& oe : opts->arr_val) {
          if (oe.kind != JsonValue::Kind::kObject) {
            continue;
          }
          dec.options.push_back(DecisionOption{
              .id = oe.GetStringCopy("id").value_or(""),
              .label = oe.GetStringCopy("label").value_or(""),
              .description = oe.GetStringCopy("description").value_or(""),
          });
        }
      }
      if (const JsonValue* status = elem.Find("status");
          status != nullptr && status->kind == JsonValue::Kind::kObject) {
        const std::string_view kind = status->GetString("state").value_or("pending");
        if (kind == "resolved") {
          dec.state = DecisionStateKind::kResolved;
          dec.resolved_option_id = status->GetStringCopy("option_id");
          dec.resolved_note = status->GetStringCopy("note");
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
  SV_ASSIGN_OR_RETURN(JsonValue root, sv::base::ParseJson(json));
  if (root.kind != JsonValue::Kind::kObject) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "UiCommand root must be a JSON object"));
  }
  const auto action = root.GetStringCopy("action");
  if (!action.has_value()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "UiCommand missing string field 'action'"));
  }

  if (*action == "set_panel") {
    return UiCommand{CmdSetPanel{.panel = root.GetStringCopy("panel").value_or("waveform")}};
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
    return UiCommand{CmdAddSignals{.signals = ReadStringArrayLossy(root, "signals")}};
  }
  if (*action == "remove_signals") {
    return UiCommand{CmdRemoveSignals{.signals = ReadStringArrayLossy(root, "signals")}};
  }
  if (*action == "set_watched_signals") {
    return UiCommand{CmdSetWatchedSignals{.signals = ReadStringArrayLossy(root, "signals")}};
  }
  if (*action == "highlight_cone") {
    return UiCommand{CmdHighlightCone{.signals = ReadStringArrayLossy(root, "signals")}};
  }
  if (*action == "select_scope") {
    return UiCommand{CmdSelectScope{.scope = root.GetStringCopy("scope").value_or("")}};
  }
  if (*action == "add_annotation") {
    return UiCommand{CmdAddAnnotation{
        .time = root.GetUint("time").value_or(0u),
        .signal_path = root.GetStringCopy("signal_path"),
        .label = root.GetStringCopy("label").value_or(""),
        .severity = ParseSeverity(root.GetStringCopy("severity").value_or("info")),
    }};
  }
  if (*action == "clear_annotations") {
    return UiCommand{CmdClearAnnotations{}};
  }
  if (*action == "propose_decision") {
    CmdProposeDecision c;
    c.title = root.GetStringCopy("title").value_or("");
    c.summary = root.GetStringCopy("summary").value_or("");
    if (const JsonValue* opts = root.Find("options");
        opts != nullptr && opts->kind == JsonValue::Kind::kArray) {
      for (const JsonValue& oe : opts->arr_val) {
        if (oe.kind != JsonValue::Kind::kObject) {
          continue;
        }
        c.options.push_back(DecisionOption{
            .id = oe.GetStringCopy("id").value_or(""),
            .label = oe.GetStringCopy("label").value_or(""),
            .description = oe.GetStringCopy("description").value_or(""),
        });
      }
    }
    return UiCommand{std::move(c)};
  }
  if (*action == "resolve_decision") {
    return UiCommand{CmdResolveDecision{
        .decision_id = root.GetUint("decision_id").value_or(0u),
        .option_id = root.GetStringCopy("option_id").value_or(""),
        .note = root.GetStringCopy("note"),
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
