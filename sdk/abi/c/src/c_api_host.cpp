/// @file
/// @brief C ABI host, workspace configuration, snapshot, analysis, and graph-build endpoints.

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "c_api_internal.hpp"
#include "sv/analysis/manager.hpp"
#include "sv/base/cancel.hpp"
#include "sv/base/diagnostic.hpp"
#include "sv/base/error.hpp"
#include "sv/base/format.hpp"
#include "sv/base/ids.hpp"
#include "sv/base/json.hpp"
#include "sv/base/vfs.hpp"
#include "sv/ir_power/upf.hpp"
#include "sv/ir_rdl/rdl.hpp"
#include "sv/ir_rtl/lower.hpp"
#include "sv/ir_rtl/netlist.hpp"
#include "sv/ir_sc/systemc.hpp"
#include "sv/ir_sdc/sdc.hpp"
#include "sv/query/filelist.hpp"
#include "sv/query/host.hpp"
#include "sv/sema/elab.hpp"
#include "sv/spine/design_graph.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/preprocessor.hpp"
#include "sv/syntax/source.hpp"

namespace sv::c_api_detail {

const sv::spine::DesignGraph* UnwrapGraphConst(const svsdk_graph_t* graph) noexcept {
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

void ClearErrorOut(svsdk_error_t** out_err) noexcept {
  if (out_err != nullptr) {
    *out_err = nullptr;
  }
}

svsdk_status_t Fail(svsdk_error_t** out_err, svsdk_status_t code, std::string message) {
  SetErrorOut(out_err, code, std::move(message));
  return code;
}

svsdk_status_t MapErrorCode(sv::ErrorCode code) noexcept {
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

char* AllocCString(std::string_view s) {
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

}  // namespace sv::c_api_detail

namespace {

using sv::c_api_detail::AllocCString;
using sv::c_api_detail::ClearErrorOut;
using sv::c_api_detail::Fail;
using sv::c_api_detail::MapErrorCode;

[[nodiscard]] std::string EscapeJsonString(std::string_view s) {
  return sv::base::EscapeJson(s);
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

[[nodiscard]] bool IsCpfExt(std::string_view ext) noexcept {
  return ext == ".cpf";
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

[[nodiscard]] sv::Durability DurabilityForPath(std::string_view path) {
  const std::string ext = LowerExtension(path);
  if (IsUpfExt(ext) || IsCpfExt(ext) || IsRdlExt(ext) || IsIpXactExt(ext)) {
    return sv::Durability::kHigh;
  }
  if (IsSdcExt(ext)) {
    return sv::Durability::kMedium;
  }
  return sv::Durability::kLow;
}

[[nodiscard]] sv::Result<std::string> ReadDiskFile(const std::string& path) {
  std::ifstream in(std::filesystem::path(path), std::ios::binary | std::ios::ate);
  if (!in.is_open()) {
    return std::unexpected(
        sv::Error::Make(sv::ErrorCode::kIo, sv::Format("failed to open file '{}'", path)));
  }
  const std::streampos end_pos = in.tellg();
  std::string content;
  if (end_pos > 0) {
    content.resize(static_cast<size_t>(end_pos));
    in.seekg(0, std::ios::beg);
    in.read(content.data(), static_cast<std::streamsize>(content.size()));
    const std::streamsize bytes_read = in.gcount();
    if (bytes_read >= 0 && static_cast<size_t>(bytes_read) < content.size()) {
      content.resize(static_cast<size_t>(bytes_read));
    }
  } else if (end_pos < 0) {
    in.clear();
    in.seekg(0, std::ios::beg);
    std::ostringstream ss;
    ss << in.rdbuf();
    content = ss.str();
  }
  return content;
}

void AppendUniquePath(std::vector<std::string>& out, std::string value) {
  if (value.empty()) {
    return;
  }
  if (std::ranges::find(out, value) == out.end()) {
    out.push_back(std::move(value));
  }
}

[[nodiscard]] uint64_t HashCompilationConfig(const CompilationConfig& cfg) noexcept {
  uint64_t h = 14695981039346656037ULL;
  h = sv::query::HashCombine(h, cfg.include_dirs.size());
  for (const std::string& d : cfg.include_dirs) {
    h = sv::query::HashCombine(h, sv::Fnv1a64(d));
  }
  h = sv::query::HashCombine(h, cfg.defines.size());
  for (const auto& [k, v] : cfg.defines) {
    h = sv::query::HashCombine(h, sv::Fnv1a64(k));
    h = sv::query::HashCombine(h, sv::Fnv1a64(v));
  }
  h = sv::query::HashCombine(h, cfg.filelist_files.size());
  for (const std::string& f : cfg.filelist_files) {
    h = sv::query::HashCombine(h, sv::Fnv1a64(f));
  }
  return h;
}

[[nodiscard]] std::vector<std::string> CollectOrderedSvPaths(const sv::VfsSnapshot& vfs,
                                                             const CompilationConfig& cfg) {
  std::vector<std::string> sv_paths;
  std::unordered_set<std::string> seen;

  for (const std::string& raw : cfg.filelist_files) {
    const std::string norm = sv::NormalizeVfsPath(raw);
    if (!IsSystemVerilogSourceExt(LowerExtension(norm))) {
      continue;
    }
    if (vfs.Exists(norm) && seen.insert(norm).second) {
      sv_paths.push_back(norm);
    }
  }

  for (const std::string& p : vfs.ListPaths()) {
    if (IsSystemVerilogSourceExt(LowerExtension(p)) && seen.insert(p).second) {
      sv_paths.push_back(p);
    }
  }
  return sv_paths;
}

struct ElaboratedSnapshotBundle {
  sv::syntax::SourceManager sources;
  sv::syntax::CompilationUnit unit;
  sv::sema::ElaboratedDesign design;
};

[[nodiscard]] sv::Result<std::unique_ptr<ElaboratedSnapshotBundle>> ElaborateSnapshotSv(
    const sv::query::AnalysisSnapshot& s, const CompilationConfig& cfg,
    const std::vector<std::string>& sv_paths, const std::string& top_name,
    std::string_view op_name) {
  auto bundle = std::make_unique<ElaboratedSnapshotBundle>();
  bundle->sources.SetVfsSnapshot(s.VfsPtr());
  for (const std::string& inc_dir : cfg.include_dirs) {
    bundle->sources.AddIncludeDir(inc_dir);
  }

  std::vector<uint32_t> file_ids;
  file_ids.reserve(sv_paths.size());
  for (const std::string& p : sv_paths) {
    SV_RETURN_IF_ERROR(s.CheckCancelled(op_name));
    const auto text = s.Vfs().ReadFile(p);
    if (!text.has_value()) {
      continue;
    }
    file_ids.push_back(bundle->sources.AddBuffer(p, std::string(*text)));
  }

  sv::syntax::PreprocessOptions pp_opts;
  pp_opts.vfs = s.VfsPtr();
  for (const auto& [name, val] : cfg.defines) {
    pp_opts.initial_defines.emplace(name, val);
  }

  sv::syntax::Preprocessor pp(bundle->sources, std::move(pp_opts));
  auto pp_res = pp.PreprocessFiles(file_ids);
  if (!pp_res.has_value()) {
    sv::Error err = std::move(pp_res).error();
    if (err.code != sv::ErrorCode::kCancelled) {
      err.code = sv::ErrorCode::kCompile;
    }
    return std::unexpected(std::move(err));
  }

  SV_RETURN_IF_ERROR(s.CheckCancelled(op_name));
  auto unit_res = sv::syntax::ParseTokens(*pp_res, {}, &bundle->sources);
  // Release flat token stream before elaboration to avoid retaining tokens at peak RAM.
  std::vector<sv::syntax::Token>{}.swap(pp_res->tokens);
  if (!unit_res.has_value()) {
    sv::Error err = std::move(unit_res).error();
    if (err.code != sv::ErrorCode::kCancelled) {
      err.code = sv::ErrorCode::kCompile;
    }
    return std::unexpected(std::move(err));
  }
  bundle->unit = std::move(*unit_res);

  SV_RETURN_IF_ERROR(s.CheckCancelled(op_name));
  sv::sema::ElaborateOptions elab_opts;
  if (!top_name.empty()) {
    elab_opts.top_module = top_name;
  }
  elab_opts.sources = &bundle->sources;
  auto elab_res = sv::sema::Elaborate(bundle->unit, elab_opts);
  if (!elab_res.has_value()) {
    sv::Error err = std::move(elab_res).error();
    if (err.code != sv::ErrorCode::kCancelled) {
      err.code = sv::ErrorCode::kElaboration;
    }
    return std::unexpected(std::move(err));
  }
  bundle->design = std::move(*elab_res);
  return bundle;
}

struct MemoGraphBundle {
  sv::spine::DesignGraph graph;
  std::vector<sv::ir_power::PowerIntent> power_intents;
  std::vector<sv::ir_sdc::SdcConstraints> sdc_constraints;
  std::vector<sv::ir_rdl::RdlAddrMap> rdl_maps;
};

[[nodiscard]] std::string FormatAnalysisReportJson(const sv::analysis::AnalysisReport& report) {
  std::string out;
  out.reserve(160 + report.findings.size() * 192);
  out.append("{\"instances_analyzed\":");
  out.append(std::to_string(report.instances_analyzed));
  out.append(",\"procedures_analyzed\":");
  out.append(std::to_string(report.procedures_analyzed));
  out.append(",\"driver_records\":");
  out.append(std::to_string(report.driver_records));
  out.append(",\"case_statements_analyzed\":");
  out.append(std::to_string(report.case_statements_analyzed));
  out.append(",\"assertions_analyzed\":");
  out.append(std::to_string(report.assertions_analyzed));
  out.append(",\"findings\":[");
  for (size_t i = 0; i < report.findings.size(); ++i) {
    if (i > 0) {
      out.push_back(',');
    }
    const sv::analysis::AnalysisFinding& f = report.findings[i];
    out.append("{\"code\":");
    out.append(EscapeJsonString(f.code));
    out.append(",\"severity\":");
    out.append(EscapeJsonString(sv::DiagnosticSeverityName(f.severity)));
    out.append(",\"clause\":");
    out.append(EscapeJsonString(f.clause));
    out.append(",\"instance_path\":");
    out.append(EscapeJsonString(f.instance_path));
    out.append(",\"symbol_name\":");
    out.append(EscapeJsonString(f.symbol_name));
    out.append(",\"message\":");
    out.append(EscapeJsonString(f.message));
    out.append(",\"line\":");
    out.append(std::to_string(f.loc.line));
    out.append(",\"column\":");
    out.append(std::to_string(f.loc.column));
    out.push_back('}');
  }
  out.append("]}");
  return out;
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

svsdk_status_t svsdk_host_add_include_dir(svsdk_host_t* host, const char* dir_path,
                                          svsdk_error_t** out_err) {
  ClearErrorOut(out_err);
  if (host == nullptr || dir_path == nullptr || dir_path[0] == '\0') {
    return Fail(out_err, SVSDK_ERR_INVALID_ARG,
                "svsdk_host_add_include_dir requires non-null host and non-empty dir_path");
  }
  {
    std::unique_lock lock(host->config_mu);
    AppendUniquePath(host->config.include_dirs, sv::NormalizeVfsPath(dir_path));
  }
  return SVSDK_OK;
}

svsdk_status_t svsdk_host_add_define(svsdk_host_t* host, const char* name,
                                     const char* value_or_null, svsdk_error_t** out_err) {
  ClearErrorOut(out_err);
  if (host == nullptr || name == nullptr || name[0] == '\0') {
    return Fail(out_err, SVSDK_ERR_INVALID_ARG,
                "svsdk_host_add_define requires non-null host and non-empty name");
  }
  {
    std::unique_lock lock(host->config_mu);
    host->config.defines[std::string(name)] =
        (value_or_null != nullptr) ? std::string(value_or_null) : std::string{};
  }
  return SVSDK_OK;
}

svsdk_status_t svsdk_host_load_filelist(svsdk_host_t* host, const char* filelist_path,
                                        bool relative_to_filelist, svsdk_error_t** out_err) {
  ClearErrorOut(out_err);
  if (host == nullptr || filelist_path == nullptr || filelist_path[0] == '\0') {
    return Fail(out_err, SVSDK_ERR_INVALID_ARG,
                "svsdk_host_load_filelist requires non-null host and non-empty filelist_path");
  }

  const sv::query::AnalysisSnapshot snap = host->host.Snapshot();
  sv::query::FilelistParseOptions opts;
  opts.vfs = &snap.Vfs();
  auto fl_res = sv::query::ParseFilelistFile(filelist_path, relative_to_filelist, std::move(opts));
  if (!fl_res.has_value()) {
    const svsdk_status_t code = (fl_res.error().code == sv::ErrorCode::kIo)
                                    ? SVSDK_ERR_NOT_FOUND
                                    : MapErrorCode(fl_res.error().code);
    return Fail(out_err, code, fl_res.error().message);
  }
  for (const sv::Diagnostic& diag : fl_res->diagnostics) {
    if (diag.severity == sv::DiagnosticSeverity::kError) {
      return Fail(out_err, SVSDK_ERR_PARSE, diag.message);
    }
  }

  std::vector<sv::query::FileDelta> deltas;
  std::vector<std::string> ordered_paths;
  ordered_paths.reserve(fl_res->files.size() + fl_res->lib_files.size());

  auto ingest_list = [&](const std::vector<std::string>& paths) -> svsdk_status_t {
    for (const std::string& p : paths) {
      const std::string norm = sv::NormalizeVfsPath(p);
      AppendUniquePath(ordered_paths, norm);
      if (snap.Vfs().Exists(norm)) {
        continue;
      }
      auto content = ReadDiskFile(p);
      if (!content.has_value()) {
        return Fail(out_err, SVSDK_ERR_NOT_FOUND,
                    sv::Format("filelist '{}' references unreadable file '{}'", filelist_path, p));
      }
      deltas.push_back(sv::query::FileDelta{
          .path = norm,
          .content = std::move(*content),
          .durability = DurabilityForPath(norm),
      });
    }
    return SVSDK_OK;
  };

  if (const svsdk_status_t st = ingest_list(fl_res->files); st != SVSDK_OK) {
    return st;
  }
  if (const svsdk_status_t st = ingest_list(fl_res->lib_files); st != SVSDK_OK) {
    return st;
  }

  if (!deltas.empty()) {
    const auto committed = host->host.ApplyChangeIfRevision(snap.GetRevision(), deltas);
    if (!committed.has_value()) {
      return Fail(out_err, SVSDK_ERR_CONFLICT,
                  "concurrent workspace modification detected while applying atomic change");
    }
  }

  {
    std::unique_lock lock(host->config_mu);
    for (const std::string& inc : fl_res->include_dirs) {
      AppendUniquePath(host->config.include_dirs, sv::NormalizeVfsPath(inc));
    }
    for (const auto& [k, v] : fl_res->defines) {
      host->config.defines[k] = v;
    }
    for (const std::string& p : ordered_paths) {
      AppendUniquePath(host->config.filelist_files, p);
    }
  }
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
  CompilationConfig cfg_copy;
  {
    std::shared_lock lock(host->config_mu);
    cfg_copy = host->config;
  }
  auto* snap = new (std::nothrow) svsdk_snapshot(host->host.Snapshot(), std::move(cfg_copy));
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

svsdk_status_t svsdk_snapshot_run_analysis_json(const svsdk_snapshot_t* snap,
                                                const char* top_module_or_null,
                                                uint32_t analysis_flags, uint32_t worker_count,
                                                char** out_json, svsdk_error_t** out_err) {
  ClearErrorOut(out_err);
  if (out_json != nullptr) {
    *out_json = nullptr;
  }
  if (snap == nullptr || out_json == nullptr) {
    return Fail(out_err, SVSDK_ERR_INVALID_ARG,
                "svsdk_snapshot_run_analysis_json requires non-null snap and out_json");
  }
  if (auto st = snap->snapshot.CheckCancelled("svsdk_snapshot_run_analysis_json");
      !st.has_value()) {
    return Fail(out_err, SVSDK_ERR_CANCELLED, st.error().message);
  }

  const std::string top_name = (top_module_or_null != nullptr && top_module_or_null[0] != '\0')
                                   ? std::string(top_module_or_null)
                                   : std::string{};
  const std::vector<std::string> sv_paths =
      CollectOrderedSvPaths(snap->snapshot.Vfs(), snap->config);

  sv::analysis::AnalysisReport report;
  if (!sv_paths.empty()) {
    auto elab_bundle = ElaborateSnapshotSv(snap->snapshot, snap->config, sv_paths, top_name,
                                           "svsdk_snapshot_run_analysis_json");
    if (!elab_bundle.has_value()) {
      return Fail(out_err, MapErrorCode(elab_bundle.error().code), elab_bundle.error().message);
    }

    sv::analysis::AnalysisOptions opts;
    opts.flags =
        (analysis_flags == 0u) ? static_cast<uint32_t>(sv::analysis::kAnalysisAll) : analysis_flags;
    opts.worker_count = worker_count;
    opts.cancel = &snap->snapshot.CancelToken();

    sv::analysis::AnalysisManager manager(opts);
    auto analysis_res = manager.Analyze((*elab_bundle)->design);
    if (!analysis_res.has_value()) {
      return Fail(out_err, MapErrorCode(analysis_res.error().code), analysis_res.error().message);
    }
    report = std::move(*analysis_res);
  }

  const std::string json = FormatAnalysisReportJson(report);
  char* copy = AllocCString(json);
  if (copy == nullptr) {
    return Fail(out_err, SVSDK_ERR_INTERNAL, "failed to allocate JSON string");
  }
  *out_json = copy;
  return SVSDK_OK;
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
  uint64_t input_hash =
      sv::query::HashCombine(snap->snapshot.Vfs().TreeHash(), sv::Fnv1a64(top_name));
  input_hash = sv::query::HashCombine(input_hash, HashCompilationConfig(snap->config));

  const CompilationConfig& cfg = snap->config;
  auto memo_res = snap->snapshot.Memoize<MemoGraphBundle>(
      "c_api.build_graph.v2", top_name, sv::Durability::kLow, input_hash,
      [&top_name, &cfg](const sv::query::AnalysisSnapshot& s) -> sv::Result<MemoGraphBundle> {
        SV_RETURN_IF_ERROR(s.CheckCancelled("svsdk_snapshot_build_graph"));
        const std::vector<std::string> all_paths = s.Vfs().ListPaths();
        const std::vector<std::string> sv_paths = CollectOrderedSvPaths(s.Vfs(), cfg);
        std::vector<std::string> upf_paths;
        std::vector<std::string> cpf_paths;
        std::vector<std::string> sc_paths;
        std::vector<std::string> sdc_paths;
        std::vector<std::string> rdl_paths;
        std::vector<std::string> xml_paths;
        for (const std::string& p : all_paths) {
          const std::string ext = LowerExtension(p);
          if (IsUpfExt(ext)) {
            upf_paths.push_back(p);
          } else if (IsCpfExt(ext)) {
            cpf_paths.push_back(p);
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

        MemoGraphBundle out;
        sv::spine::DesignGraph& graph = out.graph;
        if (!sv_paths.empty()) {
          SV_ASSIGN_OR_RETURN(auto elab_bundle, ElaborateSnapshotSv(s, cfg, sv_paths, top_name,
                                                                    "svsdk_snapshot_build_graph"));
          SV_RETURN_IF_ERROR(s.CheckCancelled("svsdk_snapshot_build_graph"));
          auto nl_res = sv::ir_rtl::LowerToNetlist(elab_bundle->design);
          const sv::ir_rtl::Netlist* nl_ptr = nl_res.has_value() ? &*nl_res : nullptr;
          SV_RETURN_IF_ERROR(graph.MergeDesign(&elab_bundle->design, nl_ptr, s.CancelToken()));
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
          out.power_intents.push_back(std::move(*upf_res));
        }

        for (const std::string& cpf_path : cpf_paths) {
          SV_RETURN_IF_ERROR(s.CheckCancelled("svsdk_snapshot_build_graph"));
          const auto text = s.Vfs().ReadFile(cpf_path);
          if (!text.has_value()) {
            continue;
          }
          auto cpf_res = sv::ir_power::ParseCpf(*text);
          if (!cpf_res.has_value()) {
            sv::Error err = std::move(cpf_res).error();
            if (err.code != sv::ErrorCode::kCancelled) {
              err.code = sv::ErrorCode::kCompile;
            }
            return std::unexpected(std::move(err));
          }
          SV_RETURN_IF_ERROR(graph.ApplyPowerIntent(*cpf_res, cpf_path, s.CancelToken()));
          out.power_intents.push_back(std::move(*cpf_res));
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
          out.sdc_constraints.push_back(std::move(*sdc_res));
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
          out.rdl_maps.push_back(std::move(*rdl_res));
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
          out.rdl_maps.push_back(std::move(*xml_res));
        }

        return out;
      },
      [](const MemoGraphBundle& b) -> uint64_t {
        uint64_t h = HashDesignGraph(b.graph);
        h = sv::query::HashCombine(h, b.power_intents.size());
        h = sv::query::HashCombine(h, b.sdc_constraints.size());
        h = sv::query::HashCombine(h, b.rdl_maps.size());
        return h;
      });

  if (!memo_res.has_value()) {
    return Fail(out_err, MapErrorCode(memo_res.error().code), memo_res.error().message);
  }

  auto* handle = new (std::nothrow) svsdk_graph{};
  if (handle == nullptr) {
    return Fail(out_err, SVSDK_ERR_INTERNAL, "failed to allocate svsdk_graph");
  }
  handle->owned.emplace((*memo_res)->graph);
  handle->ptr = &*handle->owned;
  handle->power_intents = (*memo_res)->power_intents;
  handle->sdc_constraints = (*memo_res)->sdc_constraints;
  handle->rdl_maps = (*memo_res)->rdl_maps;
  *out_graph = handle;
  return SVSDK_OK;
}

}  // extern "C"
