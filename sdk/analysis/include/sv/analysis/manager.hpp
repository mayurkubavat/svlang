/// @file
/// @brief Parallel Post-Elaboration Static Analysis Facade
///
///
/// Layer 1.5 (`sv::analysis`): coordinates all IEEE 1800-2023 static analysis
/// passes (`driver_tracker`, `dataflow`, `case_and_assert`) over an immutable
/// `sema::ElaboratedDesign` using `sv::WorkPool`, producing deterministic
/// pre-order findings regardless of worker thread count.

#pragma once

#include <vector>

#include "sv/analysis/case_and_assert.hpp"
#include "sv/analysis/dataflow.hpp"
#include "sv/analysis/driver_tracker.hpp"
#include "sv/analysis/types.hpp"
#include "sv/base/error.hpp"
#include "sv/sema/elab.hpp"

namespace sv::analysis {

/// Detailed per-instance summaries collected alongside flat `AnalysisReport` findings.
struct FullAnalysisOutput {
  /// Report.
  AnalysisReport report;
  /// Driver summaries.
  std::vector<InstanceDriverSummary> driver_summaries;
  /// Dataflow summaries.
  std::vector<InstanceDataflowSummary> dataflow_summaries;
  /// Case assert summaries.
  std::vector<InstanceCaseAssertSummary> case_assert_summaries;
};

/// Facade coordinating parallel IEEE 1800-2023 static analysis across an elaborated hierarchy.
class AnalysisManager {
 public:
  /// Constructs a `AnalysisManager` instance.
  explicit AnalysisManager(AnalysisOptions options = {}) noexcept : options_(options) {}

  /// Runs all enabled static analysis passes across every elaborated instance in `design`.
  [[nodiscard]] Result<AnalysisReport> Analyze(const sema::ElaboratedDesign& design) const;

  /// Runs all enabled passes and returns both the aggregate report and per-instance summaries.
  [[nodiscard]] Result<FullAnalysisOutput> AnalyzeDetailed(
      const sema::ElaboratedDesign& design) const;

  /// Options.
  [[nodiscard]] const AnalysisOptions& Options() const noexcept { return options_; }

 private:
  AnalysisOptions options_;
};

}  // namespace sv::analysis
