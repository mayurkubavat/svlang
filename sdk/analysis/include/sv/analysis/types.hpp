/// @file
/// @brief Shared Data Types for IEEE 1800-2023 Static Analysis
///
///
/// Layer 1.5 (`sv::analysis`): depends strictly on `sv::base`, `sv::syntax`, and
/// `sv::sema`. Defines immutable options, pass selection bitmasks, and structured
/// clause-indexed findings emitted by all post-elaboration static analyzers.

#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "sv/base/cancel.hpp"
#include "sv/base/diagnostic.hpp"
#include "sv/syntax/source.hpp"

namespace sv::analysis {

/// Bitmask controlling which IEEE 1800-2023 static analysis passes execute.
enum AnalysisFlag : uint32_t {
  kAnalysisNone = 0u,
  kDriverTracking = 1u << 0u,         ///< Longest Static Prefix bit-range driver checks (§9.2.2).
  kLatchAndDataflow = 1u << 1u,       ///< CFG definite-assignment, latches, sensitivity (§9.2.2.2).
  kCaseDecision = 1u << 2u,           ///< Unique/priority case overlap & completeness (§12.5.3).
  kAssertionAndCompare = 1u << 3u,    ///< SVA clock inference & tautological compares (§16.14.6).
  kFourStateCaseCoverage = 1u << 4u,  ///< Require X/Z patterns for full case coverage.
  kAllowInitialOverlay = 1u << 5u,    ///< Permit `initial` writes alongside procedural drivers.
  kAnalysisAll = kDriverTracking | kLatchAndDataflow | kCaseDecision | kAssertionAndCompare,
};

/// Configuration passed into individual analyzers and `AnalysisManager`.
struct AnalysisOptions {
  /// Flags.
  uint32_t flags = kAnalysisAll;
  /// Max case steps.
  uint32_t max_case_steps = 65535u;
  /// Max loop steps.
  uint32_t max_loop_steps = 65535u;
  uint32_t worker_count = 0u;  ///< 0 = automatic hardware worker count via `sv::WorkPool`.
  /// Cancel.
  const CancellationToken* cancel = nullptr;

  /// Returns `true` when has.
  [[nodiscard]] constexpr bool Has(AnalysisFlag flag) const noexcept {
    return (flags & static_cast<uint32_t>(flag)) != 0u;
  }
};

/// Single structured static-analysis diagnostic tied to an elaborated instance and LRM clause.
struct AnalysisFinding {
  std::string code;  ///< Stable code (e.g., "ANL-DRV-001", "ANL-LAT-001").
  /// Diagnostic severity level.
  DiagnosticSeverity severity = DiagnosticSeverity::kWarning;
  std::string clause;         ///< IEEE 1800-2023 clause reference (e.g., "IEEE 1800-2023 §9.2.2").
  std::string instance_path;  ///< Elaborated hierarchy path (e.g., "top.u_core").
  std::string symbol_name;    ///< Signal, variable, or assertion identifier.
  std::string message;        ///< Actionable diagnostic message.
  /// Source location in the compilation unit.
  SourceLoc loc = SourceLoc::Unknown();
};

/// Aggregate report emitted by `AnalysisManager::Analyze`.
struct AnalysisReport {
  /// Collected analysis or lint findings.
  std::vector<AnalysisFinding> findings;
  /// Instances analyzed.
  size_t instances_analyzed = 0u;
  /// Procedures analyzed.
  size_t procedures_analyzed = 0u;
  /// Driver records.
  size_t driver_records = 0u;
  /// Case statements analyzed.
  size_t case_statements_analyzed = 0u;
  /// Assertions analyzed.
  size_t assertions_analyzed = 0u;
};

}  // namespace sv::analysis
