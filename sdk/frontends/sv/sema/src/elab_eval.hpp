/// @file
/// @brief Internal elaboration scope environment (`ElabScopeEnv`) and constant-evaluation entry
/// points.
///
/// Invariant: internal to `sv::sema`; shared across all `elab_*.cpp` translation units.

#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "sv/sema/elab.hpp"

namespace sv::sema::detail {

using namespace sv::syntax;
using sv::syntax::NetKind;

struct ElabScopeEnv {
  /// Optional immutable enclosing scope (e.g. `$unit` or outer module/generate scope)
  /// inherited by pointer instead of deep-copying all symbol maps.
  const ElabScopeEnv* parent = nullptr;

  /// Active IEEE 1800-2023 §3.14.2 / §22.7 timescale for this scope (if explicitly set).
  std::optional<Timescale> timescale;

  std::unordered_map<std::string, ConstValue> params;
  std::unordered_map<std::string, std::vector<ConstValue>> array_params;
  std::unordered_map<std::string, AggregateConstValue> aggregate_params;
  std::unordered_map<std::string, ResolvedType> param_types;
  std::unordered_map<std::string, ResolvedType> typedefs;
  std::unordered_map<std::string, ResolvedType> var_types;
  std::unordered_map<std::string, std::vector<ResolvedUnpackedDim>> var_unpacked_dims;
  std::unordered_map<std::string, Logic4> enums;
  std::unordered_map<std::string, const SubprogramDecl*> functions;

  [[nodiscard]] std::optional<Timescale> FindTimescale() const noexcept {
    for (const ElabScopeEnv* cur = this; cur != nullptr; cur = cur->parent) {
      if (cur->timescale.has_value()) {
        return cur->timescale;
      }
    }
    return std::nullopt;
  }

