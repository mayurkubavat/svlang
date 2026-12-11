#include "svsdk/c_api.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sv/base/cancel.hpp"
#include "sv/base/error.hpp"
#include "sv/base/format.hpp"
#include "sv/base/ids.hpp"
#include "sv/base/vfs.hpp"
#include "sv/db/svdb.hpp"
#include "sv/ir_power/upf.hpp"
#include "sv/ir_rdl/rdl.hpp"
#include "sv/ir_rtl/lower.hpp"
#include "sv/ir_rtl/netlist.hpp"
#include "sv/ir_sc/systemc.hpp"
#include "sv/ir_sdc/sdc.hpp"
#include "sv/lint/linter.hpp"
#include "sv/plugin/registry.hpp"
#include "sv/query/host.hpp"
#include "sv/refactor/atomic_change.hpp"
#include "sv/sema/elab.hpp"
#include "sv/spine/design_graph.hpp"
#include "sv/spine/overlay.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/preprocessor.hpp"
#include "sv/syntax/source.hpp"

struct svsdk_error {
  svsdk_status_t code = SVSDK_OK;
  std::string message;
};

struct svsdk_host {
  svsdk_host() = default;
  sv::query::AnalysisHost host;
};

struct svsdk_snapshot {
  sv::query::AnalysisSnapshot snapshot;
  explicit svsdk_snapshot(sv::query::AnalysisSnapshot snap) noexcept : snapshot(std::move(snap)) {}
};

struct svsdk_graph {
  std::optional<sv::spine::DesignGraph> owned;
  sv::spine::DesignGraph* ptr = nullptr;

  [[nodiscard]] const sv::spine::DesignGraph* Get() const noexcept { return ptr; }
  [[nodiscard]] sv::spine::DesignGraph* GetMutable() noexcept { return ptr; }
};

struct svsdk_change {
  sv::refactor::AtomicChange change;
  explicit svsdk_change(std::string title) : change(std::move(title)) {}
};

struct svsdk_registry {
  sv::plugin::PluginRegistry registry;
};

namespace sv::c_api_detail {

[[nodiscard]] const sv::spine::DesignGraph* UnwrapGraphConst(const svsdk_graph_t* graph) noexcept {
  if (graph == nullptr) {
    return nullptr;
  }
  return graph->Get();
}

void SetErrorOut(svsdk_error_t** out_err, svsdk_status_t code, std::string message) {
  if (out_err == nullptr) {
    return;
  }
  *out_err = new (std::nothrow) svsdk_error{.code = code, .message = std::move(message)};
}

}  // namespace sv::c_api_detail

