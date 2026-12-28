/// @file
/// @brief Built-in MCP design-graph build, entity query, fanin/fanout cone, overlay, and
///        power-crossing tools.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mcp_internal.hpp"
#include "sv/base/cancel.hpp"
#include "sv/base/error.hpp"
#include "sv/base/format.hpp"
#include "sv/base/ids.hpp"
#include "sv/base/json.hpp"
#include "sv/ir_power/upf.hpp"
#include "sv/ir_rtl/lower.hpp"
#include "sv/ir_rtl/netlist.hpp"
#include "sv/mcp/server.hpp"
#include "sv/plugin/registry.hpp"
#include "sv/query/host.hpp"
#include "sv/sema/elab.hpp"
#include "sv/spine/canonical_path.hpp"
#include "sv/spine/design_graph.hpp"
#include "sv/spine/overlay.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/preprocessor.hpp"
#include "sv/syntax/source.hpp"

namespace sv::mcp {

using sv::base::EscapeJson;
using sv::base::JsonValue;
using sv::base::ParseJson;

namespace detail {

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

}  // namespace detail

void McpServer::RegisterDesignTools() {
  using namespace detail;

  // 6. design_build_graph
  AddBuiltinTool(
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
                SV_ASSIGN_OR_RETURN(syntax::PreprocessOutput pp_out, pp.PreprocessFiles(fids));
                SV_RETURN_IF_ERROR(cancel.Check("design_build_graph"));

                syntax::FeatureFlags flags{.enable_crv = true, .enable_coverage = true};
                SV_ASSIGN_OR_RETURN(const syntax::CompilationUnit unit,
                                    syntax::ParseTokens(pp_out, flags, &sm, &diags));
                // Release flat token stream before elaboration/netlist lowering to cut peak RAM.
                std::vector<syntax::Token>{}.swap(pp_out.tokens);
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
  AddBuiltinTool(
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
  AddBuiltinTool(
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
  AddBuiltinTool(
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
  AddBuiltinTool(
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
  AddBuiltinTool(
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
}

}  // namespace sv::mcp
