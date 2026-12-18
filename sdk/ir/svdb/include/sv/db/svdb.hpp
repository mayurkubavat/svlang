// =============================================================================
// sv/db/svdb.hpp — `.svdb` v2 Immutable Content-Addressed Binary Container
// =============================================================================
//
// Zero-dependency C++23 (`-fno-exceptions -fno-rtti`) canonical binary database
// container for `svlang-sdk` snapshots:
//   1. Fixed 64-byte aligned header (`kSvdbMagic`, `kSvdbFormatVersion == 2u`,
//      64-bit FNV-1a CAS `content_digest`, `header_checksum`).
//   2. 8-byte aligned Section Directory covering:
//      `kMetadata`, `kDesignGraph`, `kOverlays`, `kRtlNetlist`,
//      `kPowerIntent`, `kCausalTrace`, and `kSidecars`.
//   3. Strict bounds, alignment, overlap, enum-range, and checksum verification
//      so truncated or corrupted buffers always return a clean `sv::Error`.
//   4. Fast `InspectSvdb` summary inspection without decoding full netlists,
//      design graphs, overlays, or causal traces.
// =============================================================================

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "sv/base/diagnostic.hpp"
#include "sv/base/error.hpp"
#include "sv/base/ids.hpp"
#include "sv/ir_power/upf.hpp"
#include "sv/ir_rtl/netlist.hpp"
#include "sv/sema/elab.hpp"
#include "sv/spine/design_graph.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/preprocessor.hpp"
#include "sv/syntax/source.hpp"

