/// @file
/// @brief `.svdb` v3 Immutable Content-Addressed Binary Container & `MappedSvdbView`.
///
/// Zero-dependency C++23 (`-fno-exceptions -fno-rtti`) canonical binary database
/// container for `svlang-sdk` snapshots and cached compilation units:
///   1. Fixed 64-byte aligned header (`kSvdbMagic`, `kSvdbFormatVersion == 3u`,
///      128-bit BLAKE3 CAS `content_digest`, `header_checksum`) with 100%
///      backward read compatibility for `.svdb` v2 containers.
///   2. 16-byte aligned (`mmap`-ready) Section Directory covering:
///      `kMetadata`, `kDesignGraph`, `kOverlays`, `kRtlNetlist`, `kPowerIntent`,
///      `kCausalTrace`, `kSidecars`, `kLogicalLibraries`, `kPreprocessedUnit`,
///      and `kInterfaceSummary`.
///   3. Strict bounds, alignment, overlap, enum-range, and checksum verification
///      so truncated or corrupted buffers always return a clean `sv::Error`.
///   4. Zero-copy `MappedSvdbView` backed by `sv::MappedFile` enabling O(1)
///      `ReadInterfaceSummary()` without paging or decoding token streams.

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
#include "sv/base/hash.hpp"
#include "sv/base/ids.hpp"
#include "sv/base/mmap.hpp"
#include "sv/ir_power/upf.hpp"
#include "sv/ir_rtl/netlist.hpp"
#include "sv/sema/elab.hpp"
#include "sv/sema/sema_partition.hpp"
#include "sv/spine/design_graph.hpp"
#include "sv/syntax/interface_summary.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/preprocessor.hpp"
#include "sv/syntax/source.hpp"

