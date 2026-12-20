/// @file
/// @brief C ABI design graph query, overlay, power/timing/register ingestion, and multi-domain
///        validation endpoints.

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "c_api_internal.hpp"
#include "sv/base/cancel.hpp"
#include "sv/base/format.hpp"
#include "sv/base/ids.hpp"
#include "sv/base/json.hpp"
#include "sv/ir_power/upf.hpp"
#include "sv/ir_rdl/rdl.hpp"
#include "sv/ir_sdc/sdc.hpp"
#include "sv/spine/design_graph.hpp"
#include "sv/spine/overlay.hpp"

namespace {

using sv::c_api_detail::AllocCString;
using sv::c_api_detail::ClearErrorOut;
using sv::c_api_detail::Fail;
using sv::c_api_detail::MapErrorCode;

[[nodiscard]] std::string EscapeJsonString(std::string_view s) {
  return sv::base::EscapeJson(s);
}

[[nodiscard]] std::string_view TrimAsciiView(std::string_view s) noexcept {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())) != 0) {
    s.remove_prefix(1);
  }
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())) != 0) {
    s.remove_suffix(1);
  }
  return s;
}

[[nodiscard]] bool SdcTargetMatchesEntity(const sv::spine::EntityRecord& rec,
                                          std::string_view raw_target) {
  const std::string_view target = TrimAsciiView(raw_target);
  if (target.empty()) {
    return false;
  }
  if (rec.kind == sv::spine::EntityKind::kRoot) {
    return target == "/";
  }
  if (rec.name == target || rec.path.LeafName() == target) {
    return true;
  }
  if (rec.path.MatchesGlob(target)) {
    return true;
  }
  std::string norm(target);
  const bool has_slash = (norm.find('/') != std::string::npos);
  if (!has_slash && norm.find('.') != std::string::npos) {
    std::ranges::replace(norm, '.', '/');
  }
  if (!norm.empty() && norm.front() != '/') {
    if (rec.path.MatchesGlob("/" + norm)) {
      return true;
    }
    if (rec.path.MatchesGlob("/**/" + norm)) {
      return true;
    }
  }
  return false;
}

[[nodiscard]] bool GraphHasSdcTarget(const sv::spine::DesignGraph& graph, std::string_view target) {
  const size_t total = graph.EntityCount();
  for (size_t idx = 0; idx < total; ++idx) {
    const sv::spine::EntityRecord* rec = graph.GetEntity(sv::EntityId(static_cast<uint32_t>(idx)));
    if (rec != nullptr && SdcTargetMatchesEntity(*rec, target)) {
      return true;
    }
  }
  return false;
}

[[nodiscard]] bool GraphHasPowerElement(const sv::spine::DesignGraph& graph, std::string_view scope,
                                        std::string_view elem) {
  if (elem.empty() || elem == ".") {
    return true;
  }
  if (!scope.empty()) {
    if (graph.FindByPath(std::string(scope) + "/" + std::string(elem)).has_value()) {
      return true;
    }
  }
  if (graph.FindByPath(elem).has_value()) {
    return true;
  }
  const size_t total = graph.EntityCount();
  for (size_t idx = 0; idx < total; ++idx) {
    const sv::spine::EntityRecord* rec = graph.GetEntity(sv::EntityId(static_cast<uint32_t>(idx)));
    if (rec == nullptr) {
      continue;
    }
    if (rec->kind == sv::spine::EntityKind::kPowerDomain ||
        rec->kind == sv::spine::EntityKind::kPowerSwitch ||
        rec->kind == sv::spine::EntityKind::kIsolationRule) {
      continue;
    }
    if (rec->name == elem || rec->path.Str().ends_with("/" + std::string(elem))) {
      return true;
    }
  }
  return false;
}

struct MultiDomainFinding {
  std::string domain;
  std::string code;
  std::string severity;
  std::string target;
  std::string message;
};

