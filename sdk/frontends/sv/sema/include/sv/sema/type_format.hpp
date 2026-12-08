// =============================================================================
// sv/sema/type_format.hpp — Canonical SystemVerilog Type & Scope Formatting
// =============================================================================
//
// Provides deterministic, canonical formatting for AST `DataType`s, elaborated
// `ResolvedType`s, parameterized class arguments (`#(T, N)`), and scoped
// identifiers/calls (`seq::type_id::get()`, `uvm_config_db#(int)::get`) shared
// across `sv::sema`, linters, LSP, and simulation tools.
// =============================================================================

#pragma once

#include <span>
#include <string>
#include <string_view>

#include "sv/sema/elab.hpp"
#include "sv/syntax/ast.hpp"

namespace sv::sema {

/// Formats a single packed or unpacked `RangeDim` (e.g., `"[7:0]"`, `"[]"`, `"[$]"`).
[[nodiscard]] std::string FormatRangeDim(const syntax::RangeDim& dim);

/// Formats a lightweight canonical representation of an AST `Expr` for type/scope formatting.
[[nodiscard]] std::string FormatExpr(const syntax::Expr& expr);

/// Formats parameterized class specialization arguments (e.g., `"#(int)"`, `"#(8, logic)"`).
/// Returns an empty string when `args` is empty.
[[nodiscard]] std::string FormatClassParamArgs(std::span<const syntax::ClassParamArg> args);

/// Formats an AST `DataType` into a deterministic canonical SystemVerilog type string.
[[nodiscard]] std::string FormatDataType(const syntax::DataType& dt);

/// Formats an AST `DataType` followed by optional unpacked dimensions.
[[nodiscard]] std::string FormatDataTypeWithDims(const syntax::DataType& dt,
                                                 std::span<const syntax::RangeDim> unpacked_dims);

/// Formats an elaborated/resolved `ResolvedType` into a canonical type string.
[[nodiscard]] std::string FormatResolvedType(const ResolvedType& rt);

/// Formats a scoped identifier or call target (e.g., `{"seq", "type_id"}` + `"get()"` ->
/// `"seq::type_id::get()"`, `{"uvm_config_db#(int)"}` + `"get"` -> `"uvm_config_db#(int)::get"`).
[[nodiscard]] std::string FormatScopedCall(std::span<const std::string> scope_chain,
                                           std::string_view callee_or_member);

/// Formats an AST `ScopeSegment` chain (preserving `#(args)`) plus an optional leaf name.
[[nodiscard]] std::string FormatScopeChain(std::span<const syntax::ScopeSegment> scope_chain,
                                           std::string_view leaf = {});

}  // namespace sv::sema
