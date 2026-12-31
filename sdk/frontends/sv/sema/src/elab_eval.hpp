/// @file
/// @brief Internal elaboration scope environment (`ElabScopeEnv`) and constant-evaluation entry
/// points.
///
/// Invariant: internal to `sv::sema`; shared across all `elab_*.cpp` translation units.

#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "sv/sema/elab.hpp"

namespace sv::sema::detail {

using namespace sv::syntax;
using sv::syntax::NetKind;

/// Transparent string hasher enabling zero-allocation `std::string_view` lookups in
/// `std::unordered_map<std::string, ...>`.
struct TransparentStringHash {
  using is_transparent = void;

  [[nodiscard]] size_t operator()(std::string_view sv) const noexcept {
    return std::hash<std::string_view>{}(sv);
  }
  [[nodiscard]] size_t operator()(const std::string& s) const noexcept {
    return std::hash<std::string_view>{}(s);
  }
  [[nodiscard]] size_t operator()(const char* s) const noexcept {
    return std::hash<std::string_view>{}(s);
  }
};

template <typename V>
using ScopeMap = std::unordered_map<std::string, V, TransparentStringHash, std::equal_to<>>;

/// Shared recursion-depth and statement-step budget threaded across nested constant-function
/// evaluations within one top-level constant evaluation tree.
struct ConstEvalBudget {
  uint32_t depth = 0;
  uint32_t max_depth = 32;
  uint32_t steps = 0;
  uint32_t max_steps = 1048576;
};

/// Infers the elaborated `ResolvedType` and unpacked dimensions of an expression for `type(expr)`,
/// `$typename`, and `$bits` (§6.23, §20.6.2).
struct InferredExprTypeElab {
  ResolvedType type;
  std::vector<ResolvedUnpackedDim> unpacked_dims;
};

/// Alias entry mapping a local class name, imported class name, or `typedef` alias to its
/// canonical key in `ClassConstTable` without polluting `pkg_envs_`.
struct ScopedConstAlias {
  std::string target_key;
  bool is_wildcard = false;
};

struct ElabScopeEnv;

/// Non-owning view over a `ScopeSegment` (avoids copying move-only `ClassParamArg` AST nodes).
struct ScopeSegmentView {
  std::string_view name;
  std::span<const ClassParamArg> param_args;
};

/// Dedicated lookup table mapping canonical class and specialized-class keys (e.g. `"pkg::Cls"`,
/// `"$unit::Cls"`, `"pkg::Cls#(8)"`, `"pkg::Outer#(8)::Inner#(4)"`) to their resolved compile-time
/// constants (`params`, `local_params`, `enums`, `typedefs`, `array_params`, `aggregate_params`).
/// Kept strictly separate from `pkg_envs_` so package and class namespaces never collide.
struct ClassConstTable {
  using LazyResolveFn = std::function<const ElabScopeEnv*(
      std::span<const ScopeSegmentView> scope_chain, const ElabScopeEnv& eval_env)>;

  std::unordered_map<std::string, std::shared_ptr<const ElabScopeEnv>> entries;
  LazyResolveFn lazy_resolve;

  [[nodiscard]] const ElabScopeEnv* Find(std::string_view key) const noexcept {
    const auto it = entries.find(std::string(key));
    return (it != entries.end()) ? it->second.get() : nullptr;
  }

  const ElabScopeEnv* Insert(std::string key, std::shared_ptr<const ElabScopeEnv> env) {
    auto [it, _] = entries.insert_or_assign(std::move(key), std::move(env));
    return it->second.get();
  }
};

/// Cycle-checked lazy resolver for hierarchical signal/port types (e.g. `$bits(top.sub.sig)`).
using ResolveHierTypeFn =
    std::function<std::optional<InferredExprTypeElab>(std::string_view hier_path)>;

struct ElabScopeEnv {
  /// Lazily allocated cold symbol maps so lightweight child scopes (generate branches/loops,
  /// canonical-body cache hits, constant function frames) stay compact and avoid constructing
  /// 8 empty `std::unordered_map`s per scope.
  ///
  /// Exported symbol tables (`params`, `array_params`, `param_types`, `typedefs`, `enums`) keep
  /// `std::unordered_map<std::string, V>` so moving them into `CanonicalInstanceBody` and
  /// `ElaboratedDesign` is O(1) with zero rehashing or node reallocation. Internal-only maps
  /// (`aggregate_params`, `var_types`, `var_unpacked_dims`, `functions`) use transparent
  /// `std::string_view` hashing (`ScopeMap<V>`).
  struct RareMaps {
    std::unordered_map<std::string, std::vector<ConstValue>> array_params;
    ScopeMap<AggregateConstValue> aggregate_params;
    std::unordered_map<std::string, ResolvedType> param_types;
    std::unordered_map<std::string, ResolvedType> typedefs;
    ScopeMap<ResolvedType> var_types;
    ScopeMap<std::vector<ResolvedUnpackedDim>> var_unpacked_dims;
    std::unordered_map<std::string, Logic4> enums;
    ScopeMap<const SubprogramDecl*> functions;
    std::vector<std::string> imported_pkgs;
    ScopeMap<std::string> imported_sym_pkgs;
    ScopeMap<ScopedConstAlias> scoped_const_aliases;
  };

