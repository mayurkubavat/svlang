/// @file
/// @brief SystemRDL 2.0 & IP-XACT Register-Map Frontend & Overlays
///
///
/// Zero-dependency pure-C++23 SystemRDL 2.0 and IEEE 1685 IP-XACT XML
/// register-map parser, `DesignGraph` ingester, deterministic JSON dumper, and
/// `PluginRegistry` integration:
///   - Parses SystemRDL 2.0 `addrmap`, inline and named `reg` types, `field`
///     declarations, multi-bit `[msb:lsb]` and single-bit `[bit]` slices,
///     hex/decimal/Verilog literals, explicit `@ offset` addressing, and
///     automatic offset progression (`ParseSystemRdl`).
///   - Parses IEEE 1685 IP-XACT XML (`ipxact:` / `spirit:` / unprefixed
///     `component`/`memoryMap`/`addressBlock`/`registerFile`/`register`/`field`)
///     into the same canonical `RdlAddrMap` IR (`ParseIpXactXml`).
///   - Populates `/<addrmap>/<reg>/<field>` entities in `sv::spine::DesignGraph`
///     with `"rdl.register"` (`offset`, `width_bits`) and `"rdl.field"` (`msb`,
///     `lsb`, `sw_access`, `hw_access`, `reset`) Applied Domain Overlays.

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "sv/base/cancel.hpp"
#include "sv/base/error.hpp"
#include "sv/plugin/registry.hpp"
#include "sv/spine/design_graph.hpp"

namespace sv::ir_rdl {

/// Parsed SystemRDL 2.0 register bitfield definition.
struct RdlField {
  /// Identifier name.
  std::string name;
  /// Most-significant bit index.
  uint32_t msb = 0;
  /// Least-significant bit index.
  uint32_t lsb = 0;
  /// Sw access.
  std::string sw_access = "rw";
  /// Hw access.
  std::string hw_access = "r";
  /// Reset value.
  std::optional<uint64_t> reset_value;
  /// Desc.
  std::string desc;
};

/// Parsed SystemRDL 2.0 register instance within an address map.
struct RdlRegister {
  /// Identifier name.
  std::string name;
  /// Byte or bit offset.
  uint64_t offset = 0;
  /// Width bits.
  uint32_t width_bits = 32;
  /// Desc.
  std::string desc;
  /// Fields.
  std::vector<RdlField> fields;
};

/// Parsed SystemRDL 2.0 top-level address map.
struct RdlAddrMap {
  /// Identifier name.
  std::string name;
  /// Base addr.
  uint64_t base_addr = 0;
  /// Registers.
  std::vector<RdlRegister> registers;
};

/// Parses a SystemRDL 2.0 text buffer into a structured `RdlAddrMap`.
[[nodiscard]] Result<RdlAddrMap> ParseSystemRdl(std::string_view source);

/// Parses an IEEE 1685 IP-XACT XML register-map buffer (`ipxact:`, `spirit:`,
/// or unprefixed elements) into the canonical `RdlAddrMap` structure.
[[nodiscard]] Result<RdlAddrMap> ParseIpXactXml(std::string_view xml_source);

/// Validates `map` for SystemRDL 2.0 / IEEE 1685 IP-XACT structural legality:
/// rejects overlapping field bit-slices within any register, fields exceeding
/// register width, and colliding/overlapping register address ranges.
[[nodiscard]] Status ValidateRdlAddrMap(const RdlAddrMap& map);

/// Ingests `map` into `graph` under `/<addrmap>/<reg>/<field>` and attaches
/// `"rdl.register"` and `"rdl.field"` Applied Domain Overlays.
[[nodiscard]] Status IngestRdlToGraph(spine::DesignGraph& graph, const RdlAddrMap& map,
                                      std::string_view source_uri = {},
                                      const CancellationToken& cancel = CancellationToken::None());

/// Serializes `map` to deterministic RFC 8259 JSON.
[[nodiscard]] std::string DumpRdlJson(const RdlAddrMap& map);

/// Registers the built-in `"svlang.frontend.rdl"` frontend & overlay schema plugin
/// (`kFrontend | kOverlaySchema`, extensions `".rdl"` / `".xml"`, schemas
/// `"rdl.register"`, `"rdl.field"`).
[[nodiscard]] Status RegisterRdlPlugin(plugin::PluginRegistry& registry);

}  // namespace sv::ir_rdl
