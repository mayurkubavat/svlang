/// @file
/// @brief Transitive Type, Expression & Call Binder
///
///
/// `TypeResolver` resolves AST `DataType`s, `Expr`s, and `CallExpr`s against a
/// `DesignIndex` and lexical `ScopeContext`:
///   - Transitive `typedef` resolution across packages, imports, `$unit`, and
///     nested/base class scopes (preserving `real`, `shortreal`, signedness,
///     packed dims, unpacked dims, enums, structs/unions, and class handles)
///   - Expression type inference (`TypeOf`) including `this`, `super`, member
///     selects, indexed struct arrays (`drivers[i].R`), scoped constants/enums,
///     casts, and built-in container/string/enum methods
///   - Call target binding (`BindCall`) for instance methods, `super.`/`this.`,
///     static/scoped calls (`pkg::fn()`, `seq::type_id::get()`,
///     `uvm_config_db#(int)::get(...)`), virtual dispatch, and override links

#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "sv/sema/design_index.hpp"
#include "sv/sema/elab.hpp"
#include "sv/syntax/ast.hpp"

namespace sv::sema {

/// Result of inferring the type and resolved symbol of an expression (`TypeOf`).
struct ExprTypeResult {
  /// Associated data type.
  ResolvedType type;
  /// Unpacked array range dimensions.
  std::vector<ResolvedUnpackedDim> unpacked_dims;
  /// Named typedef, enum, class, or interface identifier.
  std::string type_name;
  /// Class sym.
  const ClassSymbol* class_sym = nullptr;
  /// Subprogram sym.
  const SubprogramSymbol* subprogram_sym = nullptr;
  /// Ast type.
  const syntax::DataType* ast_type = nullptr;
  /// Flag indicating whether is valid.
  bool is_valid = false;
  /// Flag indicating whether is lvalue.
  bool is_lvalue = false;
  /// Flag indicating whether is type ref.
  bool is_type_ref = false;
};

/// Result of binding a `CallExpr` to a concrete subprogram or built-in method (`BindCall`).
struct CallBinding {
  /// Callee.
  const SubprogramSymbol* callee = nullptr;
  /// Receiver class.
  const ClassSymbol* receiver_class = nullptr;
  /// Return type.
  ResolvedType return_type;
  /// Return type name.
  std::string return_type_name;
  /// Formatted callee.
  std::string formatted_callee;
  /// Flag indicating whether is bound.
  bool is_bound = false;
  /// True when declared `virtual`.
  bool is_virtual = false;
  /// True when declared `static`.
  bool is_static = false;
  /// Flag indicating whether is builtin method.
  bool is_builtin_method = false;
  /// Flag indicating whether is system task.
  bool is_system_task = false;
  /// Overrides base.
  const SubprogramSymbol* overrides_base = nullptr;
};

/// Transitive type, expression, and call resolver backed by an immutable `DesignIndex`.
class TypeResolver {
 public:
  /// Constructs a `TypeResolver` instance.
  explicit TypeResolver(const DesignIndex& index);

  /// Resolves `dt` transitively through typedefs, packages, imports, and class scopes.
  [[nodiscard]] ResolvedType ResolveDataType(const syntax::DataType& dt,
                                             const ScopeContext& ctx = {}) const;

  /// Infers the type, unpacked dimensions, and symbol binding of `expr` in `ctx`.
  [[nodiscard]] ExprTypeResult TypeOf(const syntax::Expr& expr, const ScopeContext& ctx) const;

  /// Binds `call` to its target subprogram, virtual override base, and return type.
  [[nodiscard]] CallBinding BindCall(const syntax::CallExpr& call, const ScopeContext& ctx) const;

  /// Builds a `ScopeContext` anchored to a `ClassSymbol` (including its enclosing pkg/module).
  [[nodiscard]] ScopeContext MakeClassScope(uint32_t class_id) const;