[[nodiscard]] std::string ValidateMultiDomainJson(const svsdk_graph& handle) {
  const sv::spine::DesignGraph& g = *handle.Get();
  std::vector<MultiDomainFinding> findings;

  // 1. Power-domain crossings from unified DesignGraph.
  const std::vector<sv::spine::PowerCrossing> crossings = g.FindPowerCrossings();
  size_t unisolated_crossings = 0u;
  for (const sv::spine::PowerCrossing& cx : crossings) {
    if (!cx.has_isolation) {
      ++unisolated_crossings;
      const auto* src_rec = g.GetEntity(cx.src);
      const auto* dst_rec = g.GetEntity(cx.dst);
      const std::string_view src_path =
          (src_rec != nullptr) ? src_rec->path.Str() : std::string_view("<unknown>");
      const std::string_view dst_path =
          (dst_rec != nullptr) ? dst_rec->path.Str() : std::string_view("<unknown>");
      findings.push_back(MultiDomainFinding{
          .domain = "power",
          .code = "MD-PWR-ISO-001",
          .severity = "error",
          .target = sv::Format("{} -> {}", src_path, dst_path),
          .message = sv::Format("unisolated power-domain crossing '{}' ({}) -> '{}' ({})", src_path,
                                cx.src_domain, dst_path, cx.dst_domain),
      });
    }
  }

  // Check whether DesignGraph contains elaborated RTL hierarchy entities for element resolution.
  bool has_rtl_hierarchy = false;
  for (size_t idx = 0; idx < g.EntityCount(); ++idx) {
    const auto* rec = g.GetEntity(sv::EntityId(static_cast<uint32_t>(idx)));
    if (rec != nullptr && (rec->kind == sv::spine::EntityKind::kModule ||
                           rec->kind == sv::spine::EntityKind::kInstance)) {
      has_rtl_hierarchy = true;
      break;
    }
  }

  // 2. IEEE 1801 UPF / CPF structural & Power State Table (PST) checks.
  for (const sv::ir_power::PowerIntent& intent : handle.power_intents) {
    const std::vector<sv::ir_power::LpViolation> violations =
        sv::ir_power::ValidatePowerIntent(intent);
    for (const sv::ir_power::LpViolation& v : violations) {
      findings.push_back(MultiDomainFinding{
          .domain = "power",
          .code = v.rule_id,
          .severity =
              (v.severity == sv::ir_power::LpViolationSeverity::kError) ? "error" : "warning",
          .target = v.target,
          .message = v.message,
      });
    }
    if (has_rtl_hierarchy) {
      for (const sv::ir_power::PowerDomain& pd : intent.domains) {
        for (const std::string& el : pd.elements) {
          if (!GraphHasPowerElement(g, pd.scope, el)) {
            findings.push_back(MultiDomainFinding{
                .domain = "power",
                .code = "LP-DOM-002",
                .severity = "error",
                .target = el,
                .message = sv::Format("power domain '{}' references unknown hierarchy element '{}'",
                                      pd.name, el),
            });
          }
        }
      }
    }
  }

  // 3. SDC timing constraint target & clock reference validation.
  std::unordered_set<std::string> declared_clocks;
  for (const sv::ir_sdc::SdcConstraints& sdc : handle.sdc_constraints) {
    for (const sv::ir_sdc::SdcClock& clk : sdc.clocks) {
      if (!clk.name.empty()) {
        declared_clocks.insert(clk.name);
      }
    }
  }
  for (const sv::ir_sdc::SdcConstraints& sdc : handle.sdc_constraints) {
    const std::string& mode = sdc.mode_name;
    for (const sv::ir_sdc::SdcClock& clk : sdc.clocks) {
      for (const std::string& tgt : clk.targets) {
        if (!TrimAsciiView(tgt).empty() && !GraphHasSdcTarget(g, tgt)) {
          findings.push_back(MultiDomainFinding{
              .domain = "sdc",
              .code = "MD-SDC-TGT-001",
              .severity = "error",
              .target = tgt,
              .message = sv::Format("SDC mode '{}' clock '{}' target '{}' matches no graph entity",
                                    mode, clk.name, tgt),
          });
        }
      }
    }
    for (const sv::ir_sdc::SdcIoDelay& io : sdc.io_delays) {
      if (!io.clock_name.empty() && !declared_clocks.contains(io.clock_name)) {
        findings.push_back(MultiDomainFinding{
            .domain = "sdc",
            .code = "MD-SDC-CLK-001",
            .severity = "warning",
            .target = io.clock_name,
            .message = sv::Format("SDC mode '{}' IO delay references undeclared clock '{}'", mode,
                                  io.clock_name),
        });
      }
      for (const std::string& tgt : io.targets) {
        if (!TrimAsciiView(tgt).empty() && !GraphHasSdcTarget(g, tgt)) {
          findings.push_back(MultiDomainFinding{
              .domain = "sdc",
              .code = "MD-SDC-TGT-002",
              .severity = "error",
              .target = tgt,
              .message = sv::Format("SDC mode '{}' IO delay target '{}' matches no graph entity",
                                    mode, tgt),
          });
        }
      }
    }
    for (const sv::ir_sdc::SdcException& ex : sdc.exceptions) {
      auto check_endpoints = [&](const std::vector<std::string>& endpoints) {
        for (const std::string& ep : endpoints) {
          const std::string_view trimmed = TrimAsciiView(ep);
          if (trimmed.empty() || declared_clocks.contains(std::string(trimmed))) {
            continue;
          }
          if (!GraphHasSdcTarget(g, trimmed)) {
            findings.push_back(MultiDomainFinding{
                .domain = "sdc",
                .code = "MD-SDC-TGT-003",
                .severity = "warning",
                .target = ep,
                .message = sv::Format("SDC mode '{}' {} endpoint '{}' matches no clock or entity",
                                      mode, ex.kind, ep),
            });
          }
        }
      };
      check_endpoints(ex.from);
      check_endpoints(ex.to);
    }
  }

  // 4. SystemRDL 2.0 / IEEE 1685 IP-XACT intra-map and cross-map address overlap checks.
  struct FlatRegisterSpan {
    std::string map_name;
    std::string reg_name;
    uint64_t start = 0;
    uint64_t end = 0;
    size_t map_index = 0;
  };
  std::vector<FlatRegisterSpan> spans;
  for (size_t mi = 0; mi < handle.rdl_maps.size(); ++mi) {
    const sv::ir_rdl::RdlAddrMap& map = handle.rdl_maps[mi];
    if (auto st = sv::ir_rdl::ValidateRdlAddrMap(map); !st.has_value()) {
      findings.push_back(MultiDomainFinding{
          .domain = "rdl",
          .code = "MD-RDL-OVL-001",
          .severity = "error",
          .target = map.name,
          .message = st.error().message,
      });
    }
    for (const sv::ir_rdl::RdlRegister& reg : map.registers) {
      const uint64_t bytes =
          std::max<uint64_t>(1u, (static_cast<uint64_t>(reg.width_bits) + 7u) / 8u);
      const uint64_t start = (map.base_addr <= std::numeric_limits<uint64_t>::max() - reg.offset)
                                 ? (map.base_addr + reg.offset)
                                 : std::numeric_limits<uint64_t>::max();
      const uint64_t span = bytes - 1u;
      const uint64_t end = (start <= std::numeric_limits<uint64_t>::max() - span)
                               ? (start + span)
                               : std::numeric_limits<uint64_t>::max();
      spans.push_back(FlatRegisterSpan{
          .map_name = map.name,
          .reg_name = reg.name,
          .start = start,
          .end = end,
          .map_index = mi,
      });
    }
  }
  for (size_t i = 0; i < spans.size(); ++i) {
    for (size_t j = i + 1u; j < spans.size(); ++j) {
      if (spans[i].map_index == spans[j].map_index) {
        continue;
      }
      if (spans[i].start <= spans[j].end && spans[j].start <= spans[i].end) {
        findings.push_back(MultiDomainFinding{
            .domain = "rdl",
            .code = "MD-RDL-OVL-002",
            .severity = "error",
            .target = sv::Format("{}.{} <-> {}.{}", spans[i].map_name, spans[i].reg_name,
                                 spans[j].map_name, spans[j].reg_name),
            .message = sv::Format(
                "cross-map register address collision: '{}.{}' [{}..{}] overlaps '{}.{}' [{}..{}]",
                spans[i].map_name, spans[i].reg_name, spans[i].start, spans[i].end,
                spans[j].map_name, spans[j].reg_name, spans[j].start, spans[j].end),
        });
      }
    }
  }

  size_t error_count = 0u;
  size_t warning_count = 0u;
  for (const MultiDomainFinding& f : findings) {
    if (f.severity == "error") {
      ++error_count;
    } else {
      ++warning_count;
    }
  }

  std::string out;
  out.reserve(256 + findings.size() * 192);
  out.append("{\"ok\":");
  out.append(error_count == 0u ? "true" : "false");
  out.append(",\"error_count\":");
  out.append(std::to_string(error_count));
  out.append(",\"warning_count\":");
  out.append(std::to_string(warning_count));
  out.append(",\"power_intents_loaded\":");
  out.append(std::to_string(handle.power_intents.size()));
  out.append(",\"sdc_modes_loaded\":");
  out.append(std::to_string(handle.sdc_constraints.size()));
  out.append(",\"rdl_maps_loaded\":");
  out.append(std::to_string(handle.rdl_maps.size()));
  out.append(",\"power_crossings\":");
  out.append(std::to_string(crossings.size()));
  out.append(",\"unisolated_power_crossings\":");
  out.append(std::to_string(unisolated_crossings));
  out.append(",\"findings\":[");
  for (size_t i = 0; i < findings.size(); ++i) {
    if (i > 0) {
      out.push_back(',');
    }
    const MultiDomainFinding& f = findings[i];
    out.append("{\"domain\":");
    out.append(EscapeJsonString(f.domain));
    out.append(",\"code\":");
    out.append(EscapeJsonString(f.code));
    out.append(",\"severity\":");
    out.append(EscapeJsonString(f.severity));
    out.append(",\"target\":");
    out.append(EscapeJsonString(f.target));
    out.append(",\"message\":");
    out.append(EscapeJsonString(f.message));
    out.push_back('}');
  }
  out.append("]}");
  return out;
}

