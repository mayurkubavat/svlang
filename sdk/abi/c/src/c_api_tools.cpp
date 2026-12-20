/// @file
/// @brief C ABI linting, atomic refactoring, plugin registry, and `.svdb` persistence endpoints.

#include <cstddef>
#include <cstdint>
#include <new>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "c_api_internal.hpp"
#include "sv/base/format.hpp"
#include "sv/base/json.hpp"
#include "sv/db/svdb.hpp"
#include "sv/ir_sc/systemc.hpp"
#include "sv/lint/linter.hpp"
#include "sv/plugin/registry.hpp"
#include "sv/query/host.hpp"
#include "sv/refactor/atomic_change.hpp"

namespace {

using sv::c_api_detail::AllocCString;
using sv::c_api_detail::ClearErrorOut;
using sv::c_api_detail::Fail;
using sv::c_api_detail::MapErrorCode;

[[nodiscard]] std::string EscapeJsonString(std::string_view s) {
  return sv::base::EscapeJson(s);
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
  sv::lint::LintOptions lint_opts;
  lint_opts.include_dirs.reserve(snap->config.include_dirs.size());
  for (const std::string& inc : snap->config.include_dirs) {
    lint_opts.include_dirs.emplace_back(inc);
  }
  lint_opts.defines = snap->config.defines;
  lint_opts.vfs = snap->snapshot.VfsPtr();
  const sv::lint::LintResult result = sv::lint::LintBuffer(path, *content, lint_opts);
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
    const auto committed = host->host.ApplyChangeIfRevision(snap.GetRevision(), deltas);
    if (!committed.has_value()) {
      return Fail(out_err, SVSDK_ERR_CONFLICT,
                  "concurrent workspace modification detected while applying atomic change");
    }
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
  if (!graph->power_intents.empty()) {
    snap.power_intent = graph->power_intents.front();
  }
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
  if (loaded->power_intent.has_value()) {
    handle->power_intents.push_back(std::move(*loaded->power_intent));
  }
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
