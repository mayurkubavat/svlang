/// @file
/// @brief Internal declarations for `bind` directives, instance arrays, and virtual interface
/// canonicalization.
///
/// Invariant: internal to `sv::sema`; never installed as a public header.

#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "elab_eval.hpp"
#include "sv/sema/elab.hpp"

namespace sv::sema::detail {

using namespace sv::syntax;
using sv::syntax::NetKind;

struct ResolvedArrayIndices {
  int32_t left = 0;
  int32_t right = 0;
  std::vector<int32_t> indices;
};

/// Evaluated parameter overrides shared between `ModuleInstDecl` and `ActiveBind` (`bind`).
struct BoundParamOverrides {
  std::unordered_map<std::string, ConstValue> overrides;
  std::unordered_map<std::string, std::vector<ConstValue>> array_overrides;
  std::unordered_map<std::string, std::shared_ptr<const AggregateConstValue>> aggregate_overrides;
  std::unordered_map<std::string, ResolvedType> type_overrides;
};

/// Callback invoked by `ApplyBindDirectives` to evaluate parameter overrides via the shared
/// `BindParamOverrides` implementation (preserving array, aggregate, and type overrides).
using BindParamOverridesFn = std::function<Result<BoundParamOverrides>(
    const ModuleDecl& child_mod, const ModuleInstDecl& inst_node, const ElabScopeEnv& env,
    bool is_bind)>;

/// Callback invoked by `ApplyBindDirectives` to elaborate each bound module instance.
using ElaborateBoundModuleFn = std::function<Result<ElaboratedInstance>(
    const ModuleDecl& mod, std::string inst_name, std::string full_path,
    const BoundParamOverrides& param_overrides, const ModuleInstDecl* inst_ast, uint32_t depth)>;

/// Strips any `#(...)` parameter specialization suffix from a canonical virtual interface type.
[[nodiscard]] std::string StripInterfaceParamSuffix(std::string_view type_name);

/// Canonicalizes a parameterized `virtual interface` type name against the interface's declared
/// parameters (so `my_if#(32)` and `my_if#(.DATA_W(32))` produce identical canonical names).
[[nodiscard]] std::string FormatVirtualInterfaceTypeName(
    std::string_view base_name, const std::vector<ClassParamArg>& ast_args,
    const std::unordered_map<std::string, const ModuleDecl*>& modules, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs);

/// Evaluates an instance-array `RangeDim` (`[4]`, `[0:3]`, `[3:0]`) into concrete element indices.
[[nodiscard]] Result<ResolvedArrayIndices> ResolveInstanceArrayIndices(
    const RangeDim& range, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs, SourceLoc loc);

/// Non-intrusively elaborates and attaches all IEEE 1800-2023 §23.11 `bind` statements
/// (both module-type targets and hierarchical instance targets) into `design.roots`.
[[nodiscard]] Status ApplyBindDirectives(
    ElaboratedDesign& design, const std::unordered_map<std::string, const ModuleDecl*>& modules,
    const ElabScopeEnv& unit_scope, const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
    const ElaborateBoundModuleFn& elab_fn, const BindParamOverridesFn& bind_params_fn);

/// Validates `.modport` references on elaborated ports/variables and `default clocking` refs.
[[nodiscard]] Status ValidateModportAndClockingRefs(
    const ElaboratedDesign& design,
    const std::unordered_map<std::string, const ModuleDecl*>& modules);

/// Discovers class specializations carrying parameterized `virtual interface` type arguments
/// (e.g. `uvm_config_db#(virtual my_if#(32))` or `uvm_config_db#(virtual my_if#(W))`).
void DiscoverParameterizedVifClassSpecs(
    const CompilationUnit& unit, const std::unordered_map<std::string, const ModuleDecl*>& modules,
    const ElabScopeEnv& unit_scope, const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
    std::unordered_map<std::string, ClassSpecialization>& specs);

}  // namespace sv::sema::detail
