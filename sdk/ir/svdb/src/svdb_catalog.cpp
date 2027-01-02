/// @file
/// @brief Logical library catalog analysis, dependency graph construction, invalidation,
///        and incremental compilation-unit assembly (`sv::db`).

#include <algorithm>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "sv/base/hash.hpp"
#include "sv/db/svdb.hpp"
#include "sv/sema/elab.hpp"
#include "sv/syntax/interface_summary.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/preprocessor.hpp"
#include "sv/syntax/source.hpp"
#include "svdb_internal.hpp"

namespace sv::db {

using detail::ReadFileBytes;

namespace {

[[nodiscard]] uint64_t ComputeUnitContentHash(std::string_view library, std::string_view source,
                                              const std::vector<std::string>& defines) noexcept {
  Blake3Hasher h = Blake3Hasher::WithDomain("sv.db.catalog.unit_content.v1");
  h.UpdateLengthPrefixed(library);
  h.UpdateLengthPrefixed(source);
  h.UpdateU64(static_cast<uint64_t>(defines.size()));
  for (const std::string& d : defines) {
    h.UpdateLengthPrefixed(d);
  }
  return h.Finalize128().lo;
}

}  // namespace

Result<AnalyzedLibraryUnit> AnalyzeLibraryUnit(std::string_view library, std::string_view path,
                                               std::string_view source,
                                               const syntax::PreprocessOptions& pp_opts,
                                               syntax::FeatureFlags features,
                                               DiagnosticBag* diags) {
  syntax::SourceManager sm;
  const uint32_t root_fid = sm.AddBuffer(std::string(path), std::string(source));
  syntax::PreprocessOptions opts = pp_opts;
  if (diags != nullptr && opts.diagnostics == nullptr) {
    opts.diagnostics = diags;
  }
  syntax::Preprocessor pp(sm, std::move(opts));
  SV_ASSIGN_OR_RETURN(syntax::PreprocessOutput pp_out, pp.PreprocessFiles({root_fid}));
  SV_ASSIGN_OR_RETURN(syntax::CompilationUnit cu,
                      syntax::ParseTokens(pp_out, features, &sm, diags));

  AnalyzedLibraryUnit rec;
  rec.library = library.empty() ? "work" : std::string(library);
  rec.path = std::string(path);
  rec.source_snapshot = std::string(source);

  rec.defines.reserve(pp_opts.initial_defines.size());
  for (const auto& [k, v] : pp_opts.initial_defines) {
    if (v.empty()) {
      rec.defines.push_back(k);
    } else {
      std::string def;
      def.reserve(k.size() + 1u + v.size());
      def.append(k);
      def.push_back('=');
      def.append(v);
      rec.defines.push_back(std::move(def));
    }
  }
  std::ranges::sort(rec.defines);
  rec.content_hash = ComputeUnitContentHash(rec.library, source, rec.defines);

  for (size_t i = 1u; i < sm.Files().size(); ++i) {
    rec.included_files.push_back(sm.Files()[i].path);
  }
  std::ranges::sort(rec.included_files);
  const auto inc_dup = std::ranges::unique(rec.included_files);
  rec.included_files.erase(inc_dup.begin(), inc_dup.end());

  const syntax::ReducedInterfaceSummary bmi = syntax::ExtractReducedInterfaceSummary(
      cu, rec.included_files, diags != nullptr && diags->HasErrors());

  std::set<std::string> def_mods;
  std::set<std::string> def_cfgs;
  for (const syntax::ModuleDecl& mod : cu.modules) {
    def_mods.insert(mod.name);
    if (mod.is_cell) {
      rec.is_cell = true;
    }
  }
  for (const syntax::ConfigDecl& cfg : cu.configs) {
    def_cfgs.insert(cfg.name);
  }

  rec.defined_packages = bmi.defined_packages;
  rec.defined_modules.assign(def_mods.begin(), def_mods.end());
  rec.defined_configs.assign(def_cfgs.begin(), def_cfgs.end());
  rec.imported_packages = bmi.imported_packages;
  rec.instantiated_cells = bmi.referenced_units;
  rec.interface_hash_128 = bmi.interface_hash;
  rec.interface_hash = bmi.interface_hash.lo;

  SV_ASSIGN_OR_RETURN(rec.cached_preprocessed_unit,
                      detail::EncodePreprocessedUnitSection(pp_out, sm));
  return rec;
}

Result<AnalyzedLibraryUnit> AnalyzeLibraryFile(std::string_view library,
                                               const std::filesystem::path& path,
                                               const syntax::PreprocessOptions& pp_opts,
                                               syntax::FeatureFlags features,
                                               DiagnosticBag* diags) {
  SV_ASSIGN_OR_RETURN(const std::vector<uint8_t> bytes, ReadFileBytes(path));
  std::string text(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  return AnalyzeLibraryUnit(library, path.string(), text, pp_opts, features, diags);
}

void BuildLibraryDependencyGraph(LogicalLibraryCatalog& catalog) {
  std::vector<std::string> order = catalog.search_order;
  for (const AnalyzedLibraryUnit& u : catalog.units) {
    if (std::ranges::find(order, u.library) == order.end()) {
      order.push_back(u.library);
    }
  }

  std::unordered_map<std::string, std::vector<size_t>> pkg_providers;
  std::unordered_map<std::string, std::vector<size_t>> mod_providers;
  for (size_t i = 0; i < catalog.units.size(); ++i) {
    for (const std::string& p : catalog.units[i].defined_packages) {
      pkg_providers[p].push_back(i);
    }
    for (const std::string& m : catalog.units[i].defined_modules) {
      mod_providers[m].push_back(i);
    }
  }

  auto pick_provider = [&](const std::string& from_lib,
                           const std::vector<size_t>& cands) -> std::optional<size_t> {
    if (cands.empty()) {
      return std::nullopt;
    }
    for (const size_t idx : cands) {
      if (catalog.units[idx].library == from_lib) {
        return idx;
      }
    }
    for (const std::string& lib : order) {
      for (const size_t idx : cands) {
        if (catalog.units[idx].library == lib) {
          return idx;
        }
      }
    }
    return cands.front();
  };

  std::vector<LibraryDependencyEdge> edges;
  for (size_t i = 0; i < catalog.units.size(); ++i) {
    const AnalyzedLibraryUnit& u = catalog.units[i];
    for (const std::string& pkg : u.imported_packages) {
      if (const auto it = pkg_providers.find(pkg); it != pkg_providers.end()) {
        if (const auto target = pick_provider(u.library, it->second);
            target.has_value() && *target != i) {
          edges.push_back(LibraryDependencyEdge{
              .from_library = u.library,
              .from_path = u.path,
              .to_library = catalog.units[*target].library,
              .to_path = catalog.units[*target].path,
              .kind = LibraryDepKind::kPackageImport,
              .symbol = pkg,
          });
        }
      }
    }
    for (const std::string& cell : u.instantiated_cells) {
      if (const auto it = mod_providers.find(cell); it != mod_providers.end()) {
        if (const auto target = pick_provider(u.library, it->second);
            target.has_value() && *target != i) {
          edges.push_back(LibraryDependencyEdge{
              .from_library = u.library,
              .from_path = u.path,
              .to_library = catalog.units[*target].library,
              .to_path = catalog.units[*target].path,
              .kind = LibraryDepKind::kCellInstantiation,
              .symbol = cell,
          });
        }
      }
    }
  }

  auto edge_key = [](const LibraryDependencyEdge& e) {
    return std::tie(e.from_library, e.from_path, e.to_library, e.to_path, e.kind, e.symbol);
  };
  std::ranges::sort(edges, [&](const LibraryDependencyEdge& a, const LibraryDependencyEdge& b) {
    return edge_key(a) < edge_key(b);
  });
  const auto edge_dup = std::ranges::unique(
      edges, [&](const LibraryDependencyEdge& a, const LibraryDependencyEdge& b) {
        return edge_key(a) == edge_key(b);
      });
  edges.erase(edge_dup.begin(), edge_dup.end());
  catalog.dependencies = std::move(edges);
}

std::vector<std::pair<std::string, std::string>> ComputeInvalidatedLibraryUnits(
    const LogicalLibraryCatalog& catalog,
    std::span<const std::pair<std::string, std::string>> changed_units) {
  auto make_key = [](const std::string& lib, const std::string& path) { return lib + '\0' + path; };
  std::unordered_map<std::string, std::vector<std::pair<std::string, std::string>>> rev;
  for (const LibraryDependencyEdge& e : catalog.dependencies) {
    rev[make_key(e.to_library, e.to_path)].emplace_back(e.from_library, e.from_path);
  }

  std::set<std::pair<std::string, std::string>> visited;
  std::deque<std::pair<std::string, std::string>> q;
  for (const auto& seed : changed_units) {
    if (visited.insert(seed).second) {
      q.push_back(seed);
    }
  }
  while (!q.empty()) {
    const auto cur = q.front();
    q.pop_front();
    if (const auto it = rev.find(make_key(cur.first, cur.second)); it != rev.end()) {
      for (const auto& dep : it->second) {
        if (visited.insert(dep).second) {
          q.push_back(dep);
        }
      }
    }
  }
  return {visited.begin(), visited.end()};
}

Result<syntax::CompilationUnit> AssembleCompilationUnitFromCatalog(
    const LogicalLibraryCatalog& catalog, syntax::SourceManager& sources,
    std::span<const std::string> library_order, syntax::FeatureFlags features,
    DiagnosticBag* diags) {
  std::vector<std::string> order(library_order.begin(), library_order.end());
  if (order.empty()) {
    order = catalog.search_order;
  }
  for (const AnalyzedLibraryUnit& u : catalog.units) {
    if (std::ranges::find(order, u.library) == order.end()) {
      order.push_back(u.library);
    }
  }
  auto lib_rank = [&](std::string_view lib) -> size_t {
    for (size_t i = 0; i < order.size(); ++i) {
      if (order[i] == lib) {
        return i;
      }
    }
    return order.size();
  };

  // Order units so library priority is respected for modules while package providers
  // precede package importers (Kahn topological sort on package-import edges).
  const size_t n = catalog.units.size();
  std::unordered_map<std::string, size_t> pkg_definer;
  for (size_t i = 0; i < n; ++i) {
    for (const std::string& p : catalog.units[i].defined_packages) {
      pkg_definer.try_emplace(p, i);
    }
  }
  std::vector<std::vector<size_t>> adj(n);
  std::vector<size_t> indeg(n, 0u);
  for (size_t i = 0; i < n; ++i) {
    std::unordered_set<size_t> added_deps;
    for (const std::string& imp : catalog.units[i].imported_packages) {
      if (const auto it = pkg_definer.find(imp);
          it != pkg_definer.end() && it->second != i && added_deps.insert(it->second).second) {
        adj[it->second].push_back(i);
        ++indeg[i];
      }
    }
  }

  std::vector<size_t> ready;
  for (size_t i = 0; i < n; ++i) {
    if (indeg[i] == 0u) {
      ready.push_back(i);
    }
  }
  auto cmp_unit = [&](size_t a, size_t b) {
    const size_t ra = lib_rank(catalog.units[a].library);
    const size_t rb = lib_rank(catalog.units[b].library);
    if (ra != rb) {
      return ra < rb;
    }
    return catalog.units[a].path < catalog.units[b].path;
  };
  std::vector<size_t> pkg_topo;
  pkg_topo.reserve(n);
  while (!ready.empty()) {
    std::ranges::sort(ready, cmp_unit);
    const size_t cur = ready.front();
    ready.erase(ready.begin());
    pkg_topo.push_back(cur);
    for (const size_t nxt : adj[cur]) {
      if (--indeg[nxt] == 0u) {
        ready.push_back(nxt);
      }
    }
  }
  for (size_t i = 0; i < n; ++i) {
    if (std::ranges::find(pkg_topo, i) == pkg_topo.end()) {
      pkg_topo.push_back(i);
    }
  }

  // Hydrate each analyzed unit directly from cached binary tokens when present,
  // falling back to preprocessing/lexing source_snapshot or on-disk file otherwise.
  std::vector<syntax::CompilationUnit> parsed(n);
  for (size_t i = 0; i < n; ++i) {
    const AnalyzedLibraryUnit& u = catalog.units[i];
    if (!u.cached_preprocessed_unit.empty()) {
      SV_ASSIGN_OR_RETURN(
          syntax::PreprocessOutput pp_out,
          detail::DecodePreprocessedUnitSection(u.cached_preprocessed_unit, sources));
      SV_ASSIGN_OR_RETURN(parsed[i], syntax::ParseTokens(pp_out, features, &sources, diags));
    } else {
      std::string src_text = u.source_snapshot;
      if (src_text.empty() && std::filesystem::is_regular_file(u.path)) {
        SV_ASSIGN_OR_RETURN(const std::vector<uint8_t> bytes, ReadFileBytes(u.path));
        src_text.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
      }
      syntax::PreprocessOptions pp_opts;
      for (const std::string& d : u.defines) {
        const size_t eq = d.find('=');
        if (eq == std::string::npos) {
          pp_opts.initial_defines.emplace(d, "");
        } else {
          pp_opts.initial_defines.emplace(d.substr(0, eq), d.substr(eq + 1u));
        }
      }
      for (const std::string& inc : u.include_dirs) {
        sources.AddIncludeDir(inc);
      }
      SV_ASSIGN_OR_RETURN(parsed[i], syntax::ParseSourceString(sources, u.path, std::move(src_text),
                                                               pp_opts, features, diags));
    }
    for (syntax::ModuleDecl& m : parsed[i].modules) {
      m.library_name = u.library;
    }
  }

  syntax::CompilationUnit merged;
  // Merge packages in package-topological order.
  for (const size_t idx : pkg_topo) {
    for (syntax::PackageDecl& p : parsed[idx].packages) {
      merged.packages.push_back(std::move(p));
    }
    for (syntax::ModuleItem& ui : parsed[idx].unit_items) {
      merged.unit_items.push_back(std::move(ui));
    }
    for (syntax::ConfigDecl& cfg : parsed[idx].configs) {
      merged.configs.push_back(std::move(cfg));
    }
  }

  // Merge modules in library search order so default name resolution honors `library_order`.
  std::vector<size_t> mod_order(n);
  for (size_t i = 0; i < n; ++i) {
    mod_order[i] = i;
  }
  std::ranges::sort(mod_order, cmp_unit);
  for (const size_t idx : mod_order) {
    for (syntax::ModuleDecl& m : parsed[idx].modules) {
      merged.modules.push_back(std::move(m));
    }
  }
  return merged;
}

Result<sema::ElaboratedDesign> ElaborateFromCatalog(const LogicalLibraryCatalog& catalog,
                                                    syntax::CompilationUnit& out_unit,
                                                    syntax::SourceManager& out_sources,
                                                    const sema::ElaborateOptions& elab_opts,
                                                    std::span<const std::string> library_order,
                                                    syntax::FeatureFlags features) {
  SV_ASSIGN_OR_RETURN(
      out_unit, AssembleCompilationUnitFromCatalog(catalog, out_sources, library_order, features,
                                                   elab_opts.diagnostics));
  sema::ElaborateOptions opts = elab_opts;
  if (opts.sources == nullptr) {
    opts.sources = &out_sources;
  }
  return sema::Elaborate(out_unit, opts);
}

}  // namespace sv::db
