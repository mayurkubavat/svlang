// =============================================================================
// sv/syntax/workspace_driver.hpp — Incremental Multi-File SV Workspace Driver
// =============================================================================
//
// Layer 1 (`sv::syntax`, depends on `sv::query` and `sv::base`):
//   Connects `sv::query::AnalysisHost`, `sv::query::FilelistResult`, and
//   `sv::query::CompilationGraph` with the SystemVerilog preprocessor and parser.
//   Provides memoized `ParseUnit`, topological `ParseAll`, and incremental
//   `ApplyFileEdit` with header & package-interface invalidation.
// =============================================================================

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "sv/base/diagnostic.hpp"
#include "sv/base/error.hpp"
#include "sv/base/vfs.hpp"
#include "sv/query/filelist.hpp"
#include "sv/query/host.hpp"
#include "sv/query/workspace.hpp"
#include "sv/syntax/ast.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/preprocessor.hpp"

namespace sv::syntax {

/// Memoized per-unit parse result cached inside `sv::query::AnalysisHost`.
struct ParsedUnitArtifact {
  std::string path;
  CompilationUnit unit;
  std::vector<Diagnostic> diagnostics;
  bool had_errors = false;
  std::vector<std::string> included_files;
  std::vector<MacroDef> macro_defs;
  std::vector<MacroRef> macro_refs;
  std::vector<InactiveRange> inactive_ranges;
  uint64_t interface_hash = 0;
};

/// Incremental SystemVerilog workspace driver managing filelist ingestion,
/// memoized preprocessing/parsing, and dependency-graph invalidation.
class WorkspaceDriver {
 public:
  explicit WorkspaceDriver(sv::query::AnalysisHost& host, FeatureFlags features = {},
                           PreprocessOptions pp_opts = {});

  /// Loads a parsed filelist, applies its defines, and ingests on-disk files into `host`.
  Status LoadFromFilelist(sv::query::FilelistResult filelist);

  /// Preprocesses and parses `path` (memoized on `(content, includes, imported pkg interfaces)`).
  [[nodiscard]] Result<std::shared_ptr<const ParsedUnitArtifact>> ParseUnit(std::string_view path);

  /// Parses all configured filelist units in package-topological order.
  [[nodiscard]] Result<std::vector<std::shared_ptr<const ParsedUnitArtifact>>> ParseAll();

  /// Applies a file edit (or removal when `content == std::nullopt`) to the host VFS
  /// and returns all transitively affected unit paths.
  std::vector<std::string> ApplyFileEdit(std::string_view path, std::optional<std::string> content,
                                         Durability durability = Durability::kLow);

  [[nodiscard]] const sv::query::CompilationGraph& Graph() const noexcept { return graph_; }
  [[nodiscard]] sv::query::CompilationGraph& Graph() noexcept { return graph_; }
  [[nodiscard]] const sv::query::FilelistResult& Filelist() const noexcept { return filelist_; }
  [[nodiscard]] sv::query::AnalysisHost& Host() noexcept { return host_; }
  [[nodiscard]] const FeatureFlags& Features() const noexcept { return features_; }
  [[nodiscard]] const PreprocessOptions& PreprocessOpts() const noexcept { return pp_opts_; }

 private:
  sv::query::AnalysisHost& host_;
  sv::query::FilelistResult filelist_;
  sv::query::CompilationGraph graph_;
  FeatureFlags features_{};
  PreprocessOptions pp_opts_{};
  std::unordered_set<std::string> parsed_units_;
};

}  // namespace sv::syntax
