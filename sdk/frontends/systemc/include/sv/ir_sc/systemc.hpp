/// @file
/// @brief IEEE 1666-2023 SystemC 3.0 & TLM-2.0 Frontend/Emitter
///
///
/// Zero-dependency pure-C++23 SystemC 3.0 / TLM-2.0 bridge integrated with the
/// `svlang-sdk` spine (`sv::ir_rtl`, `sv::syntax`, `sv::spine`, `sv::plugin`):
///   1. Bidirectional RTL <-> SystemC `SC_MODULE` emission and parsing
///      (`EmitSystemC`, `ParseSystemCModule`, `EmitSystemVerilog`).
///   2. SystemVerilog UVM/CRAVE/FC4SC -> UVM-SystemC C++ testbench emission
///      (`EmitUvmTestbench`).
///   3. Structural SystemC 3.0 & TLM-2.0 hierarchy extraction
///      (`ExtractSystemCHierarchy`) covering ports, initiator/target sockets,
///      signals, processes, and child module instances.
///   4. Unified `DesignGraph` ingestion (`IngestSystemCToGraph`) attaching
///      OpenUSD-style `"sc.object"` domain overlay opinions under
///      `LayerPrecedence::kFunctionalDefault`, plus one-call `PluginRegistry`
///      registration (`RegisterSystemCPlugin`).

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "sv/base/cancel.hpp"
#include "sv/base/error.hpp"
#include "sv/ir_rtl/netlist.hpp"
#include "sv/plugin/registry.hpp"
#include "sv/spine/design_graph.hpp"
#include "sv/syntax/ast.hpp"

namespace sv::ir_sc {

/// Configuration options for `EmitSystemC`.
struct EmitSystemCOptions {
  /// Include systemc header.
  bool include_systemc_header = true;
  bool emit_metadata = true;  ///< Embed deterministic port/state metadata comments.
};

/// Configuration options for `EmitUvmTestbench`.
struct EmitUvmOptions {
  /// Include uvm headers.
  bool include_uvm_headers = true;
  bool emit_crave = true;  ///< Map `rand`/`randc` + `constraint` to Accellera CRAVE.
  bool emit_fc4sc = true;  ///< Map `covergroup`/`coverpoint`/`cross` to FC4SC.
};

/// Extracted TLM-2.0 initiator or target socket declaration on an `SC_MODULE`.
struct ScSocket {
  /// Identifier name.
  std::string name;
  std::string kind;       ///< `"initiator"` or `"target"`.
  std::string bus_width;  ///< Bus width template argument (defaults to `"32"`).
};

/// Extracted SystemC RTL port (`sc_in`, `sc_out`, `sc_inout`).
struct ScPort {
  /// Identifier name.
  std::string name;
  std::string direction;  ///< `"in"`, `"out"`, or `"inout"`.
  /// Bit width.
  uint32_t width = 1;
};

/// Extracted child SystemC module member instantiation.
struct ScSubInstance {
  /// Named typedef, enum, class, or interface identifier.
  std::string type_name;
  /// Local instance identifier name.
  std::string inst_name;
};

/// Structural summary of one SystemC `SC_MODULE` / `sc_module` class.
struct ScModuleSummary {
  /// Identifier name.
  std::string name;
  /// Port declarations.
  std::vector<ScPort> ports;
  /// Sockets.
  std::vector<ScSocket> sockets;
  /// Sub instances.
  std::vector<ScSubInstance> sub_instances;
  /// Signal declarations or references.
  std::vector<std::string> signals;
  /// Processes.
  std::vector<std::string> processes;
};

/// Emits a deterministic, compilable IEEE 1666-2023 SystemC `SC_MODULE` header
/// from a verified `sv::ir_rtl::Netlist`.
[[nodiscard]] Result<std::string> EmitSystemC(const ir_rtl::Netlist& nl,
                                              const EmitSystemCOptions& options = {});

/// Parses a SystemC `SC_MODULE` RTL header (`sc_in`/`sc_out`/`sc_inout`,
/// `sc_signal`, `SC_METHOD` combinational + clocked assignments) into a
/// canonical `sv::ir_rtl::Netlist`.
[[nodiscard]] Result<ir_rtl::Netlist> ParseSystemCModule(std::string_view sc_source);

/// Emits deterministic IEEE 1800-2023 SystemVerilog RTL from a verified
/// `sv::ir_rtl::Netlist`.
[[nodiscard]] Result<std::string> EmitSystemVerilog(const ir_rtl::Netlist& nl);

/// Emits a deterministic UVM-SystemC + CRAVE + FC4SC C++ testbench header from
/// a parsed SystemVerilog `CompilationUnit`.
[[nodiscard]] Result<std::string> EmitUvmTestbench(const syntax::CompilationUnit& unit,
                                                   const EmitUvmOptions& options = {});

/// Extracts structural SystemC 3.0 & TLM-2.0 hierarchy summaries (modules,
/// ports, TLM-2.0 sockets, signals, processes, and child module instances).
[[nodiscard]] Result<std::vector<ScModuleSummary>> ExtractSystemCHierarchy(
    std::string_view sc_source);

/// Ingests SystemC / TLM-2.0 structural entities (`kScModule`, `kPort`,
/// `kScSocket`, `kVar`, `kProcess`, `kInstance`) into `graph` and attaches
/// `"sc.object"` Applied Domain Overlay opinions (`kind`, `socket_role`,
/// `bus_width`, `source_uri`) under `LayerPrecedence::kFunctionalDefault`.
[[nodiscard]] Status IngestSystemCToGraph(
    spine::DesignGraph& graph, std::string_view source_uri, std::string_view sc_source,
    const CancellationToken& cancel = CancellationToken::None());

/// Registers the built-in `"svlang.frontend.systemc"` frontend & overlay schema
/// plugin (`.sc.h`, `.sc.hpp`, `.sysc.h`, schema `"sc.object"`) into `registry`.
[[nodiscard]] Status RegisterSystemCPlugin(plugin::PluginRegistry& registry);

}  // namespace sv::ir_sc
