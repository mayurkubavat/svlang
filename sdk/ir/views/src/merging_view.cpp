#include "sv/views/merging_view.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "sv/base/cancel.hpp"
#include "sv/base/error.hpp"
#include "sv/base/format.hpp"
#include "sv/base/ids.hpp"
#include "sv/db/svdb.hpp"
#include "sv/spine/canonical_path.hpp"
#include "sv/spine/design_graph.hpp"
#include "sv/views/ui_bridge.hpp"

namespace sv::views {

namespace {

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

std::string SerializeMergedEntity(const MergedEntityView& view) {
  std::string out;
  out.reserve(160u);
  out.append(R"({"id":)");
  out.append(std::to_string(view.id.raw));
  out.append(R"(,"path":)");
  AppendEscapedJsonString(out, view.path);
  out.append(R"(,"kind":)");
  AppendEscapedJsonString(out, view.kind);
  out.append(R"(,"width":)");
  out.append(std::to_string(view.width));
  out.append(R"(,"power_domain":)");
  AppendOptString(out, view.power_domain);
  out.append(R"(,"live_value":)");
  AppendOptString(out, view.live_value);
  out.append(R"(,"live_driver":)");
  if (view.live_driver.has_value()) {
    out.append(std::to_string(view.live_driver->raw));
  } else {
    out.append("null");
  }
  out.append(R"(,"highlighted":)");
  out.append(view.highlighted ? "true" : "false");
  out.append(R"(,"overlay_schemas":[)");
  for (size_t i = 0; i < view.overlay_schemas.size(); ++i) {
    if (i > 0) {
      out.push_back(',');
    }
    AppendEscapedJsonString(out, view.overlay_schemas[i]);
  }
  out.append("]}");
  return out;
}

size_t EnvelopeOverheadBytes(size_t total_matched, size_t max_cursor) {
  const std::string cursor_str = std::to_string(max_cursor);
  const size_t worst_cursor_len = std::max<size_t>(cursor_str.size(), 4u);  // "null" vs digits
  std::string sample;
  sample.append(R"({"items":[],"total_matched":)");
  sample.append(std::to_string(total_matched));
  sample.append(R"(,"next_cursor":)");
  sample.append(worst_cursor_len, '0');
  sample.append(R"(,"truncated_by_budget":false})");
  return sample.size();
}

}  // namespace

std::string MergedViewportPage::ToJson() const {
  std::string out;
  out.reserve(256u + (items.size() * 160u));
  out.append(R"({"items":[)");
  for (size_t i = 0; i < items.size(); ++i) {
    if (i > 0) {
      out.push_back(',');
    }
    out.append(SerializeMergedEntity(items[i]));
  }
  out.append(R"(],"total_matched":)");
  out.append(std::to_string(total_matched));
  out.append(R"(,"next_cursor":)");
  if (next_cursor.has_value()) {
    out.append(std::to_string(*next_cursor));
  } else {
    out.append("null");
  }
  out.append(R"(,"truncated_by_budget":)");
  out.append(truncated_by_budget ? "true" : "false");
  out.push_back('}');
  return out;
}

MergingViewIndex::MergingViewIndex(const spine::DesignGraph& graph) noexcept : graph_(graph) {}

void MergingViewIndex::AttachTrace(const db::CausalTrace* trace) {
  if (trace == nullptr) {
    return;
  }
  const size_t trace_idx = traces_.size();
  traces_.push_back(trace);

  std::unordered_set<EntityId> touched;
  for (size_t ev_idx = 0; ev_idx < trace->events.size(); ++ev_idx) {
    const db::CausalEvent& ev = trace->events[ev_idx];
    if (!ev.entity.IsValid()) {
      continue;
    }
    entity_events_[ev.entity].push_back(IndexedEventRef{
        .time_or_cycle = ev.time_or_cycle,
        .trace_index = trace_idx,
        .event_index = ev_idx,
    });
    touched.insert(ev.entity);
  }

  for (const EntityId eid : touched) {
    auto& refs = entity_events_[eid];
    std::ranges::sort(refs, [](const IndexedEventRef& a, const IndexedEventRef& b) {
      if (a.time_or_cycle != b.time_or_cycle) {
        return a.time_or_cycle < b.time_or_cycle;
      }
      if (a.trace_index != b.trace_index) {
        return a.trace_index < b.trace_index;
      }
      return a.event_index < b.event_index;
    });
  }
}

void MergingViewIndex::ClearTraces() noexcept {
  traces_.clear();
  entity_events_.clear();
}

std::optional<db::CausalEvent> MergingViewIndex::ResolveValueAtTime(EntityId entity,
                                                                    uint64_t time) const {
  if (!entity.IsValid()) {
    return std::nullopt;
  }
  const auto it = entity_events_.find(entity);
  if (it == entity_events_.end() || it->second.empty()) {
    return std::nullopt;
  }
  const auto& refs = it->second;
  const auto upper = std::ranges::upper_bound(
      refs, time, std::less<>{}, [](const IndexedEventRef& ref) { return ref.time_or_cycle; });
  if (upper == refs.begin()) {
    return std::nullopt;
  }
  const IndexedEventRef& chosen = *(upper - 1);
  if (chosen.trace_index >= traces_.size()) {
    return std::nullopt;
  }
  const db::CausalTrace* trace = traces_[chosen.trace_index];
  if (trace == nullptr || chosen.event_index >= trace->events.size()) {
    return std::nullopt;
  }
  return trace->events[chosen.event_index];
}

Result<MergedViewportPage> MergingViewIndex::QueryViewport(const ViewportQuery& query,
                                                           const UiState* ui,
                                                           const CancellationToken& cancel) const {
  SV_RETURN_IF_ERROR(cancel.Check("MergingViewIndex::QueryViewport"));

  // Build normalized lookup set for highlighted signals from UI state.
  std::unordered_set<std::string> highlighted_paths;
  if (ui != nullptr) {
    highlighted_paths.reserve(ui->highlighted_cone.size() * 2u);
    for (const std::string& raw_sig : ui->highlighted_cone) {
      highlighted_paths.insert(raw_sig);
      const spine::CanonicalPath canonical = spine::CanonicalPath::Parse(raw_sig);
      highlighted_paths.emplace(canonical.Str());
    }
  }

  std::optional<uint64_t> effective_time = query.at_time;
  if (!effective_time.has_value() && ui != nullptr && ui->viewport.cursor_primary.has_value()) {
    effective_time = ui->viewport.cursor_primary;
  }

  const std::string_view glob = query.path_glob.empty() ? std::string_view("**") : query.path_glob;
  const size_t total_entities = graph_.EntityCount();

  std::vector<EntityId> matched_ids;
  matched_ids.reserve(total_entities);
  for (size_t i = 0; i < total_entities; ++i) {
    if ((i & 63u) == 0u) {
      SV_RETURN_IF_ERROR(cancel.Check("MergingViewIndex::QueryViewport"));
    }
    const EntityId eid(static_cast<uint32_t>(i));
    const spine::EntityRecord* rec = graph_.GetEntity(eid);
    if (rec == nullptr) {
      continue;
    }
    if (rec->path.MatchesGlob(glob)) {
      matched_ids.push_back(eid);
    }
  }

  MergedViewportPage page;
  page.total_matched = matched_ids.size();
  if (query.cursor >= matched_ids.size()) {
    return page;
  }
  if (query.limit == 0u) {
    page.next_cursor = query.cursor;
    return page;
  }

  const size_t end_idx = std::min(matched_ids.size(), query.cursor + query.limit);
  const size_t overhead = EnvelopeOverheadBytes(page.total_matched, matched_ids.size());
  size_t used_bytes = overhead;

  for (size_t idx = query.cursor; idx < end_idx; ++idx) {
    if (((idx - query.cursor) & 31u) == 0u) {
      SV_RETURN_IF_ERROR(cancel.Check("MergingViewIndex::QueryViewport"));
    }
    const EntityId eid = matched_ids[idx];
    const spine::EntityRecord* rec = graph_.GetEntity(eid);
    if (rec == nullptr) {
      continue;
    }

    MergedEntityView view;
    view.id = rec->id;
    view.path = std::string(rec->path.Str());
    view.kind = std::string(spine::EntityKindName(rec->kind));
    view.width = rec->width;

    std::string pd = graph_.ResolvePowerDomain(rec->id);
    if (!pd.empty()) {
      view.power_domain = std::move(pd);
    }

    if (effective_time.has_value()) {
      if (auto ev = ResolveValueAtTime(rec->id, *effective_time); ev.has_value()) {
        view.live_value = std::move(ev->value);
        if (ev->driver_entity.IsValid()) {
          view.live_driver = ev->driver_entity;
        }
      }
    }

    if (!highlighted_paths.empty()) {
      view.highlighted = highlighted_paths.contains(view.path);
    }
    view.overlay_schemas = graph_.Overlays().SchemasForEntity(rec->id);

    const std::string item_json = SerializeMergedEntity(view);
    const size_t sep_bytes = page.items.empty() ? 0u : 1u;
    if (query.budget_bytes > 0u &&
        (used_bytes + sep_bytes + item_json.size()) > query.budget_bytes) {
      page.truncated_by_budget = true;
      page.next_cursor = idx;
      return page;
    }

    used_bytes += sep_bytes + item_json.size();
    page.items.push_back(std::move(view));
  }

  if (end_idx < matched_ids.size()) {
    page.next_cursor = end_idx;
  }
  return page;
}

}  // namespace sv::views