[[nodiscard]] std::string FormatPowerCrossingsJson(
    const sv::spine::DesignGraph& graph, const std::vector<sv::spine::PowerCrossing>& crossings) {
  std::string out;
  out.reserve(64 + crossings.size() * 160);
  out.append("{\"count\":");
  out.append(std::to_string(crossings.size()));
  out.append(",\"crossings\":[");
  for (size_t i = 0; i < crossings.size(); ++i) {
    if (i > 0) {
      out.push_back(',');
    }
    const sv::spine::PowerCrossing& cx = crossings[i];
    const auto* src_rec = graph.GetEntity(cx.src);
    const auto* dst_rec = graph.GetEntity(cx.dst);
    out.append("{\"src\":");
    out.append(std::to_string(cx.src.raw));
    out.append(",\"src_path\":");
    out.append(EscapeJsonString(src_rec != nullptr ? src_rec->path.Str() : std::string_view{}));
    out.append(",\"dst\":");
    out.append(std::to_string(cx.dst.raw));
    out.append(",\"dst_path\":");
    out.append(EscapeJsonString(dst_rec != nullptr ? dst_rec->path.Str() : std::string_view{}));
    out.append(",\"src_domain\":");
    out.append(EscapeJsonString(cx.src_domain));
    out.append(",\"dst_domain\":");
    out.append(EscapeJsonString(cx.dst_domain));
    out.append(",\"has_isolation\":");
    out.append(cx.has_isolation ? "true" : "false");
    out.append(",\"isolation_rule\":");
    out.append(EscapeJsonString(cx.isolation_rule));
    out.push_back('}');
  }
  out.append("]}");
  return out;
}

}  // namespace

