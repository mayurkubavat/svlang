/// @file
/// @brief Incremental Multi-File SV Workspace Driver
///
///
/// Layer 1 (`sv::syntax`, depends on `sv::query` and `sv::base`):
///   Connects `sv::query::AnalysisHost`, `sv::query::FilelistResult`, and
///   `sv::query::CompilationGraph` with the SystemVerilog preprocessor and parser.
///   Provides memoized `ParseUnit`, deterministic stratum-parallel topological
///   `ParseAll`, and incremental `ApplyFileEdit` with header & package-interface
///   invalidation.

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "sv/base/cancel.hpp"
#include "sv/base/diagnostic.hpp"
#include "sv/base/error.hpp"
#include "sv/base/hash.hpp"
#include "sv/base/vfs.hpp"
#include "sv/query/filelist.hpp"
#include "sv/query/host.hpp"
#include "sv/query/workspace.hpp"
#include "sv/syntax/ast.hpp"
#include "sv/syntax/interface_summary.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/preprocessor.hpp"

namespace sv::syntax {

/// Options controlling stratum-parallel compilation-unit parsing in `WorkspaceDriver`.
struct WorkspaceParseOptions {
  /// Number of parallel worker threads (`0` = hardware default via `sv::WorkPool`,
  /// `1` = inline single-threaded execution).
  uint32_t worker_count = 0u;
  /// Optional cooperative cancellation token checked before each stratum and unit.
  const CancellationToken* cancel = nullptr;
};

/// Memoized per-unit parse result cached inside `sv::query::AnalysisHost`.
struct ParsedUnitArtifact {
  /// File or hierarchical canonical path.
  std::string path;
  /// Unit.
  CompilationUnit unit;
  /// Collected compiler diagnostics.
  std::vector<Diagnostic> diagnostics;
  /// Had errors.
  bool had_errors = false;
  /// Included files.
  std::vector<std::string> included_files;
  /// Macro defs.
  std::vector<MacroDef> macro_defs;
  /// Macro refs.
  std::vector<MacroRef> macro_refs;
  /// Inactive ranges.
  std::vector<InactiveRange> inactive_ranges;
  /// Low 64 bits of the span-stripped 128-bit reduced interface hash.
  uint64_t interface_hash = 0;
  /// Full 128-bit BLAKE3 span-stripped reduced interface hash.
  StableHash128 interface_hash_128{};
  /// Unified span-stripped reduced interface summary (`.svbmi`), heap-allocated to keep
  /// `ParsedUnitArtifact` compact on worker-thread stacks.
  std::shared_ptr<const ReducedInterfaceSummary> interface_summary;
};

/// Incremental SystemVerilog workspace driver managing filelist ingestion,
/// memoized preprocessing/parsing, and dependency-graph invalidation.
class WorkspaceDriver {
 public:
  /// Constructs a `WorkspaceDriver` instance.
  explicit WorkspaceDriver(sv::query::AnalysisHost& host, FeatureFlags features = {},
                           PreprocessOptions pp_opts = {});

  /// Loads a parsed filelist, applies its defines, and ingests on-disk files into `host`.
  Status LoadFromFilelist(sv::query::FilelistResult filelist);

  /// Preprocesses and parses `path` (memoized on `(content, includes, imported pkg interfaces)`).
  [[nodiscard]] Result<std::shared_ptr<const ParsedUnitArtifact>> ParseUnit(std::string_view path);

  /// Parses all configured filelist units in deterministic package-topological order
  /// using stratum-parallel fork-join execution (`worker_count = 0` default).
  [[nodiscard]] Result<std::vector<std::shared_ptr<const ParsedUnitArtifact>>> ParseAll();

  /// Parses all configured filelist units in deterministic package-topological order
  /// with configurable concurrency (`opts.worker_count`) and cooperative cancellation
  /// (`opts.cancel`).
  [[nodiscard]] Result<std::vector<std::shared_ptr<const ParsedUnitArtifact>>> ParseAll(
      const WorkspaceParseOptions& opts);

  /// Applies a file edit (or removal when `content == std::nullopt`) to the host VFS
  /// and returns all transitively affected unit paths.
  std::vector<std::string> ApplyFileEdit(std::string_view path, std::optional<std::string> content,
                                         Durability durability = Durability::kLow);

  /// Graph.
  [[nodiscard]] const sv::query::CompilationGraph& Graph() const noexcept { return graph_; }
  /// Graph.
  [[nodiscard]] sv::query::CompilationGraph& Graph() noexcept { return graph_; }
  /// Filelist.
  [[nodiscard]] const sv::query::FilelistResult& Filelist() const noexcept { return filelist_; }
  /// Host.
  [[nodiscard]] sv::query::AnalysisHost& Host() noexcept { return host_; }
  /// Features.
  [[nodiscard]] const FeatureFlags& Features() const noexcept { return features_; }
  /// Preprocess opts.
  [[nodiscard]] const PreprocessOptions& PreprocessOpts() const noexcept { return pp_opts_; }

 private:
  sv::query::AnalysisHost& host_;
  sv::query::FilelistResult filelist_;
  sv::query::CompilationGraph graph_;
  FeatureFlags features_{};
  PreprocessOptions pp_opts_{};
  std::unordered_set<std::string> parsed_units_;
  std::unordered_map<std::string, uint64_t> last_input_hashes_;
};

/// Single `library <name> <file_path_spec>, ... [-incdir <dir>, ...];` entry in an
/// IEEE 1800-2023 §33.3 library map file (`lib.map`).
struct LibMapDecl {
  /// Identifier name.
  std::string name;
  /// File specs.
  std::vector<std::string> file_specs;
  /// Incdirs.
  std::vector<std::string> incdirs;
};

/// Parsed IEEE 1800-2023 §33.3 library map (`lib.map`).
struct LibMap {
  /// Decls.
  std::vector<LibMapDecl> decls;

  /// Returns the logical library name matching `path`, or `std::nullopt` if unmapped.
  [[nodiscard]] std::optional<std::string> MatchLibrary(std::string_view path) const;

  /// Expands all file path specifications into `{library_name, file_path, incdirs}` tuples.
  struct ExpandedFile {
    /// Library.
    std::string library;
    /// File or hierarchical canonical path.
    std::string path;
    /// Incdirs.
    std::vector<std::string> incdirs;
  };
  /// Expand files.
  [[nodiscard]] std::vector<ExpandedFile> ExpandFiles() const;
};

/// Parses an IEEE 1800-2023 §33.3 library map (`lib.map`) string relative to `base_dir`.
[[nodiscard]] LibMap ParseLibMap(std::string_view src, std::string_view base_dir = ".");

/// Parses an IEEE 1800-2023 §33.3 library map file from disk (recursively resolving `include`).
[[nodiscard]] Result<LibMap> ParseLibMapFile(std::string_view path);

/// Loads primary sources, `-libmap` logical libraries, and `-v` / `-y` / `+libext+` library cells
/// from `filelist` into a merged `CompilationUnit` preserving per-module `library_name` and
/// `is_cell` (`celldefine`) metadata without name collisions across libraries.
[[nodiscard]] Result<CompilationUnit> LoadCompilationUnitFromFilelist(
    const sv::query::FilelistResult& filelist, SourceManager& sources,
    PreprocessOptions pp_opts = {}, FeatureFlags features = {}, DiagnosticBag* diags = nullptr);

}  // namespace sv::syntax
