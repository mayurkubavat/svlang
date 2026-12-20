/// @file
/// @brief High-level workspace helper coordinating filelist ingestion with `AnalysisHost`.
///
/// Invariant: zero hidden global state; all queries run against pinned `AnalysisSnapshot`
/// instances.

#include "sv/query/workspace.hpp"

#include <algorithm>
#include <filesystem>
#include <functional>
#include <queue>
#include <utility>

#include "sv/base/vfs.hpp"

namespace sv::query {
namespace {

[[nodiscard]] std::string NormalizeUnitPath(std::string_view raw) {
  if (raw.empty()) {
    return {};
  }
  std::string s =
      sv::NormalizeVfsPath(std::filesystem::path(raw).lexically_normal().generic_string());
  while (s.size() > 2 && s.ends_with("/.")) {
    s.erase(s.size() - 2);
  }
  if (s.size() > 1 && s.back() == '/') {
    s.pop_back();
  }
  return s;
}

void EraseFromIndex(std::unordered_map<std::string, std::unordered_set<std::string>>& index,
                    const std::string& key, std::string_view unit_path) {
  const auto it = index.find(key);
  if (it == index.end()) {
    return;
  }
  it->second.erase(std::string(unit_path));
  if (it->second.empty()) {
    index.erase(it);
  }
}

}  // namespace

void CompilationGraph::UnlinkUnit(std::string_view norm_path, const UnitDepSummary& summary) {
  for (const std::string& inc : summary.included_files) {
    EraseFromIndex(include_to_units_, inc, norm_path);
  }
  for (const std::string& pkg : summary.defined_packages) {
    EraseFromIndex(pkg_to_definers_, pkg, norm_path);
  }
  for (const std::string& pkg : summary.imported_packages) {
    EraseFromIndex(pkg_to_importers_, pkg, norm_path);
  }
}

void CompilationGraph::UpsertUnit(UnitDepSummary summary) {
  summary.path = NormalizeUnitPath(summary.path);
  for (std::string& inc : summary.included_files) {
    inc = NormalizeUnitPath(inc);
  }

  if (const auto it = units_.find(summary.path); it != units_.end()) {
    UnlinkUnit(summary.path, it->second);
  }

  for (const std::string& inc : summary.included_files) {
    if (!inc.empty()) {
      include_to_units_[inc].insert(summary.path);
    }
  }
  for (const std::string& pkg : summary.defined_packages) {
    if (!pkg.empty()) {
      pkg_to_definers_[pkg].insert(summary.path);
    }
  }
  for (const std::string& pkg : summary.imported_packages) {
    if (!pkg.empty()) {
      pkg_to_importers_[pkg].insert(summary.path);
    }
  }

  units_.insert_or_assign(summary.path, std::move(summary));
}

bool CompilationGraph::RemoveUnit(std::string_view path) {
  const std::string norm = NormalizeUnitPath(path);
  const auto it = units_.find(norm);
  if (it == units_.end()) {
    return false;
  }
  UnlinkUnit(norm, it->second);
  units_.erase(it);
  return true;
}

std::vector<std::string> CompilationGraph::AffectedUnits(
    std::span<const std::string_view> changed_paths) const {
  std::unordered_set<std::string> visited;
  std::queue<std::string> worklist;

  auto enqueue = [&](const std::string& unit_path) {
    if (visited.insert(unit_path).second) {
      worklist.push(unit_path);
    }
  };

  for (const std::string_view raw : changed_paths) {
    const std::string norm = NormalizeUnitPath(raw);
    if (norm.empty()) {
      continue;
    }
    if (units_.contains(norm)) {
      enqueue(norm);
    }
    if (const auto it = include_to_units_.find(norm); it != include_to_units_.end()) {
      for (const std::string& unit_path : it->second) {
        enqueue(unit_path);
      }
    }
  }

  while (!worklist.empty()) {
    const std::string cur = std::move(worklist.front());
    worklist.pop();
    const auto uit = units_.find(cur);
    if (uit == units_.end()) {
      continue;
    }
    for (const std::string& pkg : uit->second.defined_packages) {
      if (const auto iit = pkg_to_importers_.find(pkg); iit != pkg_to_importers_.end()) {
        for (const std::string& importer : iit->second) {
          enqueue(importer);
        }
      }
    }
  }

  std::vector<std::string> affected(visited.begin(), visited.end());
  std::ranges::sort(affected);
  return affected;
}

std::vector<std::string> CompilationGraph::PackageTopologicalOrder() const {
  std::vector<std::string> all_units;
  all_units.reserve(units_.size());
  for (const auto& [path, _] : units_) {
    all_units.push_back(path);
  }
  std::ranges::sort(all_units);

  std::unordered_map<std::string, size_t> in_degree;
  std::unordered_map<std::string, std::unordered_set<std::string>> adj;
  in_degree.reserve(all_units.size());
  for (const std::string& u : all_units) {
    in_degree.emplace(u, 0u);
  }

  for (const std::string& u : all_units) {
    const UnitDepSummary& summary = units_.at(u);
    for (const std::string& pkg : summary.imported_packages) {
      const auto dit = pkg_to_definers_.find(pkg);
      if (dit == pkg_to_definers_.end()) {
        continue;
      }
      for (const std::string& definer : dit->second) {
        if (definer == u) {
          continue;
        }
        if (adj[definer].insert(u).second) {
          ++in_degree[u];
        }
      }
    }
  }

  std::priority_queue<std::string, std::vector<std::string>, std::greater<>> ready;
  for (const std::string& u : all_units) {
    if (in_degree[u] == 0u) {
      ready.push(u);
    }
  }

  std::vector<std::string> ordered;
  ordered.reserve(all_units.size());
  std::unordered_set<std::string> emitted;
  emitted.reserve(all_units.size());

  while (!ready.empty()) {
    std::string cur = ready.top();
    ready.pop();
    if (!emitted.insert(cur).second) {
      continue;
    }
    ordered.push_back(cur);
    if (const auto ait = adj.find(cur); ait != adj.end()) {
      for (const std::string& next : ait->second) {
        auto& deg = in_degree[next];
        if (deg > 0u) {
          --deg;
        }
        if (deg == 0u) {
          ready.push(next);
        }
      }
    }
  }

  // Deterministic fallback if a cyclic package import exists.
  for (const std::string& u : all_units) {
    if (emitted.insert(u).second) {
      ordered.push_back(u);
    }
  }

  return ordered;
}

const UnitDepSummary* CompilationGraph::GetUnit(std::string_view path) const noexcept {
  const auto it = units_.find(NormalizeUnitPath(path));
  if (it == units_.end()) {
    return nullptr;
  }
  return &it->second;
}

uint64_t CompilationGraph::PackageInterfaceHash(std::string_view package_name) const noexcept {
  const auto dit = pkg_to_definers_.find(std::string(package_name));
  if (dit == pkg_to_definers_.end() || dit->second.empty()) {
    return 0ULL;
  }
  std::vector<std::string_view> paths;
  paths.reserve(dit->second.size());
  for (const std::string& p : dit->second) {
    paths.emplace_back(p);
  }
  std::ranges::sort(paths);
  uint64_t h = 14695981039346656037ULL;
  constexpr uint64_t kPrime = 1099511628211ULL;
  for (const std::string_view p : paths) {
    const auto uit = units_.find(std::string(p));
    if (uit != units_.end()) {
      h ^= uit->second.interface_hash;
      h *= kPrime;
    }
  }
  return h;
}

}  // namespace sv::query
