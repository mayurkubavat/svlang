/// @file
/// @brief Unified Multi-Domain EDA Design Graph
///
///
/// Bridges SystemVerilog elaboration (`sv::sema::ElaboratedDesign`), word-level
/// RTL netlist (`sv::ir_rtl::Netlist`), IEEE 1801 UPF power intent
/// (`sv::ir_power::PowerIntent`), and external plugin domains (SystemC, SDC,
/// RDL) into a single dense-ID entity/edge graph with OpenUSD-style overlays.
///
/// Core properties:
///   - Distinguishes nets (`kNet`) from variables (`kVar`), ports (`kPort`),
///     memories (`kMemory`), processes (`kProcess`), UPF objects, and SystemC.
///   - Bounded, cancellable BFS fanin/fanout cones (`FaninCone` / `FanoutCone`).
///   - Power-domain crossing detection (`FindPowerCrossings`) honoring overlays.
///   - Byte-budgeted RFC 8259 JSON export for MCP/LSP/agent consumers.

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "sv/base/cancel.hpp"
#include "sv/base/error.hpp"
#include "sv/base/ids.hpp"
#include "sv/ir_power/upf.hpp"
#include "sv/ir_rtl/netlist.hpp"
#include "sv/sema/elab.hpp"
#include "sv/spine/canonical_path.hpp"
#include "sv/spine/overlay.hpp"

namespace sv::spine {

/// Cross-domain entity discriminator (explicitly distinguishing `kNet` vs `kVar`).
enum class EntityKind : uint8_t {
  kRoot = 0,
  kModule,
  kInstance,
  kPort,
  kNet,
  kVar,
  kProcess,
  kMemory,
  kPowerDomain,
  kPowerSwitch,
  kIsolationRule,
  kScModule,
  kScSocket,
  kCustom,
};

/// Returns the canonical lowercase string name for `kind`.
[[nodiscard]] std::string_view EntityKindName(EntityKind kind) noexcept;

/// Universal entity record stored densely in `DesignGraph` by `EntityId`.
struct EntityRecord {
  /// Unique identifier.
  EntityId id = EntityId::Invalid();
  /// Parent entity or scope reference.
  EntityId parent = EntityId::Invalid();
  /// Discriminator kind tag.
  EntityKind kind = EntityKind::kCustom;
  /// Identifier name.
  std::string name;
  /// File or hierarchical canonical path.
  CanonicalPath path;
  /// Bit width.
  uint32_t width = 0;
  /// True when interpreted as signed.
  bool is_signed = false;
  /// Domain tag.
  std::string domain_tag;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Directed typed relationship between two entities.
struct EdgeRecord {
  /// Source entity or endpoint.
  EntityId src = EntityId::Invalid();
  /// Destination entity or endpoint.
  EntityId dst = EntityId::Invalid();
  std::string kind;  ///< e.g. "drives", "loads", "contains", "power_domain", "isolated_by"
};

/// Bounded fanin or fanout cone slice rooted at `root`.
struct ConeSlice {
  /// Root.
  EntityId root = EntityId::Invalid();
  /// Graph or cone nodes.
  std::vector<EntityId> nodes;
  /// Directed graph edges.
  std::vector<EdgeRecord> edges;
  /// True if output was truncated to fit `budget_bytes`.
  bool truncated = false;
};

/// Cross-power-domain `"drives"` edge with isolation status.
struct PowerCrossing {
  /// Source entity or endpoint.
  EntityId src = EntityId::Invalid();
  /// Destination entity or endpoint.
  EntityId dst = EntityId::Invalid();
  /// Src domain.
  std::string src_domain;
  /// Dst domain.
  std::string dst_domain;
  /// Flag indicating whether has isolation.
  bool has_isolation = false;
  /// Isolation rule.
  std::string isolation_rule;
};

/// Unified multi-domain entity/edge graph with layered domain overlays.
class DesignGraph {
 public:
  DesignGraph() = default;

  /// Adds an entity under `parent` (`EntityId::Invalid()` for top-level/root) and
  /// returns its dense `EntityId`. Automatically links `parent -> id` via `"contains"`.
  [[nodiscard]] EntityId AddEntity(EntityId parent, EntityKind kind, std::string name,
                                   uint32_t width = 0, bool is_signed = false,
                                   std::string domain_tag = {},
                                   SourceLoc loc = SourceLoc::Unknown());

  /// Adds a directed typed edge `src -> dst` (deduplicates identical `(src, dst, kind)`).
  void AddEdge(EntityId src, EntityId dst, std::string kind);

