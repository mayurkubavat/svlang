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

#include "sv/base/hash.hpp"
#include "sv/sema/elab.hpp"

namespace sv::sema::detail {

/// Two-level content-addressed BLAKE3 digests computed for a module/sub-hierarchy partition.
struct PartitionDigests {
  /// 128-bit BLAKE3 digest of this module's own `ModuleDecl` AST and own compilation-unit scope.
  StableHash128 own_body_hash{};
  /// 128-bit BLAKE3 digest of resolved parameter/type/array/aggregate overrides and timescale.
  StableHash128 param_env_hash{};
  /// 128-bit BLAKE3 digest of `.svbmi` interface hashes for reachable child modules and packages.
  StableHash128 dep_interface_hash{};
  /// 128-bit BLAKE3 digest covering this module and all descendant module bodies.
  StableHash128 subtree_hash{};
  /// 256-bit BLAKE3 body-level partition key (stable across child internal RTL body edits).
  Digest256 partition_key{};
  /// True when at least one referenced child module was resolved via `external_module_bmi_hashes`
  /// without an AST `ModuleDecl` in the current `CompilationUnit`.
  bool has_external_children = false;
  /// True when at least one referenced child module resolved to a local AST `ModuleDecl` in the
  /// current `CompilationUnit`.
  bool has_local_children = false;
};

/// Inputs required to compute sound, content-addressed structural digests for an elaborated
/// sub-hierarchy partition rooted at `mod` at `full_path`.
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
  const std::unordered_map<std::string, StableHash128>* external_module_bmi_hashes = nullptr;
  const std::unordered_map<std::string, StableHash128>* external_package_bmi_hashes = nullptr;
};

/// Computes deterministic BLAKE3 two-level digests (`own_body_hash`, `param_env_hash`,
/// `dep_interface_hash`, `partition_key`, `subtree_hash`) for `ctx`.
[[nodiscard]] PartitionDigests ComputePartitionDigests(const PartitionFingerprintContext& ctx);

/// Computes a deterministic 64-bit structural fingerprint over `ctx.mod` and its sub-hierarchy
/// (equivalent to `ComputePartitionDigests(ctx).subtree_hash.lo`).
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
