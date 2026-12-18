// =============================================================================
// sv/sema/sdf_annotator.hpp — IEEE 1497-2001 SDF Hierarchy Scope Resolution &
//                             Diagnostic Matcher against ElaboratedDesign
// =============================================================================
//
// Parses IEEE 1497-2001 Standard Delay Format (SDF) `(CELL ...)` entries and
// resolves their hierarchical `(INSTANCE ...)` paths (including `/` or `.`
// hierarchy dividers and escaped identifiers such as `\u_bus[0]` or `u_bus\[0\]`)
// against a concrete `ElaboratedDesign`, producing actionable diagnostics for:
//   - unannotated / unresolved SDF cells,
//   - celltype mismatches,
//   - missing ports referenced by IOPATH / TIMINGCHECK entries,
//   - negative-limit timing-check conflicts (IEEE 1800-2023 §31.9).
// =============================================================================

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sv/base/diagnostic.hpp"
#include "sv/base/error.hpp"
#include "sv/sema/elab.hpp"

namespace sv::sema {

/// Single SDF `(TIMINGCHECK ...)` entry extracted from a `(CELL ...)` block.
struct SdfTimingCheckEntry {
  std::string
      check_type;  ///< Uppercase SDF keyword (`"SETUP"`, `"HOLD"`, `"SETUPHOLD"`, `"RECREM"`, ...).
  std::string data_port;
  std::string ref_port;
  std::optional<double> limit1;
  std::optional<double> limit2;
  uint32_t line = 0;
};

/// Single SDF `(CELL ...)` annotation block.
struct SdfCellEntry {
  std::string celltype;
  std::string instance_path;  ///< Empty for top-level `(INSTANCE)` or `"*"` for wildcard.
  std::vector<std::string> ports;
  std::vector<SdfTimingCheckEntry> timing_checks;
  uint32_t line = 0;
};

/// Parsed subset of an IEEE 1497-2001 SDF `(DELAYFILE ...)`.
struct SdfFile {
  char divider = '/';
  std::vector<SdfCellEntry> cells;
};

/// Classification of SDF-to-elaborated-hierarchy matching diagnostics.
enum class SdfDiagKind : uint8_t {
  kUnannotatedCell = 0,
  kCellTypeMismatch = 1,
  kMissingPort = 2,
  kNegativeLimitConflict = 3,
};

/// Single actionable SDF annotation diagnostic.
struct SdfAnnotationDiag {
  SdfDiagKind kind = SdfDiagKind::kUnannotatedCell;
  std::string sdf_instance;
  std::string celltype;
  std::string detail;
  uint32_t sdf_line = 0;
};

/// Result of matching an `SdfFile` against an `ElaboratedDesign`.
struct SdfMatchResult {
  std::vector<std::pair<const SdfCellEntry*, const ElaboratedInstance*>> matched_cells;
  std::vector<SdfAnnotationDiag> diagnostics;

  [[nodiscard]] bool HasDiagnostics() const noexcept { return !diagnostics.empty(); }
};

/// Parses IEEE 1497-2001 SDF text into an `SdfFile`.
[[nodiscard]] Result<SdfFile> ParseSdfText(std::string_view sdf_text);

/// Normalizes an SDF hierarchical instance path using `divider` (`/` or `.`) and unescaping
/// SDF escaped characters (`\[`, `\]`, `\u_bus[0]`) into canonical dot-separated segments.
[[nodiscard]] std::vector<std::string> NormalizeSdfInstancePath(std::string_view raw_path,
                                                                char divider = '/');

/// Resolves every `SdfCellEntry` in `sdf` against `design` (optionally rooted at `scope_prefix`),
/// validating celltypes, referenced ports, and negative timing-check limits.
/// When `diag_bag != nullptr`, every `SdfAnnotationDiag` is also emitted into `*diag_bag`.
[[nodiscard]] SdfMatchResult MatchSdfToDesign(const SdfFile& sdf, const ElaboratedDesign& design,
                                              std::string_view scope_prefix = {},
                                              DiagnosticBag* diag_bag = nullptr);

}  // namespace sv::sema
