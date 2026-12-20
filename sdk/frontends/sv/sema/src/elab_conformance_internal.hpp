/// @file
/// @brief Internal declarations linking the split `elab_conformance_*.cpp` TUs.

#pragma once

#include <string>
#include <unordered_map>
#include <vector>

#include "elab_conformance.hpp"
#include "sv/sema/design_index.hpp"
#include "sv/sema/type_resolver.hpp"

namespace sv::sema::detail {

[[nodiscard]] inline const syntax::Expr* StripSelectBase(const syntax::Expr* e) noexcept {
  while (e != nullptr) {
    if (const auto* ix = std::get_if<syntax::IndexExpr>(&e->node); ix != nullptr) {
      e = ix->base.get();
    } else if (const auto* sl = std::get_if<syntax::SliceExpr>(&e->node); sl != nullptr) {
      e = sl->base.get();
    } else {
      break;
    }
  }
  return e;
}

[[nodiscard]] Status ValidateNewItems(const std::vector<syntax::ModuleItem>& items,
                                      const EmitConformanceErrorFn& emit_error);
[[nodiscard]] Status ValidateOopAndOverrides(const syntax::CompilationUnit& unit,
                                             const EmitConformanceErrorFn& emit_error);
[[nodiscard]] Status ValidateInterfaceClassConformance(
    const DesignIndex& index, const EmitConformanceCodedErrorFn& emit_coded);
[[nodiscard]] Status ValidateClassMemberAccess(const syntax::CompilationUnit& unit,
                                               const DesignIndex& index,
                                               const TypeResolver& resolver,
                                               const EmitConformanceCodedErrorFn& emit_coded);
[[nodiscard]] Status ValidateAbstractConstAndExternClasses(
    const syntax::CompilationUnit& unit, const DesignIndex& index, const TypeResolver& resolver,
    const EmitConformanceErrorFn& emit_error);

[[nodiscard]] Status ValidateDpiScope(const std::vector<syntax::ModuleItem>& items,
                                      const EmitConformanceErrorFn& emit_error);
[[nodiscard]] Status ValidateClauses14_17_24(
    const syntax::CompilationUnit& unit,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs, const ElabScopeEnv& unit_scope,
    const EmitConformanceErrorFn& emit_error);
[[nodiscard]] Status ValidateImplicitStaticUnit(const syntax::CompilationUnit& unit,
                                                const EmitConformanceErrorFn& emit_error);

[[nodiscard]] Status ValidateNettypeDecls(const syntax::CompilationUnit& unit,
                                          const DesignIndex& index, const TypeResolver& resolver,
                                          const EmitConformanceErrorFn& emit_error);
[[nodiscard]] Status ValidateTaggedAndStream(const syntax::CompilationUnit& unit,
                                             const DesignIndex& index, const TypeResolver& resolver,
                                             const EmitConformanceErrorFn& emit_error);

}  // namespace sv::sema::detail