  /// Optional immutable enclosing scope (e.g. `$unit` or outer module/generate scope)
  /// inherited by pointer instead of deep-copying all symbol maps.
  const ElabScopeEnv* parent = nullptr;

  /// Active IEEE 1800-2023 §3.14.2 / §22.7 timescale for this scope (if explicitly set).
  std::optional<Timescale> timescale;

  /// Configurable statement step cap for constant function evaluation (inherited via `parent`).
  std::optional<uint32_t> max_const_func_steps;

  /// Configurable nested call depth cap for constant function evaluation (inherited via `parent`).
  std::optional<uint32_t> max_const_func_depth;

  /// Active shared budget for the current constant-evaluation tree (non-owning, inherited via
  /// `parent`).
  ConstEvalBudget* const_eval_budget = nullptr;

  /// Optional shared table of resolved class/specialized-class constant scopes (non-owning,
  /// inherited via `parent`). Strictly separate from `pkg_envs_`.
  ClassConstTable* class_const_table = nullptr;

  /// Optional cycle-checked lazy hierarchical type resolver for `$bits(hier.path)` /
  /// `type(hier.path)` (non-owning, inherited via `parent`).
  const ResolveHierTypeFn* resolve_hier_type = nullptr;

  std::unordered_map<std::string, ConstValue> params;

  ElabScopeEnv() = default;
  explicit ElabScopeEnv(const ElabScopeEnv* parent_in) noexcept : parent(parent_in) {}
  ElabScopeEnv(const ElabScopeEnv& other)
      : parent(other.parent),
        timescale(other.timescale),
        max_const_func_steps(other.max_const_func_steps),
        max_const_func_depth(other.max_const_func_depth),
        const_eval_budget(other.const_eval_budget),
        class_const_table(other.class_const_table),
        resolve_hier_type(other.resolve_hier_type),
        params(other.params),
        rare_(other.rare_ ? std::make_unique<RareMaps>(*other.rare_) : nullptr) {}
  ElabScopeEnv& operator=(const ElabScopeEnv& other) {
    if (this != &other) {
      parent = other.parent;
      timescale = other.timescale;
      max_const_func_steps = other.max_const_func_steps;
      max_const_func_depth = other.max_const_func_depth;
      const_eval_budget = other.const_eval_budget;
      class_const_table = other.class_const_table;
      resolve_hier_type = other.resolve_hier_type;
      params = other.params;
      rare_ = other.rare_ ? std::make_unique<RareMaps>(*other.rare_) : nullptr;
    }
    return *this;
  }
  ElabScopeEnv(ElabScopeEnv&&) noexcept = default;
  ElabScopeEnv& operator=(ElabScopeEnv&&) noexcept = default;
  ~ElabScopeEnv() = default;

  [[nodiscard]] RareMaps& Rare() {
    if (rare_ == nullptr) {
      rare_ = std::make_unique<RareMaps>();
    }
    return *rare_;
  }
  [[nodiscard]] const RareMaps* RareOrNull() const noexcept { return rare_.get(); }
  [[nodiscard]] RareMaps* MutableRareOrNull() noexcept { return rare_.get(); }

  [[nodiscard]] std::unordered_map<std::string, std::vector<ConstValue>>& ArrayParams() {
    return Rare().array_params;
  }
  [[nodiscard]] ScopeMap<AggregateConstValue>& AggregateParams() { return Rare().aggregate_params; }
  [[nodiscard]] std::unordered_map<std::string, ResolvedType>& ParamTypes() {
    return Rare().param_types;
  }
  [[nodiscard]] std::unordered_map<std::string, ResolvedType>& Typedefs() {
    return Rare().typedefs;
  }
  [[nodiscard]] ScopeMap<ResolvedType>& VarTypes() { return Rare().var_types; }
  [[nodiscard]] ScopeMap<std::vector<ResolvedUnpackedDim>>& VarUnpackedDims() {
    return Rare().var_unpacked_dims;
  }
  [[nodiscard]] std::unordered_map<std::string, Logic4>& Enums() { return Rare().enums; }
  [[nodiscard]] ScopeMap<const SubprogramDecl*>& Functions() { return Rare().functions; }
  [[nodiscard]] std::vector<std::string>& ImportedPkgs() { return Rare().imported_pkgs; }
  [[nodiscard]] ScopeMap<std::string>& ImportedSymPkgs() { return Rare().imported_sym_pkgs; }
  [[nodiscard]] ScopeMap<ScopedConstAlias>& ScopedConstAliases() {
    return Rare().scoped_const_aliases;
  }