namespace {

void ClearErrorOut(svsdk_error_t** out_err) noexcept {
  if (out_err != nullptr) {
    *out_err = nullptr;
  }
}

[[nodiscard]] svsdk_status_t Fail(svsdk_error_t** out_err, svsdk_status_t code,
                                  std::string message) {
  sv::c_api_detail::SetErrorOut(out_err, code, std::move(message));
  return code;
}

[[nodiscard]] svsdk_status_t MapErrorCode(sv::ErrorCode code) noexcept {
  switch (code) {
    case sv::ErrorCode::kCancelled:
      return SVSDK_ERR_CANCELLED;
    case sv::ErrorCode::kCompile:
      return SVSDK_ERR_PARSE;
    case sv::ErrorCode::kElaboration:
      return SVSDK_ERR_ELAB;
    case sv::ErrorCode::kSignalNotFound:
    case sv::ErrorCode::kScopeNotFound:
      return SVSDK_ERR_NOT_FOUND;
    case sv::ErrorCode::kInvalidOption:
    case sv::ErrorCode::kInvalidWidth:
      return SVSDK_ERR_INVALID_ARG;
    default:
      return SVSDK_ERR_INTERNAL;
  }
}

[[nodiscard]] char* AllocCString(std::string_view s) {
  auto* buf = new (std::nothrow) char[s.size() + 1];
  if (buf == nullptr) {
    return nullptr;
  }
  if (!s.empty()) {
    std::memcpy(buf, s.data(), s.size());
  }
  buf[s.size()] = '\0';
  return buf;
}

[[nodiscard]] std::string EscapeJsonString(std::string_view s) {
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

[[nodiscard]] std::string LowerExtension(std::string_view path) {
  const size_t slash = path.find_last_of("/\\");
  const size_t dot = path.find_last_of('.');
  if (dot == std::string_view::npos || (slash != std::string_view::npos && dot < slash)) {
    return {};
  }
  std::string ext;
  ext.reserve(path.size() - dot);
  for (const char ch : path.substr(dot)) {
    ext.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
  }
  return ext;
}

[[nodiscard]] bool IsSystemVerilogSourceExt(std::string_view ext) noexcept {
  return ext == ".sv" || ext == ".v";
}

[[nodiscard]] bool IsUpfExt(std::string_view ext) noexcept {
  return ext == ".upf";
}

[[nodiscard]] bool IsSdcExt(std::string_view ext) noexcept {
  return ext == ".sdc";
}

[[nodiscard]] bool IsRdlExt(std::string_view ext) noexcept {
  return ext == ".rdl";
}

[[nodiscard]] bool IsIpXactExt(std::string_view ext) noexcept {
  return ext == ".xml";
}

[[nodiscard]] bool IsSystemCSourcePath(std::string_view path) {
  std::string lower;
  lower.reserve(path.size());
  for (const char ch : path) {
    lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
  }
  return lower.ends_with(".sc.h") || lower.ends_with(".sc.hpp") || lower.ends_with(".sysc.h");
}

[[nodiscard]] uint64_t HashDesignGraph(const sv::spine::DesignGraph& graph) noexcept {
  uint64_t h = sv::query::HashCombine(14695981039346656037ULL, graph.EntityCount());
  h = sv::query::HashCombine(h, graph.Edges().size());
  h = sv::query::HashCombine(h, graph.Overlays().LayerCount());
  for (size_t i = 0; i < graph.EntityCount(); ++i) {
    const auto* rec = graph.GetEntity(sv::EntityId(static_cast<uint32_t>(i)));
    if (rec != nullptr) {
      h = sv::query::HashCombine(h, sv::Fnv1a64(rec->path.Str()));
      h = sv::query::HashCombine(h, rec->width);
      h = sv::query::HashCombine(h, static_cast<uint64_t>(rec->kind));
    }
  }
  return h;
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

[[nodiscard]] std::string FormatStringArrayJson(const std::vector<std::string>& items) {
  std::string out;
  out.push_back('[');
  for (size_t i = 0; i < items.size(); ++i) {
    if (i > 0) {
      out.push_back(',');
    }
    out.append(EscapeJsonString(items[i]));
  }
  out.push_back(']');
  return out;
}

[[nodiscard]] std::string FormatPluginListJson(
    const std::vector<const sv::plugin::PluginDescriptor*>& plugins) {
  std::string out;
  out.reserve(64 + plugins.size() * 192);
  out.append("{\"count\":");
  out.append(std::to_string(plugins.size()));
  out.append(",\"plugins\":[");
  for (size_t i = 0; i < plugins.size(); ++i) {
    if (i > 0) {
      out.push_back(',');
    }
    const sv::plugin::PluginDescriptor& p = *plugins[i];
    out.append("{\"id\":");
    out.append(EscapeJsonString(p.manifest.id));
    out.append(",\"name\":");
    out.append(EscapeJsonString(p.manifest.name));
    out.append(",\"version\":");
    out.append(EscapeJsonString(p.manifest.version));
    out.append(",\"abi_version\":");
    out.append(std::to_string(p.manifest.abi_version));
    out.append(",\"capabilities\":");
    out.append(std::to_string(p.manifest.capabilities));
    out.append(",\"is_builtin\":");
    out.append(p.is_builtin ? "true" : "false");
    out.append(",\"extensions\":");
    out.append(FormatStringArrayJson(p.manifest.extensions));
    out.append(",\"overlay_schemas\":");
    out.append(FormatStringArrayJson(p.manifest.overlay_schemas));
    out.push_back('}');
  }
  out.append("]}");
  return out;
}

}  // namespace

extern "C" {

void svsdk_abi_version(uint32_t* major, uint32_t* minor) {
  if (major != nullptr) {
    *major = SVSDK_ABI_VERSION_MAJOR;
  }
  if (minor != nullptr) {
    *minor = SVSDK_ABI_VERSION_MINOR;
  }
}

svsdk_status_t svsdk_error_code(const svsdk_error_t* err) {
  if (err == nullptr) {
    return SVSDK_OK;
  }
  return err->code;
}

const char* svsdk_error_message(const svsdk_error_t* err) {
  if (err == nullptr) {
    return "";
  }
  return err->message.c_str();
}

void svsdk_error_destroy(svsdk_error_t* err) {
  delete err;
}

void svsdk_string_destroy(char* str) {
  delete[] str;
}

svsdk_host_t* svsdk_host_create(void) {
  return new (std::nothrow) svsdk_host{};
}

void svsdk_host_destroy(svsdk_host_t* host) {
  delete host;
}

svsdk_status_t svsdk_host_set_file(svsdk_host_t* host, const char* path, const char* content,
                                   size_t content_len, svsdk_durability_t durability,
                                   svsdk_error_t** out_err) {
  ClearErrorOut(out_err);
  if (host == nullptr || path == nullptr || path[0] == '\0') {
    return Fail(out_err, SVSDK_ERR_INVALID_ARG,
                "svsdk_host_set_file requires non-null host and non-empty path");
  }
  if (content == nullptr && content_len > 0) {
    return Fail(out_err, SVSDK_ERR_INVALID_ARG,
                "svsdk_host_set_file received null content with non-zero content_len");
  }
  sv::Durability cpp_durability = sv::Durability::kLow;
  switch (durability) {
    case SVSDK_DURABILITY_LOW:
      cpp_durability = sv::Durability::kLow;
      break;
    case SVSDK_DURABILITY_MEDIUM:
      cpp_durability = sv::Durability::kMedium;
      break;
    case SVSDK_DURABILITY_HIGH:
      cpp_durability = sv::Durability::kHigh;
      break;
    default:
      return Fail(out_err, SVSDK_ERR_INVALID_ARG,
                  sv::Format("invalid durability tier {}", static_cast<uint32_t>(durability)));
  }

  std::string text;
  if (content != nullptr && content_len > 0) {
    text.assign(content, content_len);
  }
  (void)host->host.SetFile(path, std::move(text), cpp_durability);
  return SVSDK_OK;
}

svsdk_status_t svsdk_host_remove_file(svsdk_host_t* host, const char* path,
                                      svsdk_error_t** out_err) {
  ClearErrorOut(out_err);
  if (host == nullptr || path == nullptr || path[0] == '\0') {
    return Fail(out_err, SVSDK_ERR_INVALID_ARG,
                "svsdk_host_remove_file requires non-null host and non-empty path");
  }
  (void)host->host.RemoveFile(path);
  return SVSDK_OK;
}

uint64_t svsdk_host_revision(const svsdk_host_t* host) {
  if (host == nullptr) {
    return 0u;
  }
  return host->host.CurrentRevision();
}

svsdk_status_t svsdk_host_snapshot_take(const svsdk_host_t* host, svsdk_snapshot_t** out_snap,
                                        svsdk_error_t** out_err) {
  ClearErrorOut(out_err);
  if (out_snap != nullptr) {
    *out_snap = nullptr;
  }
  if (host == nullptr || out_snap == nullptr) {
    return Fail(out_err, SVSDK_ERR_INVALID_ARG,
                "svsdk_host_snapshot_take requires non-null host and out_snap");
  }
  auto* snap = new (std::nothrow) svsdk_snapshot(host->host.Snapshot());
  if (snap == nullptr) {
    return Fail(out_err, SVSDK_ERR_INTERNAL, "failed to allocate svsdk_snapshot");
  }
  *out_snap = snap;
  return SVSDK_OK;
}

void svsdk_snapshot_destroy(svsdk_snapshot_t* snap) {
  delete snap;
}

uint64_t svsdk_snapshot_revision(const svsdk_snapshot_t* snap) {
  if (snap == nullptr) {
    return 0u;
  }
  return snap->snapshot.GetRevision();
}

bool svsdk_snapshot_is_cancelled(const svsdk_snapshot_t* snap) {
  if (snap == nullptr) {
    return false;
  }
  return snap->snapshot.CancelToken().IsCancelled();
}

svsdk_status_t svsdk_snapshot_build_graph(const svsdk_snapshot_t* snap,
                                          const char* top_module_or_null, svsdk_graph_t** out_graph,
                                          svsdk_error_t** out_err) {
  ClearErrorOut(out_err);
  if (out_graph != nullptr) {
    *out_graph = nullptr;
  }
  if (snap == nullptr || out_graph == nullptr) {
    return Fail(out_err, SVSDK_ERR_INVALID_ARG,
                "svsdk_snapshot_build_graph requires non-null snap and out_graph");
  }
  if (auto st = snap->snapshot.CheckCancelled("svsdk_snapshot_build_graph"); !st.has_value()) {
    return Fail(out_err, SVSDK_ERR_CANCELLED, st.error().message);
  }

  const std::string top_name = (top_module_or_null != nullptr && top_module_or_null[0] != '\0')
                                   ? std::string(top_module_or_null)
                                   : std::string{};
  const uint64_t input_hash =
      sv::query::HashCombine(snap->snapshot.Vfs().TreeHash(), sv::Fnv1a64(top_name));

  auto memo_res = snap->snapshot.Memoize<sv::spine::DesignGraph>(
      "c_api.build_graph", top_name, sv::Durability::kLow, input_hash,
      [&top_name](const sv::query::AnalysisSnapshot& s) -> sv::Result<sv::spine::DesignGraph> {
        SV_RETURN_IF_ERROR(s.CheckCancelled("svsdk_snapshot_build_graph"));
        const std::vector<std::string> all_paths = s.Vfs().ListPaths();
        std::vector<std::string> sv_paths;
        std::vector<std::string> upf_paths;
        std::vector<std::string> sc_paths;
        std::vector<std::string> sdc_paths;
        std::vector<std::string> rdl_paths;
        std::vector<std::string> xml_paths;
        for (const std::string& p : all_paths) {
          const std::string ext = LowerExtension(p);
          if (IsSystemVerilogSourceExt(ext)) {
            sv_paths.push_back(p);
          } else if (IsUpfExt(ext)) {
            upf_paths.push_back(p);
          } else if (IsSystemCSourcePath(p)) {
            sc_paths.push_back(p);
          } else if (IsSdcExt(ext)) {
            sdc_paths.push_back(p);
          } else if (IsRdlExt(ext)) {
            rdl_paths.push_back(p);
          } else if (IsIpXactExt(ext)) {
            xml_paths.push_back(p);
          }
        }

        sv::spine::DesignGraph graph;
        if (!sv_paths.empty()) {
          sv::syntax::SourceManager sm;
          std::vector<uint32_t> file_ids;
          file_ids.reserve(sv_paths.size());
          for (const std::string& p : sv_paths) {
            SV_RETURN_IF_ERROR(s.CheckCancelled("svsdk_snapshot_build_graph"));
            const auto text = s.Vfs().ReadFile(p);
            if (!text.has_value()) {
              continue;
            }
            file_ids.push_back(sm.AddBuffer(p, std::string(*text)));
          }

          sv::syntax::Preprocessor pp(sm);
          auto pp_res = pp.PreprocessFiles(file_ids);
          if (!pp_res.has_value()) {
            sv::Error err = std::move(pp_res).error();
            if (err.code != sv::ErrorCode::kCancelled) {
              err.code = sv::ErrorCode::kCompile;
            }
            return std::unexpected(std::move(err));
          }

          SV_RETURN_IF_ERROR(s.CheckCancelled("svsdk_snapshot_build_graph"));
          auto unit_res = sv::syntax::ParseTokens(*pp_res, {}, &sm);
          if (!unit_res.has_value()) {
            sv::Error err = std::move(unit_res).error();
            if (err.code != sv::ErrorCode::kCancelled) {
              err.code = sv::ErrorCode::kCompile;
            }
            return std::unexpected(std::move(err));
          }

          SV_RETURN_IF_ERROR(s.CheckCancelled("svsdk_snapshot_build_graph"));
          sv::sema::ElaborateOptions elab_opts;
          if (!top_name.empty()) {
            elab_opts.top_module = top_name;
          }
          elab_opts.sources = &sm;
          auto elab_res = sv::sema::Elaborate(*unit_res, elab_opts);
          if (!elab_res.has_value()) {
            sv::Error err = std::move(elab_res).error();
            if (err.code != sv::ErrorCode::kCancelled) {
              err.code = sv::ErrorCode::kElaboration;
            }
            return std::unexpected(std::move(err));
          }

          SV_RETURN_IF_ERROR(s.CheckCancelled("svsdk_snapshot_build_graph"));
          auto nl_res = sv::ir_rtl::LowerToNetlist(*elab_res);
          const sv::ir_rtl::Netlist* nl_ptr = nl_res.has_value() ? &*nl_res : nullptr;
          SV_RETURN_IF_ERROR(graph.MergeDesign(&*elab_res, nl_ptr, s.CancelToken()));
        }

        for (const std::string& upf_path : upf_paths) {
          SV_RETURN_IF_ERROR(s.CheckCancelled("svsdk_snapshot_build_graph"));
          const auto text = s.Vfs().ReadFile(upf_path);
          if (!text.has_value()) {
            continue;
          }
          auto upf_res = sv::ir_power::ParseUpf(*text);
          if (!upf_res.has_value()) {
            sv::Error err = std::move(upf_res).error();
            if (err.code != sv::ErrorCode::kCancelled) {
              err.code = sv::ErrorCode::kCompile;
            }
            return std::unexpected(std::move(err));
          }
          SV_RETURN_IF_ERROR(graph.ApplyPowerIntent(*upf_res, upf_path, s.CancelToken()));
        }

        for (const std::string& sc_path : sc_paths) {
          SV_RETURN_IF_ERROR(s.CheckCancelled("svsdk_snapshot_build_graph"));
          const auto text = s.Vfs().ReadFile(sc_path);
          if (!text.has_value()) {
            continue;
          }
          SV_RETURN_IF_ERROR(
              sv::ir_sc::IngestSystemCToGraph(graph, sc_path, *text, s.CancelToken()));
        }

        for (const std::string& sdc_path : sdc_paths) {
          SV_RETURN_IF_ERROR(s.CheckCancelled("svsdk_snapshot_build_graph"));
          const auto text = s.Vfs().ReadFile(sdc_path);
          if (!text.has_value()) {
            continue;
          }
          const std::string sdc_mode = sv::ir_sdc::InferSdcModeFromPath(sdc_path);
          auto sdc_res = sv::ir_sdc::ParseSdc(*text, sdc_mode);
          if (!sdc_res.has_value()) {
            sv::Error err = std::move(sdc_res).error();
            if (err.code != sv::ErrorCode::kCancelled) {
              err.code = sv::ErrorCode::kCompile;
            }
            return std::unexpected(std::move(err));
          }
          SV_RETURN_IF_ERROR(
              sv::ir_sdc::ApplySdcOverlay(graph, *sdc_res, sdc_path, s.CancelToken()));
        }

        for (const std::string& rdl_path : rdl_paths) {
          SV_RETURN_IF_ERROR(s.CheckCancelled("svsdk_snapshot_build_graph"));
          const auto text = s.Vfs().ReadFile(rdl_path);
          if (!text.has_value()) {
            continue;
          }
          auto rdl_res = sv::ir_rdl::ParseSystemRdl(*text);
          if (!rdl_res.has_value()) {
            sv::Error err = std::move(rdl_res).error();
            if (err.code != sv::ErrorCode::kCancelled) {
              err.code = sv::ErrorCode::kCompile;
            }
            return std::unexpected(std::move(err));
          }
          SV_RETURN_IF_ERROR(
              sv::ir_rdl::IngestRdlToGraph(graph, *rdl_res, rdl_path, s.CancelToken()));
        }

        for (const std::string& xml_path : xml_paths) {
          SV_RETURN_IF_ERROR(s.CheckCancelled("svsdk_snapshot_build_graph"));
          const auto text = s.Vfs().ReadFile(xml_path);
          if (!text.has_value()) {
            continue;
          }
          auto xml_res = sv::ir_rdl::ParseIpXactXml(*text);
          if (!xml_res.has_value()) {
            sv::Error err = std::move(xml_res).error();
            if (err.code != sv::ErrorCode::kCancelled) {
              err.code = sv::ErrorCode::kCompile;
            }
            return std::unexpected(std::move(err));
          }
          SV_RETURN_IF_ERROR(
              sv::ir_rdl::IngestRdlToGraph(graph, *xml_res, xml_path, s.CancelToken()));
        }

        return graph;
      },
      [](const sv::spine::DesignGraph& g) -> uint64_t { return HashDesignGraph(g); });

  if (!memo_res.has_value()) {
    return Fail(out_err, MapErrorCode(memo_res.error().code), memo_res.error().message);
  }

  auto* handle = new (std::nothrow) svsdk_graph{};
  if (handle == nullptr) {
    return Fail(out_err, SVSDK_ERR_INTERNAL, "failed to allocate svsdk_graph");
  }
  handle->owned.emplace(**memo_res);
  handle->ptr = &*handle->owned;
  *out_graph = handle;
  return SVSDK_OK;
}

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

svsdk_status_t svsdk_snapshot_lint_file_json(const svsdk_snapshot_t* snap, const char* path,
                                             char** out_json, svsdk_error_t** out_err) {
  ClearErrorOut(out_err);
  if (out_json != nullptr) {
    *out_json = nullptr;
  }
  if (snap == nullptr || path == nullptr || path[0] == '\0' || out_json == nullptr) {
    return Fail(out_err, SVSDK_ERR_INVALID_ARG,
                "svsdk_snapshot_lint_file_json requires non-null snap, path, out_json");
  }
  if (auto st = snap->snapshot.CheckCancelled("svsdk_snapshot_lint_file_json"); !st.has_value()) {
    return Fail(out_err, SVSDK_ERR_CANCELLED, st.error().message);
  }
  const auto content = snap->snapshot.Vfs().ReadFile(path);
  if (!content.has_value()) {
    return Fail(out_err, SVSDK_ERR_NOT_FOUND, sv::Format("file '{}' not found in snapshot", path));
  }
  const sv::lint::LintResult result = sv::lint::LintBuffer(path, *content);
  const std::string json = sv::lint::RenderLintJson(result);
  char* copy = AllocCString(json);
  if (copy == nullptr) {
    return Fail(out_err, SVSDK_ERR_INTERNAL, "failed to allocate JSON string");
  }
  *out_json = copy;
  return SVSDK_OK;
}

svsdk_change_t* svsdk_change_create(const char* title) {
  return new (std::nothrow) svsdk_change(title != nullptr ? std::string(title) : std::string{});
}

void svsdk_change_destroy(svsdk_change_t* change) {
  delete change;
}

svsdk_status_t svsdk_change_add_edit(svsdk_change_t* change, const char* path, uint32_t byte_offset,
                                     uint32_t byte_length, const char* replacement,
                                     bool unsafe_edit, const char* rule_id) {
  if (change == nullptr || path == nullptr || path[0] == '\0' || replacement == nullptr) {
    return SVSDK_ERR_INVALID_ARG;
  }
  sv::refactor::FileEdit edit;
  edit.path = path;
  edit.byte_offset = byte_offset;
  edit.byte_length = byte_length;
  edit.replacement = replacement;
  edit.safety = unsafe_edit ? sv::lint::FixSafety::kUnsafe : sv::lint::FixSafety::kSafe;
  if (rule_id != nullptr) {
    edit.rule_id = rule_id;
  }
  change->change.AddEdit(std::move(edit));
  return SVSDK_OK;
}

svsdk_status_t svsdk_change_preview_json(const svsdk_change_t* change, const svsdk_snapshot_t* snap,
                                         bool allow_unsafe, bool verify_parse, char** out_json,
                                         svsdk_error_t** out_err) {
  ClearErrorOut(out_err);
  if (out_json != nullptr) {
    *out_json = nullptr;
  }
  if (change == nullptr || snap == nullptr || out_json == nullptr) {
    return Fail(out_err, SVSDK_ERR_INVALID_ARG,
                "svsdk_change_preview_json requires non-null change, snap, out_json");
  }
  sv::refactor::PreviewOptions opts;
  opts.allow_unsafe = allow_unsafe;
  opts.reject_macro_drops = true;
  opts.verify_parse = verify_parse;
  opts.atomic_all_or_nothing = true;

  auto preview = change->change.Preview(snap->snapshot.Vfs(), opts, snap->snapshot.CancelToken());
  if (!preview.has_value()) {
    return Fail(out_err, MapErrorCode(preview.error().code), preview.error().message);
  }
  const std::string json = preview->ToJson();
  char* copy = AllocCString(json);
  if (copy == nullptr) {
    return Fail(out_err, SVSDK_ERR_INTERNAL, "failed to allocate JSON string");
  }
  *out_json = copy;
  return SVSDK_OK;
}

svsdk_status_t svsdk_change_apply_to_host(const svsdk_change_t* change, svsdk_host_t* host,
                                          bool allow_unsafe, bool verify_parse, char** out_json,
                                          svsdk_error_t** out_err) {
  ClearErrorOut(out_err);
  if (out_json != nullptr) {
    *out_json = nullptr;
  }
  if (change == nullptr || host == nullptr) {
    return Fail(out_err, SVSDK_ERR_INVALID_ARG,
                "svsdk_change_apply_to_host requires non-null change and host");
  }

  sv::refactor::PreviewOptions opts;
  opts.allow_unsafe = allow_unsafe;
  opts.reject_macro_drops = true;
  opts.verify_parse = verify_parse;
  opts.atomic_all_or_nothing = true;

  const sv::query::AnalysisSnapshot snap = host->host.Snapshot();
  auto preview = change->change.Preview(snap.Vfs(), opts, snap.CancelToken());
  if (!preview.has_value()) {
    return Fail(out_err, MapErrorCode(preview.error().code), preview.error().message);
  }

  if (out_json != nullptr) {
    char* copy = AllocCString(preview->ToJson());
    if (copy == nullptr) {
      return Fail(out_err, SVSDK_ERR_INTERNAL, "failed to allocate JSON string");
    }
    *out_json = copy;
  }

  if (!preview->ok) {
    std::string reason = "atomic change rejected due to edit conflicts";
    if (!preview->conflicts.empty()) {
      reason = sv::Format("atomic change conflict on '{}': {}", preview->conflicts.front().path,
                          preview->conflicts.front().reason);
    }
    return Fail(out_err, SVSDK_ERR_CONFLICT, std::move(reason));
  }

  std::vector<sv::query::FileDelta> deltas;
  deltas.reserve(preview->files.size());
  for (const sv::refactor::FileChangePreview& f : preview->files) {
    sv::Durability dur = sv::Durability::kLow;
    if (const auto existing = snap.Vfs().GetEntry(f.path); existing.has_value()) {
      dur = existing->durability;
    }
    deltas.push_back(sv::query::FileDelta{
        .path = f.path,
        .content = f.updated_content,
        .durability = dur,
    });
  }
  if (!deltas.empty()) {
    (void)host->host.ApplyChange(deltas);
  }
  return SVSDK_OK;
}

svsdk_registry_t* svsdk_registry_create(void) {
  return new (std::nothrow) svsdk_registry{};
}

void svsdk_registry_destroy(svsdk_registry_t* reg) {
  delete reg;
}

svsdk_status_t svsdk_registry_register_builtins(svsdk_registry_t* reg, svsdk_error_t** out_err) {
  ClearErrorOut(out_err);
  if (reg == nullptr) {
    return Fail(out_err, SVSDK_ERR_INVALID_ARG,
                "svsdk_registry_register_builtins requires non-null reg");
  }
  if (auto st = reg->registry.RegisterCoreBuiltins(); !st.has_value()) {
    return Fail(out_err, MapErrorCode(st.error().code), st.error().message);
  }
  if (auto st = sv::ir_sc::RegisterSystemCPlugin(reg->registry); !st.has_value()) {
    return Fail(out_err, MapErrorCode(st.error().code), st.error().message);
  }
  if (auto st = sv::ir_sdc::RegisterSdcPlugin(reg->registry); !st.has_value()) {
    return Fail(out_err, MapErrorCode(st.error().code), st.error().message);
  }
  if (auto st = sv::ir_rdl::RegisterRdlPlugin(reg->registry); !st.has_value()) {
    return Fail(out_err, MapErrorCode(st.error().code), st.error().message);
  }
  return SVSDK_OK;
}

svsdk_status_t svsdk_registry_register_c_plugin(svsdk_registry_t* reg,
                                                const svsdk_plugin_descriptor_v1* desc,
                                                svsdk_error_t** out_err) {
  ClearErrorOut(out_err);
  if (reg == nullptr || desc == nullptr) {
    return Fail(out_err, SVSDK_ERR_INVALID_ARG,
                "svsdk_registry_register_c_plugin requires non-null reg and desc");
  }
  if (desc->abi_version != SVSDK_PLUGIN_ABI_VERSION) {
    return Fail(out_err, SVSDK_ERR_INVALID_ARG,
                sv::Format("C plugin ABI version {} does not match host ABI version {}",
                           desc->abi_version, SVSDK_PLUGIN_ABI_VERSION));
  }
  if (desc->struct_size != sizeof(svsdk_plugin_descriptor_v1)) {
    return Fail(out_err, SVSDK_ERR_INVALID_ARG,
                sv::Format("C plugin descriptor struct_size {} does not match expected {}",
                           desc->struct_size, sizeof(svsdk_plugin_descriptor_v1)));
  }
  if (desc->id == nullptr || desc->id[0] == '\0') {
    return Fail(out_err, SVSDK_ERR_INVALID_ARG, "C plugin descriptor missing non-empty id");
  }
  for (const uint64_t pad : desc->reserved) {
    if (pad != 0u) {
      return Fail(out_err, SVSDK_ERR_INVALID_ARG,
                  "C plugin descriptor reserved padding fields must be zero-initialized");
    }
  }

  sv::plugin::PluginDescriptor cpp_desc;
  cpp_desc.manifest.id = desc->id;
  cpp_desc.manifest.name = (desc->name != nullptr && desc->name[0] != '\0') ? desc->name : desc->id;
  cpp_desc.manifest.version =
      (desc->version != nullptr && desc->version[0] != '\0') ? desc->version : "0.0.0";
  cpp_desc.manifest.abi_version = desc->abi_version;
  cpp_desc.manifest.capabilities = desc->capabilities;
  cpp_desc.is_builtin = false;

  if (desc->on_pass != nullptr) {
    const svsdk_plugin_pass_fn pass_cb = desc->on_pass;
    void* const user_data = desc->user_data;
    const std::string plugin_id = cpp_desc.manifest.id;
    cpp_desc.on_pass = [pass_cb, user_data, plugin_id](
                           sv::spine::DesignGraph& graph,
                           const sv::CancellationToken& cancel) -> sv::Status {
      SV_RETURN_IF_ERROR(cancel.Check(plugin_id));
      svsdk_graph view{};
      view.ptr = &graph;
      const svsdk_status_t st = pass_cb(&view, user_data);
      if (st != SVSDK_OK) {
        const sv::ErrorCode code =
            (st == SVSDK_ERR_CANCELLED) ? sv::ErrorCode::kCancelled : sv::ErrorCode::kInternal;
        return std::unexpected(sv::Error::Make(
            code, sv::Format("C plugin '{}' pass returned status {}", plugin_id, st)));
      }
      return sv::OkStatus();
    };
  }

  if (auto st = reg->registry.RegisterPlugin(std::move(cpp_desc)); !st.has_value()) {
    return Fail(out_err, MapErrorCode(st.error().code), st.error().message);
  }
  return SVSDK_OK;
}

svsdk_status_t svsdk_registry_list_json(const svsdk_registry_t* reg, char** out_json,
                                        svsdk_error_t** out_err) {
  ClearErrorOut(out_err);
  if (out_json != nullptr) {
    *out_json = nullptr;
  }
  if (reg == nullptr || out_json == nullptr) {
    return Fail(out_err, SVSDK_ERR_INVALID_ARG,
                "svsdk_registry_list_json requires non-null reg and out_json");
  }
  const std::string json = FormatPluginListJson(reg->registry.ListPlugins());
  char* copy = AllocCString(json);
  if (copy == nullptr) {
    return Fail(out_err, SVSDK_ERR_INTERNAL, "failed to allocate JSON string");
  }
  *out_json = copy;
  return SVSDK_OK;
}

svsdk_status_t svsdk_registry_run_passes(const svsdk_registry_t* reg, svsdk_graph_t* graph,
                                         svsdk_error_t** out_err) {
  ClearErrorOut(out_err);
  if (reg == nullptr || graph == nullptr || graph->GetMutable() == nullptr) {
    return Fail(out_err, SVSDK_ERR_INVALID_ARG,
                "svsdk_registry_run_passes requires non-null reg and graph");
  }
  if (auto st = reg->registry.RunPasses(*graph->GetMutable()); !st.has_value()) {
    return Fail(out_err, MapErrorCode(st.error().code), st.error().message);
  }
  return SVSDK_OK;
}

svsdk_status_t svsdk_graph_save_svdb(const svsdk_graph_t* graph, const char* file_path,
                                     svsdk_error_t** out_err) {
  ClearErrorOut(out_err);
  if (graph == nullptr || graph->Get() == nullptr || file_path == nullptr || file_path[0] == '\0') {
    return Fail(out_err, SVSDK_ERR_INVALID_ARG,
                "svsdk_graph_save_svdb requires non-null graph and non-empty file_path");
  }
  sv::db::SvdbSnapshot snap;
  snap.graph = *graph->Get();
  if (auto st = sv::db::SaveSvdbFile(snap, file_path); !st.has_value()) {
    return Fail(out_err, MapErrorCode(st.error().code), st.error().message);
  }
  return SVSDK_OK;
}

svsdk_status_t svsdk_graph_load_svdb(const char* file_path, svsdk_graph_t** out_graph,
                                     svsdk_error_t** out_err) {
  ClearErrorOut(out_err);
  if (out_graph != nullptr) {
    *out_graph = nullptr;
  }
  if (file_path == nullptr || file_path[0] == '\0' || out_graph == nullptr) {
    return Fail(out_err, SVSDK_ERR_INVALID_ARG,
                "svsdk_graph_load_svdb requires non-empty file_path and non-null out_graph");
  }
  auto loaded = sv::db::LoadSvdbFile(file_path);
  if (!loaded.has_value()) {
    return Fail(out_err, MapErrorCode(loaded.error().code), loaded.error().message);
  }
  auto* handle = new (std::nothrow) svsdk_graph{};
  if (handle == nullptr) {
    return Fail(out_err, SVSDK_ERR_INTERNAL, "failed to allocate svsdk_graph");
  }
  handle->owned = std::move(loaded->graph);
  handle->ptr = &*handle->owned;
  *out_graph = handle;
  return SVSDK_OK;
}

svsdk_status_t svsdk_svdb_inspect_json(const char* file_path, char** out_json,
                                       svsdk_error_t** out_err) {
  ClearErrorOut(out_err);
  if (out_json != nullptr) {
    *out_json = nullptr;
  }
  if (file_path == nullptr || file_path[0] == '\0' || out_json == nullptr) {
    return Fail(out_err, SVSDK_ERR_INVALID_ARG,
                "svsdk_svdb_inspect_json requires non-empty file_path and non-null out_json");
  }
  auto summary = sv::db::InspectSvdbFile(file_path);
  if (!summary.has_value()) {
    return Fail(out_err, MapErrorCode(summary.error().code), summary.error().message);
  }
  const std::string json = sv::db::DumpSummaryJson(*summary);
  char* copy = AllocCString(json);
  if (copy == nullptr) {
    return Fail(out_err, SVSDK_ERR_INTERNAL, "failed to allocate JSON string");
  }
  *out_json = copy;
  return SVSDK_OK;
}

}  // extern "C"