  /// Builds a unified `DesignGraph` from optional elaborated SV hierarchy, word-level
  /// RTL netlist, and IEEE 1801 UPF power intent.
  [[nodiscard]] static Result<DesignGraph> Build(
      const sema::ElaboratedDesign* elab, const ir_rtl::Netlist* nl,
      const ir_power::PowerIntent* upf,
      const CancellationToken& cancel = CancellationToken::None());

  /// Merges elaborated SV hierarchy and/or RTL netlist into this graph.
  [[nodiscard]] Status MergeDesign(const sema::ElaboratedDesign* elab, const ir_rtl::Netlist* nl,
                                   const CancellationToken& cancel = CancellationToken::None());

  /// Applies IEEE 1801 UPF power intent into this graph as `kSocSublayer` overlays and entities.
  [[nodiscard]] Status ApplyPowerIntent(
      const ir_power::PowerIntent& upf, std::string source_uri = {},
      const CancellationToken& cancel = CancellationToken::None());

  /// Returns the total number of entities in the graph.
  [[nodiscard]] size_t EntityCount() const noexcept { return entities_.size(); }

  /// Returns the entity record for `id`, or `nullptr` if invalid/out-of-range.
  [[nodiscard]] const EntityRecord* GetEntity(EntityId id) const noexcept;

  /// Returns a mutable entity record for `id`, or `nullptr` if invalid/out-of-range.
  [[nodiscard]] EntityRecord* GetEntityMutable(EntityId id) noexcept;

  /// Looks up an entity by canonical slash path or dotted hierarchical path.
  [[nodiscard]] std::optional<EntityId> FindByPath(std::string_view path) const;

  /// Returns direct child entity IDs of `parent` (empty span if none or invalid).
  [[nodiscard]] std::span<const EntityId> Children(EntityId parent) const noexcept;

  /// Returns read-only access to the attached `OverlayRegistry`.
  [[nodiscard]] const OverlayRegistry& Overlays() const noexcept { return overlays_; }

  /// Returns mutable access to the attached `OverlayRegistry`.
  [[nodiscard]] OverlayRegistry& Overlays() noexcept { return overlays_; }

  /// Returns all directed edges in insertion order.
  [[nodiscard]] const std::vector<EdgeRecord>& Edges() const noexcept { return edges_; }

  /// Resolves the effective power domain for `id` (checking `"upf.power_domain"` overlays
  /// first, then `domain_tag`, walking up the parent hierarchy).
  [[nodiscard]] std::string ResolvePowerDomain(EntityId id) const;

  /// Computes a bounded, cancellable BFS fanin cone following incoming `"drives"` edges.
  [[nodiscard]] Result<ConeSlice> FaninCone(
      EntityId root, uint32_t max_depth = 8, size_t max_nodes = 256,
      const CancellationToken& cancel = CancellationToken::None()) const;

  /// Computes a bounded, cancellable BFS fanout cone following outgoing `"drives"` edges.
  [[nodiscard]] Result<ConeSlice> FanoutCone(
      EntityId root, uint32_t max_depth = 8, size_t max_nodes = 256,
      const CancellationToken& cancel = CancellationToken::None()) const;

  /// Finds all `"drives"` edges crossing distinct non-empty power domains and checks
  /// whether an isolation rule/overlay covers each crossing.
  [[nodiscard]] std::vector<PowerCrossing> FindPowerCrossings() const;

  /// Exports up to `max_entities` entities as valid RFC 8259 JSON bounded by `budget_bytes`.
  [[nodiscard]] std::string ExportEntitiesJson(size_t max_entities = 256,
                                               size_t budget_bytes = 65536) const;

  /// Exports a `ConeSlice` as valid RFC 8259 JSON bounded by `budget_bytes`.
  [[nodiscard]] std::string ExportConeJson(const ConeSlice& cone,
                                           size_t budget_bytes = 65536) const;

 private:
  [[nodiscard]] EntityId EnsureRoot();
  [[nodiscard]] EntityId EnsureHierarchyPath(std::string_view raw_path, EntityKind leaf_kind,
                                             uint32_t width, bool is_signed, SourceLoc loc);

  std::vector<EntityRecord> entities_;
  std::vector<std::vector<EntityId>> children_;
  std::unordered_map<std::string, EntityId> path_index_;
  std::vector<EdgeRecord> edges_;
  std::vector<std::vector<size_t>> outgoing_drives_;
  std::vector<std::vector<size_t>> incoming_drives_;
  std::vector<std::vector<size_t>> isolated_by_edges_;
  OverlayRegistry overlays_;
};

}  // namespace sv::spine
