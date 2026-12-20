/// @file
/// @brief Internal declarations for incremental elaboration partition caching.
///
/// Invariant: internal to `sv::sema`; never installed as a public header.

// =============================================================================
// elab_partition_cache.hpp — Partitioned Incremental Elaboration Cache Helpers
// =============================================================================

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "sv/sema/elab.hpp"

namespace sv::sema::detail {

/// Inputs required to compute a sound, content-addressed structural fingerprint
/// for an elaborated sub-hierarchy partition rooted at `mod` at `full_path`.
struct PartitionFingerprintContext {
  const syntax::CompilationUnit& unit;
  const std::unordered_map<std::string, const syntax::ModuleDecl*>& modules;
  const std::unordered_map<std::string, const syntax::ModuleDecl*>& modules_by_lib;
  const std::unordered_map<std::string, const syntax::PackageDecl*>& packages;
  const std::unordered_map<std::string, std::unordered_map<std::string, ConstValue>>&
      defparams_by_inst;
  const std::vector<std::vector<std::string>>& liblist_stack;
  const syntax::ConfigDecl* active_config = nullptr;
  const syntax::ModuleDecl& mod;
  std::string_view full_path;
  const std::unordered_map<std::string, ConstValue>& overrides;
  const std::unordered_map<std::string, ResolvedType>* type_overrides = nullptr;
  const std::unordered_map<std::string, std::vector<ConstValue>>* array_overrides = nullptr;
  const std::unordered_map<std::string, std::shared_ptr<const AggregateConstValue>>*
      aggregate_overrides = nullptr;
  uint64_t boundary_interface_hash = 0;
};

/// Computes a deterministic 64-bit structural fingerprint over `ctx.mod`, all
/// transitively instantiated descendant modules/interfaces, referenced packages,
/// `$unit` declarations, parameter/type/array/aggregate overrides, active
/// `defparam`s, connected interface boundaries, and `bind`/`config` rules.
[[nodiscard]] uint64_t ComputePartitionFingerprint(const PartitionFingerprintContext& ctx);

/// Computes a fingerprint of an interface (or module) port boundary passed into a
/// child instantiation (covering the connected interface's AST and resolved
/// parameters/ports/signals).
[[nodiscard]] uint64_t ComputeInterfaceBoundaryHash(
    const syntax::ModuleInstDecl* inst_ast,
    const std::vector<CanonicalChildSpec>& parent_child_specs,
    const std::unordered_map<std::string, const syntax::ModuleDecl*>& modules,
    const std::vector<ElaboratedSignal>& parent_ports,
    const std::vector<ElaboratedSignal>& parent_signals);

}  // namespace sv::sema::detail
