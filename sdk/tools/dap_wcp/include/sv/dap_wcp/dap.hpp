// =============================================================================
// sv/dap_wcp/dap.hpp — Debug Adapter Protocol (DAP v1.71) for Sim & Formal Traces
// =============================================================================
//
// Pure zero-dependency JSON-RPC DAP handler stepping interactively forward and
// backward over any `sv::db::CausalTrace` (`origin == "sim"` simulation waveforms
// or `origin == "formal"` BTOR2/SMT counterexamples). Resolves live signal
// values via `sv::views::MergingViewIndex::ResolveValueAtTime` and optionally
// auto-syncs a `sv::views::UiBridge` cursor and causal cone on every step.
// =============================================================================

#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "sv/db/svdb.hpp"
#include "sv/spine/design_graph.hpp"
#include "sv/views/merging_view.hpp"
#include "sv/views/ui_bridge.hpp"

namespace sv::dap_wcp {

/// Pure in-process DAP v1.71 server over `CausalTrace`, `DesignGraph`, and `UiBridge`.
class DapServer {
 public:
  /// Constructs a DAP server bound to an optional trace, design graph, and UI bridge.
  explicit DapServer(const db::CausalTrace* trace = nullptr,
                     const spine::DesignGraph* graph = nullptr, views::UiBridge* bridge = nullptr);

  /// Attaches or replaces the active `CausalTrace` and rebuilds the step timeline.
  void AttachTrace(const db::CausalTrace* trace);

  /// Attaches or replaces the `DesignGraph` used for symbol paths, overlays, and views.
  void SetDesignGraph(const spine::DesignGraph* graph);

  /// Attaches or clears the `UiBridge` synchronized on launch and step operations.
  void SetUiBridge(views::UiBridge* bridge) noexcept;

  /// Adds a timestamp/cycle breakpoint honored by `continue`.
  void AddBreakpointTime(uint64_t time);

  /// Clears all configured timestamp/cycle breakpoints.
  void ClearBreakpoints();

  /// Returns the current 0-based index into the unique sorted trace timeline.
  [[nodiscard]] size_t CurrentStepIndex() const noexcept;

  /// Returns the timestamp/cycle at the current step, or `std::nullopt` if empty.
  [[nodiscard]] std::optional<uint64_t> CurrentTime() const noexcept;

  /// Returns the total number of unique timestamps/cycles in the attached trace.
  [[nodiscard]] size_t TotalSteps() const noexcept;

  /// Returns true after a `disconnect` request has been handled.
  [[nodiscard]] bool IsDisconnected() const noexcept;

  /// Handles a single DAP JSON request and returns an RFC 8259 JSON DAP response.
  [[nodiscard]] std::string HandleRequest(std::string_view json);

 private:
  void RebuildIndicesLocked();
  void SyncUiLocked();
  [[nodiscard]] std::optional<db::CausalEvent> ResolveEntityAtTimeLocked(EntityId entity,
                                                                         uint64_t time) const;
  [[nodiscard]] std::string FormatEntityPathLocked(EntityId entity) const;
  [[nodiscard]] std::string FormatEntityTypeLocked(EntityId entity) const;
  [[nodiscard]] std::optional<EntityId> LookupEntityLocked(std::string_view expr) const;
  [[nodiscard]] std::string ThreadNameLocked() const;
  [[nodiscard]] uint64_t NextSeqLocked() noexcept;

  mutable std::mutex mu_;
  const db::CausalTrace* trace_ = nullptr;
  const spine::DesignGraph* graph_ = nullptr;
  views::UiBridge* bridge_ = nullptr;
  std::unique_ptr<views::MergingViewIndex> merging_index_;
  std::vector<uint64_t> timeline_;
  std::vector<EntityId> trace_entities_;
  std::set<uint64_t> breakpoint_times_;
  size_t step_index_ = 0;
  uint64_t next_seq_ = 1;
  bool initialized_ = false;
  bool launched_ = false;
  bool configured_ = false;
  bool disconnected_ = false;
};

}  // namespace sv::dap_wcp
