/// @file
/// @brief Hydra-2.0-Style Lazy Merging View Index
///
///
/// Lazily composes a static `const sv::spine::DesignGraph&` with optional
/// attached `const sv::db::CausalTrace*` sidecars and an optional
/// `const sv::views::UiState*` onto paginated, byte-budgeted viewport queries
/// without mutating or copying the underlying design graph or traces.

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "sv/base/cancel.hpp"
#include "sv/base/error.hpp"
#include "sv/base/ids.hpp"
#include "sv/db/svdb.hpp"
#include "sv/spine/design_graph.hpp"
#include "sv/views/ui_bridge.hpp"

namespace sv::views {

/// Bounded, paginated viewport query against `MergingViewIndex`.
struct ViewportQuery {
  /// Path glob.
  std::string path_glob = "**";
  /// At time.
  std::optional<uint64_t> at_time;
  /// Opaque pagination cursor.
  size_t cursor = 0;
  /// Maximum number of returned items.
  size_t limit = 64;
  /// Maximum output byte budget.
  size_t budget_bytes = 65536;
};

/// Lazily fused view of one design entity across static RTL, overlays, trace, and UI state.
struct MergedEntityView {
  /// Unique identifier.
  EntityId id = EntityId::Invalid();
  /// File or hierarchical canonical path.
  std::string path;
  /// Discriminator kind tag.
  std::string kind;
  /// Bit width.
  uint32_t width = 0;
  /// Power domain.
  std::optional<std::string> power_domain;
  /// Live value.
  std::optional<std::string> live_value;
  /// Live driver.
  std::optional<EntityId> live_driver;
  /// Highlighted.
  bool highlighted = false;
  /// Overlay schemas.
  std::vector<std::string> overlay_schemas;
};

/// Paginated, byte-budgeted page returned by `MergingViewIndex::QueryViewport`.
struct MergedViewportPage {
  /// Contained declaration or clause items.
  std::vector<MergedEntityView> items;
  /// Total matched.
  size_t total_matched = 0;
  /// Next cursor.
  std::optional<size_t> next_cursor;
  /// Truncated by budget.
  bool truncated_by_budget = false;

  /// Serializes this viewport page into deterministic RFC 8259 JSON.
  [[nodiscard]] std::string ToJson() const;
};

/// Zero-copy lazy view composer over `DesignGraph`, `CausalTrace` sidecars, and `UiState`.
class MergingViewIndex {
 public:
  /// Constructs a read-only view index bound to `graph` (caller retains ownership).
  explicit MergingViewIndex(const spine::DesignGraph& graph) noexcept;

  /// Attaches a non-owning `CausalTrace` sidecar and indexes its events by `EntityId`.
  /// Passing `nullptr` is a safe no-op.
  void AttachTrace(const db::CausalTrace* trace);

  /// Detaches all previously attached traces.
  void ClearTraces() noexcept;

  /// Returns the number of currently attached traces.
  [[nodiscard]] size_t TraceCount() const noexcept { return traces_.size(); }

  /// Returns the underlying immutable `DesignGraph`.
  [[nodiscard]] const spine::DesignGraph& Graph() const noexcept { return graph_; }

  /// Queries a glob-filtered, paginated, byte-budgeted slice of merged entity views.
  [[nodiscard]] Result<MergedViewportPage> QueryViewport(
      const ViewportQuery& query, const UiState* ui = nullptr,
      const CancellationToken& cancel = CancellationToken::None()) const;

  /// Resolves the latest `CausalEvent` for `entity` whose `time_or_cycle <= time`.
  /// Ties at equal timestamps are broken in favor of later trace/event order.
  [[nodiscard]] std::optional<db::CausalEvent> ResolveValueAtTime(EntityId entity,
                                                                  uint64_t time) const;

 private:
  struct IndexedEventRef {
    uint64_t time_or_cycle = 0;
    size_t trace_index = 0;
    size_t event_index = 0;
  };

  const spine::DesignGraph& graph_;
  std::vector<const db::CausalTrace*> traces_;
  std::unordered_map<EntityId, std::vector<IndexedEventRef>> entity_events_;
};

}  // namespace sv::views
