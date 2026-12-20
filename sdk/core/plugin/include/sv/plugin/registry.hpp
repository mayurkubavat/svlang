/// @file
/// @brief Microkernel 6-SPI Plugin Registry
///
///
/// Provides a zero-dependency, deterministic plugin microkernel supporting six
/// orthogonal Service Provider Interfaces (SPIs):
///   1. `kFrontend`      — Ingest source buffers (SV, UPF, SystemC, SDC, RDL) into `DesignGraph`
///   2. `kOverlaySchema` — Declare and author layered domain overlay schemas
///   3. `kPass`          — Run deterministic analysis/annotation passes over `DesignGraph`
///   4. `kBackend`       — Emit target artifacts (BTOR2, AIGER, JSON, netlists)
///   5. `kSidecar`       — Expose external MCP/RPC/tool sidecars
///   6. `kProjection`    — Project specialized views (hierarchy, waveforms, schematics)
///
/// Host isolation invariant:
///   Core `sv::plugin` performs ZERO OS shared-library loading directly. Dynamic
///   plugin manifests are materialized exclusively through a host-injected
///   `DynamicLoaderFn` callback.

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "sv/base/cancel.hpp"
#include "sv/base/error.hpp"
#include "sv/spine/design_graph.hpp"

namespace sv::plugin {

/// Current stable binary/contract ABI version enforced by `PluginRegistry`.
inline constexpr uint32_t kPluginAbiVersion = 1u;

/// Bitflag capabilities identifying which of the 6 SPIs a plugin implements.
enum class PluginCapability : uint32_t {  // NOLINT(performance-enum-size)
  kNone = 0u,
  kFrontend = 1u << 0u,
  kOverlaySchema = 1u << 1u,
  kPass = 1u << 2u,
  kBackend = 1u << 3u,
  kSidecar = 1u << 4u,
  kProjection = 1u << 5u,
};

/// Overloaded `|` operator.
[[nodiscard]] constexpr uint32_t operator|(PluginCapability a, PluginCapability b) noexcept {
  return static_cast<uint32_t>(a) | static_cast<uint32_t>(b);
}

/// Overloaded `|` operator.
[[nodiscard]] constexpr uint32_t operator|(uint32_t a, PluginCapability b) noexcept {
  return a | static_cast<uint32_t>(b);
}

/// Overloaded `|` operator.
[[nodiscard]] constexpr uint32_t operator|(PluginCapability a, uint32_t b) noexcept {
  return static_cast<uint32_t>(a) | b;
}

/// Returns `true` when has capability.
[[nodiscard]] constexpr bool HasCapability(uint32_t mask, PluginCapability cap) noexcept {
  const auto bit = static_cast<uint32_t>(cap);
  return bit != 0u && (mask & bit) == bit;
}

/// Returns the canonical lowercase string identifier for a single `PluginCapability` bit.
[[nodiscard]] std::string_view PluginCapabilityName(PluginCapability cap) noexcept;

/// Declarative metadata loaded from a plugin manifest (or constructed in-process).
struct PluginManifest {
  /// Unique identifier.
  std::string id;
  /// Identifier name.
  std::string name;
  /// Format or semantic version.
  std::string version;
  /// Abi version.
  uint32_t abi_version = kPluginAbiVersion;
  /// Capabilities.
  uint32_t capabilities = 0u;
  /// Extensions.
  std::vector<std::string> extensions;
  /// Overlay schemas.
  std::vector<std::string> overlay_schemas;
  /// Mcp tools.
  std::vector<std::string> mcp_tools;
  /// Library path.
  std::string library_path;
};

/// Parses a `PluginManifest` from an RFC 8259 JSON object without third-party dependencies.
///
/// Accepts `capabilities` either as an unsigned integer bitmask or as a JSON array of
/// capability names (`"frontend"`, `"overlay_schema"`, `"pass"`, `"backend"`, `"sidecar"`,
/// `"projection"`).
[[nodiscard]] Result<PluginManifest> ParsePluginManifestJson(std::string_view json);

/// Frontend callback ingesting one source buffer into `DesignGraph`.
using FrontendFn = std::function<Status(spine::DesignGraph&, std::string_view source_uri,
                                        std::string_view content, const CancellationToken&)>;

/// Analysis/annotation pass callback operating on `DesignGraph`.
using PassFn = std::function<Status(spine::DesignGraph&, const CancellationToken&)>;

/// Registered plugin descriptor combining manifest metadata and active SPI callbacks.
struct PluginDescriptor {
  /// Manifest.
  PluginManifest manifest;
  /// Flag indicating whether is builtin.
  bool is_builtin = false;
  /// On frontend.
  FrontendFn on_frontend;
  /// On pass.
  PassFn on_pass;
};

/// Host-supplied callback for materializing an external/dynamic plugin from its manifest.
using DynamicLoaderFn = std::function<Result<PluginDescriptor>(const PluginManifest&)>;

/// Deterministic microkernel registry managing builtin and host-loaded plugins.
class PluginRegistry {
 public:
  PluginRegistry() = default;

  /// Registers `descriptor`. Rejects empty IDs, duplicate IDs, and `abi_version != 1`.
  [[nodiscard]] Status RegisterPlugin(PluginDescriptor descriptor);

  /// Registers the core built-in plugins:
  ///   - `svlang.frontend.sv`
  ///   - `svlang.overlay.upf`
  ///   - `svlang.pass.power_crossings`
  [[nodiscard]] Status RegisterCoreBuiltins();

  /// Returns the plugin matching `id`, or `nullptr` if not registered.
  [[nodiscard]] const PluginDescriptor* FindById(std::string_view id) const noexcept;

  /// Returns all plugins advertising `capability` in deterministic sorted `id` order.
  [[nodiscard]] std::vector<const PluginDescriptor*> FindByCapability(
      PluginCapability capability) const;

  /// Returns the lexicographically first frontend plugin handling file extension `ext`
  /// (case-insensitive, with or without leading dot), or `nullptr` if none matches.
  [[nodiscard]] const PluginDescriptor* FindFrontendForExtension(
      std::string_view ext) const noexcept;

  /// Returns all registered plugins in deterministic lexicographical `id` order.
  [[nodiscard]] std::vector<const PluginDescriptor*> ListPlugins() const;

  /// Runs a frontend plugin identified by exact plugin ID or file extension (`".sv"`, `"upf"`).
  [[nodiscard]] Status RunFrontend(
      std::string_view ext_or_id, spine::DesignGraph& graph, std::string_view source_uri,
      std::string_view content, const CancellationToken& cancel = CancellationToken::None()) const;

  /// Runs every registered pass plugin in deterministic sorted `id` order.
  [[nodiscard]] Status RunPasses(spine::DesignGraph& graph,
                                 const CancellationToken& cancel = CancellationToken::None()) const;

  /// Validates `manifest`, invokes the host-supplied `host_loader` callback, and registers
  /// the resulting `PluginDescriptor`.
  [[nodiscard]] Status LoadDynamicManifest(const PluginManifest& manifest,
                                           const DynamicLoaderFn& host_loader);

  /// Returns the number of registered plugins.
  [[nodiscard]] size_t PluginCount() const noexcept { return plugins_.size(); }

 private:
  std::map<std::string, PluginDescriptor, std::less<>> plugins_;
};

}  // namespace sv::plugin
