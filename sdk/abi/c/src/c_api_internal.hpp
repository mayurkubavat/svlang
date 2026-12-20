/// @file
/// @brief Internal opaque handle definitions and shared C ABI firewall helpers.

#pragma once

#include <cstring>
#include <map>
#include <new>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <vector>

#include "sv/base/error.hpp"
#include "sv/ir_power/upf.hpp"
#include "sv/ir_rdl/rdl.hpp"
#include "sv/ir_sdc/sdc.hpp"
#include "sv/plugin/registry.hpp"
#include "sv/query/host.hpp"
#include "sv/refactor/atomic_change.hpp"
#include "sv/spine/design_graph.hpp"
#include "svsdk/c_api.h"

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

[[nodiscard]] const sv::spine::DesignGraph* UnwrapGraphConst(const svsdk_graph_t* graph) noexcept;
void SetErrorOut(svsdk_error_t** out_err, svsdk_status_t code, std::string message);
void ClearErrorOut(svsdk_error_t** out_err) noexcept;
[[nodiscard]] svsdk_status_t Fail(svsdk_error_t** out_err, svsdk_status_t code,
                                  std::string message);
[[nodiscard]] svsdk_status_t MapErrorCode(sv::ErrorCode code) noexcept;
[[nodiscard]] char* AllocCString(std::string_view s);

}  // namespace sv::c_api_detail
