/// @file
/// @brief Longest Static Prefix Bit-Range Driver Tracker
///
///
/// Layer 1.5 (`sv::analysis`): depends strictly on `sv::base`, `sv::syntax`, and
/// `sv::sema`.
///
/// Implements a Disjoint Bit-Interval Map + Longest Static Prefix (LSP) Extractor
/// enforcing IEEE 1800-2023 §6.5, §6.6, §9.2.2, and §11.5.3 single-driver rules:
///   - Extracts module-level variable and net drivers from continuous `assign`
///     statements, procedural blocks (`always_comb`, `always_ff`, `always_latch`,
///     `always`, `initial`), and child instance `output`/`inout` port connections.
///   - Resolves constant bit-selects, part-selects, indexed part-selects (`+:` /
///     `-:`), struct field chains, fixed array indices, and concatenations.
///   - Emits `ANL-DRV-001` on overlapping multi-driver conflicts over variables
///     (`NetKind::kNone`) or unresolved nets (`NetKind::kUwire`), while allowing
///     disjoint bit slices, disjoint array elements, disjoint struct fields, and
///     multi-driver continuous assignments on resolved nets (`wire`, `tri`, ...).
///   - Emits `ANL-DRV-002` on illegal procedural writes to nets (`NetKind != kNone`).

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "sv/analysis/types.hpp"
#include "sv/base/error.hpp"
#include "sv/sema/elab.hpp"

namespace sv::analysis {

/// Inclusive bit-index interval on a packed vector or field (`is_full` covers all bits).
struct BitRange {
  /// Lo.
  int64_t lo = 0;
  /// Hi.
  int64_t hi = 0;
  /// Flag indicating whether is full.
  bool is_full = true;

  /// Returns true if this bit interval shares at least one bit with `other`.
  [[nodiscard]] constexpr bool Overlaps(const BitRange& other) const noexcept {
    if (is_full || other.is_full) {
      return true;
    }
    const int64_t a_lo = lo <= hi ? lo : hi;
    const int64_t a_hi = lo <= hi ? hi : lo;
    const int64_t b_lo = other.lo <= other.hi ? other.lo : other.hi;
    const int64_t b_hi = other.lo <= other.hi ? other.hi : other.lo;
    return a_lo <= b_hi && b_lo <= a_hi;
  }

  /// Equality comparison operator.
  [[nodiscard]] constexpr bool operator==(const BitRange&) const noexcept = default;
};

/// IEEE 1800-2023 §11.5.3 Longest Static Prefix targeting a module-level signal or port.
struct StaticPrefix {
  /// Root signal.
  std::string root_signal;
  /// Field path.
  std::string field_path;
  /// Bit range.
  BitRange bit_range;
  /// Array index.
  std::optional<int64_t> array_index;

  /// Returns true if two static prefixes can designate overlapping storage bits.
  [[nodiscard]] bool Overlaps(const StaticPrefix& other) const noexcept;

  /// Formats a human-readable SystemVerilog select expression for diagnostics.
  [[nodiscard]] std::string Format() const;

  /// Equality comparison operator.
  [[nodiscard]] bool operator==(const StaticPrefix&) const noexcept = default;
};

/// Classification of the RTL construct driving a `StaticPrefix`.
enum class DriverKind : uint8_t {
  kContinuousAssign,
  kAlwaysComb,
  kAlwaysFf,
  kAlwaysLatch,
  kAlwaysLegacy,
  kInitial,
  kChildPortOutput,
};

/// Returns a concise human-readable label for `kind`.
[[nodiscard]] std::string_view DriverKindName(DriverKind kind) noexcept;

/// Single driver occurrence extracted from an elaborated module instance.
struct DriverRecord {
  /// Prefix.
  StaticPrefix prefix;
  /// Discriminator kind tag.
  DriverKind kind = DriverKind::kContinuousAssign;
  /// Process id.
  uint32_t process_id = 0u;
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Per-instance summary of all discovered drivers and conflict counts.
struct InstanceDriverSummary {
  /// Instance path.
  std::string instance_path;
  /// Drivers.
  std::vector<DriverRecord> drivers;
  /// Conflict count.
  size_t conflict_count = 0u;
};

/// Extracts all module-level drivers in `inst` and appends `ANL-DRV-001` /
/// `ANL-DRV-002` findings into `findings` per IEEE 1800-2023 §6.5 / §9.2.2 / §11.5.3.
[[nodiscard]] InstanceDriverSummary AnalyzeInstanceDrivers(const sema::ElaboratedInstance& inst,
                                                           const AnalysisOptions& opts,
                                                           std::vector<AnalysisFinding>& findings);

}  // namespace sv::analysis