  /// Builds a `ScopeContext` anchored to a `PackageSymbol` or `ModuleSymbol`.
  [[nodiscard]] ScopeContext MakePackageScope(uint32_t package_id) const noexcept;
  /// Make module scope.
  [[nodiscard]] ScopeContext MakeModuleScope(uint32_t module_id) const noexcept;

 private:
  struct FullTypeInfo {
    ResolvedType type;
    std::vector<ResolvedUnpackedDim> unpacked_dims;
    std::string type_name;
    const ClassSymbol* class_sym = nullptr;
    const syntax::DataType* ast_type = nullptr;
  };

  [[nodiscard]] FullTypeInfo ResolveDataTypeImpl(const syntax::DataType& dt,
                                                 const ScopeContext& ctx, uint32_t depth) const;
  [[nodiscard]] FullTypeInfo ResolveClassScopedChainImpl(
      std::string_view raw_pkg_name, std::span<const syntax::ScopeSegment> raw_segments,
      std::string_view member_name, std::span<const syntax::ClassParamArg> member_param_args,
      syntax::NetKind net_kind, syntax::DriveStrengthSpec drive_strength,
      syntax::ChargeStrength charge_strength, std::string_view fallback_type_name,
      const ScopeContext& ctx, uint32_t depth) const;
  [[nodiscard]] ResolvedType ResolveIdentTypeImpl(const syntax::IdentExpr& id,
                                                  const ScopeContext& ctx, uint32_t depth) const;
  [[nodiscard]] FullTypeInfo ResolveVarLikeType(const syntax::DataType& dt,
                                                std::span<const syntax::RangeDim> unpacked_dims,
                                                const ScopeContext& ctx) const;
  [[nodiscard]] std::optional<int64_t> TryEvalConstInt(const syntax::Expr& expr,
                                                       const ScopeContext& ctx,
                                                       uint32_t depth = 0) const;
  [[nodiscard]] ResolvedUnpackedDim ResolveUnpackedDim(const syntax::RangeDim& dim,
                                                       const ScopeContext& ctx) const;
  [[nodiscard]] std::unordered_map<std::string, ResolvedType> BindClassTypeArgs(
      const ClassSymbol& cls, std::span<const syntax::ClassParamArg> args,
      const ScopeContext& ctx) const;
  [[nodiscard]] ScopeContext MakeOwnerScope(ScopeKind owner_kind, uint32_t owner_id) const;

  [[nodiscard]] ExprTypeResult ScopedResultToExpr(const ScopedSymbolResult& sym,
                                                  const ScopeContext& lookup_ctx,
                                                  const ScopeContext& type_arg_ctx) const;
  [[nodiscard]] ExprTypeResult ResolveScopedIdent(const syntax::IdentExpr& id,
                                                  const ScopeContext& ctx) const;
  [[nodiscard]] ExprTypeResult ResolveUnqualifiedIdent(std::string_view name,
                                                       const ScopeContext& ctx) const;
  [[nodiscard]] ExprTypeResult ResolveMemberAccess(const ExprTypeResult& base_res,
                                                   std::string_view member,
                                                   const ScopeContext& ctx) const;
  [[nodiscard]] ExprTypeResult ResolveStructField(const ResolvedStructField& sf,
                                                  const syntax::DataType* ast_struct_dt,
                                                  std::string_view member,
                                                  const ScopeContext& ctx) const;
  [[nodiscard]] CallBinding BindBuiltinMethod(const ExprTypeResult& base_res,
                                              std::string_view method_name) const;
  [[nodiscard]] CallBinding BindSystemCall(std::string_view sys_name) const;
  [[nodiscard]] CallBinding BindResolvedSubprogram(const SubprogramSymbol& sub,
                                                   const ClassSymbol* recv_cls,
                                                   std::string formatted_callee,
                                                   const ScopeContext& call_ctx,
                                                   const ScopeContext& owner_ctx) const;

  const DesignIndex& index_;
};

}  // namespace sv::sema
