#include "elab_eval.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <string_view>
#include <utility>
#include <vector>

#include "sv/base/format.hpp"

namespace sv::sema::detail {

using namespace sv::syntax;
using sv::syntax::NetKind;

namespace {

uint32_t Clog2U64(uint64_t v) noexcept {
  if (v <= 1u) {
    return 0u;
  }
  uint64_t x = v - 1u;
  uint32_t bits = 0;
  while (x > 0u) {
    x >>= 1u;
    ++bits;
  }
  return bits;
}

std::vector<std::string> SuggestConstIdent(std::string_view needle, const ElabScopeEnv& env) {
  std::vector<std::string_view> cands;
  cands.reserve(env.params.size() + env.enums.size());
  for (const auto& [k, _] : env.params) {
    cands.push_back(k);
  }
  for (const auto& [k, _] : env.enums) {
    cands.push_back(k);
  }
  return DidYouMean(needle, cands);
}

// IEEE 1800-2023 §5.9: string literal in an integral context packs big-endian 8 bits/char.
Logic4 PackStringLiteralToLogic4(std::string_view s) {
  if (s.empty()) {
    return Logic4::Zero(8u, false);
  }
  const auto width = static_cast<uint32_t>(s.size() * 8u);
  Logic4 out = Logic4::Zero(width, false);
  for (size_t i = 0; i < s.size(); ++i) {
    const auto ch = static_cast<uint32_t>(static_cast<uint8_t>(s[i]));
    const auto byte_lsb = static_cast<uint32_t>((s.size() - 1u - i) * 8u);
    for (uint32_t b = 0; b < 8u; ++b) {
      out.SetBit(byte_lsb + b, ((ch >> b) & 1u) != 0u ? Bit4::kOne : Bit4::kZero);
    }
  }
  return out;
}

Result<Logic4> ExpectLogicConst(Result<ConstValue> res, SourceLoc loc) {
  SV_ASSIGN_OR_RETURN(ConstValue cv, std::move(res));
  if (auto* lv = std::get_if<Logic4>(&cv); lv != nullptr) {
    return std::move(*lv);
  }
  if (const auto* dv = std::get_if<double>(&cv); dv != nullptr) {
    return Logic4::FromI64(64, static_cast<int64_t>(std::llround(*dv)), true);
  }
  if (const auto* sv = std::get_if<std::string>(&cv); sv != nullptr) {
    return PackStringLiteralToLogic4(*sv);
  }
  return std::unexpected(
      Error::Make(ErrorCode::kElaboration, "expected integer constant expression", loc));
}

std::optional<double> ConstToDouble(const ConstValue& cv) noexcept {
  if (const auto* dv = std::get_if<double>(&cv); dv != nullptr) {
    return *dv;
  }
  if (const auto* lv = std::get_if<Logic4>(&cv); lv != nullptr) {
    if (!lv->IsKnown()) {
      return 0.0;
    }
    if (lv->IsSigned()) {
      const auto wide = lv->Resize(64, true).ToU64();
      return wide.has_value() ? static_cast<double>(static_cast<int64_t>(*wide)) : 0.0;
    }
    const auto u = lv->ToU64();
    return u.has_value() ? static_cast<double>(*u) : 0.0;
  }
  return std::nullopt;
}

}  // namespace

Result<int64_t> EvalElabConstI64(const Expr& e, const ElabScopeEnv& env,
                                 const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs) {
  SV_ASSIGN_OR_RETURN(Logic4 lv, ExpectLogicConst(EvalElabConst(e, env, pkg_envs), e.loc));
  const auto wide = lv.Resize(64, lv.IsSigned()).ToU64();
  if (!wide.has_value()) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "constant expression contains X/Z", e.loc));
  }
  return static_cast<int64_t>(*wide);
}

Result<ConstValue> EvalTypedParamElab(
    const ParamDecl& param, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
    const std::function<Result<ResolvedType>(const DataType&)>& resolve_type) {
  const bool has_explicit_type = !param.type.packed_dims.empty() ||
                                 param.type.kind != BaseTypeKind::kLogic || param.type.is_signed ||
                                 param.type.explicit_unsigned;
  std::optional<ResolvedType> target_rt;
  std::optional<uint32_t> ctx_w;
  if (has_explicit_type && param.type.kind != BaseTypeKind::kString &&
      param.type.kind != BaseTypeKind::kReal) {
    if (auto rt = resolve_type(param.type); rt.has_value()) {
      ctx_w = rt->width;
      target_rt = std::move(*rt);
    }
  }
  SV_ASSIGN_OR_RETURN(ConstValue cv, EvalElabConst(*param.default_value, env, pkg_envs, ctx_w));
  if (std::holds_alternative<UnboundedConst>(cv)) {
    return cv;
  }
  if (param.type.kind == BaseTypeKind::kReal) {
    if (const auto dv = ConstToDouble(cv); dv.has_value()) {
      return ConstValue{*dv};
    }
  }
  if (target_rt.has_value()) {
    if (const auto* dv = std::get_if<double>(&cv); dv != nullptr) {
      cv = Logic4::FromI64(target_rt->width, static_cast<int64_t>(std::llround(*dv)),
                           target_rt->is_signed);
    }
    if (const auto* sv = std::get_if<std::string>(&cv); sv != nullptr) {
      cv = PackStringLiteralToLogic4(*sv);
    }
    if (auto* lv = std::get_if<Logic4>(&cv); lv != nullptr) {
      Logic4 sized = lv->Resize(target_rt->width, lv->IsSigned())
                         .Resize(target_rt->width, target_rt->is_signed);
      if (!target_rt->four_state) {
        sized = sized.ToTwoState();
      }
      cv = std::move(sized);
    }
  }
  return cv;
}

