/// @file
/// @brief Internal entry points for unit-level and instance-level IEEE 1800-2023 semantic
/// conformance checks.
///
/// Invariant: internal to `sv::sema`; implemented across
/// `elab_conformance_{oop,dpi_scope,misc,warnings}.cpp`.

#pragma once

#include <functional>
#include <string>
#include <unordered_map>

#include "elab_eval.hpp"
#include "sv/sema/design_index.hpp"
#include "sv/sema/elab.hpp"

namespace sv::sema::detail {

/// Callback invoked by conformance validators to report an elaboration-time semantic error
/// (either collecting into `DiagnosticBag` when recovering, or failing fast).
using EmitConformanceErrorFn = std::function<Status(std::string, SourceLoc)>;

/// Callback invoked by conformance validators to report an elaboration-time error with a specific
/// `DiagnosticCode` (e.g., `E3018`, `E3019`, `E3020`).
using EmitConformanceCodedErrorFn = std::function<Status(DiagnosticCode, std::string, SourceLoc)>;

/// Callback invoked by conformance validators to report a structured semantic warning.
using EmitConformanceWarningFn =
    std::function<void(DiagnosticCode, std::string, SourceLoc, uint32_t)>;

/// Validate §18.5 class constraints after out-of-block bodies and base classes are linked.
[[nodiscard]] Status ValidateClassConstraints(const DesignIndex& index,
                                              const EmitConformanceErrorFn& emit_error);

/// Validates IEEE 1800-2023 compilation-unit semantic rules:
/// - §8.7 `class_new` / `dynamic_array_new` expression context
/// - §8.13 / §8.17 / §8.20 / §18.5.1 / §19.3 OOP `:final`/`:extends`/`:initial`, inheritance
///   cycles, `new(default)`, `covergroup extends`, and out-of-block constraint specifier parity
/// - §8.18 `local` / `protected` class member access control (`E3020`)
/// - §8.26 `interface class` / `implements` conformance (`E3019`)
/// - §14.14 / §14.16 duplicate `global clocking` & driving clocking `input` signals
/// - §17.2 / §24.3 `checker` UDNT/hierarchical-ref and `program` `always*`/design-ref restrictions
/// - §35.5 / §35.7 DPI-C spec string, `pure`/return/argument types, and `export` target resolution
[[nodiscard]] Status ValidateUnitConformanceSemantics(
    const syntax::CompilationUnit& unit,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs, const ElabScopeEnv& unit_scope,
    const EmitConformanceErrorFn& emit_error, const EmitConformanceCodedErrorFn& emit_coded = {},
    bool vcs_compat = false);

/// Validates IEEE 1800-2023 elaborated-instance semantic rules:
/// - §22.8 `` `default_nettype none `` implicit net rejection (`E3018`)
/// - §28.3 / §28.7 / §29.3 built-in gate, UDP, and bidirectional switch user-defined `nettype`
///   terminal connection restrictions
/// - §23.3.3.2 explicit port connection width mismatch warnings (`W3507`)
/// - §23.9 procedural local variable shadowing warnings (`W3508`)
[[nodiscard]] Status ValidateInstanceConformanceSemantics(
    const ElaboratedInstance& inst, const EmitConformanceErrorFn& emit_error,
    const EmitConformanceWarningFn& emit_warning = {}, std::string_view default_nettype = "wire",
    const EmitConformanceCodedErrorFn& emit_coded = {});

}  // namespace sv::sema::detail