namespace sv::db {

/// 8-byte magic header identifying legacy `.svdb` v2 containers (read-compatible).
inline constexpr std::array<uint8_t, 8> kSvdbMagicV2 = {'S', 'V', 'D', 'B', 0, 0, 2, 0};

/// 8-byte magic header identifying `.svdb` v3 containers.
inline constexpr std::array<uint8_t, 8> kSvdbMagic = {'S', 'V', 'D', 'B', 0, 0, 3, 0};

/// Legacy `.svdb` v2 binary container format version (supported for reads).
inline constexpr uint32_t kSvdbFormatVersionV2 = 2u;

/// Current `.svdb` binary container format version.
inline constexpr uint32_t kSvdbFormatVersion = 3u;

/// Header flag indicating 128-bit BLAKE3 content digest and BLAKE3 section checksums.
inline constexpr uint32_t kSvdbFlagBlake3 = 1u;

/// Fixed 64-byte aligned file header size in bytes.
inline constexpr size_t kSvdbHeaderBytes = 64u;

/// Fixed 32-byte section directory entry size in bytes.
inline constexpr size_t kSvdbSectionEntryBytes = 32u;

/// Required byte alignment for `.svdb` v2 section tables and payloads.
inline constexpr size_t kSvdbAlignmentV2 = 8u;

/// Required byte alignment for `.svdb` v3 section tables and `mmap`-ready section payloads.
inline constexpr size_t kSvdbAlignment = 16u;

/// Section discriminator in the `.svdb` Section Directory (stored as 32-bit LE on disk).
enum class SectionKind : uint8_t {
  kMetadata = 1,
  kDesignGraph = 2,
  kOverlays = 3,
  kRtlNetlist = 4,
  kPowerIntent = 5,
  kCausalTrace = 6,
  kSidecars = 7,
  kLogicalLibraries = 8,
  kPreprocessedUnit = 9,
  kInterfaceSummary = 10,
  /// Persisted elaborated semantic partition (`PersistedSemaPartition`).
  kSemaPartition = 11,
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
    case SectionKind::kPreprocessedUnit:
      return "preprocessed_unit";
    case SectionKind::kInterfaceSummary:
      return "interface_summary";
    case SectionKind::kSemaPartition:
      return "sema_partition";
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
  /// Library.
  std::string library = "work";
  /// File or hierarchical canonical path.
  std::string path;
  /// Content hash.
  uint64_t content_hash = 0;
  /// Low 64 bits of the span-stripped 128-bit reduced interface hash.
  uint64_t interface_hash = 0;
  /// Full 128-bit BLAKE3 span-stripped reduced interface hash.
  StableHash128 interface_hash_128{};
  /// Flag indicating whether is cell.
  bool is_cell = false;
  /// Include dirs.
  std::vector<std::string> include_dirs;
  /// Defines.
  std::vector<std::string> defines;
  /// Included files.
  std::vector<std::string> included_files;
  /// Defined packages.
  std::vector<std::string> defined_packages;
  /// Defined modules.
  std::vector<std::string> defined_modules;
  /// Defined configs.
  std::vector<std::string> defined_configs;
  /// Imported packages.
  std::vector<std::string> imported_packages;
  /// Instantiated cells.
  std::vector<std::string> instantiated_cells;
  /// Source snapshot.
  std::string source_snapshot;
  /// Optional binary `kPreprocessedUnit` payload for direct token hydration without re-lexing.
  std::vector<uint8_t> cached_preprocessed_unit;
};

/// Directed dependency edge between analyzed logical-library compilation units.
struct LibraryDependencyEdge {
  /// From library.
  std::string from_library;
  /// From path.
  std::string from_path;
  /// To library.
  std::string to_library;
  /// To path.
  std::string to_path;
  /// Discriminator kind tag.
  LibraryDepKind kind = LibraryDepKind::kPackageImport;
  /// Symbol.
  std::string symbol;
};

/// Multi-library analyzed unit index and cross-library dependency graph stored in `.svdb`.
struct LogicalLibraryCatalog {
  /// Search order.
  std::vector<std::string> search_order;
  /// Units.
  std::vector<AnalyzedLibraryUnit> units;
  /// Dependencies.
  std::vector<LibraryDependencyEdge> dependencies;
};

/// Out-of-band sidecar artifact reference stored in the `kSidecars` section.
struct SidecarLink {
  std::string kind;  ///< "waveform" | "witness" | "ucis" | "proof"
  /// Uri.
  std::string uri;
  /// Overlay schema identifier.
  std::string schema;
  /// Content hash.
  uint64_t content_hash = 0;
};

/// Single timestamped/cycled causal event linking an entity to its value and driver.
struct CausalEvent {
  /// Entity.
  EntityId entity = EntityId::Invalid();
  /// Time or cycle.
  uint64_t time_or_cycle = 0;
  /// Associated value payload.
  std::string value;
  /// Driver entity.
  EntityId driver_entity = EntityId::Invalid();
  /// Optional human-readable provenance note.
  std::string note;
};

/// Simulation or formal counterexample/witness causal trace attached to a snapshot.
struct CausalTrace {
  /// Identifier name.
  std::string name;
  std::string origin;  ///< "sim" | "formal"
  /// Events.
  std::vector<CausalEvent> events;
};

/// Complete canonical multi-domain snapshot persisted in a `.svdb` container.
struct SvdbSnapshot {
  /// Binary container format version.
  uint32_t format_version = kSvdbFormatVersion;
  /// Tool/version string that generated this artifact.
  std::string producer = "svlang-sdk 0.8.0";
  uint64_t source_tree_hash = 0;  ///< Content-addressed input source tree key.
  spine::DesignGraph graph;       ///< Entities, edges, and layered overlays with provenance.
  /// Netlist.
  std::optional<ir_rtl::Netlist> netlist;
  /// Power intent.
  std::optional<ir_power::PowerIntent> power_intent;
  /// Traces.
  std::vector<CausalTrace> traces;
  /// Sidecars.
  std::vector<SidecarLink> sidecars;
  /// Logical libraries.
  std::optional<LogicalLibraryCatalog> logical_libraries;
  /// Optional span-stripped reduced interface summary (`.svbmi`).
  std::optional<syntax::ReducedInterfaceSummary> interface_summary;
};

/// Parsed fixed 64-byte `.svdb` container header.
struct SvdbContainerHeader {
  /// Container format version (`2u` or `3u`).
  uint32_t format_version = 0;
  /// Header flags (`kSvdbFlagBlake3` for v3 BLAKE3 containers).
  uint32_t flags = 0;
  /// Number of sections in the section directory.
  uint32_t section_count = 0;
  /// 128-bit content integrity digest (`hi == 0` for legacy v2 containers).
  StableHash128 content_digest{};
  /// Total container byte length.
  uint64_t total_bytes = 0;
  /// Byte offset of the section directory.
  uint64_t section_table_offset = 0;
};

/// Lightweight O(sections) container inspection summary without full IR decoding.
struct SvdbHeaderSummary {
  /// Binary container format version.
  uint32_t format_version = 0;
  /// Low 64 bits of content integrity digest.
  uint64_t content_digest = 0;
  /// Full 128-bit content integrity digest (`hi == 0` for v2).
  StableHash128 content_digest_128{};
  /// Total size in bytes.
  uint64_t total_bytes = 0;
  /// Content-addressed hash of the input source tree.
  uint64_t source_tree_hash = 0;
  /// Tool/version string that generated this artifact.
  std::string producer;
  /// Sections.
  std::vector<std::string> sections;
  /// Entity count.
  size_t entity_count = 0;
  /// Sidecar count.
  size_t sidecar_count = 0;
  /// Trace count.
  size_t trace_count = 0;
};

/// Zero-copy read-only `mmap` view over a `.svdb` v2 or v3 container file.
class MappedSvdbView {
 public:
  MappedSvdbView() noexcept = default;
  MappedSvdbView(const MappedSvdbView&) = delete;
  MappedSvdbView& operator=(const MappedSvdbView&) = delete;
  /// Move constructor.
  MappedSvdbView(MappedSvdbView&&) noexcept = default;
  /// Move assignment operator.
  MappedSvdbView& operator=(MappedSvdbView&&) noexcept = default;
  /// Destructor.
  ~MappedSvdbView() noexcept = default;