Result<ConstValue> EvalElabConst(const Expr& e, const ElabScopeEnv& env,
                                 const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
                                 std::optional<uint32_t> ctx_width,
                                 std::optional<bool> ctx_signed) {
  return std::visit(
      [&](const auto& node) -> Result<ConstValue> {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, IntLiteralExpr>) {
          Bit4 fb = Bit4::kZero;
          if (IsUnsizedFillRaw(node.raw, fb)) {
            return ConstValue{FillConstBits(ctx_width.value_or(1u), fb, false)};
          }
          auto parsed = Logic4::ParseSvLiteral(node.raw);
          if (!parsed.has_value()) {
            return std::unexpected(Error::Make(
                ErrorCode::kCompile,
                sv::Format("invalid SystemVerilog integer literal '{}'", node.raw), e.loc));
          }
          return ConstValue{std::move(*parsed)};
        } else if constexpr (std::is_same_v<T, RealLiteralExpr>) {
          return ConstValue{node.value};
        } else if constexpr (std::is_same_v<T, DollarExpr>) {
          return ConstValue{UnboundedConst{}};
        } else if constexpr (std::is_same_v<T, StringLiteralExpr>) {
          return ConstValue{node.value};
        } else if constexpr (std::is_same_v<T, IdentExpr>) {
          const ElabScopeEnv* lookup = &env;
          if (!node.package_scope.empty()) {
            const auto pit = pkg_envs.find(node.package_scope);
            if (pit != pkg_envs.end()) {
              lookup = &pit->second;
            }
          }
          if (const auto pit = lookup->params.find(node.name); pit != lookup->params.end()) {
            return pit->second;
          }
          if (const auto eit = lookup->enums.find(node.name); eit != lookup->enums.end()) {
            return ConstValue{eit->second};
          }
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration,
                          sv::Format("unknown constant identifier '{}'", node.name), e.loc)
                  .WithSuggestions(SuggestConstIdent(node.name, *lookup)));
        } else if constexpr (std::is_same_v<T, UnaryExpr>) {
          const bool ctx_det = (node.op == UnaryOp::kPlus || node.op == UnaryOp::kMinus ||
                                node.op == UnaryOp::kBitNot);
          if (ctx_det) {
            const ConstTypeInfo oi = InferConstType(*node.operand, env, pkg_envs);
            const uint32_t w = std::max(ctx_width.value_or(0u), oi.width);
            const bool sg = ctx_signed.value_or(oi.is_signed);
            SV_ASSIGN_OR_RETURN(ConstValue ov, EvalElabConst(*node.operand, env, pkg_envs, w, sg));
            if (const auto* dv = std::get_if<double>(&ov);
                dv != nullptr && (node.op == UnaryOp::kPlus || node.op == UnaryOp::kMinus)) {
              return ConstValue{node.op == UnaryOp::kMinus ? -(*dv) : *dv};
            }
            SV_ASSIGN_OR_RETURN(Logic4 v, ExpectLogicConst(std::move(ov), e.loc));
            const uint32_t eff_w = std::max(w, v.Width());
            return ConstValue{EvalConstUnaryLogic(node.op, v.Resize(eff_w, sg))};
          }
          SV_ASSIGN_OR_RETURN(Logic4 v,
                              ExpectLogicConst(EvalElabConst(*node.operand, env, pkg_envs), e.loc));
          return ConstValue{EvalConstUnaryLogic(node.op, v)};
        } else if constexpr (std::is_same_v<T, BinaryExpr>) {
          const bool is_logical = (node.op == BinaryOp::kLogAnd || node.op == BinaryOp::kLogOr ||
                                   node.op == BinaryOp::kImplies || node.op == BinaryOp::kIff);
          const bool is_cmp = (node.op == BinaryOp::kEq || node.op == BinaryOp::kNeq ||
                               node.op == BinaryOp::kCaseEq || node.op == BinaryOp::kCaseNeq ||
                               node.op == BinaryOp::kWildEq || node.op == BinaryOp::kWildNeq ||
                               node.op == BinaryOp::kLt || node.op == BinaryOp::kLe ||
                               node.op == BinaryOp::kGt || node.op == BinaryOp::kGe);
          const bool is_shift = (node.op == BinaryOp::kShl || node.op == BinaryOp::kShr ||
                                 node.op == BinaryOp::kAShl || node.op == BinaryOp::kAShr);
          if (is_logical) {
            SV_ASSIGN_OR_RETURN(Logic4 a,
                                ExpectLogicConst(EvalElabConst(*node.lhs, env, pkg_envs), e.loc));
            SV_ASSIGN_OR_RETURN(Logic4 b,
                                ExpectLogicConst(EvalElabConst(*node.rhs, env, pkg_envs), e.loc));
            return ConstValue{EvalConstBinaryLogic(node.op, a, b)};
          }
          if (is_shift) {
            const ConstTypeInfo li = InferConstType(*node.lhs, env, pkg_envs);
            const uint32_t w = std::max(ctx_width.value_or(0u), li.width);
            const bool sg = ctx_signed.value_or(li.is_signed);
            SV_ASSIGN_OR_RETURN(
                Logic4 a, ExpectLogicConst(EvalElabConst(*node.lhs, env, pkg_envs, w, sg), e.loc));
            SV_ASSIGN_OR_RETURN(Logic4 b,
                                ExpectLogicConst(EvalElabConst(*node.rhs, env, pkg_envs), e.loc));
            const uint32_t eff_w = std::max(w, a.Width());
            return ConstValue{EvalConstBinaryLogic(node.op, a.Resize(eff_w, sg), b)};
          }
          if (node.op == BinaryOp::kPow) {
            const ConstTypeInfo li = InferConstType(*node.lhs, env, pkg_envs);
            const uint32_t w = std::max(ctx_width.value_or(0u), li.width);
            const bool sg = ctx_signed.value_or(li.is_signed);
            SV_ASSIGN_OR_RETURN(ConstValue lhs_cv, EvalElabConst(*node.lhs, env, pkg_envs, w, sg));
            SV_ASSIGN_OR_RETURN(ConstValue rhs_cv, EvalElabConst(*node.rhs, env, pkg_envs));
            if (std::holds_alternative<double>(lhs_cv) || std::holds_alternative<double>(rhs_cv)) {
              const auto la = ConstToDouble(lhs_cv);
              const auto rb = ConstToDouble(rhs_cv);
              if (la.has_value() && rb.has_value()) {
                return ConstValue{std::pow(*la, *rb)};
              }
            }
            SV_ASSIGN_OR_RETURN(Logic4 a, ExpectLogicConst(std::move(lhs_cv), e.loc));
            SV_ASSIGN_OR_RETURN(Logic4 b, ExpectLogicConst(std::move(rhs_cv), e.loc));
            const uint32_t eff_w = std::max(w, a.Width());
            return ConstValue{EvalConstBinaryLogic(node.op, a.Resize(eff_w, sg), b)};
          }
          const ConstTypeInfo li = InferConstType(*node.lhs, env, pkg_envs);
          const ConstTypeInfo ri = InferConstType(*node.rhs, env, pkg_envs);
          const uint32_t w = is_cmp ? std::max(li.width, ri.width)
                                    : std::max({ctx_width.value_or(0u), li.width, ri.width});
          const bool sg = is_cmp ? (li.is_signed && ri.is_signed)
                                 : ctx_signed.value_or(li.is_signed && ri.is_signed);
          SV_ASSIGN_OR_RETURN(ConstValue lhs_cv, EvalElabConst(*node.lhs, env, pkg_envs, w, sg));
          SV_ASSIGN_OR_RETURN(ConstValue rhs_cv, EvalElabConst(*node.rhs, env, pkg_envs, w, sg));
          if (std::holds_alternative<double>(lhs_cv) || std::holds_alternative<double>(rhs_cv)) {
            const auto la = ConstToDouble(lhs_cv);
            const auto rb = ConstToDouble(rhs_cv);
            if (la.has_value() && rb.has_value()) {
              switch (node.op) {
                case BinaryOp::kAdd:
                  return ConstValue{*la + *rb};
                case BinaryOp::kSub:
                  return ConstValue{*la - *rb};
                case BinaryOp::kMul:
                  return ConstValue{*la * *rb};
                case BinaryOp::kDiv:
                  return ConstValue{*rb != 0.0 ? (*la / *rb) : 0.0};
                case BinaryOp::kPow:
                  return ConstValue{std::pow(*la, *rb)};
                case BinaryOp::kEq:
                case BinaryOp::kCaseEq:
                case BinaryOp::kWildEq:
                  return ConstValue{Logic4::FromU64(1u, (*la == *rb) ? 1u : 0u, false)};
                case BinaryOp::kNeq:
                case BinaryOp::kCaseNeq:
                case BinaryOp::kWildNeq:
                  return ConstValue{Logic4::FromU64(1u, (*la != *rb) ? 1u : 0u, false)};
                case BinaryOp::kLt:
                  return ConstValue{Logic4::FromU64(1u, (*la < *rb) ? 1u : 0u, false)};
                case BinaryOp::kLe:
                  return ConstValue{Logic4::FromU64(1u, (*la <= *rb) ? 1u : 0u, false)};
                case BinaryOp::kGt:
                  return ConstValue{Logic4::FromU64(1u, (*la > *rb) ? 1u : 0u, false)};
                case BinaryOp::kGe:
                  return ConstValue{Logic4::FromU64(1u, (*la >= *rb) ? 1u : 0u, false)};
                default:
                  break;
              }
            }
          }
          if (is_cmp) {
            const auto* ls = std::get_if<std::string>(&lhs_cv);
            const auto* rs = std::get_if<std::string>(&rhs_cv);
            if (ls != nullptr && rs != nullptr) {
              bool res = false;
              switch (node.op) {
                case BinaryOp::kEq:
                case BinaryOp::kCaseEq:
                case BinaryOp::kWildEq:
                  res = (*ls == *rs);
                  break;
                case BinaryOp::kNeq:
                case BinaryOp::kCaseNeq:
                case BinaryOp::kWildNeq:
                  res = (*ls != *rs);
                  break;
                case BinaryOp::kLt:
                  res = (*ls < *rs);
                  break;
                case BinaryOp::kLe:
                  res = (*ls <= *rs);
                  break;
                case BinaryOp::kGt:
                  res = (*ls > *rs);
                  break;
                case BinaryOp::kGe:
                  res = (*ls >= *rs);
                  break;
                default:
                  break;
              }
              return ConstValue{Logic4::FromU64(1u, res ? 1u : 0u, false)};
            }
          }
          SV_ASSIGN_OR_RETURN(Logic4 a, ExpectLogicConst(std::move(lhs_cv), e.loc));
          SV_ASSIGN_OR_RETURN(Logic4 b, ExpectLogicConst(std::move(rhs_cv), e.loc));
          const uint32_t eff_w = std::max({w, a.Width(), b.Width()});
          return ConstValue{
              EvalConstBinaryLogic(node.op, a.Resize(eff_w, sg), b.Resize(eff_w, sg))};
        } else if constexpr (std::is_same_v<T, TernaryExpr>) {
          SV_ASSIGN_OR_RETURN(Logic4 c,
                              ExpectLogicConst(EvalElabConst(*node.cond, env, pkg_envs), e.loc));
          const ConstTypeInfo ti = InferConstType(*node.then_expr, env, pkg_envs);
          const ConstTypeInfo ei = InferConstType(*node.else_expr, env, pkg_envs);
          const uint32_t w = std::max({ctx_width.value_or(0u), ti.width, ei.width});
          const bool sg = ctx_signed.value_or(ti.is_signed && ei.is_signed);
          if (c.IsTrue() || c.IsKnown()) {
            SV_ASSIGN_OR_RETURN(ConstValue res,
                                EvalElabConst(c.IsTrue() ? *node.then_expr : *node.else_expr, env,
                                              pkg_envs, w, sg));
            if (auto* lv = std::get_if<Logic4>(&res); lv != nullptr) {
              *lv = lv->Resize(std::max(w, lv->Width()), sg);
            }
            return res;
          }
          SV_ASSIGN_OR_RETURN(
              Logic4 tv,
              ExpectLogicConst(EvalElabConst(*node.then_expr, env, pkg_envs, w, sg), e.loc));
          SV_ASSIGN_OR_RETURN(
              Logic4 ev,
              ExpectLogicConst(EvalElabConst(*node.else_expr, env, pkg_envs, w, sg), e.loc));
          const uint32_t eff_w = std::max({w, tv.Width(), ev.Width()});
          const Logic4 st = tv.Resize(eff_w, sg);
          const Logic4 se = ev.Resize(eff_w, sg);
          Logic4 out(eff_w, sg);
          for (uint32_t b = 0; b < eff_w; ++b) {
            const Bit4 bt = st.Bit(b);
            const Bit4 be = se.Bit(b);
            out.SetBit(b, (bt == be && (bt == Bit4::kZero || bt == Bit4::kOne)) ? bt : Bit4::kX);
          }
          return ConstValue{std::move(out)};
        } else if constexpr (std::is_same_v<T, ConcatExpr>) {
          std::vector<Logic4> parts;
          uint32_t total_w = 0;
          for (const ExprPtr& el : node.elements) {
            if (const auto* rep = std::get_if<ReplicateExpr>(&el->node); rep != nullptr) {
              SV_ASSIGN_OR_RETURN(const int64_t cnt, EvalElabConstI64(*rep->count, env, pkg_envs));
              if (cnt <= 0) {
                continue;
              }
            }
            SV_ASSIGN_OR_RETURN(Logic4 pv,
                                ExpectLogicConst(EvalElabConst(*el, env, pkg_envs), el->loc));
            total_w += pv.Width();
            parts.push_back(std::move(pv));
          }
          Logic4 out(std::max<uint32_t>(1u, total_w), false);
          uint32_t cursor = total_w;
          for (const Logic4& pv : parts) {
            cursor -= pv.Width();
            for (uint32_t b = 0; b < pv.Width(); ++b) {
              out.SetBit(cursor + b, pv.Bit(b));
            }
          }
          return ConstValue{std::move(out)};
        } else if constexpr (std::is_same_v<T, ReplicateExpr>) {
          SV_ASSIGN_OR_RETURN(const int64_t cnt, EvalElabConstI64(*node.count, env, pkg_envs));
          std::vector<Logic4> parts;
          uint32_t unit_w = 0;
          for (const ExprPtr& el : node.elements) {
            SV_ASSIGN_OR_RETURN(Logic4 pv,
                                ExpectLogicConst(EvalElabConst(*el, env, pkg_envs), el->loc));
            unit_w += pv.Width();
            parts.push_back(std::move(pv));
          }
          const uint32_t n = static_cast<uint32_t>(std::max<int64_t>(0, cnt));
          const uint32_t total_w = std::max<uint32_t>(1u, unit_w * n);
          Logic4 out(total_w, false);
          uint32_t cursor = unit_w * n;
          for (uint32_t rep = 0; rep < n; ++rep) {
            for (const Logic4& pv : parts) {
              cursor -= pv.Width();
              for (uint32_t b = 0; b < pv.Width(); ++b) {
                out.SetBit(cursor + b, pv.Bit(b));
              }
            }
          }
          return ConstValue{std::move(out)};
        } else if constexpr (std::is_same_v<T, IndexExpr>) {
          SV_ASSIGN_OR_RETURN(const int64_t idx, EvalElabConstI64(*node.index, env, pkg_envs));
          if (const auto* bid = std::get_if<IdentExpr>(&node.base->node); bid != nullptr) {
            const ElabScopeEnv* lookup = &env;
            if (!bid->package_scope.empty()) {
              if (const auto pit = pkg_envs.find(bid->package_scope); pit != pkg_envs.end()) {
                lookup = &pit->second;
              }
            }
            if (const auto ait = lookup->array_params.find(bid->name);
                ait != lookup->array_params.end()) {
              if (idx >= 0 && static_cast<size_t>(idx) < ait->second.size()) {
                return ait->second[static_cast<size_t>(idx)];
              }
              return ConstValue{Logic4::Zero(32, false)};
            }
          }
          SV_ASSIGN_OR_RETURN(Logic4 base,
                              ExpectLogicConst(EvalElabConst(*node.base, env, pkg_envs), e.loc));
          if (idx < 0 || std::cmp_greater_equal(idx, base.Width())) {
            return ConstValue{Logic4::AllX(1, false)};
          }
          return ConstValue{Bit1Const(base.Bit(static_cast<uint32_t>(idx)))};
        } else if constexpr (std::is_same_v<T, SliceExpr>) {
          SV_ASSIGN_OR_RETURN(Logic4 base,
                              ExpectLogicConst(EvalElabConst(*node.base, env, pkg_envs), e.loc));
          int64_t lsb = 0;
          uint32_t width = 1;
          if (node.kind == SliceKind::kConstRange) {
            SV_ASSIGN_OR_RETURN(const int64_t hi, EvalElabConstI64(*node.lhs, env, pkg_envs));
            SV_ASSIGN_OR_RETURN(const int64_t lo, EvalElabConstI64(*node.rhs, env, pkg_envs));
            width = static_cast<uint32_t>(std::abs(hi - lo) + 1);
            lsb = std::min(hi, lo);
          } else {
            SV_ASSIGN_OR_RETURN(const int64_t start, EvalElabConstI64(*node.lhs, env, pkg_envs));
            SV_ASSIGN_OR_RETURN(const int64_t w_i64, EvalElabConstI64(*node.rhs, env, pkg_envs));
            width = static_cast<uint32_t>(std::max<int64_t>(1, w_i64));
            lsb = (node.kind == SliceKind::kIndexedMinus)
                      ? (start - static_cast<int64_t>(width) + 1)
                      : start;
          }
          Logic4 out(width, false);
          for (uint32_t i = 0; i < width; ++i) {
            const int64_t bit = lsb + static_cast<int64_t>(i);
            out.SetBit(i, (bit < 0 || std::cmp_greater_equal(bit, base.Width()))
                              ? Bit4::kX
                              : base.Bit(static_cast<uint32_t>(bit)));
          }
          return ConstValue{std::move(out)};
        } else if constexpr (std::is_same_v<T, CallExpr>) {
          if (const auto* id = std::get_if<IdentExpr>(&node.callee->node); id != nullptr) {
            if (id->name == "$signed" && node.args.size() == 1) {
              SV_ASSIGN_OR_RETURN(
                  Logic4 v, ExpectLogicConst(EvalElabConst(*node.args[0], env, pkg_envs), e.loc));
              return ConstValue{v.Resize(v.Width(), true)};
            }
            if (id->name == "$unsigned" && node.args.size() == 1) {
              SV_ASSIGN_OR_RETURN(
                  Logic4 v, ExpectLogicConst(EvalElabConst(*node.args[0], env, pkg_envs), e.loc));
              return ConstValue{v.Resize(v.Width(), false)};
            }
            if (id->name == "$isunbounded" && node.args.size() == 1 && node.args[0] != nullptr) {
              SV_ASSIGN_OR_RETURN(ConstValue cv, EvalElabConst(*node.args[0], env, pkg_envs));
              return ConstValue{
                  Logic4::FromU64(1, std::holds_alternative<UnboundedConst>(cv) ? 1u : 0u, false)};
            }
            if (id->name == "$rtoi" && node.args.size() == 1 && node.args[0] != nullptr) {
              SV_ASSIGN_OR_RETURN(ConstValue cv, EvalElabConst(*node.args[0], env, pkg_envs));
              const double dv = ConstToDouble(cv).value_or(0.0);
              return ConstValue{Logic4::FromI64(32, static_cast<int64_t>(dv), true)};
            }
            if (id->name == "$itor" && node.args.size() == 1 && node.args[0] != nullptr) {
              SV_ASSIGN_OR_RETURN(ConstValue cv, EvalElabConst(*node.args[0], env, pkg_envs));
              return ConstValue{ConstToDouble(cv).value_or(0.0)};
            }
            if (id->name == "$realtobits" && node.args.size() == 1 && node.args[0] != nullptr) {
              SV_ASSIGN_OR_RETURN(ConstValue cv, EvalElabConst(*node.args[0], env, pkg_envs));
              const double dv = ConstToDouble(cv).value_or(0.0);
              return ConstValue{Logic4::FromU64(64, std::bit_cast<uint64_t>(dv), false)};
            }
            if (id->name == "$bitstoreal" && node.args.size() == 1 && node.args[0] != nullptr) {
              SV_ASSIGN_OR_RETURN(
                  Logic4 v, ExpectLogicConst(EvalElabConst(*node.args[0], env, pkg_envs), e.loc));
              return ConstValue{std::bit_cast<double>(v.Resize(64, false).ToU64().value_or(0))};
            }
            if (id->name == "$shortrealtobits" && node.args.size() == 1 &&
                node.args[0] != nullptr) {
              SV_ASSIGN_OR_RETURN(ConstValue cv, EvalElabConst(*node.args[0], env, pkg_envs));
              const auto fv = static_cast<float>(ConstToDouble(cv).value_or(0.0));
              return ConstValue{Logic4::FromU64(32, std::bit_cast<uint32_t>(fv), false)};
            }
            if (id->name == "$bitstoshortreal" && node.args.size() == 1 &&
                node.args[0] != nullptr) {
              SV_ASSIGN_OR_RETURN(
                  Logic4 v, ExpectLogicConst(EvalElabConst(*node.args[0], env, pkg_envs), e.loc));
              const auto bits = static_cast<uint32_t>(v.Resize(32, false).ToU64().value_or(0));
              return ConstValue{static_cast<double>(std::bit_cast<float>(bits))};
            }
            // IEEE 1800-2023 §20.8.2 Real math system functions in constant expressions.
            if (node.args.size() == 1 && node.args[0] != nullptr &&
                (id->name == "$sin" || id->name == "$cos" || id->name == "$tan" ||
                 id->name == "$asin" || id->name == "$acos" || id->name == "$atan" ||
                 id->name == "$sinh" || id->name == "$cosh" || id->name == "$tanh" ||
                 id->name == "$asinh" || id->name == "$acosh" || id->name == "$atanh" ||
                 id->name == "$exp" || id->name == "$ln" || id->name == "$log10" ||
                 id->name == "$sqrt" || id->name == "$floor" || id->name == "$ceil")) {
              SV_ASSIGN_OR_RETURN(ConstValue cv, EvalElabConst(*node.args[0], env, pkg_envs));
              const double x = ConstToDouble(cv).value_or(0.0);
              double out = 0.0;
              if (id->name == "$sin")
                out = std::sin(x);
              else if (id->name == "$cos")
                out = std::cos(x);
              else if (id->name == "$tan")
                out = std::tan(x);
              else if (id->name == "$asin")
                out = std::asin(x);
              else if (id->name == "$acos")
                out = std::acos(x);
              else if (id->name == "$atan")
                out = std::atan(x);
              else if (id->name == "$sinh")
                out = std::sinh(x);
              else if (id->name == "$cosh")
                out = std::cosh(x);
              else if (id->name == "$tanh")
                out = std::tanh(x);
              else if (id->name == "$asinh")
                out = std::asinh(x);
              else if (id->name == "$acosh")
                out = std::acosh(x);
              else if (id->name == "$atanh")
                out = std::atanh(x);
              else if (id->name == "$exp")
                out = std::exp(x);
              else if (id->name == "$ln")
                out = std::log(x);
              else if (id->name == "$log10")
                out = std::log10(x);
              else if (id->name == "$sqrt")
                out = std::sqrt(x);
              else if (id->name == "$floor")
                out = std::floor(x);
              else if (id->name == "$ceil")
                out = std::ceil(x);
              return ConstValue{out};
            }
            if (node.args.size() == 2 && node.args[0] != nullptr && node.args[1] != nullptr &&
                (id->name == "$pow" || id->name == "$atan2" || id->name == "$hypot")) {
              SV_ASSIGN_OR_RETURN(ConstValue cv0, EvalElabConst(*node.args[0], env, pkg_envs));
              SV_ASSIGN_OR_RETURN(ConstValue cv1, EvalElabConst(*node.args[1], env, pkg_envs));
              const double a = ConstToDouble(cv0).value_or(0.0);
              const double b = ConstToDouble(cv1).value_or(0.0);
              if (id->name == "$pow")
                return ConstValue{std::pow(a, b)};
              if (id->name == "$atan2")
                return ConstValue{std::atan2(a, b)};
              return ConstValue{std::hypot(a, b)};
            }
            if (id->name == "$clog2" && node.args.size() == 1) {
              SV_ASSIGN_OR_RETURN(const int64_t v, EvalElabConstI64(*node.args[0], env, pkg_envs));
              const uint32_t res = (v <= 1) ? 0u : Clog2U64(static_cast<uint64_t>(v));
              return ConstValue{Logic4::FromU64(32, res, true)};
            }
            if ((id->name == "$low" || id->name == "$high" || id->name == "$left" ||
                 id->name == "$right" || id->name == "$size") &&
                !node.args.empty() && node.args[0] != nullptr) {
              if (const auto* aid = std::get_if<IdentExpr>(&node.args[0]->node); aid != nullptr) {
                const ElabScopeEnv* lookup = &env;
                if (!aid->package_scope.empty()) {
                  if (const auto pit = pkg_envs.find(aid->package_scope); pit != pkg_envs.end()) {
                    lookup = &pit->second;
                  }
                }
                if (const auto ait = lookup->array_params.find(aid->name);
                    ait != lookup->array_params.end()) {
                  const auto sz = static_cast<int64_t>(ait->second.size());
                  int64_t ans = 0;
                  if (id->name == "$size") {
                    ans = sz;
                  } else if (id->name == "$low" || id->name == "$left") {
                    ans = 0;
                  } else {
                    ans = sz > 0 ? (sz - 1) : 0;
                  }
                  return ConstValue{Logic4::FromI64(32, ans, true)};
                }
              }
            }
            if (id->name == "$bits" && node.args.size() == 1 && node.args[0] != nullptr) {
              if (const auto* ta = std::get_if<TypeArgExpr>(&node.args[0]->node);
                  ta != nullptr && ta->type != nullptr) {
                SV_ASSIGN_OR_RETURN(const uint32_t w,
                                    EvalTypeBitWidthElab(*ta->type, env, pkg_envs));
                return ConstValue{Logic4::FromU64(32, w, true)};
              }
              if (const auto* tid = std::get_if<IdentExpr>(&node.args[0]->node); tid != nullptr) {
                const ElabScopeEnv* lookup = &env;
                if (!tid->package_scope.empty()) {
                  if (const auto pit = pkg_envs.find(tid->package_scope); pit != pkg_envs.end()) {
                    lookup = &pit->second;
                  }
                }
                if (const auto tit = lookup->typedefs.find(tid->name);
                    tit != lookup->typedefs.end()) {
                  return ConstValue{Logic4::FromU64(32, tit->second.width, true)};
                }
                if (const auto pit = lookup->params.find(tid->name); pit != lookup->params.end()) {
                  if (const auto* lv = std::get_if<Logic4>(&pit->second); lv != nullptr) {
                    return ConstValue{Logic4::FromU64(32, lv->Width(), true)};
                  }
                }
              }
              return ConstValue{Logic4::FromU64(32, 32, true)};
            }
            return EvalElabConstFuncCall(node, *id, env, pkg_envs, e.loc);
          }
          return std::unexpected(Error::Make(
              ErrorCode::kElaboration, "unsupported function call in constant expression", e.loc));
        } else if constexpr (std::is_same_v<T, CastExpr>) {
          if (node.target_type == "const") {
            return EvalElabConst(*node.operand, env, pkg_envs, ctx_width, ctx_signed);
          }
          if (node.target_type == "real" || (node.target_data_type != nullptr &&
                                             node.target_data_type->kind == BaseTypeKind::kReal)) {
            SV_ASSIGN_OR_RETURN(ConstValue inner, EvalElabConst(*node.operand, env, pkg_envs));
            return ConstValue{ConstToDouble(inner).value_or(0.0)};
          }
          std::optional<uint32_t> target_w;
          std::optional<bool> target_sg;
          bool to_two_state = false;
          if (node.target_data_type != nullptr) {
            const DataType& tdt = *node.target_data_type;
            SV_ASSIGN_OR_RETURN(const uint32_t w, EvalTypeBitWidthElab(tdt, env, pkg_envs));
            target_w = std::max<uint32_t>(1u, w);
            if (tdt.kind == BaseTypeKind::kNamed) {
              const ElabScopeEnv* lookup = &env;
              if (!tdt.package_name.empty()) {
                if (const auto pit = pkg_envs.find(tdt.package_name); pit != pkg_envs.end()) {
                  lookup = &pit->second;
                }
              }
              if (const auto tit = lookup->typedefs.find(tdt.type_name);
                  tit != lookup->typedefs.end()) {
                target_sg = tit->second.is_signed;
                to_two_state = !tit->second.four_state;
              } else {
                target_sg = tdt.is_signed;
              }
            } else {
              target_sg = tdt.is_signed;
              to_two_state = (tdt.kind == BaseTypeKind::kBit || tdt.kind == BaseTypeKind::kByte ||
                              tdt.kind == BaseTypeKind::kShortint ||
                              tdt.kind == BaseTypeKind::kInt || tdt.kind == BaseTypeKind::kLongint);
            }
          } else if (node.target_type == "signed") {
            target_sg = true;
          } else if (node.target_type == "unsigned") {
            target_sg = false;
          } else if (node.target_type == "byte") {
            target_w = 8u;
            target_sg = true;
            to_two_state = true;
          } else if (node.target_type == "shortint") {
            target_w = 16u;
            target_sg = true;
            to_two_state = true;
          } else if (node.target_type == "int") {
            target_w = 32u;
            target_sg = true;
            to_two_state = true;
          } else if (node.target_type == "integer") {
            target_w = 32u;
            target_sg = true;
          } else if (node.target_type == "longint") {
            target_w = 64u;
            target_sg = true;
            to_two_state = true;
          } else if (node.target_type == "bit") {
            target_w = 1u;
            target_sg = false;
            to_two_state = true;
          } else if (node.target_type == "logic") {
            target_w = 1u;
            target_sg = false;
          } else if (!node.target_type.empty()) {
            const ElabScopeEnv* lookup = &env;
            if (!node.package_scope.empty()) {
              if (const auto pit = pkg_envs.find(node.package_scope); pit != pkg_envs.end()) {
                lookup = &pit->second;
              }
            }
            if (const auto tit = lookup->typedefs.find(node.target_type);
                tit != lookup->typedefs.end()) {
              target_w = tit->second.width;
              target_sg = tit->second.is_signed;
              to_two_state = !tit->second.four_state;
            } else if (const auto pit = lookup->params.find(node.target_type);
                       pit != lookup->params.end()) {
              if (const auto* lv = std::get_if<Logic4>(&pit->second); lv != nullptr) {
                if (const auto u = lv->ToU64(); u.has_value() && *u > 0u) {
                  target_w = static_cast<uint32_t>(*u);
                }
              }
            }
          } else if (node.width_expr != nullptr) {
            SV_ASSIGN_OR_RETURN(const int64_t w, EvalElabConstI64(*node.width_expr, env, pkg_envs));
            target_w = static_cast<uint32_t>(std::max<int64_t>(1, w));
          }
          SV_ASSIGN_OR_RETURN(ConstValue inner,
                              EvalElabConst(*node.operand, env, pkg_envs, target_w));
          if (auto* lv = std::get_if<Logic4>(&inner); lv != nullptr) {
            const uint32_t w = target_w.value_or(lv->Width());
            const bool sg = target_sg.value_or(lv->IsSigned());
            Logic4 out = lv->Resize(w, lv->IsSigned()).Resize(w, sg);
            if (to_two_state) {
              out = out.ToTwoState();
            }
            return ConstValue{std::move(out)};
          }
          return inner;
        } else if constexpr (std::is_same_v<T, AssignExpr>) {
          SV_ASSIGN_OR_RETURN(ConstValue rv,
                              EvalElabConst(*node.rhs, env, pkg_envs, ctx_width, ctx_signed));
          if (node.compound_op.has_value()) {
            SV_ASSIGN_OR_RETURN(Logic4 lv, ExpectLogicConst(EvalElabConst(*node.lhs, env, pkg_envs,
                                                                          ctx_width, ctx_signed),
                                                            e.loc));
            SV_ASSIGN_OR_RETURN(Logic4 rlv, ExpectLogicConst(std::move(rv), e.loc));
            return ConstValue{EvalConstBinaryLogic(*node.compound_op, lv, rlv)};
          }
          return rv;
        } else {
          return EvalElabComplexExpr(e, env, pkg_envs);
        }
      },
      e.node);
}

