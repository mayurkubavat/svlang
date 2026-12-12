#include "svsdk/c_api.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <shared_mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "sv/analysis/manager.hpp"
#include "sv/base/cancel.hpp"
#include "sv/base/diagnostic.hpp"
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
#include "sv/query/filelist.hpp"
#include "sv/query/host.hpp"
#include "sv/refactor/atomic_change.hpp"
#include "sv/sema/elab.hpp"
#include "sv/spine/design_graph.hpp"
#include "sv/spine/overlay.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/preprocessor.hpp"
#include "sv/syntax/source.hpp"

struct CompilationConfig {
  std::vector<std::string> include_dirs;
  std::map<std::string, std::string> defines;
  std::vector<std::string> filelist_files;
};

struct svsdk_error {
  svsdk_status_t code = SVSDK_OK;
  std::string message;
};

struct svsdk_host {
  svsdk_host() = default;
  sv::query::AnalysisHost host;
  mutable std::shared_mutex config_mu;
  CompilationConfig config;
};

struct svsdk_snapshot {
  sv::query::AnalysisSnapshot snapshot;
  CompilationConfig config;
  svsdk_snapshot(sv::query::AnalysisSnapshot snap, CompilationConfig cfg) noexcept
      : snapshot(std::move(snap)), config(std::move(cfg)) {}
};

struct svsdk_graph {
  std::optional<sv::spine::DesignGraph> owned;
  sv::spine::DesignGraph* ptr = nullptr;
  std::vector<sv::ir_power::PowerIntent> power_intents;
  std::vector<sv::ir_sdc::SdcConstraints> sdc_constraints;
  std::vector<sv::ir_rdl::RdlAddrMap> rdl_maps;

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
    (void)host->host.ApplyChange(deltas);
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
