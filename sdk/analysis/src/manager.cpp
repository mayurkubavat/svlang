/// @file
/// @brief Parallel top-level static analysis orchestrator (`AnalysisManager`).
///
/// Invariant: deterministically merges per-instance worker results independent of thread
/// scheduling.

// =============================================================================
// sv/analysis/src/manager.cpp — Parallel Post-Elaboration Static Analysis Facade
// =============================================================================

#include "sv/analysis/manager.hpp"

#include <utility>

#include "sv/base/work_pool.hpp"

namespace sv::analysis {
namespace {

void CollectInstancesPreOrder(const sema::ElaboratedInstance& inst,
                              std::vector<const sema::ElaboratedInstance*>& out) {
  out.push_back(&inst);
  for (const sema::ElaboratedInstance& child : inst.children) {
    CollectInstancesPreOrder(child, out);
  }
}

struct PerInstanceResult {
  std::vector<AnalysisFinding> findings;
  InstanceDriverSummary drivers;
  InstanceDataflowSummary dataflow;
  InstanceCaseAssertSummary case_assert;
};

}  // namespace

Result<FullAnalysisOutput> AnalysisManager::AnalyzeDetailed(
    const sema::ElaboratedDesign& design) const {
  if (options_.cancel != nullptr && options_.cancel->IsCancelled()) {
    return std::unexpected(
        Error::Make(ErrorCode::kCancelled, "static analysis cancelled before start"));
  }

  std::vector<const sema::ElaboratedInstance*> instances;
  for (const sema::ElaboratedInstance& root : design.roots) {
    CollectInstancesPreOrder(root, instances);
  }

  auto analyze_one = [&](size_t idx) -> Result<PerInstanceResult> {
    if (options_.cancel != nullptr && options_.cancel->IsCancelled()) {
      return std::unexpected(Error::Make(ErrorCode::kCancelled, "static analysis cancelled"));
    }
    const sema::ElaboratedInstance& inst = *instances[idx];
    PerInstanceResult slot;
    if (options_.Has(kDriverTracking)) {
      slot.drivers = AnalyzeInstanceDrivers(inst, options_, slot.findings);
    }
    if (options_.Has(kLatchAndDataflow)) {
      slot.dataflow = AnalyzeInstanceDataflow(inst, options_, slot.findings);
    }
    if (options_.Has(kCaseDecision) || options_.Has(kAssertionAndCompare)) {
      slot.case_assert = AnalyzeInstanceCaseAndAssert(inst, options_, slot.findings);
    }
    if (options_.cancel != nullptr && options_.cancel->IsCancelled()) {
      return std::unexpected(Error::Make(ErrorCode::kCancelled, "static analysis cancelled"));
    }
    return slot;
  };

  std::vector<PerInstanceResult> slots;
  if (instances.size() <= 1u || options_.worker_count == 1u) {
    slots.reserve(instances.size());
    for (size_t i = 0; i < instances.size(); ++i) {
      auto r = analyze_one(i);
      if (!r.has_value()) {
        return std::unexpected(std::move(r.error()));
      }
      slots.push_back(std::move(*r));
    }
  } else {
    WorkPool pool(options_.worker_count);
    auto mapped =
        pool.ParallelMap<PerInstanceResult>(instances.size(), options_.cancel, analyze_one);
    if (!mapped.has_value()) {
      return std::unexpected(std::move(mapped.error()));
    }
    slots = std::move(*mapped);
  }

  FullAnalysisOutput out;
  out.report.instances_analyzed = slots.size();
  out.driver_summaries.reserve(slots.size());
  out.dataflow_summaries.reserve(slots.size());
  out.case_assert_summaries.reserve(slots.size());

  for (PerInstanceResult& slot : slots) {
    out.report.driver_records += slot.drivers.drivers.size();
    out.report.procedures_analyzed += slot.dataflow.procedures.size();
    out.report.case_statements_analyzed += slot.case_assert.case_statements;
    out.report.assertions_analyzed += slot.case_assert.assertions;
    for (AnalysisFinding& f : slot.findings) {
      out.report.findings.push_back(std::move(f));
    }
    out.driver_summaries.push_back(std::move(slot.drivers));
    out.dataflow_summaries.push_back(std::move(slot.dataflow));
    out.case_assert_summaries.push_back(std::move(slot.case_assert));
  }
  return out;
}

Result<AnalysisReport> AnalysisManager::Analyze(const sema::ElaboratedDesign& design) const {
  auto detailed = AnalyzeDetailed(design);
  if (!detailed.has_value()) {
    return std::unexpected(std::move(detailed.error()));
  }
  return std::move(detailed->report);
}

}  // namespace sv::analysis