Result<ResolvedType> ResolveStructOrUnionElab(
    const DataType& dt, const std::function<Result<ResolvedType>(const DataType&)>& resolve_field) {
  ResolvedType rt;
  rt.kind = dt.kind;
  rt.net_kind = dt.net_kind;
  rt.is_signed = dt.is_signed;
  rt.is_packed = dt.is_packed;
  rt.type_name = dt.type_name;
  rt.modport_name = dt.modport_name;

  std::vector<ResolvedType> field_types;
  field_types.reserve(dt.struct_fields.size());
  bool any_four_state = false;
  for (const StructFieldDecl& f : dt.struct_fields) {
    if (f.type->kind == BaseTypeKind::kVoid) {
      ResolvedType vt;
      vt.kind = BaseTypeKind::kVoid;
      vt.width = 0;
      vt.four_state = false;
      field_types.push_back(std::move(vt));
      continue;
    }
    SV_ASSIGN_OR_RETURN(ResolvedType ft, resolve_field(*f.type));
    any_four_state = any_four_state || ft.four_state;
    field_types.push_back(std::move(ft));
  }

  if (dt.kind == BaseTypeKind::kStructPacked) {
    uint32_t total_bits = 0;
    for (const ResolvedType& ft : field_types) {
      total_bits += ft.width;
    }
    uint32_t cursor = total_bits;
    for (size_t i = 0; i < dt.struct_fields.size(); ++i) {
      const ResolvedType& ft = field_types[i];
      cursor -= ft.width;
      rt.struct_fields.push_back(ResolvedStructField{
          .name = dt.struct_fields[i].name,
          .lsb_offset = cursor,
          .width = ft.width,
          .is_signed = ft.is_signed,
          .four_state = ft.four_state,
          .is_real = (ft.kind == BaseTypeKind::kReal),
          .is_shortreal = ft.is_shortreal,
          .is_void = false,
          .tag_index = 0,
          .packed_elem_width = ft.packed_elem_width,
          .sub_fields = ft.struct_fields,
      });
    }
    rt.width = std::max<uint32_t>(1, total_bits);
    rt.msb = static_cast<int32_t>(rt.width - 1);
    rt.lsb = 0;
    rt.four_state = any_four_state;
    return rt;
  }

  // Packed union (`union packed`) or Tagged union (`union tagged`, IEEE 1800-2023 §7.3).
  rt.is_union = true;
  uint32_t max_payload = 0;
  for (const ResolvedType& ft : field_types) {
    if (ft.kind != BaseTypeKind::kVoid) {
      max_payload = std::max(max_payload, ft.width);
    }
  }
  if (dt.kind == BaseTypeKind::kUnionTagged) {
    rt.is_tagged_union = true;
    const auto num_members = static_cast<uint32_t>(dt.struct_fields.size());
    rt.tag_width = std::max<uint32_t>(1u, Clog2U64(num_members));
    rt.tag_lsb = max_payload;
    for (size_t i = 0; i < dt.struct_fields.size(); ++i) {
      const ResolvedType& ft = field_types[i];
      const bool is_void_m = (ft.kind == BaseTypeKind::kVoid);
      rt.struct_fields.push_back(ResolvedStructField{
          .name = dt.struct_fields[i].name,
          .lsb_offset = 0,
          .width = is_void_m ? 0u : ft.width,
          .is_signed = ft.is_signed,
          .four_state = ft.four_state,
          .is_real = (ft.kind == BaseTypeKind::kReal),
          .is_shortreal = ft.is_shortreal,
          .is_void = is_void_m,
          .tag_index = static_cast<uint32_t>(i),
          .packed_elem_width = ft.packed_elem_width,
          .sub_fields = ft.struct_fields,
      });
    }
    rt.width = std::max<uint32_t>(1u, rt.tag_width + max_payload);
    rt.msb = static_cast<int32_t>(rt.width - 1);
    rt.lsb = 0;
    rt.four_state = any_four_state;
    return rt;
  }

  // Packed union (`union packed`): all members alias at bit 0.
  for (size_t i = 0; i < dt.struct_fields.size(); ++i) {
    const ResolvedType& ft = field_types[i];
    rt.struct_fields.push_back(ResolvedStructField{
        .name = dt.struct_fields[i].name,
        .lsb_offset = 0,
        .width = ft.width,
        .is_signed = ft.is_signed,
        .four_state = ft.four_state,
        .is_real = (ft.kind == BaseTypeKind::kReal),
        .is_shortreal = ft.is_shortreal,
        .is_void = false,
        .tag_index = 0,
        .packed_elem_width = ft.packed_elem_width,
        .sub_fields = ft.struct_fields,
    });
  }
  rt.width = std::max<uint32_t>(1u, max_payload);
  rt.msb = static_cast<int32_t>(rt.width - 1);
  rt.lsb = 0;
  rt.four_state = any_four_state;
  return rt;
}