namespace sv::db {

/// 8-byte magic header identifying `.svdb` v2 containers.
inline constexpr std::array<uint8_t, 8> kSvdbMagic = {'S', 'V', 'D', 'B', 0, 0, 2, 0};

/// Current `.svdb` binary container format version.
inline constexpr uint32_t kSvdbFormatVersion = 2u;

/// Fixed 64-byte aligned file header size in bytes.
inline constexpr size_t kSvdbHeaderBytes = 64u;

/// Fixed 32-byte section directory entry size in bytes.
inline constexpr size_t kSvdbSectionEntryBytes = 32u;

/// Required byte alignment for the section table and every section payload.
inline constexpr size_t kSvdbAlignment = 8u;

/// Section discriminator in the `.svdb` v2 Section Directory (stored as 32-bit LE on disk).
enum class SectionKind : uint8_t {
  kMetadata = 1,
  kDesignGraph = 2,
  kOverlays = 3,
  kRtlNetlist = 4,
  kPowerIntent = 5,
  kCausalTrace = 6,
  kSidecars = 7,
  kLogicalLibraries = 8,
};

/// Returns the canonical lowercase string name for a `SectionKind`.
[[nodiscard]] constexpr std::string_view SectionKindName(SectionKind kind) noexcept {
  switch (kind) {
    case SectionKind::kMetadata:
      return "metadata";
    case SectionKind::kDesignGraph:
      return "design_graph";
    case SectionKind::kOverlays:
      return "overlays";
    case SectionKind::kRtlNetlist:
      return "rtl_netlist";
    case SectionKind::kPowerIntent:
      return "power_intent";
    case SectionKind::kCausalTrace:
      return "causal_trace";
    case SectionKind::kSidecars:
      return "sidecars";
    case SectionKind::kLogicalLibraries:
      return "logical_libraries";
  }
  return "unknown";
}

/// Directed cross-library dependency relationship between analyzed units.
enum class LibraryDepKind : uint8_t {
  kPackageImport = 1,
  kCellInstantiation = 2,
  kIncludeFile = 3,
};

/// Persisted analyzed compilation unit in a named logical library (`work`, `rtl_lib`, `vip_lib`).
struct AnalyzedLibraryUnit {
  std::string library = "work";
  std::string path;
  uint64_t content_hash = 0;
  uint64_t interface_hash = 0;
  bool is_cell = false;
  std::vector<std::string> include_dirs;
  std::vector<std::string> defines;
  std::vector<std::string> included_files;
  std::vector<std::string> defined_packages;
  std::vector<std::string> defined_modules;
  std::vector<std::string> defined_configs;
  std::vector<std::string> imported_packages;
  std::vector<std::string> instantiated_cells;
  std::string source_snapshot;
};

/// Directed dependency edge between analyzed logical-library compilation units.
struct LibraryDependencyEdge {
  std::string from_library;
  std::string from_path;
  std::string to_library;
  std::string to_path;
  LibraryDepKind kind = LibraryDepKind::kPackageImport;
  std::string symbol;
};

/// Multi-library analyzed unit index and cross-library dependency graph stored in `.svdb`.
struct LogicalLibraryCatalog {
  std::vector<std::string> search_order;
  std::vector<AnalyzedLibraryUnit> units;
  std::vector<LibraryDependencyEdge> dependencies;
};

/// Out-of-band sidecar artifact reference stored in the `kSidecars` section.
struct SidecarLink {
  std::string kind;  ///< "waveform" | "witness" | "ucis" | "proof"
  std::string uri;
  std::string schema;
  uint64_t content_hash = 0;
};

/// Single timestamped/cycled causal event linking an entity to its value and driver.
struct CausalEvent {
  EntityId entity = EntityId::Invalid();
  uint64_t time_or_cycle = 0;
  std::string value;
  EntityId driver_entity = EntityId::Invalid();
  std::string note;
};

/// Simulation or formal counterexample/witness causal trace attached to a snapshot.
struct CausalTrace {
  std::string name;
  std::string origin;  ///< "sim" | "formal"
  std::vector<CausalEvent> events;
};

/// Complete canonical multi-domain snapshot persisted in a `.svdb` v2 container.
struct SvdbSnapshot {
  uint32_t format_version = kSvdbFormatVersion;
  std::string producer = "svlang-sdk 0.8.0";
  uint64_t source_tree_hash = 0;  ///< Content-addressed input source tree key.
  spine::DesignGraph graph;       ///< Entities, edges, and layered overlays with provenance.
  std::optional<ir_rtl::Netlist> netlist;
  std::optional<ir_power::PowerIntent> power_intent;
  std::vector<CausalTrace> traces;
  std::vector<SidecarLink> sidecars;
  std::optional<LogicalLibraryCatalog> logical_libraries;
};

/// Lightweight O(sections) container inspection summary without full IR decoding.
struct SvdbHeaderSummary {
  uint32_t format_version = 0;
  uint64_t content_digest = 0;
  uint64_t total_bytes = 0;
  uint64_t source_tree_hash = 0;
  std::string producer;
  std::vector<std::string> sections;
  size_t entity_count = 0;
  size_t sidecar_count = 0;
  size_t trace_count = 0;
};

/// Serializes `snapshot` into an alignment-friendly, checksummed `.svdb` v2 byte buffer.
[[nodiscard]] Result<std::vector<uint8_t>> SerializeSvdb(const SvdbSnapshot& snapshot);

/// Validates and deserializes a `.svdb` v2 byte buffer back into an `SvdbSnapshot`.
[[nodiscard]] Result<SvdbSnapshot> DeserializeSvdb(std::span<const uint8_t> bytes);

/// Validates header, section table, checksums, and metadata without decoding full IR sections.
[[nodiscard]] Result<SvdbHeaderSummary> InspectSvdb(std::span<const uint8_t> bytes);

/// Writes a `.svdb` v2 snapshot to `path`.
[[nodiscard]] Status SaveSvdbFile(const SvdbSnapshot& snapshot, const std::filesystem::path& path);

/// Loads and validates a `.svdb` v2 snapshot from `path`.
[[nodiscard]] Result<SvdbSnapshot> LoadSvdbFile(const std::filesystem::path& path);

/// Inspects a `.svdb` v2 file from `path` without decoding full IR sections.
[[nodiscard]] Result<SvdbHeaderSummary> InspectSvdbFile(const std::filesystem::path& path);

/// Formats `summary` as deterministic RFC 8259 JSON.
[[nodiscard]] std::string DumpSummaryJson(const SvdbHeaderSummary& summary);

/// Analyzes an in-memory SystemVerilog compilation unit into logical library `library`
/// (`work`, `rtl_lib`, `vip_lib`, ...) and produces a serializable `AnalyzedLibraryUnit`.
[[nodiscard]] Result<AnalyzedLibraryUnit> AnalyzeLibraryUnit(
    std::string_view library, std::string_view path, std::string_view source,
    const syntax::PreprocessOptions& pp_opts = {}, syntax::FeatureFlags features = {},
    DiagnosticBag* diags = nullptr);

/// Analyzes an on-disk SystemVerilog file into logical library `library`.
[[nodiscard]] Result<AnalyzedLibraryUnit> AnalyzeLibraryFile(
    std::string_view library, const std::filesystem::path& path,
    const syntax::PreprocessOptions& pp_opts = {}, syntax::FeatureFlags features = {},
    DiagnosticBag* diags = nullptr);

/// Recomputes `catalog.dependencies` deterministically across all analyzed units and libraries.
void BuildLibraryDependencyGraph(LogicalLibraryCatalog& catalog);

/// Computes the transitive closure of `(library, path)` units invalidated across all logical
/// libraries when `changed_units` change.
[[nodiscard]] std::vector<std::pair<std::string, std::string>> ComputeInvalidatedLibraryUnits(
    const LogicalLibraryCatalog& catalog,
    std::span<const std::pair<std::string, std::string>> changed_units);

/// Reassembles a merged multi-library `CompilationUnit` (in package-topological order, preserving
/// per-module `library_name` and `is_cell`) from a loaded `.svdb` `LogicalLibraryCatalog`.
[[nodiscard]] Result<syntax::CompilationUnit> AssembleCompilationUnitFromCatalog(
    const LogicalLibraryCatalog& catalog, syntax::SourceManager& sources,
    std::span<const std::string> library_order = {}, syntax::FeatureFlags features = {},
    DiagnosticBag* diags = nullptr);

/// Performs fresh-session elaboration directly from a persisted `LogicalLibraryCatalog`.
///
/// NOTE: `out_unit` and `out_sources` must outlive the returned `ElaboratedDesign`.
[[nodiscard]] Result<sema::ElaboratedDesign> ElaborateFromCatalog(
    const LogicalLibraryCatalog& catalog, syntax::CompilationUnit& out_unit,
    syntax::SourceManager& out_sources, const sema::ElaborateOptions& elab_opts = {},
    std::span<const std::string> library_order = {}, syntax::FeatureFlags features = {});

}  // namespace sv::db
