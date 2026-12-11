#pragma once

#include <functional>
#include <string>
#include <unordered_map>

#include "elab_eval.hpp"
#include "sv/sema/elab.hpp"

namespace sv::sema::detail {

/// Callback invoked by conformance validators to report an elaboration-time semantic error
/// (either collecting into `DiagnosticBag` when recovering, or failing fast).
using EmitConformanceErrorFn = std::function<Status(std::string, SourceLoc)>;

/// Validates IEEE 1800-2023 compilation-unit semantic rules:
/// - §8.7 `class_new` / `dynamic_array_new` expression context
/// - §8.13 / §8.17 / §8.20 / §18.5.1 / §19.3 OOP `:final`/`:extends`/`:initial`, inheritance
///   cycles, `new(default)`, `covergroup extends`, and out-of-block constraint specifier parity
/// - §14.14 / §14.16 duplicate `global clocking` & driving clocking `input` signals
/// - §17.2 / §24.3 `checker` UDNT/hierarchical-ref and `program` `always*`/design-ref restrictions
/// - §35.5 / §35.7 DPI-C spec string, `pure`/return/argument types, and `export` target resolution
[[nodiscard]] Status ValidateUnitConformanceSemantics(
    const syntax::CompilationUnit& unit,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs, const ElabScopeEnv& unit_scope,
    const EmitConformanceErrorFn& emit_error);

/// Validates IEEE 1800-2023 elaborated-instance semantic rules:
/// - §28.3 / §28.7 / §29.3 built-in gate, UDP, and bidirectional switch user-defined `nettype`
///   terminal connection restrictions
[[nodiscard]] Status ValidateInstanceConformanceSemantics(const ElaboratedInstance& inst,
                                                          const EmitConformanceErrorFn& emit_error);

}  // namespace sv::sema::detail
