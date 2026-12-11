// =============================================================================
// sv/ir_sdc/sdc.hpp — Synopsys Design Constraints (SDC) Frontend & Overlays
// =============================================================================
//
// Zero-dependency pure-C++23 SDC timing constraint parser and OpenUSD-style
// multi-apply named overlay applier integrated with `sv::spine::DesignGraph`
// and `sv::plugin::PluginRegistry`:
//   - Parses `create_clock`, `create_generated_clock`, `set_input_delay`,
//     `set_output_delay`, `set_false_path`, `set_multicycle_path`, and
//     `set_clock_groups` (with `#` comments and backslash line continuations).
//   - Matches target ports/pins/nets against `DesignGraph` entities using
//     `CanonicalPath::MatchesGlob` and leaf-name resolution.
//   - Applies multi-mode named overlay schemas (`"sdc.clock:<mode>"`,
//     `"sdc.io_delay:<mode>"`, `"sdc.exception:<mode>"`) under
//     `LayerPrecedence::kModeOverlay` with full provenance.
// =============================================================================

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "sv/base/cancel.hpp"
#include "sv/base/error.hpp"
#include "sv/plugin/registry.hpp"
#include "sv/spine/design_graph.hpp"

namespace sv::ir_sdc {

/// Parsed SDC primary or generated clock definition.
struct SdcClock {
  std::string name;
  double period_ns = 0.0;
  std::vector<double> waveform;
  std::vector<std::string> targets;
  bool is_generated = false;
  std::string source_target;
};

/// Parsed SDC input or output boundary delay constraint.
struct SdcIoDelay {
  bool is_input = true;
  std::string clock_name;
  double delay_ns = 0.0;
  std::vector<std::string> targets;
};

/// Parsed SDC timing exception (`false_path`, `multicycle_path`, or `clock_groups`).
struct SdcException {
  std::string kind;  ///< `"false_path"`, `"multicycle_path"`, or `"clock_groups"`.
  std::vector<std::string> from;
  std::vector<std::string> to;
  uint32_t multiplier = 0;
  bool async_groups = false;
};

/// Mode-tagged collection of parsed SDC timing constraints.
struct SdcConstraints {
  std::string mode_name = "default";
  std::vector<SdcClock> clocks;
  std::vector<SdcIoDelay> io_delays;
  std::vector<SdcException> exceptions;
};

/// Parses an SDC text buffer into structured timing constraints tagged with `mode_name`.
[[nodiscard]] Result<SdcConstraints> ParseSdc(std::string_view source,
                                              std::string_view mode_name = "default");

/// Infers a standard timing mode name (`"func"`, `"scan"`, `"mbist"`) from a
/// source URI stem (e.g., `"constraints/mbist.sdc"` -> `"mbist"`), falling back
/// to `"default"` for unrecognised stems.
[[nodiscard]] std::string InferSdcModeFromPath(std::string_view source_uri);

/// Applies parsed SDC constraints onto matching entities in `graph` as OpenUSD-style
/// multi-apply named overlays (`"sdc.clock:<mode>"`, `"sdc.io_delay:<mode>"`,
/// `"sdc.exception:<mode>"`) under `LayerPrecedence::kModeOverlay`.
[[nodiscard]] Status ApplySdcOverlay(spine::DesignGraph& graph, const SdcConstraints& sdc,
                                     std::string_view source_uri = {},
                                     const CancellationToken& cancel = CancellationToken::None());

/// Serializes `sdc` to deterministic RFC 8259 JSON.
[[nodiscard]] std::string DumpSdcJson(const SdcConstraints& sdc);

/// Registers the built-in `"svlang.frontend.sdc"` frontend & overlay schema plugin
/// (`kFrontend | kOverlaySchema`, extension `".sdc"`, schema `"sdc.clock"`).
[[nodiscard]] Status RegisterSdcPlugin(plugin::PluginRegistry& registry);

}  // namespace sv::ir_sdc