extern "C" {

void svsdk_graph_destroy(svsdk_graph_t* graph) {
  delete graph;
}

size_t svsdk_graph_entity_count(const svsdk_graph_t* graph) {
  const auto* g = sv::c_api_detail::UnwrapGraphConst(graph);
  if (g == nullptr) {
    return 0u;
  }
  return g->EntityCount();
}

svsdk_status_t svsdk_graph_find_entity(const svsdk_graph_t* graph, const char* canonical_path,
                                       uint32_t* out_entity_id) {
  const auto* g = sv::c_api_detail::UnwrapGraphConst(graph);
  if (g == nullptr || canonical_path == nullptr || out_entity_id == nullptr) {
    return SVSDK_ERR_INVALID_ARG;
  }
  const auto found = g->FindByPath(canonical_path);
  if (!found.has_value()) {
    return SVSDK_ERR_NOT_FOUND;
  }
  *out_entity_id = found->raw;
  return SVSDK_OK;
}

svsdk_status_t svsdk_graph_export_entities_json(const svsdk_graph_t* graph, size_t max_entities,
                                                size_t budget_bytes, char** out_json,
                                                svsdk_error_t** out_err) {
  ClearErrorOut(out_err);
  if (out_json != nullptr) {
    *out_json = nullptr;
  }
  const auto* g = sv::c_api_detail::UnwrapGraphConst(graph);
  if (g == nullptr || out_json == nullptr) {
    return Fail(out_err, SVSDK_ERR_INVALID_ARG,
                "svsdk_graph_export_entities_json requires non-null graph and out_json");
  }
  const std::string json = g->ExportEntitiesJson(max_entities, budget_bytes);
  char* copy = AllocCString(json);
  if (copy == nullptr) {
    return Fail(out_err, SVSDK_ERR_INTERNAL, "failed to allocate JSON string");
  }
  *out_json = copy;
  return SVSDK_OK;
}

svsdk_status_t svsdk_graph_fanin_cone_json(const svsdk_graph_t* graph, uint32_t entity_id,
                                           uint32_t max_depth, size_t max_nodes,
                                           size_t budget_bytes, char** out_json,
                                           svsdk_error_t** out_err) {
  ClearErrorOut(out_err);
  if (out_json != nullptr) {
    *out_json = nullptr;
  }
  const auto* g = sv::c_api_detail::UnwrapGraphConst(graph);
  if (g == nullptr || out_json == nullptr) {
    return Fail(out_err, SVSDK_ERR_INVALID_ARG,
                "svsdk_graph_fanin_cone_json requires non-null graph and out_json");
  }
  const sv::EntityId id(entity_id);
  if (g->GetEntity(id) == nullptr) {
    return Fail(out_err, SVSDK_ERR_NOT_FOUND, sv::Format("unknown entity_id {}", entity_id));
  }
  auto cone = g->FaninCone(id, max_depth, max_nodes);
  if (!cone.has_value()) {
    return Fail(out_err, MapErrorCode(cone.error().code), cone.error().message);
  }
  const std::string json = g->ExportConeJson(*cone, budget_bytes);
  char* copy = AllocCString(json);
  if (copy == nullptr) {
    return Fail(out_err, SVSDK_ERR_INTERNAL, "failed to allocate JSON string");
  }
  *out_json = copy;
  return SVSDK_OK;
}

svsdk_status_t svsdk_graph_explain_overlay_json(const svsdk_graph_t* graph, uint32_t entity_id,
                                                const char* schema, const char* prop,
                                                char** out_json, svsdk_error_t** out_err) {
  ClearErrorOut(out_err);
  if (out_json != nullptr) {
    *out_json = nullptr;
  }
  const auto* g = sv::c_api_detail::UnwrapGraphConst(graph);
  if (g == nullptr || schema == nullptr || prop == nullptr || out_json == nullptr) {
    return Fail(out_err, SVSDK_ERR_INVALID_ARG,
                "svsdk_graph_explain_overlay_json requires non-null graph, schema, prop, out_json");
  }
  const sv::EntityId id(entity_id);
  if (g->GetEntity(id) == nullptr) {
    return Fail(out_err, SVSDK_ERR_NOT_FOUND, sv::Format("unknown entity_id {}", entity_id));
  }
  const sv::spine::ValueExplanation explanation =
      g->Overlays().ExplainValueSource(id, schema, prop);
  const std::string json = g->Overlays().DumpExplanationJson(explanation);
  char* copy = AllocCString(json);
  if (copy == nullptr) {
    return Fail(out_err, SVSDK_ERR_INTERNAL, "failed to allocate JSON string");
  }
  *out_json = copy;
  return SVSDK_OK;
}

svsdk_status_t svsdk_graph_apply_overlay_str(svsdk_graph_t* graph, uint32_t entity_id,
                                             const char* layer_name, const char* schema,
                                             const char* prop, const char* value,
                                             svsdk_error_t** out_err) {
  ClearErrorOut(out_err);
  if (graph == nullptr || graph->GetMutable() == nullptr || layer_name == nullptr ||
      layer_name[0] == '\0' || schema == nullptr || schema[0] == '\0' || prop == nullptr ||
      prop[0] == '\0' || value == nullptr) {
    return Fail(out_err, SVSDK_ERR_INVALID_ARG,
                "svsdk_graph_apply_overlay_str requires non-null graph, layer_name, schema, prop, "
                "value");
  }
  sv::spine::DesignGraph& g = *graph->GetMutable();
  const sv::EntityId id(entity_id);
  if (g.GetEntity(id) == nullptr) {
    return Fail(out_err, SVSDK_ERR_NOT_FOUND, sv::Format("unknown entity_id {}", entity_id));
  }

  sv::LayerId layer_id = sv::LayerId::Invalid();
  for (const sv::spine::OverlayLayer& layer : g.Overlays().Layers()) {
    if (layer.name == layer_name) {
      layer_id = layer.id;
    }
  }
  if (!layer_id.IsValid()) {
    layer_id = g.Overlays().AddLayer(layer_name, sv::spine::LayerPrecedence::kModeOverlay,
                                     "c-api://overlay");
  }
  g.Overlays().ApplyOpinion(layer_id, id, schema, prop, std::string(value));
  return SVSDK_OK;
}

svsdk_status_t svsdk_graph_power_crossings_json(const svsdk_graph_t* graph, char** out_json,
                                                svsdk_error_t** out_err) {
  ClearErrorOut(out_err);
  if (out_json != nullptr) {
    *out_json = nullptr;
  }
  const auto* g = sv::c_api_detail::UnwrapGraphConst(graph);
  if (g == nullptr || out_json == nullptr) {
    return Fail(out_err, SVSDK_ERR_INVALID_ARG,
                "svsdk_graph_power_crossings_json requires non-null graph and out_json");
  }
  const std::vector<sv::spine::PowerCrossing> crossings = g->FindPowerCrossings();
  const std::string json = FormatPowerCrossingsJson(*g, crossings);
  char* copy = AllocCString(json);
  if (copy == nullptr) {
    return Fail(out_err, SVSDK_ERR_INTERNAL, "failed to allocate JSON string");
  }
  *out_json = copy;
  return SVSDK_OK;
}

svsdk_status_t svsdk_graph_load_upf(svsdk_graph_t* graph, const char* upf_text,
                                    svsdk_error_t** out_err) {
  ClearErrorOut(out_err);
  if (graph == nullptr || graph->GetMutable() == nullptr || upf_text == nullptr) {
    return Fail(out_err, SVSDK_ERR_INVALID_ARG,
                "svsdk_graph_load_upf requires non-null graph and upf_text");
  }
  auto upf_res = sv::ir_power::ParseUpf(upf_text);
  if (!upf_res.has_value()) {
    const svsdk_status_t code =
        (upf_res.error().code == sv::ErrorCode::kCancelled) ? SVSDK_ERR_CANCELLED : SVSDK_ERR_PARSE;
    return Fail(out_err, code, upf_res.error().message);
  }
  if (auto st = graph->GetMutable()->ApplyPowerIntent(*upf_res, "c-api://upf"); !st.has_value()) {
    return Fail(out_err, MapErrorCode(st.error().code), st.error().message);
  }
  graph->power_intents.push_back(std::move(*upf_res));
  return SVSDK_OK;
}

svsdk_status_t svsdk_graph_load_cpf(svsdk_graph_t* graph, const char* cpf_text,
                                    svsdk_error_t** out_err) {
  ClearErrorOut(out_err);
  if (graph == nullptr || graph->GetMutable() == nullptr || cpf_text == nullptr) {
    return Fail(out_err, SVSDK_ERR_INVALID_ARG,
                "svsdk_graph_load_cpf requires non-null graph and cpf_text");
  }
  auto cpf_res = sv::ir_power::ParseCpf(cpf_text);
  if (!cpf_res.has_value()) {
    const svsdk_status_t code =
        (cpf_res.error().code == sv::ErrorCode::kCancelled) ? SVSDK_ERR_CANCELLED : SVSDK_ERR_PARSE;
    return Fail(out_err, code, cpf_res.error().message);
  }
  if (auto st = graph->GetMutable()->ApplyPowerIntent(*cpf_res, "c-api://cpf"); !st.has_value()) {
    return Fail(out_err, MapErrorCode(st.error().code), st.error().message);
  }
  graph->power_intents.push_back(std::move(*cpf_res));
  return SVSDK_OK;
}

svsdk_status_t svsdk_graph_load_sdc(svsdk_graph_t* graph, const char* sdc_text,
                                    const char* mode_name_or_null, svsdk_error_t** out_err) {
  ClearErrorOut(out_err);
  if (graph == nullptr || graph->GetMutable() == nullptr || sdc_text == nullptr) {
    return Fail(out_err, SVSDK_ERR_INVALID_ARG,
                "svsdk_graph_load_sdc requires non-null graph and sdc_text");
  }
  const std::string_view mode = (mode_name_or_null != nullptr && mode_name_or_null[0] != '\0')
                                    ? std::string_view(mode_name_or_null)
                                    : std::string_view("default");
  auto sdc_res = sv::ir_sdc::ParseSdc(sdc_text, mode);
  if (!sdc_res.has_value()) {
    const svsdk_status_t code =
        (sdc_res.error().code == sv::ErrorCode::kCancelled) ? SVSDK_ERR_CANCELLED : SVSDK_ERR_PARSE;
    return Fail(out_err, code, sdc_res.error().message);
  }
  if (auto st = sv::ir_sdc::ApplySdcOverlay(*graph->GetMutable(), *sdc_res, "c-api://sdc");
      !st.has_value()) {
    return Fail(out_err, MapErrorCode(st.error().code), st.error().message);
  }
  graph->sdc_constraints.push_back(std::move(*sdc_res));
  return SVSDK_OK;
}

svsdk_status_t svsdk_graph_load_rdl(svsdk_graph_t* graph, const char* rdl_text,
                                    svsdk_error_t** out_err) {
  ClearErrorOut(out_err);
  if (graph == nullptr || graph->GetMutable() == nullptr || rdl_text == nullptr) {
    return Fail(out_err, SVSDK_ERR_INVALID_ARG,
                "svsdk_graph_load_rdl requires non-null graph and rdl_text");
  }
  auto rdl_res = sv::ir_rdl::ParseSystemRdl(rdl_text);
  if (!rdl_res.has_value()) {
    const svsdk_status_t code =
        (rdl_res.error().code == sv::ErrorCode::kCancelled) ? SVSDK_ERR_CANCELLED : SVSDK_ERR_PARSE;
    return Fail(out_err, code, rdl_res.error().message);
  }
  if (auto st = sv::ir_rdl::IngestRdlToGraph(*graph->GetMutable(), *rdl_res, "c-api://rdl");
      !st.has_value()) {
    return Fail(out_err, MapErrorCode(st.error().code), st.error().message);
  }
  graph->rdl_maps.push_back(std::move(*rdl_res));
  return SVSDK_OK;
}

svsdk_status_t svsdk_graph_load_ipxact(svsdk_graph_t* graph, const char* xml_text,
                                       svsdk_error_t** out_err) {
  ClearErrorOut(out_err);
  if (graph == nullptr || graph->GetMutable() == nullptr || xml_text == nullptr) {
    return Fail(out_err, SVSDK_ERR_INVALID_ARG,
                "svsdk_graph_load_ipxact requires non-null graph and xml_text");
  }
  auto xml_res = sv::ir_rdl::ParseIpXactXml(xml_text);
  if (!xml_res.has_value()) {
    const svsdk_status_t code =
        (xml_res.error().code == sv::ErrorCode::kCancelled) ? SVSDK_ERR_CANCELLED : SVSDK_ERR_PARSE;
    return Fail(out_err, code, xml_res.error().message);
  }
  if (auto st = sv::ir_rdl::IngestRdlToGraph(*graph->GetMutable(), *xml_res, "c-api://ipxact");
      !st.has_value()) {
    return Fail(out_err, MapErrorCode(st.error().code), st.error().message);
  }
  graph->rdl_maps.push_back(std::move(*xml_res));
  return SVSDK_OK;
}

svsdk_status_t svsdk_graph_validate_multi_domain_json(const svsdk_graph_t* graph, char** out_json,
                                                      svsdk_error_t** out_err) {
  ClearErrorOut(out_err);
  if (out_json != nullptr) {
    *out_json = nullptr;
  }
  if (graph == nullptr || graph->Get() == nullptr || out_json == nullptr) {
    return Fail(out_err, SVSDK_ERR_INVALID_ARG,
                "svsdk_graph_validate_multi_domain_json requires non-null graph and out_json");
  }
  const std::string json = ValidateMultiDomainJson(*graph);
  char* copy = AllocCString(json);
  if (copy == nullptr) {
    return Fail(out_err, SVSDK_ERR_INTERNAL, "failed to allocate JSON string");
  }
  *out_json = copy;
  return SVSDK_OK;
}

}  // extern "C"
