// =============================================================================
// sv/analysis/case_and_assert.hpp — 4-State Case Decision, SVA Clock & Compare
// =============================================================================
//
// Layer 1.5 (`sv::analysis`): depends strictly on `sv::base`, `sv::syntax`, and
// `sv::sema`. Implements three post-elaboration static analysis passes:
//   1. 4-State Bit-Cube / Case Decision Analyzer (IEEE 1800-2023 §12.5.3):
//      detects overlapping case arms (`ANL-CAS-001`), incomplete case coverage
//      via bounded Shannon-expansion Decision DAG (`ANL-CAS-002`), and
//      unreachable/redundant duplicate arms (`ANL-CAS-003`).
//   2. SVA Leading-Clock Inference Analyzer (IEEE 1800-2023 §16.14.6):
//      resolves leading clocks across explicit property/sequence events,
//      enclosing `always_ff`/`always` edge controls, and `default clocking`
//      declarations (`ANL-CLK-001`).
//   3. Tautological & Impossible Comparison Analyzer (IEEE 1800-2023 §11.4.4):
//      flags unsigned `< 0` / `>= 0` (`ANL-CMP-001`) and out-of-range
//      comparisons against constants strictly exceeding `2^W - 1` (`ANL-CMP-002`).
// =============================================================================

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "sv/analysis/types.hpp"
#include "sv/sema/elab.hpp"

namespace sv::analysis {

/// Compact 4-state bit-cube over up to 64 selector bits (IEEE 1800-2023 §12.5.3).
///
/// For each bit position `i < width`:
///   - `care_mask` bit `i == 1`: bit `i` is constrained to `(val_mask[i], xz_mask[i])`.
///   - `care_mask` bit `i == 0`: bit `i` is a wildcard (`?`/`z` in `casez`,
///     `?`/`z`/`x` in `casex`/`case inside`) matching any bit value.
///   - `xz_mask` bit `i == 1` with `care_mask` bit `i == 1`: bit `i` explicitly
///     matches `X` (`val=0, xz=1`) or `Z` (`val=1, xz=1`).
struct CaseBitCube {
  uint64_t val_mask = 0u;
  uint64_t care_mask = 0u;
  uint64_t xz_mask = 0u;
  uint32_t width = 0u;

  /// True iff two bit-cubes have a non-empty intersection in the selector domain.
  [[nodiscard]] constexpr bool Overlaps(const CaseBitCube& other) const noexcept {
    const uint64_t common_care = care_mask & other.care_mask;
    return ((val_mask & common_care) == (other.val_mask & common_care)) &&
           ((xz_mask & common_care) == (other.xz_mask & common_care));
  }

  /// True iff both cubes constrain identical bit positions to identical 4-state values.
  [[nodiscard]] constexpr bool ExactEquals(const CaseBitCube& other) const noexcept {
    return care_mask == other.care_mask && (val_mask & care_mask) == (other.val_mask & care_mask) &&
           (xz_mask & care_mask) == (other.xz_mask & care_mask);
  }
};

/// Per-instance telemetry summary emitted by `AnalyzeInstanceCaseAndAssert`.
struct InstanceCaseAssertSummary {
  std::string instance_path;
  size_t case_statements = 0u;
  size_t assertions = 0u;
  size_t inferred_clocks = 0u;
};

/// Executes IEEE 1800-2023 §12.5.3 case decision analysis, §16.14.6 SVA
/// leading-clock inference, and §11.4.4 tautological/impossible comparison
/// checks across `inst`, appending structured findings to `findings`.
[[nodiscard]] InstanceCaseAssertSummary AnalyzeInstanceCaseAndAssert(
    const sema::ElaboratedInstance& inst, const AnalysisOptions& opts,
    std::vector<AnalysisFinding>& findings);

}  // namespace sv::analysis