  [[nodiscard]] const ConstValue* FindParam(const std::string& name) const noexcept {
    for (const ElabScopeEnv* cur = this; cur != nullptr; cur = cur->parent) {
      if (const auto it = cur->params.find(name); it != cur->params.end()) {
        return &it->second;
      }
    }
    return nullptr;
  }
  [[nodiscard]] const std::vector<ConstValue>* FindArrayParam(
      const std::string& name) const noexcept {
    for (const ElabScopeEnv* cur = this; cur != nullptr; cur = cur->parent) {
      if (const auto it = cur->array_params.find(name); it != cur->array_params.end()) {
        return &it->second;
      }
    }
    return nullptr;
  }
  [[nodiscard]] const AggregateConstValue* FindAggregateParam(
      const std::string& name) const noexcept {
    for (const ElabScopeEnv* cur = this; cur != nullptr; cur = cur->parent) {
      if (const auto it = cur->aggregate_params.find(name); it != cur->aggregate_params.end()) {
        return &it->second;
      }
    }
    return nullptr;
  }
  [[nodiscard]] const ResolvedType* FindParamType(const std::string& name) const noexcept {
    for (const ElabScopeEnv* cur = this; cur != nullptr; cur = cur->parent) {
      if (const auto it = cur->param_types.find(name); it != cur->param_types.end()) {
        return &it->second;
      }
    }
    return nullptr;
  }
  [[nodiscard]] const ResolvedType* FindTypedef(const std::string& name) const noexcept {
    for (const ElabScopeEnv* cur = this; cur != nullptr; cur = cur->parent) {
      if (const auto it = cur->typedefs.find(name); it != cur->typedefs.end()) {
        return &it->second;
      }
    }
    return nullptr;
  }
  [[nodiscard]] const ResolvedType* FindVarType(const std::string& name) const noexcept {
    for (const ElabScopeEnv* cur = this; cur != nullptr; cur = cur->parent) {
      if (const auto it = cur->var_types.find(name); it != cur->var_types.end()) {
        return &it->second;
      }
    }
    return nullptr;
  }
  [[nodiscard]] std::pair<const ResolvedType*, const std::vector<ResolvedUnpackedDim>*>
  FindVarTypeAndUnpackedDims(const std::string& name) const noexcept {
    for (const ElabScopeEnv* cur = this; cur != nullptr; cur = cur->parent) {
      if (const auto it = cur->var_types.find(name); it != cur->var_types.end()) {
        const auto uit = cur->var_unpacked_dims.find(name);
        return {&it->second, (uit != cur->var_unpacked_dims.end()) ? &uit->second : nullptr};
      }
    }
    return {nullptr, nullptr};
  }
  [[nodiscard]] const Logic4* FindEnum(const std::string& name) const noexcept {
    for (const ElabScopeEnv* cur = this; cur != nullptr; cur = cur->parent) {
      if (const auto it = cur->enums.find(name); it != cur->enums.end()) {
        return &it->second;
      }
    }
    return nullptr;
  }
  [[nodiscard]] const SubprogramDecl* FindFunction(const std::string& name) const noexcept {
    for (const ElabScopeEnv* cur = this; cur != nullptr; cur = cur->parent) {
      if (const auto it = cur->functions.find(name); it != cur->functions.end()) {
        return it->second;
      }
    }
    return nullptr;
  }
};

struct ConstTypeInfo {
  uint32_t width = 32;
  bool is_signed = true;
};

struct PackedSliceRef {
  std::string root_name;
  std::string root_pkg;
  const Logic4* value = nullptr;
  int64_t bit_lsb = 0;
  uint32_t width = 1;
  bool is_signed = false;
  bool oob = false;
  ResolvedType sub_type;
};

/// Resolves arbitrary interleaved `IdentExpr` / `IndexExpr` / `MemberExpr` / `SliceExpr` chains
/// over packed vectors, multi-dim packed arrays, packed structs, and packed arrays of structs.
[[nodiscard]] std::optional<PackedSliceRef> TryResolvePackedSlice(
    const Expr& e, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs, bool require_value = true,
    ElabScopeEnv* mut_env = nullptr);

[[nodiscard]] bool IsUnsizedFillRaw(std::string_view raw, Bit4& out_bit) noexcept;
[[nodiscard]] Logic4 FillConstBits(uint32_t width, Bit4 bit, bool is_signed = false);
[[nodiscard]] Logic4 Bit1Const(Bit4 b);
[[nodiscard]] Logic4 PackStringLiteralToLogic4Elab(std::string_view s);
[[nodiscard]] std::string UnpackLogic4ToStringElab(const Logic4& lv);
[[nodiscard]] std::optional<double> ConstValueToDoubleElab(const ConstValue& cv) noexcept;
[[nodiscard]] ConstTypeInfo InferConstType(
    const Expr& e, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs);
[[nodiscard]] Logic4 EvalConstUnaryLogic(UnaryOp op, const Logic4& v);
[[nodiscard]] Logic4 EvalConstBinaryLogic(BinaryOp op, const Logic4& a, const Logic4& b);

[[nodiscard]] Result<ConstValue> EvalElabConst(
    const Expr& e, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
    std::optional<uint32_t> ctx_width = std::nullopt, std::optional<bool> ctx_signed = std::nullopt,
    ElabScopeEnv* mut_env = nullptr);

/// Evaluates IEEE 1800-2023 §11.4.13 `lhs inside { ranges... }` matching, returning 1-bit `Logic4`.
[[nodiscard]] Result<Logic4> EvalElabInsideRanges(
    const ConstValue& lhs, const std::vector<InsideRange>& ranges, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs, SourceLoc loc,
    ElabScopeEnv* mut_env = nullptr, const Expr* lhs_expr = nullptr);

/// Evaluates an IEEE 1800-2023 §11.4.13 `InsideExpr` (`value inside { ... }`).
[[nodiscard]] Result<ConstValue> EvalElabInsideExpr(
    const InsideExpr& node, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs, SourceLoc loc,
    ElabScopeEnv* mut_env = nullptr);

/// Matches a single `case (sel) inside` pattern item (`[lo:hi]`, unpacked array, or scalar/wild).
[[nodiscard]] Result<Logic4> EvalElabInsideItem(
    const ConstValue& lhs, const Expr& item, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs, SourceLoc loc,
    ElabScopeEnv* mut_env = nullptr, const Expr* lhs_expr = nullptr);

/// Evaluates an expression to an `AggregateConstValue` (scalar, struct, union, array, queue,
/// assoc).
[[nodiscard]] Result<AggregateConstValue> EvalElabAggregateConst(
    const Expr& e, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
    const ResolvedType* target_type = nullptr,
    const std::vector<ResolvedUnpackedDim>* target_dims = nullptr, ElabScopeEnv* mut_env = nullptr);

/// Evaluates an assignment pattern (`'{...}`) into an `AggregateConstValue` for unpacked
/// structs/unions, multidimensional unpacked arrays, queues, and associative arrays.
[[nodiscard]] Result<AggregateConstValue> EvalElabAggregateAssignPattern(
    const AssignPatternExpr& pat, const ResolvedType* target_type,
    const std::vector<ResolvedUnpackedDim>* target_dims, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs, SourceLoc loc,
    ElabScopeEnv* mut_env = nullptr);

/// Resolves a `DataType` purely against an `ElabScopeEnv` (for const-function locals & patterns).
[[nodiscard]] Result<ResolvedType> ResolveDataTypeElab(
    const DataType& dt, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs);

/// Resolves unpacked array/queue/associative dimensions against an `ElabScopeEnv`.
[[nodiscard]] Result<std::vector<ResolvedUnpackedDim>> ResolveUnpackedDimsElab(
    const CompactVector<RangeDim>& dims, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs);

/// Constructs a default-initialized `AggregateConstValue` matching `(rt, dims)`.
[[nodiscard]] AggregateConstValue MakeDefaultAggregateValue(
    const ResolvedType& rt, const std::vector<ResolvedUnpackedDim>& dims, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs);

/// Resolves a mutable aggregate lvalue (`x`, `s.f`, `a[i]`, `m[k]`) inside `mut_env`.
/// Auto-inserts a default slot when indexing an associative array (`AssocValue`).
[[nodiscard]] Result<AggregateConstValue*> ResolveAggregateLvalueElab(
    const Expr& lhs, ElabScopeEnv& mut_env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs);

/// Evaluates a `ParamDecl` initializer with IEEE §6.20.2 / §11.6 target type context.
[[nodiscard]] Result<ConstValue> EvalTypedParamElab(
    const ParamDecl& param, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
    const std::function<Result<ResolvedType>(const DataType&)>& resolve_type);

[[nodiscard]] Result<int64_t> EvalElabConstI64(
    const Expr& e, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs);

/// Evaluates IEEE 1800-2023 §13.4.3 constant function calls during elaboration.
[[nodiscard]] Result<ConstValue> EvalElabConstFuncCall(
    const CallExpr& call, const IdentExpr& callee_id, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs, SourceLoc loc,
    uint32_t depth = 0);

/// Evaluates IEEE 1800-2023 §13.4.3 constant function calls returning scalar or aggregate values.
[[nodiscard]] Result<AggregateConstValue> EvalElabConstFuncCallAggregate(
    const CallExpr& call, const IdentExpr& callee_id, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs, SourceLoc loc,
    uint32_t depth = 0);

/// Evaluates constant assignment patterns (`'{...}`) against an optional resolved type.
[[nodiscard]] Result<ConstValue> EvalElabAssignPattern(
    const AssignPatternExpr& pat, const ResolvedType* target_type, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs, SourceLoc loc);

/// Evaluates complex constant expressions (concat, replicate, index, slice, assign pattern).
[[nodiscard]] Result<ConstValue> EvalElabComplexExpr(
    const Expr& e, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs, ElabScopeEnv* mut_env = nullptr);

/// Evaluates and binds a `ParamDecl` (scalar, packed struct/array pattern, or unpacked array).
[[nodiscard]] Status BindParamDeclElab(
    const ParamDecl& p, ElabScopeEnv& env, GenerateContext* gen_ctx,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
    const std::function<Result<ResolvedType>(const DataType&)>& resolve_type);

/// Resolves packed/unpacked struct, union, and tagged union layouts (§7.2, §7.3).
[[nodiscard]] Result<ResolvedType> ResolveStructOrUnionElab(
    const DataType& dt, const std::function<Result<ResolvedType>(const DataType&)>& resolve_field,
    const std::function<Result<int64_t>(const Expr&)>& eval_i64 = {});

/// Computes compile-time bit width for `$bits(type)` constant expressions (§20.6.2).
[[nodiscard]] Result<uint32_t> EvalTypeBitWidthElab(
    const DataType& dt, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs);

/// Infers the elaborated `ResolvedType` of an expression for `type(expr)` and `$typename` (§6.23).
struct InferredExprTypeElab {
  ResolvedType type;
  std::vector<ResolvedUnpackedDim> unpacked_dims;
};

[[nodiscard]] InferredExprTypeElab InferExprTypeWithUnpackedElab(
    const Expr& expr, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs);

[[nodiscard]] ResolvedType InferExprResolvedTypeElab(
    const Expr& expr, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs);

/// Resolves an IEEE 1800-2023 §6.23 `type(data_type_or_expr)` expression node.
[[nodiscard]] Result<ResolvedType> ResolveTypeOpElab(
    const TypeOpExpr& top, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs);

/// Returns true iff `a` and `b` are matching types per IEEE 1800-2023 §6.22.1 / §6.23.
[[nodiscard]] bool AreTypesMatchingElab(const ResolvedType& a, const ResolvedType& b) noexcept;

}  // namespace sv::sema::detail