  /// Memory-maps and fully validates a `.svdb` v2/v3 file (header, directory, all section
  /// checksums, and container content digest).
  [[nodiscard]] static Result<MappedSvdbView> Open(const std::filesystem::path& path);

  /// Memory-maps and validates only the 64-byte header and section directory bounds/alignment
  /// without scanning unrelated section payloads (ideal for O(1) `ReadInterfaceSummary()`).
  [[nodiscard]] static Result<MappedSvdbView> OpenHeaderOnly(const std::filesystem::path& path);

  /// Returns the parsed container header.
  [[nodiscard]] const SvdbContainerHeader& Header() const noexcept { return header_; }

  /// Returns a zero-copy byte span over the entire mapped container.
  [[nodiscard]] std::span<const uint8_t> Bytes() const noexcept { return file_.Data(); }

  /// Inspects container metadata summary without decoding full IR sections.
  [[nodiscard]] Result<SvdbHeaderSummary> InspectSummary() const;

  /// Returns a zero-copy byte span for section `kind`, or `std::nullopt` if absent.
  [[nodiscard]] std::optional<std::span<const uint8_t>> GetSectionSpan(
      SectionKind kind) const noexcept;

  /// Verifies and decodes the `kInterfaceSummary` section (`.svbmi`).
  [[nodiscard]] Result<syntax::ReducedInterfaceSummary> ReadInterfaceSummary() const;

  /// Verifies and decodes the `kPreprocessedUnit` section into `PreprocessOutput`, remapping
  /// local file IDs into `sm` and optionally populating `out_diagnostics`.
  [[nodiscard]] Result<syntax::PreprocessOutput> ReadPreprocessedUnit(
      syntax::SourceManager& sm, std::vector<Diagnostic>* out_diagnostics = nullptr) const;

  /// Verifies and decodes the `kSemaPartition` section into a `PersistedSemaPartition`.
  [[nodiscard]] Result<sema::PersistedSemaPartition> ReadSemaPartition() const;

 private:
  struct SectionDesc {
    SectionKind kind = SectionKind::kMetadata;
    uint32_t flags = 0;
    uint64_t offset = 0;
    uint64_t byte_length = 0;
    uint64_t checksum = 0;
  };

  [[nodiscard]] static Result<MappedSvdbView> OpenImpl(const std::filesystem::path& path,
                                                       bool verify_all_sections);
  [[nodiscard]] const SectionDesc* FindSection(SectionKind kind) const noexcept;

  MappedFile file_;
  SvdbContainerHeader header_{};
  std::vector<SectionDesc> sections_;
  bool all_sections_verified_ = false;
};

/// Serializes `snapshot` into an alignment-friendly, checksummed `.svdb` v3 byte buffer.
[[nodiscard]] Result<std::vector<uint8_t>> SerializeSvdb(const SvdbSnapshot& snapshot);

/// Serializes a preprocessed compilation unit (`kPreprocessedUnit`) and its span-stripped
/// interface summary (`kInterfaceSummary`) into a 16-byte aligned `.svdb` v3 container.
[[nodiscard]] Result<std::vector<uint8_t>> SerializePreprocessedUnitSvdb(
    const syntax::PreprocessOutput& pp, const syntax::SourceManager& sm,
    const syntax::ReducedInterfaceSummary& bmi, std::span<const Diagnostic> diagnostics = {},
    uint64_t source_tree_hash = 0, std::string_view producer = "svlang-sdk 0.8.0");

/// Validates and deserializes a `.svdb` v2 or v3 byte buffer back into an `SvdbSnapshot`.
[[nodiscard]] Result<SvdbSnapshot> DeserializeSvdb(std::span<const uint8_t> bytes);

/// Validates header, section table, checksums, and metadata without decoding full IR sections.
[[nodiscard]] Result<SvdbHeaderSummary> InspectSvdb(std::span<const uint8_t> bytes);

/// Writes a `.svdb` v3 snapshot to `path`.
[[nodiscard]] Status SaveSvdbFile(const SvdbSnapshot& snapshot, const std::filesystem::path& path);

/// Loads and validates a `.svdb` v2 or v3 snapshot from `path`.
[[nodiscard]] Result<SvdbSnapshot> LoadSvdbFile(const std::filesystem::path& path);

/// Inspects a `.svdb` v2 or v3 file from `path` without decoding full IR sections.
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
///
/// Units carrying a cached `kPreprocessedUnit` payload hydrate directly from binary tokens
/// without re-preprocessing or re-lexing.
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