Result<uint32_t> EvalTypeBitWidthElab(
    const DataType& dt, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs) {
  uint32_t base_w = 1;
  switch (dt.kind) {
    case BaseTypeKind::kLogic:
    case BaseTypeKind::kBit:
      base_w = 1;
      break;
    case BaseTypeKind::kByte:
      base_w = 8;
      break;
    case BaseTypeKind::kShortint:
      base_w = 16;
      break;
    case BaseTypeKind::kInt:
    case BaseTypeKind::kInteger:
      base_w = 32;
      break;
    case BaseTypeKind::kLongint:
    case BaseTypeKind::kTime:
    case BaseTypeKind::kReal:
      base_w = 64;
      break;
    case BaseTypeKind::kVoid:
      base_w = 0;
      break;
    case BaseTypeKind::kEnum:
      if (dt.enum_base != nullptr) {
        SV_ASSIGN_OR_RETURN(base_w, EvalTypeBitWidthElab(*dt.enum_base, env, pkg_envs));
      } else {
        base_w = 32;
      }
      break;
    case BaseTypeKind::kStructPacked: {
      uint32_t sum = 0;
      for (const StructFieldDecl& f : dt.struct_fields) {
        SV_ASSIGN_OR_RETURN(const uint32_t fw, EvalTypeBitWidthElab(*f.type, env, pkg_envs));
        sum += fw;
      }
      base_w = std::max<uint32_t>(1u, sum);
      break;
    }
    case BaseTypeKind::kUnionPacked:
    case BaseTypeKind::kUnionTagged: {
      uint32_t max_w = 0;
      for (const StructFieldDecl& f : dt.struct_fields) {
        if (f.type->kind == BaseTypeKind::kVoid) {
          continue;
        }
        SV_ASSIGN_OR_RETURN(const uint32_t fw, EvalTypeBitWidthElab(*f.type, env, pkg_envs));
        max_w = std::max(max_w, fw);
      }
      if (dt.kind == BaseTypeKind::kUnionTagged) {
        const uint32_t tw = std::max<uint32_t>(1u, Clog2U64(dt.struct_fields.size()));
        base_w = std::max<uint32_t>(1u, tw + max_w);
      } else {
        base_w = std::max<uint32_t>(1u, max_w);
      }
      break;
    }
    case BaseTypeKind::kNamed: {
      const ElabScopeEnv* lookup = &env;
      if (!dt.package_name.empty()) {
        if (const auto pit = pkg_envs.find(dt.package_name); pit != pkg_envs.end()) {
          lookup = &pit->second;
        }
      }
      if (const auto tit = lookup->typedefs.find(dt.type_name); tit != lookup->typedefs.end()) {
        base_w = tit->second.width;
      } else {
        base_w = 32;
      }
      break;
    }
    default:
      base_w = 32;
      break;
  }
  uint32_t total = base_w;
  if (!dt.packed_dims.empty()) {
    if (dt.kind == BaseTypeKind::kLogic || dt.kind == BaseTypeKind::kBit) {
      total = 1;
    }
    for (const RangeDim& d : dt.packed_dims) {
      if (d.kind == RangeDim::Kind::kRange && d.msb != nullptr && d.lsb != nullptr) {
        SV_ASSIGN_OR_RETURN(const int64_t hi, EvalElabConstI64(*d.msb, env, pkg_envs));
        SV_ASSIGN_OR_RETURN(const int64_t lo, EvalElabConstI64(*d.lsb, env, pkg_envs));
        total *= static_cast<uint32_t>(std::abs(hi - lo) + 1);
      } else if (d.kind == RangeDim::Kind::kSize && d.msb != nullptr) {
        SV_ASSIGN_OR_RETURN(const int64_t sz, EvalElabConstI64(*d.msb, env, pkg_envs));
        total *= static_cast<uint32_t>(std::max<int64_t>(1, sz));
      }
    }
  }
  return total;
}

}  // namespace sv::sema::detail
