// =============================================================================
// sv/query/workspace.hpp — Incremental Compilation Unit Dependency Graph
// =============================================================================
//
// Layer 0 (`sv::query`, depends ONLY on `sv::base`):
//   Tracks per-unit include, package-definition, and package-import edges,
//   computes transitive blast-radius sets (`AffectedUnits`), and produces
//   deterministic package-dependency compilation order (`PackageTopologicalOrder`).
// =============================================================================

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace sv::query {

/// Dependency and interface summary for one parsed compilation unit.
struct UnitDepSummary {
  std::string path;
  std::vector<std::string> included_files;
  std::vector<std::string> defined_packages;
  std::vector<std::string> imported_packages;
  std::vector<std::string> defined_units;
  uint64_t interface_hash = 0;
};

/// Incremental unit dependency graph supporting transitive invalidation and
/// package-dependency topological ordering.
class CompilationGraph {
 public:
  CompilationGraph() = default;

  /// Inserts or replaces the dependency summary for `summary.path`.
  void UpsertUnit(UnitDepSummary summary);

  /// Removes `path` and all its outgoing/reverse edges. Returns true if present.
  bool RemoveUnit(std::string_view path);

  /// Returns all unit paths transitively affected when `changed_paths` change
  /// (direct units, units including changed headers, and transitive package importers).
  [[nodiscard]] std::vector<std::string> AffectedUnits(
      std::span<const std::string_view> changed_paths) const;

  /// Returns unit paths ordered so units defining packages precede units importing them.
  [[nodiscard]] std::vector<std::string> PackageTopologicalOrder() const;

  /// Looks up a unit summary by path (`nullptr` if absent).
  [[nodiscard]] const UnitDepSummary* GetUnit(std::string_view path) const noexcept;

  /// Returns a combined interface hash across all units defining `package_name`.
  [[nodiscard]] uint64_t PackageInterfaceHash(std::string_view package_name) const noexcept;

  /// Returns the number of tracked compilation units.
  [[nodiscard]] size_t UnitCount() const noexcept { return units_.size(); }

 private:
  void UnlinkUnit(std::string_view norm_path, const UnitDepSummary& summary);

  std::unordered_map<std::string, UnitDepSummary> units_;
  std::unordered_map<std::string, std::unordered_set<std::string>> include_to_units_;
  std::unordered_map<std::string, std::unordered_set<std::string>> pkg_to_definers_;
  std::unordered_map<std::string, std::unordered_set<std::string>> pkg_to_importers_;
};

}  // namespace sv::query
