// =============================================================================
// sv/dap_wcp/wcp.hpp — Surfer-Compatible Waveform Control Protocol (WCP) Server
// =============================================================================
//
// Zero-dependency pure JSON WCP message handler driving a `sv::views::UiBridge`
// and an optional `const sv::spine::DesignGraph*` for signal-path validation.
//
// Supported commands:
//   - `greeting`
//   - `get_item_list`
//   - `add_variables` (validates against `DesignGraph` when attached)
//   - `remove_items`
//   - `set_cursor`
//   - `focus_time`
//   - `highlight_cone`
//   - `add_annotation`
//   - `get_state` (returns `UiState::ToJson()`)
// =============================================================================

#pragma once

#include <string>
#include <string_view>

#include "sv/spine/design_graph.hpp"
#include "sv/views/ui_bridge.hpp"

namespace sv::dap_wcp {

/// Pure in-process JSON handler implementing the Waveform Control Protocol (WCP).
class WcpServer {
 public:
  /// Constructs a WCP server bound to `bridge` and an optional immutable `graph`.
  explicit WcpServer(views::UiBridge& bridge, const spine::DesignGraph* graph = nullptr) noexcept;

  /// Attaches or detaches the `DesignGraph` used to validate signal paths.
  void SetDesignGraph(const spine::DesignGraph* graph) noexcept { graph_ = graph; }

  /// Returns the currently attached `DesignGraph` (or `nullptr`).
  [[nodiscard]] const spine::DesignGraph* DesignGraph() const noexcept { return graph_; }

  /// Returns the bound `UiBridge`.
  [[nodiscard]] views::UiBridge& Bridge() noexcept { return bridge_; }

  /// Handles a single JSON WCP command message and returns an RFC 8259 JSON response.
  [[nodiscard]] std::string HandleMessage(std::string_view json);

 private:
  views::UiBridge& bridge_;
  const spine::DesignGraph* graph_ = nullptr;
};

}  // namespace sv::dap_wcp