  [[nodiscard]] ClassConstTable* FindClassConstTable() const noexcept {
    for (const ElabScopeEnv* cur = this; cur != nullptr; cur = cur->parent) {
      if (cur->class_const_table != nullptr) {
        return cur->class_const_table;
      }
    }
    return nullptr;
  }

  [[nodiscard]] const ResolveHierTypeFn* FindResolveHierType() const noexcept {
    for (const ElabScopeEnv* cur = this; cur != nullptr; cur = cur->parent) {
      if (cur->resolve_hier_type != nullptr) {
        return cur->resolve_hier_type;
      }
    }
    return nullptr;
  }

  [[nodiscard]] const ScopedConstAlias* FindScopedConstAlias(
      std::string_view name, bool include_wildcard = true) const noexcept {
    for (const ElabScopeEnv* cur = this; cur != nullptr; cur = cur->parent) {
      if (cur->rare_ == nullptr || cur->rare_->scoped_const_aliases.empty()) {
        continue;
      }
      if (const auto it = cur->rare_->scoped_const_aliases.find(name);
          it != cur->rare_->scoped_const_aliases.end()) {
        return (include_wildcard || !it->second.is_wildcard) ? &it->second : nullptr;
      }
    }
    return nullptr;
  }

  [[nodiscard]] std::optional<Timescale> FindTimescale() const noexcept {
    for (const ElabScopeEnv* cur = this; cur != nullptr; cur = cur->parent) {
      if (cur->timescale.has_value()) {
        return cur->timescale;
      }
    }
    return std::nullopt;
  }

  [[nodiscard]] uint32_t FindMaxConstFuncSteps() const noexcept {
    for (const ElabScopeEnv* cur = this; cur != nullptr; cur = cur->parent) {
      if (cur->max_const_func_steps.has_value()) {
        return *cur->max_const_func_steps;
      }
    }
    return 1048576u;
  }

  [[nodiscard]] uint32_t FindMaxConstFuncDepth() const noexcept {
    for (const ElabScopeEnv* cur = this; cur != nullptr; cur = cur->parent) {
      if (cur->max_const_func_depth.has_value()) {
        return *cur->max_const_func_depth;
      }
    }
    return 32u;
  }

  [[nodiscard]] ConstEvalBudget* FindConstEvalBudget() const noexcept {
    for (const ElabScopeEnv* cur = this; cur != nullptr; cur = cur->parent) {
      if (cur->const_eval_budget != nullptr) {
        return cur->const_eval_budget;
      }
    }
    return nullptr;
  }

