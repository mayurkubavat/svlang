/// @file
/// @brief Shared internal helpers for `sv::mcp` built-in tool translation units.

#pragma once

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "sv/base/ids.hpp"
#include "sv/base/json.hpp"
#include "sv/base/vfs.hpp"
#include "sv/lint/linter.hpp"
#include "sv/plugin/registry.hpp"
#include "sv/refactor/atomic_change.hpp"
#include "sv/spine/design_graph.hpp"

namespace sv::mcp::detail {

inline constexpr size_t kMinEffectiveBudget = 128u;

[[nodiscard]] inline std::string ToLowerAscii(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (const char ch : s) {
    out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
  }
  return out;
}

[[nodiscard]] inline std::string ExtractLowerExtension(std::string_view path) {
  const size_t slash = path.find_last_of("/\\");
  const size_t dot = path.rfind('.');
  if (dot == std::string_view::npos || (slash != std::string_view::npos && dot < slash)) {
    return {};
  }
  return ToLowerAscii(path.substr(dot));
}

[[nodiscard]] inline bool IsSvSourceExt(std::string_view ext) noexcept {
  return ext == ".sv" || ext == ".v";
}

[[nodiscard]] inline bool IsSvHeaderExt(std::string_view ext) noexcept {
  return ext == ".svh" || ext == ".vh";
}

[[nodiscard]] inline std::optional<Durability> ParseDurability(std::string_view name) noexcept {
  if (name == "low" || name == "kLow") {
    return Durability::kLow;
  }
  if (name == "medium" || name == "kMedium") {
    return Durability::kMedium;
  }
  if (name == "high" || name == "kHigh") {
    return Durability::kHigh;
  }
  return std::nullopt;
}

[[nodiscard]] inline std::string_view DurabilityName(Durability d) noexcept {
  switch (d) {
    case Durability::kLow:
      return "low";
    case Durability::kMedium:
      return "medium";
    case Durability::kHigh:
      return "high";
  }
  return "low";
}

[[nodiscard]] inline std::optional<lint::FixSafety> ParseFixSafety(std::string_view name) noexcept {
  if (name == "safe" || name == "kSafe") {
    return lint::FixSafety::kSafe;
  }
  if (name == "unsafe" || name == "kUnsafe") {
    return lint::FixSafety::kUnsafe;
  }
  if (name == "display_only" || name == "kDisplayOnly") {
    return lint::FixSafety::kDisplayOnly;
  }
  return std::nullopt;
}

[[nodiscard]] inline std::string_view FixSafetyName(lint::FixSafety safety) noexcept {
  switch (safety) {
    case lint::FixSafety::kSafe:
      return "safe";
    case lint::FixSafety::kUnsafe:
      return "unsafe";
    case lint::FixSafety::kDisplayOnly:
      return "display_only";
  }
  return "safe";
}

[[nodiscard]] inline std::string_view LintSeverityName(lint::LintSeverity sev) noexcept {
  switch (sev) {
    case lint::LintSeverity::kInfo:
      return "info";
    case lint::LintSeverity::kWarning:
      return "warning";
    case lint::LintSeverity::kError:
      return "error";
  }
  return "warning";
}

[[nodiscard]] inline std::optional<plugin::PluginCapability> ParseCapabilityFilter(
    std::string_view name) noexcept {
  if (name == "frontend") {
    return plugin::PluginCapability::kFrontend;
  }
  if (name == "overlay_schema" || name == "overlay") {
    return plugin::PluginCapability::kOverlaySchema;
  }
  if (name == "pass") {
    return plugin::PluginCapability::kPass;
  }
  if (name == "backend") {
    return plugin::PluginCapability::kBackend;
  }
  if (name == "sidecar") {
    return plugin::PluginCapability::kSidecar;
  }
  if (name == "projection") {
    return plugin::PluginCapability::kProjection;
  }
  return std::nullopt;
}

[[nodiscard]] inline size_t EffectiveBudget(const sv::base::JsonValue& args,
                                            size_t default_budget) noexcept {
  if (const auto b = args.GetUint("budget_bytes"); b.has_value()) {
    return static_cast<size_t>(std::max<uint64_t>(*b, kMinEffectiveBudget));
  }
  return std::max(default_budget, kMinEffectiveBudget);
}

[[nodiscard]] uint64_t ComputePluginFingerprint(const plugin::PluginRegistry& registry);
[[nodiscard]] uint64_t HashDesignGraph(const spine::DesignGraph& g);
[[nodiscard]] std::optional<EntityId> ResolveTargetEntity(const spine::DesignGraph& graph,
                                                          const sv::base::JsonValue& args,
                                                          bool& missing_target);
[[nodiscard]] std::string BuildBoundedPreviewJson(std::string_view change_id,
                                                  std::string_view workspace_id,
                                                  Revision base_revision,
                                                  const refactor::ChangePreview& preview,
                                                  size_t budget_bytes);

}  // namespace sv::mcp::detail
