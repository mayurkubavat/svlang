/// @file
/// @brief IEEE 1800-2023 expression type inference (`TypeResolver::TypeOf`).
///
/// Invariant: follows §11.8.1 Table 11-21 widths (including self-determined LHS width for `**`) and
/// guards replication widths.

#include <algorithm>
#include <cstdlib>
#include <type_traits>
#include <utility>
#include <variant>

#include "sv/base/logic4.hpp"
#include "sv/base/range_span.hpp"
#include "sv/sema/type_format.hpp"
#include "sv/sema/type_resolver.hpp"

namespace sv::sema {

namespace {

ResolvedType MakeSimpleExprType(syntax::BaseTypeKind kind, uint32_t width, bool is_signed,
                                bool four_state, bool is_shortreal = false) {
  ResolvedType rt;
  rt.kind = kind;
  rt.width = width;
  rt.msb = width > 0u ? static_cast<int32_t>(width - 1u) : 0;
  rt.lsb = 0;
  rt.is_signed = is_signed;
  rt.is_packed = true;
  rt.four_state = four_state;
  rt.is_shortreal = is_shortreal;
  return rt;
}

ExprTypeResult MakeExprResult(ResolvedType rt, std::string tname = {}) {
  ExprTypeResult res;
  res.type = std::move(rt);
  res.type_name = tname.empty() ? FormatResolvedType(res.type) : std::move(tname);
  res.is_valid = true;
  return res;
}

ExprTypeResult MakeClassExprResult(const ClassSymbol& cls) {
  ResolvedType rt;
  rt.kind = syntax::BaseTypeKind::kNamed;
  rt.width = 64;
  rt.is_packed = false;
  rt.four_state = false;
  rt.type_name = cls.name;
  ExprTypeResult out = MakeExprResult(std::move(rt), cls.name);
  out.class_sym = &cls;
  return out;
}

}  // namespace

ExprTypeResult TypeResolver::ResolveScopedIdent(const syntax::IdentExpr& id,
                                                const ScopeContext& ctx) const {
  if (id.package_scope == "local") {
    return ResolveUnqualifiedIdent(id.name, ctx);
  }
  if (!id.scope_chain.empty()) {
    const std::string& head = id.scope_chain[0].name;
    ScopedSymbolResult sym = index_.LookupVisibleSymbol(head, ctx);
    if (!sym) {
      if (id.scope_chain.size() == 1u) {
        return ScopedResultToExpr(index_.LookupScopedSymbol(head, id.name), ctx, ctx);
      }
      if (const PackageSymbol* p = index_.FindPackage(head); p != nullptr) {
        sym = {.kind = ScopedSymbolResult::Kind::kPackage, .symbol_id = p->id, .package_sym = p};
      } else if (const ModuleSymbol* m = index_.FindModule(head); m != nullptr) {
        sym = {.kind = ScopedSymbolResult::Kind::kModule, .symbol_id = m->id, .module_sym = m};
      } else if (const ClassSymbol* c = index_.FindClass(head, ctx); c != nullptr) {
        sym = {.kind = ScopedSymbolResult::Kind::kClass, .symbol_id = c->id, .class_sym = c};
      }
    }

    auto step_sym = [&](const ScopedSymbolResult& cur,
                        std::string_view next_name) -> ScopedSymbolResult {
      if (cur.kind == ScopedSymbolResult::Kind::kPackage && cur.package_sym != nullptr) {
        return index_.LookupScopedSymbol(cur.package_sym->name, next_name);
      }
      if (cur.kind == ScopedSymbolResult::Kind::kModule && cur.module_sym != nullptr) {
        return index_.LookupScopedSymbol(cur.module_sym->name, next_name);
      }
      if (cur.kind == ScopedSymbolResult::Kind::kClass && cur.class_sym != nullptr) {
        return index_.LookupScopedSymbol(cur.class_sym->qualified_name, next_name);
      }
      if (cur.kind == ScopedSymbolResult::Kind::kTypedef && cur.typedef_sym != nullptr &&
          cur.typedef_sym->decl != nullptr) {
        const FullTypeInfo td_fti = ResolveDataTypeImpl(
            cur.typedef_sym->decl->type,
            MakeOwnerScope(cur.typedef_sym->owner_kind, cur.typedef_sym->owner_id), 0u);
        if (td_fti.class_sym != nullptr) {
          return index_.LookupScopedSymbol(td_fti.class_sym->qualified_name, next_name);
        }
      }
      return {};
    };

    ScopeContext active_ctx = ctx;
    for (size_t i = 0; i < id.scope_chain.size() && sym; ++i) {
      if (i > 0u) {
        sym = step_sym(sym, id.scope_chain[i].name);
      }
      if (sym.kind == ScopedSymbolResult::Kind::kClass && sym.class_sym != nullptr &&
          !id.scope_chain[i].param_args.empty()) {
        active_ctx.type_param_bindings =
            BindClassTypeArgs(*sym.class_sym, id.scope_chain[i].param_args, ctx);
      }
    }
    sym = step_sym(sym, id.name);
    return ScopedResultToExpr(sym, ctx, active_ctx);
  }

  if (!id.package_scope.empty()) {
    return ScopedResultToExpr(index_.LookupScopedSymbol(id.package_scope, id.name), ctx, ctx);
  }
  return {};
}

ExprTypeResult TypeResolver::ResolveUnqualifiedIdent(std::string_view name,
                                                     const ScopeContext& ctx) const {
  auto finish_var = [&](const syntax::DataType& dt,
                        std::span<const syntax::RangeDim> udims) -> ExprTypeResult {
    FullTypeInfo fti = ResolveVarLikeType(dt, udims, ctx);
    ExprTypeResult out;
    out.type = std::move(fti.type);
    out.unpacked_dims = std::move(fti.unpacked_dims);
    out.type_name = std::move(fti.type_name);
    out.class_sym = fti.class_sym;
    out.ast_type = fti.ast_type;
    out.is_valid = true;
    out.is_lvalue = true;
    return out;
  };

  if (const auto lit = ctx.local_vars.find(std::string(name));
      lit != ctx.local_vars.end() && lit->second != nullptr) {
    return finish_var(lit->second->type, lit->second->unpacked_dims);
  }

  const syntax::SubprogramDecl* sub_decl = ctx.subprogram_decl;
  if (sub_decl == nullptr && ctx.subprogram_id != kInvalidSymbolId) {
    if (const SubprogramSymbol* sub = index_.GetSubprogram(ctx.subprogram_id); sub != nullptr) {
      sub_decl = sub->decl;
    }
  }
  if (sub_decl != nullptr) {
    for (const syntax::VarDecl& lv : sub_decl->local_vars) {
      if (lv.name == name) {
        return finish_var(lv.type, lv.unpacked_dims);
      }
    }
    for (const syntax::SubprogramArg& arg : sub_decl->args) {
      if (arg.name == name) {
        return finish_var(arg.type, arg.unpacked_dims);
      }
    }
    if (!sub_decl->is_task && sub_decl->name == name) {
      return finish_var(sub_decl->return_type, {});
    }
  }

  return ScopedResultToExpr(index_.LookupVisibleSymbol(name, ctx), ctx, ctx);
}

ExprTypeResult TypeResolver::ResolveMemberAccess(const ExprTypeResult& base_res,
                                                 std::string_view member,
                                                 const ScopeContext& ctx) const {
  if (!base_res.is_valid) {
    return {};
  }

  if (!base_res.unpacked_dims.empty()) {
    if (const CallBinding bi = BindBuiltinMethod(base_res, member); bi.is_bound) {
      return MakeExprResult(bi.return_type, bi.return_type_name);
    }
    return {};
  }

  if (base_res.class_sym != nullptr) {
    const ClassMemberResult mr =
        index_.FindMember(base_res.class_sym->id, member, /*include_inherited=*/true);
    const ScopeContext oc = MakeClassScope(mr.owner_class_id);
    if (mr.kind == ClassMemberResult::Kind::kField && mr.field != nullptr) {
      return ScopedResultToExpr({.kind = ScopedSymbolResult::Kind::kVar,
                                 .symbol_id = mr.field->id,
                                 .owner_kind = ScopeKind::kClass,
                                 .owner_id = mr.owner_class_id,
                                 .var_sym = mr.field},
                                oc, oc);
    }
    if (mr.kind == ClassMemberResult::Kind::kMethod && mr.method != nullptr) {
      return ScopedResultToExpr({.kind = ScopedSymbolResult::Kind::kSubprogram,
                                 .symbol_id = mr.method->id,
                                 .owner_kind = ScopeKind::kClass,
                                 .owner_id = mr.owner_class_id,
                                 .subprogram_sym = mr.method},
                                oc, oc);
    }
    if (mr.kind == ClassMemberResult::Kind::kParam && mr.param != nullptr &&
        mr.param->decl != nullptr) {
      return MakeExprResult(ResolveDataType(mr.param->decl->type, oc));
    }
    if (mr.kind == ClassMemberResult::Kind::kEnumConst) {
      return MakeExprResult(MakeSimpleExprType(syntax::BaseTypeKind::kInt, 32, true, false));
    }
    if (const CallBinding bi = BindBuiltinMethod(base_res, member); bi.is_bound) {
      return MakeExprResult(bi.return_type, bi.return_type_name);
    }
    return {};
  }

  if (base_res.type.kind == syntax::BaseTypeKind::kStructPacked ||
      base_res.type.kind == syntax::BaseTypeKind::kUnionPacked ||
      base_res.type.kind == syntax::BaseTypeKind::kUnionTagged) {
    for (const ResolvedStructField& sf : base_res.type.struct_fields) {
      if (sf.name == member) {
        return ResolveStructField(sf, base_res.ast_type, member, ctx);
      }
    }
    if (const CallBinding bi = BindBuiltinMethod(base_res, member); bi.is_bound) {
      return MakeExprResult(bi.return_type, bi.return_type_name);
    }
    return {};
  }

  if (base_res.type.kind == syntax::BaseTypeKind::kVirtualInterface ||
      base_res.type.kind == syntax::BaseTypeKind::kNamed) {
    std::string_view if_name = base_res.type.type_name;
    if (const size_t hp = if_name.find('#'); hp != std::string_view::npos) {
      if_name = if_name.substr(0, hp);
    }
    if (const ModuleSymbol* iface = index_.FindModule(if_name); iface != nullptr) {
      const ScopedSymbolResult ms = index_.LookupScopedSymbol(iface->name, member);
      if (ms) {
        return ScopedResultToExpr(ms, MakeOwnerScope(ScopeKind::kModule, iface->id), ctx);
      }
    }
  }

  if (const CallBinding bi = BindBuiltinMethod(base_res, member); bi.is_bound) {
    return MakeExprResult(bi.return_type, bi.return_type_name);
  }
  return {};
}

ExprTypeResult TypeResolver::TypeOf(const syntax::Expr& expr, const ScopeContext& ctx) const {
  return std::visit(
      [&](const auto& node) -> ExprTypeResult {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, syntax::IntLiteralExpr>) {
          if (node.raw == "'0" || node.raw == "'1" || node.raw == "'x" || node.raw == "'X" ||
              node.raw == "'z" || node.raw == "'Z") {
            return MakeExprResult(MakeSimpleExprType(syntax::BaseTypeKind::kLogic, 1, false, true));
          }
          if (node.raw.find('\'') == std::string::npos) {
            return MakeExprResult(MakeSimpleExprType(syntax::BaseTypeKind::kInt, 32, true, false));
          }
          if (auto lv = Logic4::ParseSvLiteral(node.raw); lv.has_value()) {
            return MakeExprResult(MakeSimpleExprType(syntax::BaseTypeKind::kLogic, lv->Width(),
                                                     lv->IsSigned(), true));
          }
          return MakeExprResult(MakeSimpleExprType(syntax::BaseTypeKind::kInt, 32, true, false));
        } else if constexpr (std::is_same_v<T, syntax::RealLiteralExpr>) {
          return MakeExprResult(MakeSimpleExprType(syntax::BaseTypeKind::kReal, 64, true, false),
                                "real");
        } else if constexpr (std::is_same_v<T, syntax::TimeLiteralExpr>) {
          return MakeExprResult(MakeSimpleExprType(syntax::BaseTypeKind::kTime, 64, false, true),
                                "time");
        } else if constexpr (std::is_same_v<T, syntax::StringLiteralExpr>) {
          return MakeExprResult(MakeSimpleExprType(syntax::BaseTypeKind::kString, 64, false, false),
                                "string");
        } else if constexpr (std::is_same_v<T, syntax::DollarExpr>) {
          return MakeExprResult(MakeSimpleExprType(syntax::BaseTypeKind::kInt, 32, true, false));
        } else if constexpr (std::is_same_v<T, syntax::NullExpr>) {
          ResolvedType rt;
          rt.kind = syntax::BaseTypeKind::kNamed;
          rt.width = 64;
          rt.is_packed = false;
          rt.four_state = false;
          rt.type_name = "null";
          return MakeExprResult(std::move(rt), "null");
        } else if constexpr (std::is_same_v<T, syntax::ThisExpr>) {
          const ClassSymbol* cls = index_.GetClass(ctx.class_id);
          return cls != nullptr ? MakeClassExprResult(*cls) : ExprTypeResult{};
        } else if constexpr (std::is_same_v<T, syntax::SuperExpr>) {
          const ClassSymbol* cls = index_.GetClass(ctx.class_id);
          const ClassSymbol* base = cls != nullptr ? index_.GetClass(cls->base_class_id) : nullptr;
          return base != nullptr ? MakeClassExprResult(*base) : ExprTypeResult{};
        } else if constexpr (std::is_same_v<T, syntax::IdentExpr>) {
          return (!node.scope_chain.empty() || !node.package_scope.empty())
                     ? ResolveScopedIdent(node, ctx)
                     : ResolveUnqualifiedIdent(node.name, ctx);
        } else if constexpr (std::is_same_v<T, syntax::MemberExpr>) {
          return node.base != nullptr
                     ? ResolveMemberAccess(TypeOf(*node.base, ctx), node.member, ctx)
                     : ExprTypeResult{};
        } else if constexpr (std::is_same_v<T, syntax::IndexExpr>) {
          if (node.base == nullptr) {
            return {};
          }
          ExprTypeResult base_res = TypeOf(*node.base, ctx);
          if (!base_res.is_valid) {
            return {};
          }
          if (!base_res.unpacked_dims.empty()) {
            base_res.unpacked_dims.erase(base_res.unpacked_dims.begin());
            base_res.is_lvalue = true;
            return base_res;
          }
          if (base_res.type.kind == syntax::BaseTypeKind::kString) {
            ExprTypeResult out =
                MakeExprResult(MakeSimpleExprType(syntax::BaseTypeKind::kByte, 8, true, false));
            out.is_lvalue = true;
            return out;
          }
          const bool elem_signed = (base_res.type.packed_elem_signed_mask & 1ULL) != 0u;
          if (base_res.type.packed_dims.size() > 1u) {
            const auto [d_msb, d_lsb] = base_res.type.packed_dims.front();
            const uint32_t d_span =
                std::max<uint32_t>(1u, sv::base::ClampedRangeSpan(d_msb, d_lsb));
            const uint32_t elem_w = base_res.type.packed_elem_width > 0u
                                        ? base_res.type.packed_elem_width
                                        : std::max<uint32_t>(1u, base_res.type.width / d_span);
            base_res.type.packed_dims.erase(base_res.type.packed_dims.begin());
            base_res.type.packed_elem_signed_mask >>= 1u;
            base_res.type.width = elem_w;
            const auto [n_msb, n_lsb] = base_res.type.packed_dims.front();
            const uint32_t n_span =
                std::max<uint32_t>(1u, sv::base::ClampedRangeSpan(n_msb, n_lsb));
            const bool still_multi = base_res.type.packed_dims.size() > 1u ||
                                     !base_res.type.struct_fields.empty() || elem_w > n_span;
            base_res.type.msb = still_multi ? static_cast<int32_t>(elem_w - 1u) : n_msb;
            base_res.type.lsb = still_multi ? 0 : n_lsb;
            base_res.type.packed_elem_width =
                still_multi ? std::max<uint32_t>(1u, elem_w / n_span) : 0u;
            base_res.type.is_signed = elem_signed;
            base_res.type_name = FormatResolvedType(base_res.type);
            base_res.is_lvalue = true;
            return base_res;
          }
          if (base_res.type.packed_dims.size() == 1u &&
              (base_res.type.packed_elem_width > 0u || !base_res.type.struct_fields.empty() ||
               elem_signed)) {
            const auto [d_msb, d_lsb] = base_res.type.packed_dims.front();
            const uint32_t d_span =
                std::max<uint32_t>(1u, sv::base::ClampedRangeSpan(d_msb, d_lsb));
            const uint32_t elem_w = base_res.type.packed_elem_width > 0u
                                        ? base_res.type.packed_elem_width
                                        : std::max<uint32_t>(1u, base_res.type.width / d_span);
            base_res.type.packed_dims.clear();
            base_res.type.packed_elem_signed_mask >>= 1u;
            base_res.type.width = elem_w;
            base_res.type.msb = static_cast<int32_t>(elem_w > 0u ? elem_w - 1u : 0u);
            base_res.type.lsb = 0;
            base_res.type.packed_elem_width = 0u;
            base_res.type.is_signed = elem_signed;
            base_res.type_name = FormatResolvedType(base_res.type);
            base_res.is_lvalue = true;
            return base_res;
          }
          ExprTypeResult out = MakeExprResult(MakeSimpleExprType(
              base_res.type.four_state ? syntax::BaseTypeKind::kLogic : syntax::BaseTypeKind::kBit,
              1, false, base_res.type.four_state));
          out.is_lvalue = true;
          return out;
        } else if constexpr (std::is_same_v<T, syntax::SliceExpr>) {
          if (node.base == nullptr) {
            return {};
          }
          ExprTypeResult base_res = TypeOf(*node.base, ctx);
          if (!base_res.is_valid || !base_res.unpacked_dims.empty()) {
            return base_res;
          }
          uint32_t w = 1;
          if (node.lhs != nullptr && node.rhs != nullptr) {
            const auto lhs_v = TryEvalConstInt(*node.lhs, ctx);
            const auto rhs_v = TryEvalConstInt(*node.rhs, ctx);
            if (node.kind == syntax::SliceKind::kConstRange && lhs_v.has_value() &&
                rhs_v.has_value()) {
              w = sv::base::ClampedRangeSpan(*lhs_v, *rhs_v);
            } else if (node.kind != syntax::SliceKind::kConstRange && rhs_v.has_value() &&
                       *rhs_v > 0) {
              w = static_cast<uint32_t>(*rhs_v);
            }
          }
          const bool has_sub_elem =
              !base_res.type.packed_dims.empty() &&
              (base_res.type.packed_dims.size() > 1u || base_res.type.packed_elem_width > 0u ||
               !base_res.type.struct_fields.empty() || base_res.type.packed_elem_signed_mask != 0u);
          if (has_sub_elem) {
            const auto [d_msb, d_lsb] = base_res.type.packed_dims.front();
            const uint32_t d_span =
                std::max<uint32_t>(1u, sv::base::ClampedRangeSpan(d_msb, d_lsb));
            const uint32_t elem_w = base_res.type.packed_elem_width > 0u
                                        ? base_res.type.packed_elem_width
                                        : std::max<uint32_t>(1u, base_res.type.width / d_span);
            base_res.type.packed_dims.front() = {static_cast<int32_t>(w > 0u ? w - 1u : 0u), 0};
            const uint64_t wide = static_cast<uint64_t>(w) * static_cast<uint64_t>(elem_w);
            base_res.type.width = static_cast<uint32_t>(
                std::clamp<uint64_t>(wide, 1u, std::numeric_limits<uint32_t>::max()));
            base_res.type.msb = static_cast<int32_t>(base_res.type.width - 1u);
            base_res.type.lsb = 0;
            base_res.type.is_signed = false;
            base_res.type.packed_elem_width = (base_res.type.packed_dims.size() > 1u ||
                                               !base_res.type.struct_fields.empty() || elem_w > 1u)
                                                  ? elem_w
                                                  : 0u;
            base_res.type_name = FormatResolvedType(base_res.type);
            return base_res;
          }
          ExprTypeResult out = MakeExprResult(MakeSimpleExprType(
              base_res.type.four_state ? syntax::BaseTypeKind::kLogic : syntax::BaseTypeKind::kBit,
              w, false, base_res.type.four_state));
          out.is_lvalue = base_res.is_lvalue;
          return out;
        } else if constexpr (std::is_same_v<T, syntax::CastExpr>) {
          auto from_dt = [&](const syntax::DataType& dt) -> ExprTypeResult {
            FullTypeInfo fti = ResolveDataTypeImpl(dt, ctx, 0u);
            ExprTypeResult out;
            out.type = std::move(fti.type);
            out.unpacked_dims = std::move(fti.unpacked_dims);
            out.type_name = std::move(fti.type_name);
            out.class_sym = fti.class_sym;
            out.ast_type = fti.ast_type;
            out.is_valid = true;
            return out;
          };
          if (node.target_data_type != nullptr) {
            return from_dt(*node.target_data_type);
          }
          if (node.target_type == "signed" || node.target_type == "unsigned") {
            ExprTypeResult op_res =
                node.operand != nullptr ? TypeOf(*node.operand, ctx) : ExprTypeResult{};
            if (op_res.is_valid) {
              op_res.type.is_signed = (node.target_type == "signed");
              op_res.type_name = FormatResolvedType(op_res.type);
            }
            return op_res;
          }
          if (!node.target_type.empty()) {
            syntax::DataType dt;
            dt.kind = syntax::BaseTypeKind::kNamed;
            dt.type_name = node.target_type;
            dt.package_name =
                !node.scope_chain.empty() ? FormatScopeChain(node.scope_chain) : node.package_scope;
            return from_dt(dt);
          }
          if (node.width_expr != nullptr) {
            const auto w = static_cast<uint32_t>(
                std::max<int64_t>(1, TryEvalConstInt(*node.width_expr, ctx).value_or(1)));
            return MakeExprResult(MakeSimpleExprType(syntax::BaseTypeKind::kLogic, w, false, true));
          }
          return {};
        } else if constexpr (std::is_same_v<T, syntax::UnaryExpr>) {
          if (node.operand == nullptr) {
            return {};
          }
          ExprTypeResult op = TypeOf(*node.operand, ctx);
          if (!op.is_valid) {
            return {};
          }
          if (node.op == syntax::UnaryOp::kLogNot || node.op == syntax::UnaryOp::kRedAnd ||
              node.op == syntax::UnaryOp::kRedNand || node.op == syntax::UnaryOp::kRedOr ||
              node.op == syntax::UnaryOp::kRedNor || node.op == syntax::UnaryOp::kRedXor ||
              node.op == syntax::UnaryOp::kRedXnor) {
            return MakeExprResult(MakeSimpleExprType(
                op.type.four_state ? syntax::BaseTypeKind::kLogic : syntax::BaseTypeKind::kBit, 1,
                false, op.type.four_state));
          }
          return op;
        } else if constexpr (std::is_same_v<T, syntax::BinaryExpr>) {
          if (node.lhs == nullptr || node.rhs == nullptr) {
            return {};
          }
          ExprTypeResult lhs = TypeOf(*node.lhs, ctx);
          const ExprTypeResult rhs = TypeOf(*node.rhs, ctx);
          if (node.op == syntax::BinaryOp::kEq || node.op == syntax::BinaryOp::kNeq ||
              node.op == syntax::BinaryOp::kCaseEq || node.op == syntax::BinaryOp::kCaseNeq ||
              node.op == syntax::BinaryOp::kWildEq || node.op == syntax::BinaryOp::kWildNeq ||
              node.op == syntax::BinaryOp::kLt || node.op == syntax::BinaryOp::kLe ||
              node.op == syntax::BinaryOp::kGt || node.op == syntax::BinaryOp::kGe ||
              node.op == syntax::BinaryOp::kLogAnd || node.op == syntax::BinaryOp::kLogOr ||
              node.op == syntax::BinaryOp::kImplies || node.op == syntax::BinaryOp::kIff) {
            const bool four = lhs.type.four_state || rhs.type.four_state;
            return MakeExprResult(MakeSimpleExprType(
                four ? syntax::BaseTypeKind::kLogic : syntax::BaseTypeKind::kBit, 1, false, four));
          }
          if (node.op == syntax::BinaryOp::kShl || node.op == syntax::BinaryOp::kShr ||
              node.op == syntax::BinaryOp::kAShl || node.op == syntax::BinaryOp::kAShr) {
            return lhs;
          }
          if (lhs.type.kind == syntax::BaseTypeKind::kReal ||
              rhs.type.kind == syntax::BaseTypeKind::kReal) {
            const bool both_short = lhs.type.kind == syntax::BaseTypeKind::kReal &&
                                    rhs.type.kind == syntax::BaseTypeKind::kReal &&
                                    lhs.type.is_shortreal && rhs.type.is_shortreal;
            return MakeExprResult(
                MakeSimpleExprType(syntax::BaseTypeKind::kReal, both_short ? 32u : 64u, true, false,
                                   both_short),
                both_short ? "shortreal" : "real");
          }
          if (node.op == syntax::BinaryOp::kPow) {
            // IEEE 1800-2023 §11.8.1 Table 11-21: exponentiation `lhs ** rhs` has the
            // self-determined width and signedness of `lhs` (4-state if either operand is).
            ExprTypeResult res = lhs;
            const bool promoted_four = !lhs.type.four_state && rhs.type.four_state;
            res.type.four_state = lhs.type.four_state || rhs.type.four_state;
            if (res.type.four_state && res.type.kind == syntax::BaseTypeKind::kBit) {
              res.type.kind = syntax::BaseTypeKind::kLogic;
            }
            return promoted_four ? MakeExprResult(res.type) : res;
          }
          const uint32_t w = std::max(lhs.type.width, rhs.type.width);
          const bool sg = lhs.type.is_signed && rhs.type.is_signed;
          const bool four = lhs.type.four_state || rhs.type.four_state;
          return MakeExprResult(MakeSimpleExprType(
              four ? syntax::BaseTypeKind::kLogic : syntax::BaseTypeKind::kBit, w, sg, four));
        } else if constexpr (std::is_same_v<T, syntax::TernaryExpr>) {
          if (node.then_expr == nullptr || node.else_expr == nullptr) {
            return {};
          }
          ExprTypeResult t = TypeOf(*node.then_expr, ctx);
          ExprTypeResult e = TypeOf(*node.else_expr, ctx);
          if (t.type.type_name == "null" && e.class_sym != nullptr) {
            return e;
          }
          if (e.type.type_name == "null" && t.class_sym != nullptr) {
            return t;
          }
          if (t.class_sym != nullptr && e.class_sym != nullptr) {
            if (t.class_sym->id == e.class_sym->id ||
                index_.InheritsFrom(e.class_sym->id, t.class_sym->id)) {
              return t;
            }
            if (index_.InheritsFrom(t.class_sym->id, e.class_sym->id)) {
              return e;
            }
          }
          if (t.type.kind == syntax::BaseTypeKind::kReal ||
              e.type.kind == syntax::BaseTypeKind::kReal) {
            const bool both_short = t.type.kind == syntax::BaseTypeKind::kReal &&
                                    e.type.kind == syntax::BaseTypeKind::kReal &&
                                    t.type.is_shortreal && e.type.is_shortreal;
            return MakeExprResult(
                MakeSimpleExprType(syntax::BaseTypeKind::kReal, both_short ? 32u : 64u, true, false,
                                   both_short),
                both_short ? "shortreal" : "real");
          }
          if (t.is_valid && !e.is_valid) {
            return t;
          }
          if (e.is_valid && !t.is_valid) {
            return e;
          }
          const uint32_t w = std::max(t.type.width, e.type.width);
          const bool sg = t.type.is_signed && e.type.is_signed;
          const bool four = t.type.four_state || e.type.four_state;
          return MakeExprResult(MakeSimpleExprType(
              four ? syntax::BaseTypeKind::kLogic : syntax::BaseTypeKind::kBit, w, sg, four));
        } else if constexpr (std::is_same_v<T, syntax::InsideExpr>) {
          return MakeExprResult(MakeSimpleExprType(syntax::BaseTypeKind::kLogic, 1, false, true));
        } else if constexpr (std::is_same_v<T, syntax::ConcatExpr>) {
          uint32_t total_w = 0;
          bool four = false;
          bool all_str = !node.elements.empty();
          for (const syntax::ExprPtr& el : node.elements) {
            if (el == nullptr) {
              continue;
            }
            const ExprTypeResult er = TypeOf(*el, ctx);
            all_str = all_str && (er.type.kind == syntax::BaseTypeKind::kString);
            total_w += er.is_valid ? er.type.width : 1u;
            four = four || er.type.four_state;
          }
          if (all_str) {
            return MakeExprResult(
                MakeSimpleExprType(syntax::BaseTypeKind::kString, 64, false, false), "string");
          }
          return MakeExprResult(
              MakeSimpleExprType(four ? syntax::BaseTypeKind::kLogic : syntax::BaseTypeKind::kBit,
                                 std::max<uint32_t>(1u, total_w), false, four));
        } else if constexpr (std::is_same_v<T, syntax::ReplicateExpr>) {
          const int64_t cnt =
              node.count != nullptr ? TryEvalConstInt(*node.count, ctx).value_or(1) : 1;
          uint64_t elem_w = 0;
          bool four = false;
          for (const syntax::ExprPtr& el : node.elements) {
            if (el == nullptr) {
              continue;
            }
            const ExprTypeResult er = TypeOf(*el, ctx);
            elem_w += er.is_valid ? er.type.width : 1u;
            four = four || er.type.four_state;
          }
          constexpr uint64_t kMaxReplicateWidth = 1u << 26u;
          uint32_t w = 0;
          if (cnt > 0 && elem_w > 0) {
            const auto ucnt = static_cast<uint64_t>(cnt);
            if (ucnt > kMaxReplicateWidth / elem_w) {
              w = static_cast<uint32_t>(kMaxReplicateWidth);
            } else {
              w = static_cast<uint32_t>(ucnt * elem_w);
            }
          }
          return MakeExprResult(MakeSimpleExprType(
              four ? syntax::BaseTypeKind::kLogic : syntax::BaseTypeKind::kBit, w, false, four));
        } else if constexpr (std::is_same_v<T, syntax::AssignExpr>) {
          return node.lhs != nullptr ? TypeOf(*node.lhs, ctx) : ExprTypeResult{};
        } else if constexpr (std::is_same_v<T, syntax::NewExpr>) {
          if (!node.scope_chain.empty() || !node.class_scope.empty()) {
            const std::string qname =
                !node.scope_chain.empty() ? FormatScopeChain(node.scope_chain) : node.class_scope;
            if (const ClassSymbol* cls = index_.FindClass(qname, ctx); cls != nullptr) {
              return MakeClassExprResult(*cls);
            }
          }
          return MakeExprResult(MakeSimpleExprType(syntax::BaseTypeKind::kVoid, 0, false, false),
                                "void");
        } else if constexpr (std::is_same_v<T, syntax::TypeOpExpr>) {
          if (node.data_type != nullptr) {
            FullTypeInfo fti = ResolveDataTypeImpl(*node.data_type, ctx, 0u);
            ExprTypeResult out;
            out.type = std::move(fti.type);
            out.unpacked_dims = std::move(fti.unpacked_dims);
            out.type_name = std::move(fti.type_name);
            out.class_sym = fti.class_sym;
            out.ast_type = fti.ast_type;
            out.is_valid = true;
            out.is_type_ref = true;
            return out;
          }
          if (node.expr != nullptr) {
            if (const auto* id = std::get_if<syntax::IdentExpr>(&node.expr->node); id != nullptr) {
              const ScopedSymbolResult sym =
                  !id->package_scope.empty()
                      ? index_.LookupScopedSymbol(id->package_scope, id->name)
                      : index_.LookupVisibleSymbol(id->name, ctx);
              if (sym.kind == ScopedSymbolResult::Kind::kTypedef ||
                  sym.kind == ScopedSymbolResult::Kind::kClass ||
                  (sym.kind == ScopedSymbolResult::Kind::kParam && sym.param_sym != nullptr &&
                   sym.param_sym->is_type_param)) {
                syntax::DataType dt;
                dt.kind = syntax::BaseTypeKind::kNamed;
                dt.type_name = id->name;
                dt.package_name = id->package_scope;
                FullTypeInfo fti = ResolveDataTypeImpl(dt, ctx, 0u);
                ExprTypeResult out;
                out.type = std::move(fti.type);
                out.unpacked_dims = std::move(fti.unpacked_dims);
                out.type_name = std::move(fti.type_name);
                out.class_sym = fti.class_sym;
                out.ast_type = fti.ast_type;
                out.is_valid = true;
                out.is_type_ref = true;
                return out;
              }
            }
            ExprTypeResult er = TypeOf(*node.expr, ctx);
            er.is_type_ref = true;
            return er;
          }
          return {};
        } else if constexpr (std::is_same_v<T, syntax::TaggedExpr>) {
          // IEEE 1800-2023 §11.9 `tagged Member [expr]`.
          if (node.value != nullptr) {
            ExprTypeResult vr = TypeOf(*node.value, ctx);
            return vr;
          }
          return MakeExprResult(MakeSimpleExprType(syntax::BaseTypeKind::kVoid, 0, false, false),
                                "void");
        } else if constexpr (std::is_same_v<T, syntax::MatchesExpr>) {
          // IEEE 1800-2023 §12.6 `expr matches pattern`: always evaluates to 1-bit 2-state `bit`.
          if (node.expr != nullptr) {
            (void)TypeOf(*node.expr, ctx);
          }
          return MakeExprResult(MakeSimpleExprType(syntax::BaseTypeKind::kBit, 1, false, false),
                                "bit");
        } else if constexpr (std::is_same_v<T, syntax::StreamExpr>) {
          // IEEE 1800-2023 §11.4.14 streaming concatenation `{<<[slice]{...}}` /
          // `{>>[slice]{...}}`.
          if (node.slice_type != nullptr) {
            (void)ResolveDataTypeImpl(*node.slice_type, ctx, 0u);
          } else if (node.slice_expr != nullptr) {
            (void)TypeOf(*node.slice_expr, ctx);
          }
          auto elem_bits = [&](const ExprTypeResult& er) -> std::pair<uint32_t, bool> {
            auto struct_bits = [](const ResolvedType& rt, auto& self) -> uint32_t {
              if (!rt.struct_fields.empty() && (rt.kind == syntax::BaseTypeKind::kStructPacked ||
                                                rt.kind == syntax::BaseTypeKind::kUnionPacked ||
                                                rt.kind == syntax::BaseTypeKind::kUnionTagged)) {
                if (rt.width > 0u) {
                  return rt.width;
                }
                uint32_t sum = 0u;
                for (const ResolvedStructField& sf : rt.struct_fields) {
                  sum += (sf.width > 0u) ? sf.width : 1u;
                }
                return sum;
              }
              (void)self;
              return rt.width > 0u ? rt.width : 1u;
            };
            uint32_t base_w = struct_bits(er.type, struct_bits);
            bool is_dyn = false;
            for (const ResolvedUnpackedDim& d : er.unpacked_dims) {
              if (d.kind == syntax::RangeDim::Kind::kDynamic ||
                  d.kind == syntax::RangeDim::Kind::kQueue ||
                  d.kind == syntax::RangeDim::Kind::kAssociative) {
                is_dyn = true;
                break;
              }
              if (d.count > 0u) {
                base_w *= d.count;
              }
            }
            return {base_w, is_dyn};
          };
          uint32_t total_w = 0u;
          bool four = false;
          bool has_dyn = false;
          for (const syntax::ExprPtr& el : node.elements) {
            if (el == nullptr) {
              continue;
            }
            const ExprTypeResult er = TypeOf(*el, ctx);
            if (!er.is_valid) {
              continue;
            }
            const auto [bw, dyn] = elem_bits(er);
            total_w += bw;
            four = four || er.type.four_state;
            has_dyn = has_dyn || dyn;
          }
          ExprTypeResult res = MakeExprResult(
              MakeSimpleExprType(four ? syntax::BaseTypeKind::kLogic : syntax::BaseTypeKind::kBit,
                                 std::max<uint32_t>(1u, total_w), false, four));
          if (has_dyn) {
            ResolvedUnpackedDim dyn_dim;
            dyn_dim.kind = syntax::RangeDim::Kind::kDynamic;
            res.unpacked_dims.push_back(std::move(dyn_dim));
          }
          return res;
        } else if constexpr (std::is_same_v<T, syntax::CallExpr>) {
          const CallBinding cb = BindCall(node, ctx);
          if (!cb.is_bound) {
            return {};
          }
          ExprTypeResult out = MakeExprResult(cb.return_type, cb.return_type_name);
          if (cb.return_type.kind == syntax::BaseTypeKind::kNamed &&
              !cb.return_type.type_name.empty()) {
            std::string_view base_n = cb.return_type.type_name;
            if (const size_t hp = base_n.find('#'); hp != std::string_view::npos) {
              base_n = base_n.substr(0, hp);
            }
            out.class_sym = index_.FindClass(base_n, ctx);
          }
          out.subprogram_sym = cb.callee;
          return out;
        } else {
          return {};
        }
      },
      expr.node);
}

}  // namespace sv::sema
