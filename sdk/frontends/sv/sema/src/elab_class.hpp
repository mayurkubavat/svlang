/// @file
/// @brief Internal declarations for class specialization discovery during elaboration.
///
/// Invariant: internal to `sv::sema`; never installed as a public header.

#pragma once

#include <string>
#include <unordered_map>
#include <vector>

#include "elab_eval.hpp"
#include "sv/sema/elab.hpp"

namespace sv::sema::detail {

using namespace sv::syntax;
using sv::syntax::NetKind;

/// Discovers and transitively expands all parameterized class specializations across
/// packages, `$unit`, isolated `-sfcu` compilation units, modules, nested classes,
/// class `extends Base#(T)`, class `typedef`s, fields, method signatures/bodies, and
/// scoped expressions (`uvm_config_db#(virtual if)::set`).
void DiscoverAllClassSpecializations(
    const CompilationUnit& unit, const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_internal_envs,
    const ElabScopeEnv& unit_scope, const std::vector<ElabScopeEnv>& isolated_unit_scopes,
    std::unordered_map<std::string, ClassSpecialization>& specs);

}  // namespace sv::sema::detail