  [[nodiscard]] const ConstValue* FindParam(const std::string& name) const noexcept {
    for (const ElabScopeEnv* cur = this; cur != nullptr; cur = cur->parent) {
      if (cur->params.empty()) {
        continue;
      }
      if (const auto it = cur->params.find(name); it != cur->params.end()) {
        return &it->second;
      }
    }
    return nullptr;
  }
  [[nodiscard]] const std::vector<ConstValue>* FindArrayParam(
      const std::string& name) const noexcept {
    for (const ElabScopeEnv* cur = this; cur != nullptr; cur = cur->parent) {
      if (cur->rare_ == nullptr || cur->rare_->array_params.empty()) {
        continue;
      }
      if (const auto it = cur->rare_->array_params.find(name);
          it != cur->rare_->array_params.end()) {
        return &it->second;
      }
    }
    return nullptr;
  }
  [[nodiscard]] const AggregateConstValue* FindAggregateParam(
      std::string_view name) const noexcept {
    for (const ElabScopeEnv* cur = this; cur != nullptr; cur = cur->parent) {
      if (cur->rare_ == nullptr || cur->rare_->aggregate_params.empty()) {
        continue;
      }
      if (const auto it = cur->rare_->aggregate_params.find(name);
          it != cur->rare_->aggregate_params.end()) {
        return &it->second;
      }
    }
    return nullptr;
  }
  [[nodiscard]] const ResolvedType* FindParamType(const std::string& name) const noexcept {
    for (const ElabScopeEnv* cur = this; cur != nullptr; cur = cur->parent) {
      if (cur->rare_ == nullptr || cur->rare_->param_types.empty()) {
        continue;
      }
      if (const auto it = cur->rare_->param_types.find(name); it != cur->rare_->param_types.end()) {
        return &it->second;
      }
    }
    return nullptr;
  }
  [[nodiscard]] const ResolvedType* FindTypedef(const std::string& name) const noexcept {
    for (const ElabScopeEnv* cur = this; cur != nullptr; cur = cur->parent) {
      if (cur->rare_ == nullptr || cur->rare_->typedefs.empty()) {
        continue;
      }
      if (const auto it = cur->rare_->typedefs.find(name); it != cur->rare_->typedefs.end()) {
        return &it->second;
      }
    }
    return nullptr;
  }
  [[nodiscard]] const ResolvedType* FindVarType(std::string_view name) const noexcept {
    for (const ElabScopeEnv* cur = this; cur != nullptr; cur = cur->parent) {
      if (cur->rare_ == nullptr || cur->rare_->var_types.empty()) {
        continue;
      }
      if (const auto it = cur->rare_->var_types.find(name); it != cur->rare_->var_types.end()) {
        return &it->second;
      }
    }
    return nullptr;
  }
  [[nodiscard]] std::pair<const ResolvedType*, const std::vector<ResolvedUnpackedDim>*>
  FindVarTypeAndUnpackedDims(std::string_view name) const noexcept {
    for (const ElabScopeEnv* cur = this; cur != nullptr; cur = cur->parent) {
      if (cur->rare_ == nullptr || cur->rare_->var_types.empty()) {
        continue;
      }
      if (const auto it = cur->rare_->var_types.find(name); it != cur->rare_->var_types.end()) {
        const auto* udims = [&]() -> const std::vector<ResolvedUnpackedDim>* {
          if (cur->rare_->var_unpacked_dims.empty()) {
            return nullptr;
          }
          const auto uit = cur->rare_->var_unpacked_dims.find(name);
          return (uit != cur->rare_->var_unpacked_dims.end()) ? &uit->second : nullptr;
        }();
        return {&it->second, udims};
      }
    }
    return {nullptr, nullptr};
  }
  [[nodiscard]] const Logic4* FindEnum(const std::string& name) const noexcept {
    for (const ElabScopeEnv* cur = this; cur != nullptr; cur = cur->parent) {
      if (cur->rare_ == nullptr || cur->rare_->enums.empty()) {
        continue;
      }
      if (const auto it = cur->rare_->enums.find(name); it != cur->rare_->enums.end()) {
        return &it->second;
      }
    }
    return nullptr;
  }
  [[nodiscard]] const SubprogramDecl* FindFunction(std::string_view name) const noexcept {
    for (const ElabScopeEnv* cur = this; cur != nullptr; cur = cur->parent) {
      if (cur->rare_ == nullptr || cur->rare_->functions.empty()) {
        continue;
      }
      if (const auto it = cur->rare_->functions.find(name); it != cur->rare_->functions.end()) {
        return it->second;
      }
    }
    return nullptr;
  }

 private:
  std::unique_ptr<RareMaps> rare_;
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

/// Evaluates width- and signedness-aware `++`/`--` on a mutable constant-function lvalue.
[[nodiscard]] Result<Logic4> EvalConstIncDecElab(
    UnaryOp op, const Expr& operand, ElabScopeEnv& mut_env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs, SourceLoc loc);

/// Evaluates IEEE 1800-2023 §13.4.3 constant function calls during elaboration.
[[nodiscard]] Result<ConstValue> EvalElabConstFuncCall(
    const CallExpr& call, const IdentExpr& callee_id, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs, SourceLoc loc,
    uint32_t depth = 0, ElabScopeEnv* mut_env = nullptr);

/// Evaluates IEEE 1800-2023 §13.4.3 constant function calls returning scalar or aggregate values.
[[nodiscard]] Result<AggregateConstValue> EvalElabConstFuncCallAggregate(
    const CallExpr& call, const IdentExpr& callee_id, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs, SourceLoc loc,
    uint32_t depth = 0, ElabScopeEnv* mut_env = nullptr);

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

/// Resolves the scope environment for a qualified `IdentExpr` or `DataType` (`pkg::X`,
/// `Cls::PARAM`, `alias_t::PARAM`, `Cls#(N)::PARAM`, `pkg::Cls#(N)::Inner#(M)::PARAM`) while
/// keeping package (`pkg_envs`) and class (`ClassConstTable`) namespaces strictly isolated.
/// Returns `&env` when unqualified, or `nullptr` if explicitly qualified but unresolved.
[[nodiscard]] const ElabScopeEnv* ResolveScopedConstEnv(
    std::string_view package_scope, std::span<const ScopeSegmentView> scope_chain,
    const ElabScopeEnv& env, const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs);

/// Convenience overload accepting a `std::span<const ScopeSegment>` directly from AST nodes.
[[nodiscard]] const ElabScopeEnv* ResolveScopedConstEnv(
    std::string_view package_scope, std::span<const ScopeSegment> scope_chain,
    const ElabScopeEnv& env, const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs);

/// Computes compile-time bit width for `$bits(type)` constant expressions (§20.6.2).
[[nodiscard]] Result<uint32_t> EvalTypeBitWidthElab(
    const DataType& dt, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs);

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
