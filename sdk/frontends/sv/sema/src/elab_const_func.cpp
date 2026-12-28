/// @file
/// @brief Elaboration-time constant function interpreter, aggregate evaluation, and
/// assignment-pattern evaluator.
///
/// Invariant: enforces step/depth caps and rejects negative or overflowing constant replications.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "elab_eval.hpp"
#include "sv/base/format.hpp"
#include "sv/base/range_span.hpp"

namespace sv::sema::detail {

using namespace sv::syntax;
using sv::syntax::NetKind;

namespace {

/// IEEE 1800-2023 §6.12.2 real-to-integral rounding (nearest integer, halfway away from zero),
/// guarded against NaN, Inf, and int64 overflow.
[[nodiscard]] std::optional<int64_t> RoundDoubleToI64(double d) noexcept {
  if (!std::isfinite(d)) {
    return std::nullopt;
  }
  const double r = std::round(d);
  constexpr double kMinI64 = -9223372036854775808.0;
  constexpr double kMaxI64Exclusive = 9223372036854775808.0;
  if (r < kMinI64 || r >= kMaxI64Exclusive) {
    return std::nullopt;
  }
  return static_cast<int64_t>(std::llround(r));
}

void PackBitsAt(Logic4& dst, const Logic4& src, uint32_t lsb_offset, uint32_t width) noexcept {
  const Logic4 resized = src.Resize(width, src.IsSigned());
  for (uint32_t b = 0; b < width && (lsb_offset + b) < dst.Width(); ++b) {
    dst.SetBit(lsb_offset + b, resized.Bit(b));
  }
}

void PackConstValueToBits(Logic4& dst, const ConstValue& cv, uint32_t lsb_offset, uint32_t width,
                          bool is_signed) {
  if (const auto* lv = std::get_if<Logic4>(&cv); lv != nullptr) {
    PackBitsAt(dst, *lv, lsb_offset, width);
  } else if (const auto* dv = std::get_if<double>(&cv); dv != nullptr) {
    if (const auto rounded = RoundDoubleToI64(*dv); rounded.has_value()) {
      PackBitsAt(dst, Logic4::FromI64(width, *rounded, is_signed), lsb_offset, width);
    }
  }
}

Logic4 ExtractBitsAt(const Logic4& src, uint32_t lsb_offset, uint32_t width) {
  Logic4 out = Logic4::Zero(std::max<uint32_t>(1u, width), false);
  for (uint32_t b = 0; b < width; ++b) {
    const uint32_t idx = lsb_offset + b;
    out.SetBit(b, idx < src.Width() ? src.Bit(idx) : Bit4::kZero);
  }
  return out;
}

ResolvedType StructFieldToType(const ResolvedStructField& sf) {
  ResolvedType rt;
  if (sf.is_real) {
    rt.kind = BaseTypeKind::kReal;
    rt.is_shortreal = sf.is_shortreal;
  } else if (sf.is_string) {
    rt.kind = BaseTypeKind::kString;
  } else if (sf.is_void) {
    rt.kind = BaseTypeKind::kVoid;
  } else if (!sf.sub_fields.empty()) {
    rt.kind = sf.is_union ? BaseTypeKind::kUnionPacked : BaseTypeKind::kStructPacked;
  } else {
    rt.kind = sf.four_state ? BaseTypeKind::kLogic : BaseTypeKind::kBit;
  }
  rt.width = sf.width;
  rt.msb = !sf.packed_dims.empty() ? sf.packed_dims.front().first
                                   : (sf.width > 0u ? static_cast<int32_t>(sf.width - 1u) : 0);
  rt.lsb = !sf.packed_dims.empty() ? sf.packed_dims.front().second : 0;
  rt.is_signed = sf.is_signed;
  rt.is_packed = sf.is_packed;
  rt.four_state = sf.four_state;
  rt.is_union = sf.is_union;
  rt.packed_elem_width = sf.packed_elem_width;
  rt.packed_elem_signed_mask = sf.packed_elem_signed_mask;
  rt.packed_dims = sf.packed_dims;
  rt.struct_fields = sf.sub_fields;
  return rt;
}

AggregateConstValue CoerceScalarAggregate(AggregateConstValue val, const ResolvedType* rt) {
  if (rt == nullptr || !val.IsScalar()) {
    return val;
  }
  if (rt->kind == BaseTypeKind::kReal) {
    if (const auto* lv = val.AsLogic(); lv != nullptr && lv->IsKnown()) {
      if (const auto dv = ConstValueToDoubleElab(ConstValue{*lv}); dv.has_value()) {
        return AggregateConstValue::MakeDouble(*dv);
      }
    }
    return val;
  }
  if (rt->kind == BaseTypeKind::kString) {
    return val;
  }
  if (const auto* dv = val.AsDouble(); dv != nullptr && rt->width > 0u) {
    if (const auto rounded = RoundDoubleToI64(*dv); rounded.has_value()) {
      return AggregateConstValue::MakeLogic(Logic4::FromI64(rt->width, *rounded, rt->is_signed));
    }
    return val;
  }
  if (auto* lv = val.AsLogic(); lv != nullptr && rt->width > 0u) {
    Logic4 sized = lv->Resize(rt->width, lv->IsSigned()).Resize(rt->width, rt->is_signed);
    if (!rt->four_state) {
      sized = sized.ToTwoState();
    }
    return AggregateConstValue::MakeLogic(std::move(sized));
  }
  return val;
}

Result<AggregateConstValue> EvalDefaultAggregateForTarget(
    const Expr& def_expr, const ResolvedType* elem_rt,
    const std::vector<ResolvedUnpackedDim>* rem_dims, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs, SourceLoc loc,
    ElabScopeEnv* mut_env) {
  if (const auto* pat = std::get_if<AssignPatternExpr>(&def_expr.node); pat != nullptr) {
    return EvalElabAggregateAssignPattern(*pat, elem_rt, rem_dims, env, pkg_envs, loc, mut_env);
  }
  if (rem_dims != nullptr && !rem_dims->empty()) {
    const ResolvedUnpackedDim& d0 = (*rem_dims)[0];
    if (d0.kind == RangeDim::Kind::kAssociative) {
      return AggregateConstValue::MakeAssoc(
          AssocValue{.key_type = d0.assoc_key_type, .entries = {}});
    }
    if (d0.kind == RangeDim::Kind::kQueue || d0.kind == RangeDim::Kind::kDynamic) {
      return AggregateConstValue::MakeArray(ArrayValue{
          .left_bound = 0,
          .right_bound = -1,
          .is_queue = (d0.kind == RangeDim::Kind::kQueue),
          .is_dynamic = (d0.kind == RangeDim::Kind::kDynamic),
          .elements = {},
      });
    }
    std::vector<ResolvedUnpackedDim> tail(rem_dims->begin() + 1, rem_dims->end());
    SV_ASSIGN_OR_RETURN(
        AggregateConstValue sub_val,
        EvalDefaultAggregateForTarget(def_expr, elem_rt, tail.empty() ? nullptr : &tail, env,
                                      pkg_envs, loc, mut_env));
    ArrayValue arr;
    arr.left_bound = d0.left;
    arr.right_bound = d0.count > 0u ? d0.right : -1;
    arr.elements.reserve(d0.count);
    for (uint32_t i = 0; i < d0.count; ++i) {
      arr.elements.push_back(sub_val);
    }
    return AggregateConstValue::MakeArray(std::move(arr));
  }
  if (elem_rt != nullptr && !elem_rt->is_packed && !elem_rt->struct_fields.empty()) {
    if (elem_rt->is_union) {
      UnionValue uv;
      uv.type_name = elem_rt->type_name;
      const ResolvedStructField& f0 = elem_rt->struct_fields.front();
      uv.active_field = f0.name;
      const ResolvedType f0_rt = StructFieldToType(f0);
      SV_ASSIGN_OR_RETURN(
          uv.value, EvalDefaultAggregateForTarget(
                        def_expr, &f0_rt, f0.unpacked_dims.empty() ? nullptr : &f0.unpacked_dims,
                        env, pkg_envs, loc, mut_env));
      return AggregateConstValue::MakeUnion(std::move(uv));
    }
    StructValue sv;
    sv.type_name = elem_rt->type_name;
    sv.fields.reserve(elem_rt->struct_fields.size());
    for (const ResolvedStructField& sf : elem_rt->struct_fields) {
      const ResolvedType frt = StructFieldToType(sf);
      SV_ASSIGN_OR_RETURN(
          AggregateConstValue fv,
          EvalDefaultAggregateForTarget(def_expr, &frt,
                                        sf.unpacked_dims.empty() ? nullptr : &sf.unpacked_dims, env,
                                        pkg_envs, loc, mut_env));
      sv.fields.emplace_back(sf.name, std::move(fv));
    }
    return AggregateConstValue::MakeStruct(std::move(sv));
  }
  SV_ASSIGN_OR_RETURN(AggregateConstValue val,
                      EvalElabAggregateConst(def_expr, env, pkg_envs, elem_rt, nullptr, mut_env));
  return CoerceScalarAggregate(std::move(val), elem_rt);
}

bool TryParseIntKey(std::string_view key, int64_t& out) noexcept {
  if (key.empty()) {
    return false;
  }
  std::string tmp(key);
  char* end_ptr = nullptr;
  const long long parsed = std::strtoll(tmp.c_str(), &end_ptr, 10);
  if (end_ptr != tmp.c_str() && *end_ptr == '\0') {
    out = static_cast<int64_t>(parsed);
    return true;
  }
  if (auto lv = Logic4::ParseSvLiteral(key); lv.has_value() && lv->IsKnown()) {
    if (const auto u = lv->Resize(64u, lv->IsSigned()).ToU64(); u.has_value()) {
      out = static_cast<int64_t>(*u);
      return true;
    }
  }
  return false;
}

bool TryEvalPatternIndexKey(const PatternItem& item, const ElabScopeEnv& env,
                            const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
                            int64_t& out) {
  if (item.key.has_value() && TryParseIntKey(*item.key, out)) {
    return true;
  }
  if (item.key_expr != nullptr) {
    if (auto iv = EvalElabConstI64(*item.key_expr, env, pkg_envs); iv.has_value()) {
      out = *iv;
      return true;
    }
  }
  if (item.key.has_value() && !item.key->empty()) {
    if (const Logic4* ev = env.FindEnum(*item.key); ev != nullptr && ev->IsKnown()) {
      if (const auto u = ev->Resize(64u, ev->IsSigned()).ToU64(); u.has_value()) {
        out = static_cast<int64_t>(*u);
        return true;
      }
    }
    if (const ConstValue* pv = env.FindParam(*item.key); pv != nullptr) {
      if (const auto* lv = std::get_if<Logic4>(pv); lv != nullptr && lv->IsKnown()) {
        if (const auto u = lv->Resize(64u, lv->IsSigned()).ToU64(); u.has_value()) {
          out = static_cast<int64_t>(*u);
          return true;
        }
      }
    }
  }
  return false;
}

bool IsPatternTypeKey(const PatternItem& item, const ResolvedType* target_type,
                      const ElabScopeEnv& env) {
  if (!item.key.has_value() || item.key->empty()) {
    return false;
  }
  const std::string_view k = *item.key;
  if (k == "int" || k == "integer" || k == "logic" || k == "bit" || k == "byte" ||
      k == "shortint" || k == "longint" || k == "real" || k == "shortreal" || k == "string" ||
      k == "reg") {
    return true;
  }
  if (target_type != nullptr && !target_type->type_name.empty() && target_type->type_name == k) {
    return true;
  }
  return env.FindTypedef(*item.key) != nullptr;
}

bool StructFieldMatchesTypeKey(const ResolvedStructField& f, std::string_view key,
                               const ElabScopeEnv& env) {
  if (const ResolvedType* td = env.FindTypedef(std::string(key)); td != nullptr) {
    return AreTypesMatchingElab(StructFieldToType(f), *td);
  }
  if (!f.sub_fields.empty() || !f.packed_dims.empty()) {
    return false;
  }
  if (key == "logic" || key == "reg") {
    return f.four_state && f.width == 1u && !f.is_signed;
  }
  if (key == "bit") {
    return !f.four_state && f.width == 1u && !f.is_signed;
  }
  if (key == "byte") {
    return !f.four_state && f.width == 8u && f.is_signed;
  }
  if (key == "shortint") {
    return !f.four_state && f.width == 16u && f.is_signed;
  }
  if (key == "int") {
    return !f.four_state && f.width == 32u && f.is_signed;
  }
  if (key == "longint") {
    return !f.four_state && f.width == 64u && f.is_signed;
  }
  if (key == "integer") {
    return f.four_state && f.width == 32u && f.is_signed;
  }
  return false;
}

Result<ConstValue> EvalStructFieldPatternValue(
    const Expr& val_expr, const ResolvedStructField& field, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs, SourceLoc loc) {
  if (const auto* nested = std::get_if<AssignPatternExpr>(&val_expr.node);
      nested != nullptr &&
      (!field.sub_fields.empty() || field.packed_elem_width > 0u || !field.packed_dims.empty())) {
    const ResolvedType sub_rt = StructFieldToType(field);
    return EvalElabAssignPattern(*nested, &sub_rt, env, pkg_envs, loc);
  }
  return EvalElabConst(val_expr, env, pkg_envs, field.width, std::nullopt);
}

Result<ConstValue> EvalPatternForStruct(
    const AssignPatternExpr& pat, const ResolvedType& rt, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs, SourceLoc loc) {
  Logic4 out = Logic4::Zero(rt.width, rt.is_signed);

  // 1. Apply explicit `default:` item first if present, evaluating per-field in each field's
  //    width context (IEEE 1800-2023 §10.9.2, §11.8.2: LHS supplies width only, never RHS
  //    signedness) so unsized fills (`'1`, `'0`, `'x`, `'z`) and nested patterns expand properly.
  for (const PatternItem& item : pat.items) {
    if (item.key.has_value() && *item.key == "default" && item.value != nullptr) {
      for (const ResolvedStructField& f : rt.struct_fields) {
        SV_ASSIGN_OR_RETURN(ConstValue dv,
                            EvalStructFieldPatternValue(*item.value, f, env, pkg_envs, loc));
        PackConstValueToBits(out, dv, f.lsb_offset, f.width, f.is_signed);
      }
      break;
    }
  }

  // 2. Apply type-keyed items (e.g. `int: '1`, `my_t: '1`) before member-name overrides.
  for (const PatternItem& item : pat.items) {
    if (item.value == nullptr || !item.key.has_value() || *item.key == "default") {
      continue;
    }
    const bool matches_member = std::ranges::any_of(
        rt.struct_fields, [&](const ResolvedStructField& f) { return f.name == *item.key; });
    if (matches_member || !IsPatternTypeKey(item, &rt, env)) {
      continue;
    }
    for (const ResolvedStructField& f : rt.struct_fields) {
      if (!StructFieldMatchesTypeKey(f, *item.key, env)) {
        continue;
      }
      SV_ASSIGN_OR_RETURN(ConstValue fv,
                          EvalStructFieldPatternValue(*item.value, f, env, pkg_envs, loc));
      PackConstValueToBits(out, fv, f.lsb_offset, f.width, f.is_signed);
    }
  }

  // 3. Apply positional, replicated, and member-name keyed items (highest precedence).
  size_t pos_idx = 0;
  for (const PatternItem& item : pat.items) {
    if (item.value == nullptr) {
      continue;
    }
    if (item.key.has_value() && *item.key == "default") {
      continue;
    }
    if (!item.key.has_value() && item.is_replication) {
      if (const auto* rep = std::get_if<ReplicateExpr>(&item.value->node);
          rep != nullptr && rep->count != nullptr) {
        SV_ASSIGN_OR_RETURN(const int64_t cnt, EvalElabConstI64(*rep->count, env, pkg_envs));
        for (int64_t r = 0; r < cnt; ++r) {
          for (const ExprPtr& el : rep->elements) {
            if (el == nullptr || pos_idx >= rt.struct_fields.size()) {
              break;
            }
            const ResolvedStructField& field = rt.struct_fields[pos_idx++];
            SV_ASSIGN_OR_RETURN(ConstValue fv,
                                EvalStructFieldPatternValue(*el, field, env, pkg_envs, loc));
            PackConstValueToBits(out, fv, field.lsb_offset, field.width, field.is_signed);
          }
        }
        continue;
      }
    }
    const ResolvedStructField* field = nullptr;
    if (item.key.has_value()) {
      const std::string& key_name = item.key.value();
      for (const ResolvedStructField& f : rt.struct_fields) {
        if (f.name == key_name) {
          field = &f;
          break;
        }
      }
    } else if (pos_idx < rt.struct_fields.size()) {
      field = &rt.struct_fields[pos_idx++];
    }
    if (field == nullptr) {
      continue;
    }
    SV_ASSIGN_OR_RETURN(ConstValue fv,
                        EvalStructFieldPatternValue(*item.value, *field, env, pkg_envs, loc));
    PackConstValueToBits(out, fv, field->lsb_offset, field->width, field->is_signed);
  }
  return ConstValue{std::move(out)};
}

enum class FlowKind : uint8_t { kNormal, kReturn, kBreak, kContinue };

struct ConstExecState {
  ElabScopeEnv env;
  const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs;
  ConstEvalBudget* budget = nullptr;
  FlowKind flow = FlowKind::kNormal;
  std::optional<ResolvedType> ret_type;
  std::optional<AggregateConstValue> ret_val;
};

const ResolvedType* FindAggregateRootType(const Expr& lhs, const ElabScopeEnv& env) noexcept {
  const Expr* cur = &lhs;
  while (cur != nullptr) {
    if (const auto* id = std::get_if<IdentExpr>(&cur->node); id != nullptr) {
      return env.FindParamType(id->name);
    }
    if (const auto* mem = std::get_if<MemberExpr>(&cur->node); mem != nullptr) {
      cur = mem->base.get();
    } else if (const auto* idx = std::get_if<IndexExpr>(&cur->node); idx != nullptr) {
      cur = idx->base.get();
    } else {
      break;
    }
  }
  return nullptr;
}

Status ExecConstStmt(const Stmt& stmt, ConstExecState& st);

Result<int64_t> EvalConstCondI64(const Expr& e, ConstExecState& st) {
  SV_ASSIGN_OR_RETURN(ConstValue cv,
                      EvalElabConst(e, st.env, st.pkg_envs, std::nullopt, std::nullopt, &st.env));
  if (const auto* lv = std::get_if<Logic4>(&cv); lv != nullptr) {
    const auto wide = lv->Resize(64, lv->IsSigned()).ToU64();
    if (!wide.has_value()) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "constant expression contains X/Z", e.loc));
    }
    return static_cast<int64_t>(*wide);
  }
  if (const auto* dv = std::get_if<double>(&cv); dv != nullptr) {
    return *dv != 0.0 ? 1 : 0;
  }
  return std::unexpected(
      Error::Make(ErrorCode::kElaboration, "expected integer constant condition", e.loc));
}

bool MatchConstCasePattern(CaseKind kind, const ConstValue& sel, const ConstValue& pat) {
  if (const auto* ss = std::get_if<std::string>(&sel); ss != nullptr) {
    if (const auto* ps = std::get_if<std::string>(&pat); ps != nullptr) {
      return *ss == *ps;
    }
  }
  if (std::holds_alternative<double>(sel) || std::holds_alternative<double>(pat)) {
    const auto sd = ConstValueToDoubleElab(sel);
    const auto pd = ConstValueToDoubleElab(pat);
    return sd.has_value() && pd.has_value() && (*sd == *pd);
  }
  std::optional<Logic4> slv_opt;
  if (const auto* slv = std::get_if<Logic4>(&sel); slv != nullptr) {
    slv_opt = *slv;
  } else if (const auto* ss = std::get_if<std::string>(&sel); ss != nullptr) {
    slv_opt = PackStringLiteralToLogic4Elab(*ss);
  }
  std::optional<Logic4> plv_opt;
  if (const auto* plv = std::get_if<Logic4>(&pat); plv != nullptr) {
    plv_opt = *plv;
  } else if (const auto* ps = std::get_if<std::string>(&pat); ps != nullptr) {
    plv_opt = PackStringLiteralToLogic4Elab(*ps);
  }
  if (!slv_opt.has_value() || !plv_opt.has_value()) {
    return false;
  }
  const Logic4& slv = *slv_opt;
  const Logic4& plv = *plv_opt;
  if (kind == CaseKind::kCase) {
    return EvalConstBinaryLogic(BinaryOp::kCaseEq, slv, plv).IsTrue();
  }
  const uint32_t w = std::max(slv.Width(), plv.Width());
  const bool sg = slv.IsSigned() && plv.IsSigned();
  const Logic4 sa = slv.Resize(w, sg);
  const Logic4 sb = plv.Resize(w, sg);
  for (uint32_t i = 0; i < w; ++i) {
    const Bit4 ba = sa.Bit(i);
    const Bit4 bb = sb.Bit(i);
    if (kind == CaseKind::kCasez) {
      if (ba == Bit4::kZ || bb == Bit4::kZ) {
        continue;
      }
    } else if (kind == CaseKind::kCasex) {
      if (ba == Bit4::kX || ba == Bit4::kZ || bb == Bit4::kX || bb == Bit4::kZ) {
        continue;
      }
    }
    if (ba != bb) {
      return false;
    }
  }
  return true;
}

Result<int64_t> ApplyCompoundI64(BinaryOp op, int64_t a, int64_t b) {
  switch (op) {
    case BinaryOp::kAdd:
      return a + b;
    case BinaryOp::kSub:
      return a - b;
    case BinaryOp::kMul:
      return a * b;
    case BinaryOp::kDiv:
      return b != 0 ? (a / b) : 0;
    case BinaryOp::kMod:
      return b != 0 ? (a % b) : 0;
    case BinaryOp::kBitAnd:
      return static_cast<int64_t>(static_cast<uint64_t>(a) & static_cast<uint64_t>(b));
    case BinaryOp::kBitOr:
      return static_cast<int64_t>(static_cast<uint64_t>(a) | static_cast<uint64_t>(b));
    case BinaryOp::kBitXor:
      return static_cast<int64_t>(static_cast<uint64_t>(a) ^ static_cast<uint64_t>(b));
    case BinaryOp::kShl:
    case BinaryOp::kAShl:
      return static_cast<int64_t>(static_cast<uint64_t>(a) << (static_cast<uint64_t>(b) & 63u));
    case BinaryOp::kShr:
      return static_cast<int64_t>(static_cast<uint64_t>(a) >> (static_cast<uint64_t>(b) & 63u));
    default:
      return b;
  }
}

Status InitConstLocalVar(const VarDecl& lv, ConstExecState& st) {
  ResolvedType rt;
  bool has_rt = false;
  if (auto r = ResolveDataTypeElab(lv.type, st.env, st.pkg_envs); r.has_value()) {
    rt = std::move(*r);
    has_rt = true;
  }
  std::vector<ResolvedUnpackedDim> udims;
  if (!lv.unpacked_dims.empty()) {
    SV_ASSIGN_OR_RETURN(udims, ResolveUnpackedDimsElab(lv.unpacked_dims, st.env, st.pkg_envs));
  }
  if (has_rt && !rt.unpacked_dims.empty()) {
    udims.insert(udims.end(), rt.unpacked_dims.begin(), rt.unpacked_dims.end());
    rt.unpacked_dims.clear();
  }
  const bool is_aggregate =
      !udims.empty() || (has_rt && !rt.is_packed && !rt.struct_fields.empty());

  if (is_aggregate) {
    if (has_rt) {
      st.env.ParamTypes().insert_or_assign(lv.name, rt);
    }
    if (lv.init != nullptr) {
      SV_ASSIGN_OR_RETURN(
          AggregateConstValue iv,
          EvalElabAggregateConst(*lv.init, st.env, st.pkg_envs, has_rt ? &rt : nullptr,
                                 udims.empty() ? nullptr : &udims, &st.env));
      st.env.AggregateParams().insert_or_assign(lv.name, std::move(iv));
    } else {
      st.env.AggregateParams().insert_or_assign(
          lv.name, MakeDefaultAggregateValue(rt, udims, st.env, st.pkg_envs));
    }
    return OkStatus();
  }

  if (has_rt) {
    st.env.ParamTypes().insert_or_assign(lv.name, rt);
  }
  if (lv.init != nullptr) {
    if (const auto* pat = std::get_if<AssignPatternExpr>(&lv.init->node);
        pat != nullptr && has_rt) {
      SV_ASSIGN_OR_RETURN(ConstValue iv,
                          EvalElabAssignPattern(*pat, &rt, st.env, st.pkg_envs, lv.loc));
      st.env.params.insert_or_assign(lv.name, std::move(iv));
      return OkStatus();
    }
    SV_ASSIGN_OR_RETURN(ConstValue iv, EvalElabConst(*lv.init, st.env, st.pkg_envs, std::nullopt,
                                                     std::nullopt, &st.env));
    if (has_rt && rt.is_packed && rt.width > 0u) {
      if (auto* lv_val = std::get_if<Logic4>(&iv); lv_val != nullptr) {
        Logic4 sized = lv_val->Resize(rt.width, lv_val->IsSigned()).Resize(rt.width, rt.is_signed);
        if (!rt.four_state) {
          sized = sized.ToTwoState();
        }
        iv = std::move(sized);
      }
    }
    st.env.params.insert_or_assign(lv.name, std::move(iv));
  } else if (has_rt && rt.kind == BaseTypeKind::kString) {
    st.env.params.insert_or_assign(lv.name, ConstValue{std::string{}});
  } else if (has_rt && rt.kind == BaseTypeKind::kReal) {
    st.env.params.insert_or_assign(lv.name, ConstValue{0.0});
  } else {
    st.env.params.insert_or_assign(lv.name,
                                   Logic4::Zero(has_rt ? std::max<uint32_t>(1u, rt.width) : 32u,
                                                has_rt ? rt.is_signed : true));
  }
  return OkStatus();
}

void PatchPackedBits(Logic4& dst, const Logic4& src, int64_t bit_lsb, uint32_t width,
                     bool oob) noexcept {
  if (oob) {
    return;
  }
  const Logic4 resized = src.Resize(std::max<uint32_t>(1u, width), false);
  for (uint32_t b = 0; b < width; ++b) {
    const int64_t idx = bit_lsb + static_cast<int64_t>(b);
    if (idx >= 0 && std::cmp_less(idx, dst.Width())) {
      dst.SetBit(static_cast<uint32_t>(idx), resized.Bit(b));
    }
  }
}

Status AssignConstLvalue(const Expr& lhs, const Expr& rhs, std::optional<BinaryOp> compound_op,
                         ConstExecState& st, SourceLoc loc) {
  if (const auto* id = std::get_if<IdentExpr>(&lhs.node); id != nullptr) {
    if (compound_op.has_value()) {
      SV_ASSIGN_OR_RETURN(const int64_t cur, EvalConstCondI64(lhs, st));
      SV_ASSIGN_OR_RETURN(const int64_t rhs_i, EvalConstCondI64(rhs, st));
      SV_ASSIGN_OR_RETURN(const int64_t nv, ApplyCompoundI64(*compound_op, cur, rhs_i));
      const ResolvedType* target_rt = st.env.FindParamType(id->name);
      const uint32_t w = (target_rt != nullptr && target_rt->is_packed && target_rt->width > 0u)
                             ? target_rt->width
                             : 64u;
      const bool sg = (target_rt != nullptr && target_rt->is_packed) ? target_rt->is_signed : true;
      Logic4 res = Logic4::FromI64(w, nv, sg);
      if (target_rt != nullptr && !target_rt->four_state) {
        res = res.ToTwoState();
      }
      st.env.params.insert_or_assign(id->name, std::move(res));
      return OkStatus();
    }
    const auto* rare = st.env.RareOrNull();
    const bool existing_agg = rare != nullptr && !rare->aggregate_params.empty() &&
                              rare->aggregate_params.contains(id->name);
    const ResolvedType* target_rt = st.env.FindParamType(id->name);
    if (existing_agg || std::holds_alternative<AssignPatternExpr>(rhs.node)) {
      SV_ASSIGN_OR_RETURN(
          AggregateConstValue rv,
          EvalElabAggregateConst(rhs, st.env, st.pkg_envs, target_rt, nullptr, &st.env));
      if (!rv.IsScalar() || existing_agg) {
        st.env.AggregateParams().insert_or_assign(id->name, std::move(rv));
        return OkStatus();
      }
      rv = CoerceScalarAggregate(std::move(rv), target_rt);
      if (auto sc = ToConstValue(rv); sc.has_value()) {
        st.env.params.insert_or_assign(id->name, std::move(*sc));
        return OkStatus();
      }
    }
    SV_ASSIGN_OR_RETURN(
        AggregateConstValue rv,
        EvalElabAggregateConst(rhs, st.env, st.pkg_envs, target_rt, nullptr, &st.env));
    if (!rv.IsScalar()) {
      st.env.AggregateParams().insert_or_assign(id->name, std::move(rv));
      return OkStatus();
    }
    rv = CoerceScalarAggregate(std::move(rv), target_rt);
    if (auto sc = ToConstValue(rv); sc.has_value()) {
      st.env.params.insert_or_assign(id->name, std::move(*sc));
      return OkStatus();
    }
    return OkStatus();
  }

  // Packed vector / multi-dim packed array / packed struct slice lvalue (`ret[i] = v`,
  // `ret[i][j] = v`, `ret[7:0] = v`, `s.f = v`, `arr[i].f = v`).
  if (std::holds_alternative<MemberExpr>(lhs.node) || std::holds_alternative<IndexExpr>(lhs.node) ||
      std::holds_alternative<SliceExpr>(lhs.node)) {
    if (auto pslice =
            TryResolvePackedSlice(lhs, st.env, st.pkg_envs, /*require_value=*/true, &st.env);
        pslice.has_value() && pslice->root_pkg.empty()) {
      if (const auto pit = st.env.params.find(pslice->root_name); pit != st.env.params.end()) {
        if (auto* dst_lv = std::get_if<Logic4>(&pit->second); dst_lv != nullptr) {
          Logic4 rhs_lv;
          if (compound_op.has_value()) {
            SV_ASSIGN_OR_RETURN(const int64_t cur, EvalConstCondI64(lhs, st));
            SV_ASSIGN_OR_RETURN(const int64_t rhs_i, EvalConstCondI64(rhs, st));
            SV_ASSIGN_OR_RETURN(const int64_t nv, ApplyCompoundI64(*compound_op, cur, rhs_i));
            rhs_lv = Logic4::FromI64(pslice->width, nv, pslice->is_signed);
          } else {
            SV_ASSIGN_OR_RETURN(AggregateConstValue rv,
                                EvalElabAggregateConst(rhs, st.env, st.pkg_envs, &pslice->sub_type,
                                                       nullptr, &st.env));
            const auto* rlv = rv.AsLogic();
            if (rlv == nullptr) {
              return std::unexpected(Error::Make(
                  ErrorCode::kElaboration,
                  "expected integral right-hand side for packed slice assignment", loc));
            }
            rhs_lv = *rlv;
          }
          const ResolvedType* root_rt = st.env.FindParamType(pslice->root_name);
          if (!pslice->sub_type.four_state || (root_rt != nullptr && !root_rt->four_state)) {
            rhs_lv = rhs_lv.ToTwoState();
          }
          PatchPackedBits(*dst_lv, rhs_lv, pslice->bit_lsb, pslice->width, pslice->oob);
          return OkStatus();
        }
      }
    }
  }

  // Chained aggregate lvalues: `s.f = v`, `s.a.b = v`, `m[i][j] = v`, `arr[i].f += v`, `map[k] =
  // v`.
  if (std::holds_alternative<MemberExpr>(lhs.node) || std::holds_alternative<IndexExpr>(lhs.node)) {
    SV_ASSIGN_OR_RETURN(AggregateConstValue * slot,
                        ResolveAggregateLvalueElab(lhs, st.env, st.pkg_envs));
    std::optional<ResolvedType> slot_rt;
    if (FindAggregateRootType(lhs, st.env) != nullptr) {
      const InferredExprTypeElab inf = InferExprTypeWithUnpackedElab(lhs, st.env, st.pkg_envs);
      if (inf.unpacked_dims.empty() && inf.type.is_packed && inf.type.width > 0u) {
        slot_rt = inf.type;
      }
    }
    if (compound_op.has_value()) {
      int64_t cur = 0;
      uint32_t w = 64u;
      bool sg = true;
      bool four_state = true;
      if (const auto* lv = slot->AsLogic(); lv != nullptr) {
        w = lv->Width();
        sg = lv->IsSigned();
        if (lv->IsKnown()) {
          cur = static_cast<int64_t>(lv->Resize(64, lv->IsSigned()).ToU64().value_or(0));
        }
      }
      if (slot_rt.has_value()) {
        w = slot_rt->width;
        sg = slot_rt->is_signed;
        four_state = slot_rt->four_state;
      }
      SV_ASSIGN_OR_RETURN(const int64_t rhs_i, EvalConstCondI64(rhs, st));
      SV_ASSIGN_OR_RETURN(const int64_t nv, ApplyCompoundI64(*compound_op, cur, rhs_i));
      Logic4 res = Logic4::FromI64(w, nv, sg);
      if (!four_state) {
        res = res.ToTwoState();
      }
      *slot = AggregateConstValue::MakeLogic(std::move(res));
      return OkStatus();
    }
    SV_ASSIGN_OR_RETURN(
        AggregateConstValue rv,
        EvalElabAggregateConst(rhs, st.env, st.pkg_envs,
                               slot_rt.has_value() ? &(*slot_rt) : nullptr, nullptr, &st.env));
    if (slot_rt.has_value() && rv.IsScalar()) {
      rv = CoerceScalarAggregate(std::move(rv), &(*slot_rt));
    }
    *slot = std::move(rv);
    return OkStatus();
  }

  return std::unexpected(
      Error::Make(ErrorCode::kElaboration, "unsupported lvalue in constant function", loc));
}

Status ExecConstStmt(const Stmt& stmt, ConstExecState& st) {
  if (st.flow != FlowKind::kNormal) {
    return OkStatus();
  }
  if (st.budget != nullptr) {
    if (st.budget->steps >= st.budget->max_steps) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "constant function exceeded step limit", stmt.loc));
    }
    ++st.budget->steps;
  }
  return std::visit(
      [&](const auto& node) -> Status {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, EmptyStmt>) {
          return OkStatus();
        } else if constexpr (std::is_same_v<T, BlockStmt>) {
          for (const VarDecl& lv : node.local_vars) {
            SV_RETURN_IF_ERROR(InitConstLocalVar(lv, st));
          }
          for (const StmtPtr& sub : node.stmts) {
            if (sub != nullptr) {
              SV_RETURN_IF_ERROR(ExecConstStmt(*sub, st));
              if (st.flow != FlowKind::kNormal) {
                break;
              }
            }
          }
          return OkStatus();
        } else if constexpr (std::is_same_v<T, AssignStmt>) {
          if (node.lhs == nullptr || node.rhs == nullptr) {
            return OkStatus();
          }
          return AssignConstLvalue(*node.lhs, *node.rhs, node.compound_op, st, stmt.loc);
        } else if constexpr (std::is_same_v<T, ExprStmt>) {
          if (node.expr == nullptr) {
            return OkStatus();
          }
          if (const auto* ae = std::get_if<AssignExpr>(&node.expr->node);
              ae != nullptr && ae->lhs != nullptr && ae->rhs != nullptr) {
            return AssignConstLvalue(*ae->lhs, *ae->rhs, ae->compound_op, st, stmt.loc);
          }
          if (const auto* u = std::get_if<UnaryExpr>(&node.expr->node); u != nullptr) {
            if (u->operand != nullptr &&
                (u->op == UnaryOp::kPreInc || u->op == UnaryOp::kPostInc ||
                 u->op == UnaryOp::kPreDec || u->op == UnaryOp::kPostDec)) {
              SV_ASSIGN_OR_RETURN(
                  Logic4 ignored_val,
                  EvalConstIncDecElab(u->op, *u->operand, st.env, st.pkg_envs, stmt.loc));
              (void)ignored_val;
              return OkStatus();
            }
          }
          if (const auto* call = std::get_if<CallExpr>(&node.expr->node);
              call != nullptr && call->callee != nullptr) {
            if (const auto* cid = std::get_if<IdentExpr>(&call->callee->node); cid != nullptr) {
              if (cid->name == "$fatal" || cid->name == "$error") {
                return std::unexpected(
                    Error::Make(ErrorCode::kElaboration,
                                sv::Format("constant function invoked {}", cid->name), stmt.loc));
              }
              if (!cid->name.empty() && cid->name[0] == '$') {
                return OkStatus();
              }
            }
          }
          auto ignored =
              EvalElabAggregateConst(*node.expr, st.env, st.pkg_envs, nullptr, nullptr, &st.env);
          if (!ignored.has_value()) {
            return std::unexpected(std::move(ignored).error());
          }
          return OkStatus();
        } else if constexpr (std::is_same_v<T, IfStmt>) {
          SV_ASSIGN_OR_RETURN(const int64_t c, EvalConstCondI64(*node.cond, st));
          if (c != 0) {
            if (node.then_branch != nullptr) {
              SV_RETURN_IF_ERROR(ExecConstStmt(*node.then_branch, st));
            }
          } else if (node.else_branch != nullptr) {
            SV_RETURN_IF_ERROR(ExecConstStmt(*node.else_branch, st));
          }
          return OkStatus();
        } else if constexpr (std::is_same_v<T, CaseStmt>) {
          if (node.kind == CaseKind::kCaseInside) {
            SV_ASSIGN_OR_RETURN(ConstValue sel, EvalElabConst(*node.selector, st.env, st.pkg_envs,
                                                              std::nullopt, std::nullopt, &st.env));
            const CaseItem* def_item = nullptr;
            for (const CaseItem& ci : node.items) {
              if (ci.is_default) {
                def_item = &ci;
                continue;
              }
              for (const ExprPtr& pat : ci.patterns) {
                if (pat == nullptr) {
                  continue;
                }
                SV_ASSIGN_OR_RETURN(
                    Logic4 m, EvalElabInsideItem(sel, *pat, st.env, st.pkg_envs, pat->loc, &st.env,
                                                 node.selector.get()));
                if (m.IsTrue()) {
                  if (ci.body != nullptr) {
                    return ExecConstStmt(*ci.body, st);
                  }
                  return OkStatus();
                }
              }
            }
            if (def_item != nullptr && def_item->body != nullptr) {
              return ExecConstStmt(*def_item->body, st);
            }
            return OkStatus();
          }

          // IEEE 1800-2023 §12.5: determine one common width and signedness across the case
          // selector and ALL non-default case item expressions.
          const ConstTypeInfo sel_ti = InferConstType(*node.selector, st.env, st.pkg_envs);
          uint32_t common_w = sel_ti.width;
          bool all_signed = sel_ti.is_signed;
          for (const CaseItem& ci : node.items) {
            if (ci.is_default) {
              continue;
            }
            for (const ExprPtr& pat : ci.patterns) {
              if (pat == nullptr) {
                continue;
              }
              const ConstTypeInfo pti = InferConstType(*pat, st.env, st.pkg_envs);
              common_w = std::max(common_w, pti.width);
              all_signed = all_signed && pti.is_signed;
            }
          }

          SV_ASSIGN_OR_RETURN(ConstValue sel, EvalElabConst(*node.selector, st.env, st.pkg_envs,
                                                            common_w, all_signed, &st.env));
          const bool sel_is_real = std::holds_alternative<double>(sel);
          if (auto* slv = std::get_if<Logic4>(&sel); slv != nullptr) {
            const uint32_t eff_w = std::max(common_w, slv->Width());
            *slv = slv->Resize(eff_w, all_signed);
          }
          const CaseItem* def_item = nullptr;
          for (const CaseItem& ci : node.items) {
            if (ci.is_default) {
              def_item = &ci;
              continue;
            }
            for (const ExprPtr& pat : ci.patterns) {
              if (pat == nullptr) {
                continue;
              }
              SV_ASSIGN_OR_RETURN(ConstValue pv,
                                  sel_is_real ? EvalElabConst(*pat, st.env, st.pkg_envs,
                                                              std::nullopt, std::nullopt, &st.env)
                                              : EvalElabConst(*pat, st.env, st.pkg_envs, common_w,
                                                              all_signed, &st.env));
              if (!sel_is_real) {
                if (auto* plv = std::get_if<Logic4>(&pv); plv != nullptr) {
                  const uint32_t eff_w = std::max(common_w, plv->Width());
                  *plv = plv->Resize(eff_w, all_signed);
                }
              }
              if (MatchConstCasePattern(node.kind, sel, pv)) {
                if (ci.body != nullptr) {
                  return ExecConstStmt(*ci.body, st);
                }
                return OkStatus();
              }
            }
          }
          if (def_item != nullptr && def_item->body != nullptr) {
            return ExecConstStmt(*def_item->body, st);
          }
          return OkStatus();
        } else if constexpr (std::is_same_v<T, WhileStmt>) {
          while (true) {
            if (!node.is_do_while) {
              SV_ASSIGN_OR_RETURN(const int64_t c, EvalConstCondI64(*node.cond, st));
              if (c == 0) {
                break;
              }
            }
            if (node.body != nullptr) {
              SV_RETURN_IF_ERROR(ExecConstStmt(*node.body, st));
            }
            if (st.flow == FlowKind::kReturn) {
              break;
            }
            if (st.flow == FlowKind::kBreak) {
              st.flow = FlowKind::kNormal;
              break;
            }
            if (st.flow == FlowKind::kContinue) {
              st.flow = FlowKind::kNormal;
            }
            if (node.is_do_while) {
              SV_ASSIGN_OR_RETURN(const int64_t c, EvalConstCondI64(*node.cond, st));
              if (c == 0) {
                break;
              }
            }
          }
          return OkStatus();
        } else if constexpr (std::is_same_v<T, ForStmt>) {
          for (const VarDecl& iv : node.init_vars) {
            SV_RETURN_IF_ERROR(InitConstLocalVar(iv, st));
          }
          for (const StmtPtr& is : node.init_stmts) {
            if (is != nullptr) {
              SV_RETURN_IF_ERROR(ExecConstStmt(*is, st));
            }
          }
          while (true) {
            if (node.cond != nullptr) {
              SV_ASSIGN_OR_RETURN(const int64_t c, EvalConstCondI64(*node.cond, st));
              if (c == 0) {
                break;
              }
            }
            if (node.body != nullptr) {
              SV_RETURN_IF_ERROR(ExecConstStmt(*node.body, st));
            }
            if (st.flow == FlowKind::kReturn) {
              break;
            }
            if (st.flow == FlowKind::kBreak) {
              st.flow = FlowKind::kNormal;
              break;
            }
            if (st.flow == FlowKind::kContinue) {
              st.flow = FlowKind::kNormal;
            }
            for (const StmtPtr& ss : node.step_stmts) {
              if (ss != nullptr) {
                SV_RETURN_IF_ERROR(ExecConstStmt(*ss, st));
              }
            }
          }
          return OkStatus();
        } else if constexpr (std::is_same_v<T, ForeachStmt>) {
          if (node.array_expr != nullptr) {
            if (auto agg_res = EvalElabAggregateConst(*node.array_expr, st.env, st.pkg_envs,
                                                      nullptr, nullptr, &st.env);
                agg_res.has_value()) {
              if (const auto* assoc = agg_res->AsAssoc();
                  assoc != nullptr && !node.loop_vars.empty()) {
                const std::string& lvar = node.loop_vars[0];
                for (const auto& [k, _] : assoc->entries) {
                  if (!lvar.empty()) {
                    if (assoc->key_type == "string") {
                      st.env.params.insert_or_assign(lvar, ConstValue{k});
                    } else {
                      int64_t iv = 0;
                      if (TryParseIntKey(k, iv)) {
                        st.env.params.insert_or_assign(lvar, Logic4::FromI64(32, iv, true));
                      } else {
                        st.env.params.insert_or_assign(lvar, ConstValue{k});
                      }
                    }
                  }
                  if (node.body != nullptr) {
                    SV_RETURN_IF_ERROR(ExecConstStmt(*node.body, st));
                  }
                  if (st.flow == FlowKind::kReturn) {
                    break;
                  }
                  if (st.flow == FlowKind::kBreak) {
                    st.flow = FlowKind::kNormal;
                    break;
                  }
                  if (st.flow == FlowKind::kContinue) {
                    st.flow = FlowKind::kNormal;
                  }
                }
                return OkStatus();
              }
              if (agg_res->IsArray()) {
                std::vector<std::pair<int64_t, int64_t>> adims;
                const AggregateConstValue* cur = &(*agg_res);
                bool empty_dim = false;
                while (const auto* arr = cur->AsArray()) {
                  if (arr->elements.empty()) {
                    empty_dim = true;
                    break;
                  }
                  adims.emplace_back(arr->left_bound, arr->EffectiveRightBound());
                  cur = &arr->elements.front();
                }
                if (empty_dim) {
                  return OkStatus();
                }
                auto run_adim = [&](const auto& self, size_t d) -> Status {
                  if (d >= node.loop_vars.size()) {
                    if (node.body != nullptr) {
                      return ExecConstStmt(*node.body, st);
                    }
                    return OkStatus();
                  }
                  const std::string& lvar = node.loop_vars[d];
                  if (lvar.empty()) {
                    return self(self, d + 1u);
                  }
                  if (d >= adims.size()) {
                    return OkStatus();
                  }
                  const int64_t left = adims[d].first;
                  const int64_t right = adims[d].second;
                  const int64_t step = (left <= right) ? 1 : -1;
                  for (int64_t v = left;; v += step) {
                    st.env.params.insert_or_assign(lvar, Logic4::FromI64(32, v, true));
                    SV_RETURN_IF_ERROR(self(self, d + 1u));
                    if (st.flow == FlowKind::kReturn) {
                      break;
                    }
                    if (st.flow == FlowKind::kBreak) {
                      st.flow = FlowKind::kNormal;
                      break;
                    }
                    if (st.flow == FlowKind::kContinue) {
                      st.flow = FlowKind::kNormal;
                    }
                    if (v == right) {
                      break;
                    }
                  }
                  return OkStatus();
                };
                return run_adim(run_adim, 0u);
              }
            }
          }

          std::vector<std::pair<int64_t, int64_t>> dims;
          if (node.array_expr != nullptr) {
            if (const auto* id = std::get_if<IdentExpr>(&node.array_expr->node); id != nullptr) {
              const ElabScopeEnv* lookup = &st.env;
              if (!id->package_scope.empty()) {
                if (const auto pit = st.pkg_envs.find(id->package_scope);
                    pit != st.pkg_envs.end()) {
                  lookup = &pit->second;
                }
              }
              if (const std::vector<ConstValue>* av = lookup->FindArrayParam(id->name);
                  av != nullptr && !av->empty()) {
                dims.emplace_back(0, static_cast<int64_t>(av->size()) - 1);
              }
              if (const ResolvedType* ptv = lookup->FindParamType(id->name); ptv != nullptr) {
                for (const auto& [hi, lo] : ptv->packed_dims) {
                  dims.emplace_back(hi, lo);
                }
                if (ptv->packed_dims.empty() && dims.empty() && ptv->width > 1u) {
                  dims.emplace_back(ptv->msb, ptv->lsb);
                }
              } else if (dims.empty()) {
                if (const ConstValue* pv = lookup->FindParam(id->name); pv != nullptr) {
                  if (const auto* lv = std::get_if<Logic4>(pv); lv != nullptr && lv->Width() > 0u) {
                    dims.emplace_back(static_cast<int64_t>(lv->Width()) - 1, 0);
                  }
                }
              }
            }
          }
          auto run_dim = [&](const auto& self, size_t d) -> Status {
            if (d >= node.loop_vars.size()) {
              if (node.body != nullptr) {
                return ExecConstStmt(*node.body, st);
              }
              return OkStatus();
            }
            const std::string& lvar = node.loop_vars[d];
            if (lvar.empty()) {
              // IEEE §12.7.3: omitted loop variable performs no iteration for this dimension,
              // passing straight through to inner dimensions.
              return self(self, d + 1u);
            }
            if (d >= dims.size()) {
              return OkStatus();
            }
            const int64_t left = dims[d].first;
            const int64_t right = dims[d].second;
            const int64_t step = (left <= right) ? 1 : -1;
            for (int64_t v = left;; v += step) {
              st.env.params.insert_or_assign(lvar, Logic4::FromI64(32, v, true));
              SV_RETURN_IF_ERROR(self(self, d + 1u));
              if (st.flow == FlowKind::kReturn) {
                break;
              }
              if (st.flow == FlowKind::kBreak) {
                st.flow = FlowKind::kNormal;
                break;
              }
              if (st.flow == FlowKind::kContinue) {
                st.flow = FlowKind::kNormal;
              }
              if (v == right) {
                break;
              }
            }
            return OkStatus();
          };
          return run_dim(run_dim, 0u);
        } else if constexpr (std::is_same_v<T, RepeatStmt>) {
          SV_ASSIGN_OR_RETURN(const int64_t cnt, EvalConstCondI64(*node.count, st));
          for (int64_t i = 0; i < cnt; ++i) {
            if (node.body != nullptr) {
              SV_RETURN_IF_ERROR(ExecConstStmt(*node.body, st));
            }
            if (st.flow == FlowKind::kReturn) {
              break;
            }
            if (st.flow == FlowKind::kBreak) {
              st.flow = FlowKind::kNormal;
              break;
            }
            if (st.flow == FlowKind::kContinue) {
              st.flow = FlowKind::kNormal;
            }
          }
          return OkStatus();
        } else if constexpr (std::is_same_v<T, ReturnStmt>) {
          if (node.value != nullptr) {
            const ResolvedType* rtp = st.ret_type.has_value() ? &(*st.ret_type) : nullptr;
            SV_ASSIGN_OR_RETURN(
                AggregateConstValue rv,
                EvalElabAggregateConst(*node.value, st.env, st.pkg_envs, rtp, nullptr, &st.env));
            if (rv.IsScalar()) {
              rv = CoerceScalarAggregate(std::move(rv), rtp);
            }
            st.ret_val = std::move(rv);
          }
          st.flow = FlowKind::kReturn;
          return OkStatus();
        } else if constexpr (std::is_same_v<T, BreakStmt>) {
          st.flow = FlowKind::kBreak;
          return OkStatus();
        } else if constexpr (std::is_same_v<T, ContinueStmt>) {
          st.flow = FlowKind::kContinue;
          return OkStatus();
        } else {
          return std::unexpected(Error::Make(
              ErrorCode::kElaboration, "unsupported statement in constant function", stmt.loc));
        }
      },
      stmt.node);
}

}  // namespace

Result<Logic4> EvalConstIncDecElab(UnaryOp op, const Expr& operand, ElabScopeEnv& mut_env,
                                   const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
                                   SourceLoc loc) {
  const bool is_inc = (op == UnaryOp::kPreInc || op == UnaryOp::kPostInc);
  const bool is_pre = (op == UnaryOp::kPreInc || op == UnaryOp::kPreDec);
  auto step_logic = [is_inc](const Logic4& cur, uint32_t w, bool sg, bool four_state) -> Logic4 {
    const uint32_t eff_w = std::max<uint32_t>(1u, w);
    const Logic4 base = cur.Resize(eff_w, cur.IsSigned()).Resize(eff_w, sg);
    const Logic4 one = Logic4::FromU64(eff_w, 1u, sg);
    Logic4 next = is_inc ? base.Add(one) : base.Sub(one);
    if (!four_state) {
      next = next.ToTwoState();
    }
    return next;
  };

  if (const auto* id = std::get_if<IdentExpr>(&operand.node); id != nullptr) {
    if (!id->package_scope.empty() || !mut_env.params.contains(id->name)) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration,
          sv::Format("cannot increment/decrement non-mutable identifier '{}'", id->name), loc));
    }
    const ResolvedType* target_rt = mut_env.FindParamType(id->name);
    SV_ASSIGN_OR_RETURN(ConstValue cur_cv, EvalElabConst(operand, mut_env, pkg_envs, std::nullopt,
                                                         std::nullopt, &mut_env));
    const auto* cur_lv = std::get_if<Logic4>(&cur_cv);
    if (cur_lv == nullptr) {
      return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                         "increment/decrement requires integral operand", loc));
    }
    const uint32_t w = (target_rt != nullptr && target_rt->is_packed && target_rt->width > 0u)
                           ? target_rt->width
                           : cur_lv->Width();
    const bool sg =
        (target_rt != nullptr && target_rt->is_packed) ? target_rt->is_signed : cur_lv->IsSigned();
    const bool four_state = (target_rt != nullptr) ? target_rt->four_state : true;
    const uint32_t eff_w = std::max<uint32_t>(1u, w);
    Logic4 old_val = cur_lv->Resize(eff_w, cur_lv->IsSigned()).Resize(eff_w, sg);
    if (!four_state) {
      old_val = old_val.ToTwoState();
    }
    Logic4 next_val = step_logic(old_val, eff_w, sg, four_state);
    mut_env.params.insert_or_assign(id->name, next_val);
    return is_pre ? next_val : old_val;
  }

  if (std::holds_alternative<MemberExpr>(operand.node) ||
      std::holds_alternative<IndexExpr>(operand.node) ||
      std::holds_alternative<SliceExpr>(operand.node)) {
    if (auto pslice =
            TryResolvePackedSlice(operand, mut_env, pkg_envs, /*require_value=*/true, &mut_env);
        pslice.has_value() && pslice->root_pkg.empty()) {
      if (const auto pit = mut_env.params.find(pslice->root_name); pit != mut_env.params.end()) {
        if (auto* dst_lv = std::get_if<Logic4>(&pit->second); dst_lv != nullptr) {
          const ResolvedType* root_rt = mut_env.FindParamType(pslice->root_name);
          const bool four_state =
              pslice->sub_type.four_state && (root_rt == nullptr || root_rt->four_state);
          const uint32_t eff_w = std::max<uint32_t>(1u, pslice->width);
          Logic4 old_val =
              (pslice->oob || pslice->bit_lsb < 0)
                  ? Logic4::AllX(eff_w, pslice->is_signed)
                  : ExtractBitsAt(*dst_lv, static_cast<uint32_t>(pslice->bit_lsb), eff_w)
                        .Resize(eff_w, pslice->is_signed);
          if (!four_state) {
            old_val = old_val.ToTwoState();
          }
          Logic4 next_val = step_logic(old_val, eff_w, pslice->is_signed, four_state);
          PatchPackedBits(*dst_lv, next_val, pslice->bit_lsb, eff_w, pslice->oob);
          return is_pre ? next_val : old_val;
        }
      }
    }
  }

  if (std::holds_alternative<MemberExpr>(operand.node) ||
      std::holds_alternative<IndexExpr>(operand.node)) {
    SV_ASSIGN_OR_RETURN(AggregateConstValue * slot,
                        ResolveAggregateLvalueElab(operand, mut_env, pkg_envs));
    const auto* cur_lv = slot->AsLogic();
    if (cur_lv == nullptr) {
      return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                         "increment/decrement requires integral operand", loc));
    }
    uint32_t w = cur_lv->Width();
    bool sg = cur_lv->IsSigned();
    bool four_state = true;
    if (FindAggregateRootType(operand, mut_env) != nullptr) {
      const InferredExprTypeElab inf = InferExprTypeWithUnpackedElab(operand, mut_env, pkg_envs);
      if (inf.unpacked_dims.empty() && inf.type.is_packed && inf.type.width > 0u) {
        w = inf.type.width;
        sg = inf.type.is_signed;
        four_state = inf.type.four_state;
      }
    }
    const uint32_t eff_w = std::max<uint32_t>(1u, w);
    Logic4 old_val = cur_lv->Resize(eff_w, cur_lv->IsSigned()).Resize(eff_w, sg);
    if (!four_state) {
      old_val = old_val.ToTwoState();
    }
    Logic4 next_val = step_logic(old_val, eff_w, sg, four_state);
    *slot = AggregateConstValue::MakeLogic(next_val);
    return is_pre ? next_val : old_val;
  }

  return std::unexpected(
      Error::Make(ErrorCode::kElaboration,
                  "unsupported operand for increment/decrement in constant function", loc));
}

Result<AggregateConstValue> EvalElabConstFuncCallAggregate(
    const CallExpr& call, const IdentExpr& callee_id, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs, SourceLoc loc, uint32_t depth,
    ElabScopeEnv* mut_env) {
  ConstEvalBudget local_budget{
      .depth = depth,
      .max_depth = env.FindMaxConstFuncDepth(),
      .steps = 0,
      .max_steps = env.FindMaxConstFuncSteps(),
  };
  ConstEvalBudget* budget = env.FindConstEvalBudget();
  if (budget == nullptr) {
    budget = &local_budget;
  }
  if (budget->depth >= budget->max_depth) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "constant function recursion depth exceeded", loc));
  }
  struct DepthGuard {
    uint32_t& d;
    explicit DepthGuard(uint32_t& depth_ref) noexcept : d(depth_ref) { ++d; }
    ~DepthGuard() noexcept { --d; }
    DepthGuard(const DepthGuard&) = delete;
    DepthGuard& operator=(const DepthGuard&) = delete;
  } depth_guard(budget->depth);

  const ElabScopeEnv* lookup = &env;
  if (!callee_id.package_scope.empty()) {
    const auto pit = pkg_envs.find(callee_id.package_scope);
    if (pit == pkg_envs.end()) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration,
          sv::Format("unknown package '{}' in constant function call", callee_id.package_scope),
          loc));
    }
    lookup = &pit->second;
  }
  const SubprogramDecl* fn_ptr = lookup->FindFunction(callee_id.name);
  if (fn_ptr == nullptr || fn_ptr->is_task) {
    return std::unexpected(Error::Make(
        ErrorCode::kElaboration,
        sv::Format("unsupported function call '{}' in constant expression", callee_id.name), loc));
  }
  const SubprogramDecl& fn = *fn_ptr;
  ConstExecState st{.env = ElabScopeEnv(lookup), .pkg_envs = pkg_envs, .budget = budget};
  st.env.max_const_func_steps = budget->max_steps;
  st.env.max_const_func_depth = budget->max_depth;
  st.env.const_eval_budget = budget;

  ElabScopeEnv arg_env(&env);
  arg_env.max_const_func_steps = budget->max_steps;
  arg_env.max_const_func_depth = budget->max_depth;
  arg_env.const_eval_budget = budget;

  // Bind formal parameters (positional, named, or default; scalar or aggregate).
  for (size_t i = 0; i < fn.args.size(); ++i) {
    const SubprogramArg& formal = fn.args[i];
    const Expr* arg_expr = nullptr;
    for (size_t j = 0; j < call.args.size(); ++j) {
      if (j < call.arg_names.size() && !call.arg_names[j].empty()) {
        if (call.arg_names[j] == formal.name) {
          arg_expr = call.args[j].get();
          break;
        }
      } else if (j == i) {
        arg_expr = call.args[j].get();
        break;
      }
    }
    bool from_default = false;
    if (arg_expr == nullptr) {
      arg_expr = formal.default_value.get();
      from_default = true;
    }

    ResolvedType formal_rt;
    bool has_formal_rt = false;
    if (auto r = ResolveDataTypeElab(formal.type, st.env, pkg_envs); r.has_value()) {
      formal_rt = std::move(*r);
      has_formal_rt = true;
    }
    std::vector<ResolvedUnpackedDim> formal_udims;
    if (!formal.unpacked_dims.empty()) {
      if (auto ud = ResolveUnpackedDimsElab(formal.unpacked_dims, st.env, pkg_envs);
          ud.has_value()) {
        formal_udims = std::move(*ud);
      }
    }
    if (has_formal_rt && !formal_rt.unpacked_dims.empty()) {
      formal_udims.insert(formal_udims.end(), formal_rt.unpacked_dims.begin(),
                          formal_rt.unpacked_dims.end());
      formal_rt.unpacked_dims.clear();
    }
    if (has_formal_rt) {
      st.env.ParamTypes().insert_or_assign(formal.name, formal_rt);
    }

    if (arg_expr != nullptr) {
      SV_ASSIGN_OR_RETURN(
          AggregateConstValue av,
          EvalElabAggregateConst(*arg_expr, arg_env, pkg_envs, has_formal_rt ? &formal_rt : nullptr,
                                 formal_udims.empty() ? nullptr : &formal_udims,
                                 from_default ? nullptr : mut_env));
      if (!av.IsScalar()) {
        st.env.AggregateParams().insert_or_assign(formal.name, std::move(av));
      } else {
        if (has_formal_rt && formal_rt.is_packed) {
          av = CoerceScalarAggregate(std::move(av), &formal_rt);
        }
        if (auto sc = ToConstValue(av); sc.has_value()) {
          st.env.params.insert_or_assign(formal.name, std::move(*sc));
        }
      }
    } else if (!formal_udims.empty() ||
               (has_formal_rt && !formal_rt.is_packed && !formal_rt.struct_fields.empty())) {
      st.env.AggregateParams().insert_or_assign(
          formal.name, MakeDefaultAggregateValue(formal_rt, formal_udims, st.env, pkg_envs));
    } else if (has_formal_rt && formal_rt.kind == BaseTypeKind::kString) {
      st.env.params.insert_or_assign(formal.name, ConstValue{std::string{}});
    } else if (has_formal_rt && formal_rt.kind == BaseTypeKind::kReal) {
      st.env.params.insert_or_assign(formal.name, ConstValue{0.0});
    } else {
      st.env.params.insert_or_assign(
          formal.name, Logic4::Zero(has_formal_rt ? std::max<uint32_t>(1u, formal_rt.width) : 32u,
                                    has_formal_rt ? formal_rt.is_signed : true));
    }
  }

  // Initialize implicit return variable (`fn.name`) with full resolved type metadata.
  if (auto ret_rt = ResolveDataTypeElab(fn.return_type, st.env, pkg_envs); ret_rt.has_value()) {
    st.ret_type = *ret_rt;
    st.env.ParamTypes().insert_or_assign(fn.name, *ret_rt);
    if (!ret_rt->is_packed && !ret_rt->struct_fields.empty()) {
      st.env.AggregateParams().insert_or_assign(
          fn.name, MakeDefaultAggregateValue(*ret_rt, {}, st.env, pkg_envs));
    } else if (ret_rt->kind == BaseTypeKind::kString) {
      st.env.params.insert_or_assign(fn.name, ConstValue{std::string{}});
    } else if (ret_rt->kind == BaseTypeKind::kReal) {
      st.env.params.insert_or_assign(fn.name, ConstValue{0.0});
    } else {
      st.env.params.insert_or_assign(
          fn.name, Logic4::Zero(std::max<uint32_t>(1u, ret_rt->width), ret_rt->is_signed));
    }
  } else {
    st.env.params.insert_or_assign(fn.name, Logic4::Zero(32, true));
  }

  for (const VarDecl& lv : fn.local_vars) {
    SV_RETURN_IF_ERROR(InitConstLocalVar(lv, st));
  }

  for (const StmtPtr& s : fn.body) {
    if (s != nullptr) {
      SV_RETURN_IF_ERROR(ExecConstStmt(*s, st));
      if (st.flow == FlowKind::kReturn) {
        break;
      }
    }
  }
  if (st.ret_val.has_value()) {
    return std::move(*st.ret_val);
  }
  if (const auto* r = st.env.RareOrNull(); r != nullptr && !r->aggregate_params.empty()) {
    if (const auto agit = r->aggregate_params.find(fn.name); agit != r->aggregate_params.end()) {
      return agit->second;
    }
  }
  if (const auto rit = st.env.params.find(fn.name); rit != st.env.params.end()) {
    return FromConstValue(rit->second);
  }
  return AggregateConstValue::MakeLogic(Logic4::Zero(32, true));
}

Result<ConstValue> EvalElabConstFuncCall(
    const CallExpr& call, const IdentExpr& callee_id, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs, SourceLoc loc, uint32_t depth,
    ElabScopeEnv* mut_env) {
  SV_ASSIGN_OR_RETURN(
      AggregateConstValue res,
      EvalElabConstFuncCallAggregate(call, callee_id, env, pkg_envs, loc, depth, mut_env));
  if (auto scalar = ToConstValue(res); scalar.has_value()) {
    return std::move(*scalar);
  }
  return std::unexpected(Error::Make(
      ErrorCode::kElaboration,
      sv::Format("constant function '{}' returned a non-scalar aggregate", callee_id.name), loc));
}

Result<AggregateConstValue> EvalElabAggregateAssignPattern(
    const AssignPatternExpr& pat, const ResolvedType* target_type,
    const std::vector<ResolvedUnpackedDim>* target_dims, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs, SourceLoc loc,
    ElabScopeEnv* mut_env) {
  ResolvedType local_rt;
  if (target_type == nullptr) {
    if (!pat.target_type.empty()) {
      const ElabScopeEnv* lookup = &env;
      if (!pat.package_scope.empty()) {
        if (const auto pit = pkg_envs.find(pat.package_scope); pit != pkg_envs.end()) {
          lookup = &pit->second;
        }
      }
      if (const ResolvedType* tv = lookup->FindTypedef(pat.target_type); tv != nullptr) {
        target_type = tv;
      }
    } else if (pat.target_data_type != nullptr) {
      if (auto r = ResolveDataTypeElab(*pat.target_data_type, env, pkg_envs); r.has_value()) {
        local_rt = std::move(*r);
        target_type = &local_rt;
      }
    }
  }

  // Case A: Unpacked array, multidimensional array, queue, dynamic array, or associative array.
  if (target_dims != nullptr && !target_dims->empty()) {
    const ResolvedUnpackedDim& d0 = (*target_dims)[0];
    std::vector<ResolvedUnpackedDim> sub_dims(target_dims->begin() + 1, target_dims->end());
    const std::vector<ResolvedUnpackedDim>* sub_dims_ptr = sub_dims.empty() ? nullptr : &sub_dims;

    if (d0.kind == RangeDim::Kind::kAssociative) {
      AssocValue assoc;
      assoc.key_type = d0.assoc_key_type;
      size_t pos_idx = 0;
      for (const PatternItem& item : pat.items) {
        if (item.value == nullptr) {
          continue;
        }
        if (item.key.has_value() && *item.key == "default") {
          continue;
        }
        SV_ASSIGN_OR_RETURN(
            AggregateConstValue ev,
            EvalElabAggregateConst(*item.value, env, pkg_envs, target_type, sub_dims_ptr, mut_env));
        if (sub_dims.empty()) {
          ev = CoerceScalarAggregate(std::move(ev), target_type);
        }
        std::string key;
        if (item.key_expr != nullptr) {
          if (auto kv =
                  EvalElabAggregateConst(*item.key_expr, env, pkg_envs, nullptr, nullptr, mut_env);
              kv.has_value()) {
            key = CanonicalAssocKey(*kv);
          } else if (item.key.has_value()) {
            key = *item.key;
          } else {
            key = std::to_string(pos_idx++);
          }
        } else if (item.key.has_value()) {
          int64_t kidx = 0;
          if (d0.assoc_key_type != "string" && TryEvalPatternIndexKey(item, env, pkg_envs, kidx)) {
            key = std::to_string(kidx);
          } else {
            key = *item.key;
          }
        } else {
          key = std::to_string(pos_idx++);
        }
        assoc.entries.insert_or_assign(key, std::move(ev));
      }
      return AggregateConstValue::MakeAssoc(std::move(assoc));
    }

    ArrayValue arr;
    arr.is_queue = (d0.kind == RangeDim::Kind::kQueue);
    arr.is_dynamic = (d0.kind == RangeDim::Kind::kDynamic);
    arr.left_bound = (arr.is_queue || arr.is_dynamic) ? 0 : d0.left;

    uint32_t expected_count = (arr.is_queue || arr.is_dynamic) ? 0u : d0.count;
    if (pat.size_expr != nullptr) {
      SV_ASSIGN_OR_RETURN(const int64_t sz, EvalElabConstI64(*pat.size_expr, env, pkg_envs));
      expected_count = static_cast<uint32_t>(std::max<int64_t>(0, sz));
    }
    arr.right_bound =
        (arr.is_queue || arr.is_dynamic)
            ? -1
            : (d0.count > 0u
                   ? d0.right
                   : (expected_count > 0u ? static_cast<int32_t>(expected_count - 1u) : -1));

    const Expr* def_expr = nullptr;
    bool has_explicit_index_keys = false;
    bool has_positional = false;
    for (const PatternItem& item : pat.items) {
      if (item.value == nullptr) {
        continue;
      }
      if (item.key.has_value()) {
        if (*item.key == "default") {
          def_expr = item.value.get();
        } else {
          has_explicit_index_keys = true;
        }
      } else {
        has_positional = true;
      }
    }
    if (has_positional && (has_explicit_index_keys || def_expr != nullptr)) {
      return std::unexpected(Error::Make(
          ErrorCode::kElaboration,
          "cannot mix positional and keyed/default elements in array assignment pattern", loc));
    }

    std::optional<AggregateConstValue> def_elem;
    if (def_expr != nullptr) {
      SV_ASSIGN_OR_RETURN(def_elem,
                          EvalDefaultAggregateForTarget(*def_expr, target_type, sub_dims_ptr, env,
                                                        pkg_envs, loc, mut_env));
    }

    if (has_explicit_index_keys && expected_count > 0u) {
      arr.elements.reserve(expected_count);
      const AggregateConstValue fill =
          def_elem.has_value()
              ? *def_elem
              : (target_type != nullptr
                     ? MakeDefaultAggregateValue(*target_type, sub_dims, env, pkg_envs)
                     : AggregateConstValue::MakeLogic(Logic4::Zero(32u, true)));
      for (uint32_t i = 0; i < expected_count; ++i) {
        arr.elements.push_back(fill);
      }
      std::vector<int64_t> seen_keys;
      bool covered_by_type_key = false;
      for (const PatternItem& item : pat.items) {
        if (item.value == nullptr || !item.key.has_value() || *item.key == "default") {
          continue;
        }
        int64_t idx = 0;
        if (!TryEvalPatternIndexKey(item, env, pkg_envs, idx)) {
          if (IsPatternTypeKey(item, target_type, env)) {
            SV_ASSIGN_OR_RETURN(AggregateConstValue tv, EvalDefaultAggregateForTarget(
                                                            *item.value, target_type, sub_dims_ptr,
                                                            env, pkg_envs, loc, mut_env));
            for (uint32_t i = 0; i < expected_count; ++i) {
              const int64_t cur_idx =
                  arr.left_bound + (arr.left_bound <= arr.right_bound ? static_cast<int64_t>(i)
                                                                      : -static_cast<int64_t>(i));
              if (std::ranges::find(seen_keys, cur_idx) == seen_keys.end()) {
                arr.elements[i] = tv;
              }
            }
            covered_by_type_key = true;
            continue;
          }
          return std::unexpected(Error::Make(
              ErrorCode::kElaboration,
              sv::Format("unknown constant index key '{}' in array assignment pattern", *item.key),
              loc));
        }
        const auto slot = arr.ResolveIndex(idx);
        if (!slot.has_value()) {
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration,
                          sv::Format("array assignment pattern index {} out of bounds [{}:{}]", idx,
                                     arr.left_bound, arr.right_bound),
                          loc));
        }
        if (std::ranges::find(seen_keys, idx) != seen_keys.end()) {
          return std::unexpected(
              Error::Make(ErrorCode::kElaboration,
                          sv::Format("duplicate index {} in array assignment pattern", idx), loc));
        }
        seen_keys.push_back(idx);
        SV_ASSIGN_OR_RETURN(
            AggregateConstValue ev,
            EvalElabAggregateConst(*item.value, env, pkg_envs, target_type, sub_dims_ptr, mut_env));
        if (sub_dims.empty()) {
          ev = CoerceScalarAggregate(std::move(ev), target_type);
        }
        arr.elements[*slot] = std::move(ev);
      }
      if (def_expr == nullptr && !covered_by_type_key && seen_keys.size() < expected_count) {
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration,
            sv::Format(
                "insufficient elements in keyed array assignment pattern: expected {}, got {}",
                expected_count, seen_keys.size()),
            loc));
      }
      return AggregateConstValue::MakeArray(std::move(arr));
    }

    for (const PatternItem& item : pat.items) {
      if (item.value == nullptr || (item.key.has_value() && *item.key == "default")) {
        continue;
      }
      if (!item.key.has_value() && item.is_replication) {
        if (const auto* rep = std::get_if<ReplicateExpr>(&item.value->node);
            rep != nullptr && rep->count != nullptr) {
          SV_ASSIGN_OR_RETURN(const int64_t cnt, EvalElabConstI64(*rep->count, env, pkg_envs));
          const int64_t n = std::max<int64_t>(0, cnt);
          std::vector<AggregateConstValue> unit;
          unit.reserve(rep->elements.size());
          for (const ExprPtr& el : rep->elements) {
            if (el == nullptr) {
              continue;
            }
            SV_ASSIGN_OR_RETURN(
                AggregateConstValue ev,
                EvalElabAggregateConst(*el, env, pkg_envs, target_type, sub_dims_ptr, mut_env));
            if (sub_dims.empty()) {
              ev = CoerceScalarAggregate(std::move(ev), target_type);
            }
            unit.push_back(std::move(ev));
          }
          for (int64_t r = 0; r < n; ++r) {
            for (const AggregateConstValue& u : unit) {
              arr.elements.push_back(u);
            }
          }
          continue;
        }
      }
      SV_ASSIGN_OR_RETURN(
          AggregateConstValue ev,
          EvalElabAggregateConst(*item.value, env, pkg_envs, target_type, sub_dims_ptr, mut_env));
      if (sub_dims.empty()) {
        ev = CoerceScalarAggregate(std::move(ev), target_type);
      }
      arr.elements.push_back(std::move(ev));
    }

    if (!arr.is_queue && !arr.is_dynamic && expected_count > 0u &&
        arr.elements.size() > expected_count) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration,
                      sv::Format("excess elements in array assignment pattern: expected {}, got {}",
                                 expected_count, arr.elements.size()),
                      loc));
    }

    if (expected_count > 0u && arr.elements.size() < expected_count) {
      const AggregateConstValue fill =
          def_elem.has_value()
              ? *def_elem
              : (target_type != nullptr
                     ? MakeDefaultAggregateValue(*target_type, sub_dims, env, pkg_envs)
                     : AggregateConstValue::MakeLogic(Logic4::Zero(32u, true)));
      while (arr.elements.size() < expected_count) {
        arr.elements.push_back(fill);
      }
    }
    if (arr.is_queue || arr.is_dynamic) {
      arr.left_bound = 0;
      arr.right_bound = arr.elements.empty() ? -1 : static_cast<int32_t>(arr.elements.size()) - 1;
    }
    return AggregateConstValue::MakeArray(std::move(arr));
  }

  // Case B: Unpacked union (`union { ... }`).
  if (target_type != nullptr && !target_type->is_packed && target_type->is_union &&
      !target_type->struct_fields.empty()) {
    UnionValue uv;
    uv.type_name = target_type->type_name;
    const ResolvedStructField* chosen = &target_type->struct_fields.front();
    const Expr* val_expr = nullptr;
    for (const PatternItem& item : pat.items) {
      if (item.value == nullptr || (item.key.has_value() && *item.key == "default")) {
        continue;
      }
      if (item.key.has_value()) {
        const std::string_view key = *item.key;
        for (const ResolvedStructField& sf : target_type->struct_fields) {
          if (sf.name == key) {
            chosen = &sf;
            val_expr = item.value.get();
            break;
          }
        }
      } else {
        val_expr = item.value.get();
      }
      if (val_expr != nullptr) {
        break;
      }
    }
    uv.active_field = chosen->name;
    const ResolvedType frt = StructFieldToType(*chosen);
    const std::vector<ResolvedUnpackedDim>* fdims =
        chosen->unpacked_dims.empty() ? nullptr : &chosen->unpacked_dims;
    if (val_expr != nullptr) {
      SV_ASSIGN_OR_RETURN(uv.value,
                          EvalElabAggregateConst(*val_expr, env, pkg_envs, &frt, fdims, mut_env));
      if (fdims == nullptr) {
        uv.value = CoerceScalarAggregate(std::move(uv.value), &frt);
      }
    } else {
      uv.value = MakeDefaultAggregateValue(frt, chosen->unpacked_dims, env, pkg_envs);
    }
    return AggregateConstValue::MakeUnion(std::move(uv));
  }

  // Case C: Unpacked struct (`struct { ... }`, including nested unpacked structs & array fields).
  if (target_type != nullptr && !target_type->is_packed && !target_type->struct_fields.empty()) {
    AggregateConstValue base = MakeDefaultAggregateValue(*target_type, {}, env, pkg_envs);
    auto* sv = base.AsStruct();
    if (sv == nullptr) {
      return base;
    }

    // Apply `default:` first if present.
    for (const PatternItem& item : pat.items) {
      if (item.key.has_value() && *item.key == "default" && item.value != nullptr) {
        for (size_t i = 0; i < target_type->struct_fields.size(); ++i) {
          const ResolvedStructField& sf = target_type->struct_fields[i];
          const ResolvedType frt = StructFieldToType(sf);
          SV_ASSIGN_OR_RETURN(
              AggregateConstValue fv,
              EvalDefaultAggregateForTarget(*item.value, &frt,
                                            sf.unpacked_dims.empty() ? nullptr : &sf.unpacked_dims,
                                            env, pkg_envs, loc, mut_env));
          sv->fields[i].second = std::move(fv);
        }
        break;
      }
    }

    size_t pos_idx = 0;
    for (const PatternItem& item : pat.items) {
      if (item.value == nullptr || (item.key.has_value() && *item.key == "default")) {
        continue;
      }
      if (!item.key.has_value() && item.is_replication) {
        if (const auto* rep = std::get_if<ReplicateExpr>(&item.value->node);
            rep != nullptr && rep->count != nullptr) {
          SV_ASSIGN_OR_RETURN(const int64_t cnt, EvalElabConstI64(*rep->count, env, pkg_envs));
          for (int64_t r = 0; r < cnt; ++r) {
            for (const ExprPtr& el : rep->elements) {
              if (el == nullptr || pos_idx >= target_type->struct_fields.size()) {
                break;
              }
              const ResolvedStructField& sf = target_type->struct_fields[pos_idx];
              const ResolvedType frt = StructFieldToType(sf);
              const std::vector<ResolvedUnpackedDim>* fdims =
                  sf.unpacked_dims.empty() ? nullptr : &sf.unpacked_dims;
              SV_ASSIGN_OR_RETURN(AggregateConstValue fv,
                                  EvalElabAggregateConst(*el, env, pkg_envs, &frt, fdims, mut_env));
              if (fdims == nullptr) {
                fv = CoerceScalarAggregate(std::move(fv), &frt);
              }
              sv->fields[pos_idx].second = std::move(fv);
              ++pos_idx;
            }
          }
          continue;
        }
      }
      std::optional<size_t> fidx;
      if (item.key.has_value()) {
        const std::string_view key = *item.key;
        for (size_t i = 0; i < target_type->struct_fields.size(); ++i) {
          if (target_type->struct_fields[i].name == key) {
            fidx = i;
            break;
          }
        }
      } else if (pos_idx < target_type->struct_fields.size()) {
        fidx = pos_idx++;
      }
      if (!fidx.has_value()) {
        continue;
      }
      const ResolvedStructField& sf = target_type->struct_fields[*fidx];
      const ResolvedType frt = StructFieldToType(sf);
      const std::vector<ResolvedUnpackedDim>* fdims =
          sf.unpacked_dims.empty() ? nullptr : &sf.unpacked_dims;
      SV_ASSIGN_OR_RETURN(AggregateConstValue fv,
                          EvalElabAggregateConst(*item.value, env, pkg_envs, &frt, fdims, mut_env));
      if (fdims == nullptr) {
        fv = CoerceScalarAggregate(std::move(fv), &frt);
      }
      sv->fields[*fidx].second = std::move(fv);
    }
    return base;
  }

  // Case D: Packed struct / packed array / scalar vector typed pattern.
  if (target_type != nullptr && target_type->is_packed &&
      (!target_type->struct_fields.empty() || target_type->packed_elem_width > 0u ||
       target_type->width > 0u)) {
    SV_ASSIGN_OR_RETURN(ConstValue cv, EvalElabAssignPattern(pat, target_type, env, pkg_envs, loc));
    return FromConstValue(std::move(cv));
  }

  // Case E: Untyped aggregate literal (named fields -> StructValue, index keys -> AssocValue,
  // positional/replicated -> ArrayValue).
  bool any_ident_key = false;
  bool any_num_key = false;
  for (const PatternItem& item : pat.items) {
    if (item.key.has_value() && *item.key != "default") {
      int64_t dummy = 0;
      if (TryParseIntKey(*item.key, dummy)) {
        any_num_key = true;
      } else {
        any_ident_key = true;
      }
    }
  }
  if (any_ident_key) {
    StructValue sv;
    for (const PatternItem& item : pat.items) {
      if (item.value == nullptr || !item.key.has_value() || *item.key == "default") {
        continue;
      }
      SV_ASSIGN_OR_RETURN(
          AggregateConstValue fv,
          EvalElabAggregateConst(*item.value, env, pkg_envs, nullptr, nullptr, mut_env));
      sv.fields.emplace_back(*item.key, std::move(fv));
    }
    return AggregateConstValue::MakeStruct(std::move(sv));
  }
  if (any_num_key) {
    AssocValue assoc;
    for (const PatternItem& item : pat.items) {
      if (item.value == nullptr || !item.key.has_value() || *item.key == "default") {
        continue;
      }
      SV_ASSIGN_OR_RETURN(
          AggregateConstValue ev,
          EvalElabAggregateConst(*item.value, env, pkg_envs, nullptr, nullptr, mut_env));
      assoc.entries.insert_or_assign(*item.key, std::move(ev));
    }
    return AggregateConstValue::MakeAssoc(std::move(assoc));
  }

  ArrayValue arr;
  arr.left_bound = 0;
  std::optional<AggregateConstValue> def_elem;
  for (const PatternItem& item : pat.items) {
    if (item.key.has_value() && *item.key == "default" && item.value != nullptr) {
      SV_ASSIGN_OR_RETURN(
          def_elem, EvalElabAggregateConst(*item.value, env, pkg_envs, nullptr, nullptr, mut_env));
      break;
    }
  }
  for (const PatternItem& item : pat.items) {
    if (item.value == nullptr || (item.key.has_value() && *item.key == "default")) {
      continue;
    }
    if (item.is_replication) {
      if (const auto* rep = std::get_if<ReplicateExpr>(&item.value->node);
          rep != nullptr && rep->count != nullptr) {
        SV_ASSIGN_OR_RETURN(const int64_t cnt, EvalElabConstI64(*rep->count, env, pkg_envs));
        const int64_t n = std::max<int64_t>(0, cnt);
        std::vector<AggregateConstValue> unit;
        for (const ExprPtr& el : rep->elements) {
          if (el == nullptr) {
            continue;
          }
          SV_ASSIGN_OR_RETURN(
              AggregateConstValue ev,
              EvalElabAggregateConst(*el, env, pkg_envs, nullptr, nullptr, mut_env));
          unit.push_back(std::move(ev));
        }
        for (int64_t r = 0; r < n; ++r) {
          for (const AggregateConstValue& u : unit) {
            arr.elements.push_back(u);
          }
        }
        continue;
      }
    }
    SV_ASSIGN_OR_RETURN(AggregateConstValue ev, EvalElabAggregateConst(*item.value, env, pkg_envs,
                                                                       nullptr, nullptr, mut_env));
    arr.elements.push_back(std::move(ev));
  }
  if (pat.size_expr != nullptr && def_elem.has_value()) {
    SV_ASSIGN_OR_RETURN(const int64_t sz, EvalElabConstI64(*pat.size_expr, env, pkg_envs));
    while (std::cmp_less(arr.elements.size(), std::max<int64_t>(0, sz))) {
      arr.elements.push_back(*def_elem);
    }
  }
  arr.right_bound = arr.elements.empty() ? -1 : static_cast<int32_t>(arr.elements.size()) - 1;
  return AggregateConstValue::MakeArray(std::move(arr));
}

Result<ConstValue> EvalElabAssignPattern(
    const AssignPatternExpr& pat, const ResolvedType* target_type, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs, SourceLoc loc) {
  ResolvedType local_rt;
  if (target_type == nullptr) {
    if (!pat.target_type.empty()) {
      const ElabScopeEnv* lookup = &env;
      if (!pat.package_scope.empty()) {
        if (const auto pit = pkg_envs.find(pat.package_scope); pit != pkg_envs.end()) {
          lookup = &pit->second;
        }
      }
      if (const ResolvedType* tv = lookup->FindTypedef(pat.target_type); tv != nullptr) {
        target_type = tv;
      }
    } else if (pat.target_data_type != nullptr) {
      if (auto rt_res = ResolveDataTypeElab(*pat.target_data_type, env, pkg_envs);
          rt_res.has_value()) {
        local_rt = std::move(*rt_res);
        target_type = &local_rt;
      } else if (auto tw = EvalTypeBitWidthElab(*pat.target_data_type, env, pkg_envs);
                 tw.has_value()) {
        local_rt.kind = pat.target_data_type->kind;
        local_rt.width = std::max<uint32_t>(1u, *tw);
        local_rt.is_signed = pat.target_data_type->is_signed;
        target_type = &local_rt;
      }
    }
  }
  if (target_type != nullptr && target_type->packed_elem_width > 0u) {
    const uint32_t ew = target_type->packed_elem_width;
    const uint32_t count = std::max<uint32_t>(1u, target_type->width / ew);
    Logic4 out = Logic4::Zero(target_type->width, target_type->is_signed);
    ResolvedType elem_rt;
    elem_rt.width = ew;
    elem_rt.is_signed = (target_type->packed_elem_signed_mask & 1ULL) != 0u;
    elem_rt.packed_elem_signed_mask = target_type->packed_elem_signed_mask >> 1u;
    elem_rt.is_packed = target_type->is_packed;
    elem_rt.four_state = target_type->four_state;
    elem_rt.struct_fields = target_type->struct_fields;
    if (target_type->packed_dims.size() > 1u) {
      elem_rt.packed_dims.assign(target_type->packed_dims.begin() + 1,
                                 target_type->packed_dims.end());
      const auto [n_msb, n_lsb] = elem_rt.packed_dims.front();
      const uint32_t n_span = std::max<uint32_t>(1u, sv::base::ClampedRangeSpan(n_msb, n_lsb));
      elem_rt.msb = n_msb;
      elem_rt.lsb = n_lsb;
      if (elem_rt.packed_dims.size() > 1u || !elem_rt.struct_fields.empty() || ew > n_span) {
        elem_rt.packed_elem_width = std::max<uint32_t>(1u, ew / n_span);
      }
    } else {
      elem_rt.msb = static_cast<int32_t>(ew > 0u ? ew - 1u : 0u);
      elem_rt.lsb = 0;
    }
    auto eval_elem = [&](const Expr& elem_expr) -> Result<ConstValue> {
      if (const auto* nested = std::get_if<AssignPatternExpr>(&elem_expr.node); nested != nullptr) {
        return EvalElabAssignPattern(*nested, &elem_rt, env, pkg_envs, loc);
      }
      return EvalElabConst(elem_expr, env, pkg_envs, ew, std::nullopt);
    };
    for (const PatternItem& item : pat.items) {
      if (item.key.has_value() && *item.key == "default" && item.value != nullptr) {
        SV_ASSIGN_OR_RETURN(ConstValue dv, eval_elem(*item.value));
        for (uint32_t idx = 0; idx < count; ++idx) {
          PackConstValueToBits(out, dv, idx * ew, ew, elem_rt.is_signed);
        }
        break;
      }
    }
    size_t pos_idx = 0;
    const int32_t d_msb = !target_type->packed_dims.empty() ? target_type->packed_dims.front().first
                                                            : static_cast<int32_t>(count - 1u);
    const int32_t d_lsb =
        !target_type->packed_dims.empty() ? target_type->packed_dims.front().second : 0;
    for (const PatternItem& item : pat.items) {
      if (item.value == nullptr || (item.key.has_value() && *item.key == "default")) {
        continue;
      }
      if (!item.key.has_value() && item.is_replication) {
        if (const auto* rep = std::get_if<ReplicateExpr>(&item.value->node);
            rep != nullptr && rep->count != nullptr) {
          SV_ASSIGN_OR_RETURN(const int64_t cnt, EvalElabConstI64(*rep->count, env, pkg_envs));
          for (int64_t r = 0; r < cnt && pos_idx < count; ++r) {
            for (const ExprPtr& el : rep->elements) {
              if (el == nullptr || pos_idx >= count) {
                break;
              }
              SV_ASSIGN_OR_RETURN(ConstValue ev, eval_elem(*el));
              const uint32_t elem_slot = count - 1u - static_cast<uint32_t>(pos_idx);
              PackConstValueToBits(out, ev, elem_slot * ew, ew, elem_rt.is_signed);
              ++pos_idx;
            }
          }
          continue;
        }
      }
      std::optional<uint32_t> elem_slot;
      if (item.key.has_value()) {
        int64_t kidx = 0;
        if (TryEvalPatternIndexKey(item, env, pkg_envs, kidx)) {
          if (d_msb >= d_lsb && kidx >= d_lsb && kidx <= d_msb) {
            elem_slot = static_cast<uint32_t>(kidx - d_lsb);
          } else if (d_msb < d_lsb && kidx >= d_msb && kidx <= d_lsb) {
            elem_slot = static_cast<uint32_t>(d_lsb - kidx);
          } else {
            return std::unexpected(
                Error::Make(ErrorCode::kElaboration,
                            sv::Format("packed array pattern index {} out of bounds [{}:{}]", kidx,
                                       d_msb, d_lsb),
                            loc));
          }
        } else {
          continue;
        }
      } else {
        if (pos_idx >= count) {
          break;
        }
        elem_slot = count - 1u - static_cast<uint32_t>(pos_idx);
        ++pos_idx;
      }
      SV_ASSIGN_OR_RETURN(ConstValue ev, eval_elem(*item.value));
      if (elem_slot.has_value()) {
        PackConstValueToBits(out, ev, *elem_slot * ew, ew, elem_rt.is_signed);
      }
    }
    return ConstValue{std::move(out)};
  }
  if (target_type != nullptr && !target_type->struct_fields.empty()) {
    return EvalPatternForStruct(pat, *target_type, env, pkg_envs, loc);
  }
  // Vector/scalar typed assignment pattern with `default:` (e.g. `logic [7:0]'{default: 1'b1}`).
  const uint32_t target_w = target_type != nullptr ? target_type->width : 0u;
  if (target_w > 0u) {
    for (const PatternItem& item : pat.items) {
      if (item.key.has_value() && *item.key == "default" && item.value != nullptr) {
        SV_ASSIGN_OR_RETURN(ConstValue dv, EvalElabConst(*item.value, env, pkg_envs, 1u));
        if (const auto* lv = std::get_if<Logic4>(&dv); lv != nullptr) {
          Logic4 out = Logic4::Zero(target_w, target_type->is_signed);
          const Bit4 fill_b = lv->Width() > 0u ? lv->Bit(0) : Bit4::kZero;
          for (uint32_t b = 0; b < target_w; ++b) {
            out.SetBit(b, fill_b);
          }
          return ConstValue{std::move(out)};
        }
      }
    }
  }
  // Positional concatenation fallback when no struct/packed-array type context is given.
  std::vector<Logic4> parts;
  uint32_t total_w = 0;
  for (const PatternItem& item : pat.items) {
    if (item.value == nullptr) {
      continue;
    }
    SV_ASSIGN_OR_RETURN(ConstValue ev, EvalElabConst(*item.value, env, pkg_envs));
    if (const auto* lv = std::get_if<Logic4>(&ev); lv != nullptr) {
      total_w += lv->Width();
      parts.push_back(*lv);
    }
  }
  if (total_w == 0) {
    return ConstValue{Logic4::Zero(target_type != nullptr ? target_type->width : 32u, false)};
  }
  Logic4 out = Logic4::Zero(total_w, false);
  uint32_t cursor = total_w;
  for (const Logic4& p : parts) {
    cursor -= p.Width();
    PackBitsAt(out, p, cursor, p.Width());
  }
  if (target_w > 0u) {
    out = out.Resize(target_w, target_type->is_signed);
  }
  return ConstValue{std::move(out)};
}

Result<ConstValue> EvalElabComplexExpr(
    const Expr& e, const ElabScopeEnv& env,
    const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs, ElabScopeEnv* mut_env) {
  if (const auto* pat = std::get_if<AssignPatternExpr>(&e.node); pat != nullptr) {
    return EvalElabAssignPattern(*pat, nullptr, env, pkg_envs, e.loc);
  }
  if (const auto* cat = std::get_if<ConcatExpr>(&e.node); cat != nullptr) {
    std::vector<Logic4> parts;
    uint32_t total_w = 0;
    for (const ExprPtr& el : cat->elements) {
      if (el == nullptr) {
        continue;
      }
      SV_ASSIGN_OR_RETURN(ConstValue cv,
                          EvalElabConst(*el, env, pkg_envs, std::nullopt, std::nullopt, mut_env));
      const auto* lv = std::get_if<Logic4>(&cv);
      if (lv == nullptr) {
        return std::unexpected(Error::Make(
            ErrorCode::kElaboration, "non-integral element in constant concatenation", e.loc));
      }
      total_w += lv->Width();
      parts.push_back(*lv);
    }
    Logic4 out = Logic4::Zero(std::max<uint32_t>(1u, total_w), false);
    uint32_t cursor = total_w;
    for (const Logic4& p : parts) {
      cursor -= p.Width();
      PackBitsAt(out, p, cursor, p.Width());
    }
    return ConstValue{std::move(out)};
  }
  if (const auto* rep = std::get_if<ReplicateExpr>(&e.node); rep != nullptr) {
    if (rep->count == nullptr) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "missing replication count expression", e.loc));
    }
    SV_ASSIGN_OR_RETURN(const int64_t cnt, EvalElabConstI64(*rep->count, env, pkg_envs));
    if (cnt < 0) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration,
                      sv::Format("negative replication multiplier {} is illegal (IEEE 1800-2023 "
                                 "§11.4.12.1)",
                                 cnt),
                      e.loc));
    }
    constexpr uint64_t kMaxReplicateBits = 1u << 20u;
    std::vector<Logic4> parts;
    uint64_t inner_w = 0;
    for (const ExprPtr& el : rep->elements) {
      if (el == nullptr) {
        continue;
      }
      SV_ASSIGN_OR_RETURN(ConstValue cv,
                          EvalElabConst(*el, env, pkg_envs, std::nullopt, std::nullopt, mut_env));
      const auto* lv = std::get_if<Logic4>(&cv);
      if (lv == nullptr) {
        return std::unexpected(Error::Make(ErrorCode::kElaboration,
                                           "non-integral element in constant replication", e.loc));
      }
      inner_w += lv->Width();
      if (inner_w > kMaxReplicateBits) {
        return std::unexpected(Error::Make(
            ErrorCode::kInvalidWidth, "constant replication inner width exceeds maximum", e.loc));
      }
      parts.push_back(*lv);
    }
    const auto n = static_cast<uint64_t>(cnt);
    if (inner_w > 0u && n > kMaxReplicateBits / inner_w) {
      return std::unexpected(Error::Make(
          ErrorCode::kInvalidWidth,
          sv::Format("constant replication width ({} * {}) exceeds maximum", n, inner_w), e.loc));
    }
    const auto prod_w = static_cast<uint32_t>(inner_w * n);
    const uint32_t total_w = std::max<uint32_t>(1u, prod_w);
    Logic4 out = Logic4::Zero(total_w, false);
    if (prod_w == 0u || parts.empty()) {
      return ConstValue{std::move(out)};
    }
    uint32_t cursor = prod_w;
    for (uint32_t r = 0; r < static_cast<uint32_t>(n); ++r) {
      for (const Logic4& p : parts) {
        cursor -= p.Width();
        PackBitsAt(out, p, cursor, p.Width());
      }
    }
    return ConstValue{std::move(out)};
  }
  if (const auto* ix = std::get_if<IndexExpr>(&e.node); ix != nullptr) {
    SV_ASSIGN_OR_RETURN(AggregateConstValue elem,
                        EvalElabAggregateConst(e, env, pkg_envs, nullptr, nullptr, mut_env));
    if (auto sc = ToConstValue(elem); sc.has_value()) {
      return std::move(*sc);
    }
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "index expression evaluated to aggregate", e.loc));
  }
  if (const auto* sl = std::get_if<SliceExpr>(&e.node); sl != nullptr) {
    SV_ASSIGN_OR_RETURN(ConstValue bv, EvalElabConst(*sl->base, env, pkg_envs, std::nullopt,
                                                     std::nullopt, mut_env));
    const auto* lv = std::get_if<Logic4>(&bv);
    if (lv == nullptr) {
      return std::unexpected(
          Error::Make(ErrorCode::kElaboration, "non-integral base in constant slice", e.loc));
    }
    SV_ASSIGN_OR_RETURN(const int64_t lhs_v, EvalElabConstI64(*sl->lhs, env, pkg_envs));
    SV_ASSIGN_OR_RETURN(const int64_t rhs_v, EvalElabConstI64(*sl->rhs, env, pkg_envs));
    uint32_t lsb = 0;
    uint32_t width = 1;
    if (sl->kind == SliceKind::kConstRange) {
      lsb = static_cast<uint32_t>(std::max<int64_t>(0, std::min(lhs_v, rhs_v)));
      const auto span = sv::base::CheckedRangeSpan(lhs_v, rhs_v);
      if (!span.has_value()) {
        return std::unexpected(Error::Make(ErrorCode::kInvalidWidth,
                                           "constant slice range exceeds maximum width", e.loc));
      }
      width = *span;
    } else if (sl->kind == SliceKind::kIndexedPlus) {
      lsb = static_cast<uint32_t>(std::max<int64_t>(0, lhs_v));
      width = static_cast<uint32_t>(std::max<int64_t>(1, rhs_v));
    } else {
      width = static_cast<uint32_t>(std::max<int64_t>(1, rhs_v));
      lsb = static_cast<uint32_t>(std::max<int64_t>(0, lhs_v - static_cast<int64_t>(width) + 1));
    }
    return ConstValue{ExtractBitsAt(*lv, lsb, width)};
  }
  return std::unexpected(
      Error::Make(ErrorCode::kElaboration, "non-constant expression in elaboration", e.loc));
}

Status BindParamDeclElab(const ParamDecl& p, ElabScopeEnv& env, GenerateContext* gen_ctx,
                         const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
                         const std::function<Result<ResolvedType>(const DataType&)>& resolve_type) {
  if (p.is_type_param) {
    SV_ASSIGN_OR_RETURN(ResolvedType rt, resolve_type(p.type));
    env.Typedefs().insert_or_assign(p.name, std::move(rt));
    return OkStatus();
  }
  if (p.default_value == nullptr) {
    return OkStatus();
  }

  auto bind_param_type = [&](const ResolvedType& rt) {
    env.ParamTypes().insert_or_assign(p.name, rt);
    if (gen_ctx != nullptr) {
      gen_ctx->param_types.insert_or_assign(p.name, rt);
    }
  };

  std::optional<ResolvedType> resolved_rt;
  if (!p.unpacked_dims.empty()) {
    SV_ASSIGN_OR_RETURN(ResolvedType rt, resolve_type(p.type));
    resolved_rt = std::move(rt);
  } else if (auto r = resolve_type(p.type); r.has_value()) {
    resolved_rt = std::move(*r);
  }

  // Unpacked arrays (1D or multidimensional), queues, dynamic arrays, and associative arrays
  // (including typedef-carried unpacked dimensions such as `typedef logic [7:0] mem_t [0:3];`).
  if (!p.unpacked_dims.empty() ||
      (resolved_rt.has_value() && !resolved_rt->unpacked_dims.empty())) {
    ResolvedType elem_rt = std::move(*resolved_rt);
    std::vector<ResolvedUnpackedDim> udims;
    if (!p.unpacked_dims.empty()) {
      SV_ASSIGN_OR_RETURN(udims, ResolveUnpackedDimsElab(p.unpacked_dims, env, pkg_envs));
    }
    if (!elem_rt.unpacked_dims.empty()) {
      udims.insert(udims.end(), elem_rt.unpacked_dims.begin(), elem_rt.unpacked_dims.end());
      elem_rt.unpacked_dims.clear();
    }
    SV_ASSIGN_OR_RETURN(AggregateConstValue agg,
                        EvalElabAggregateConst(*p.default_value, env, pkg_envs, &elem_rt, &udims));
    if (gen_ctx != nullptr) {
      gen_ctx->aggregate_params.insert_or_assign(p.name,
                                                 std::make_shared<const AggregateConstValue>(agg));
    }
    // Preserve 1D scalar `array_params` compatibility for existing consumers.
    if (udims.size() == 1u) {
      if (const auto* arr = agg.AsArray(); arr != nullptr) {
        std::vector<ConstValue> flat_elems;
        flat_elems.reserve(arr->elements.size());
        bool all_scalar = true;
        for (const AggregateConstValue& el : arr->elements) {
          if (auto sc = ToConstValue(el); sc.has_value()) {
            flat_elems.push_back(std::move(*sc));
          } else {
            all_scalar = false;
            break;
          }
        }
        if (all_scalar) {
          if (gen_ctx != nullptr) {
            gen_ctx->array_params.insert_or_assign(p.name, flat_elems);
          }
          env.ArrayParams().insert_or_assign(p.name, std::move(flat_elems));
        }
      }
    }
    bind_param_type(elem_rt);
    env.AggregateParams().insert_or_assign(p.name, std::move(agg));
    return OkStatus();
  }

  // Check if parameter type is an unpacked struct or unpacked union (§7.2, §7.3).
  if (resolved_rt.has_value() && !resolved_rt->is_packed && !resolved_rt->struct_fields.empty()) {
    SV_ASSIGN_OR_RETURN(
        AggregateConstValue agg,
        EvalElabAggregateConst(*p.default_value, env, pkg_envs, &(*resolved_rt), nullptr));
    if (gen_ctx != nullptr) {
      gen_ctx->aggregate_params.insert_or_assign(p.name,
                                                 std::make_shared<const AggregateConstValue>(agg));
    }
    bind_param_type(*resolved_rt);
    env.AggregateParams().insert_or_assign(p.name, std::move(agg));
    return OkStatus();
  }

  // Untyped alias of an existing aggregate parameter (e.g., `localparam C2 = C1;`).
  if (const auto* id = std::get_if<IdentExpr>(&p.default_value->node); id != nullptr) {
    const ElabScopeEnv* lookup = &env;
    if (!id->package_scope.empty()) {
      if (const auto pit = pkg_envs.find(id->package_scope); pit != pkg_envs.end()) {
        lookup = &pit->second;
      }
    }
    if (const AggregateConstValue* agv = lookup->FindAggregateParam(id->name);
        agv != nullptr && !agv->IsScalar()) {
      if (gen_ctx != nullptr) {
        gen_ctx->aggregate_params.insert_or_assign(
            p.name, std::make_shared<const AggregateConstValue>(*agv));
      }
      if (const ResolvedType* ptv = lookup->FindParamType(id->name); ptv != nullptr) {
        bind_param_type(*ptv);
      }
      env.AggregateParams().insert_or_assign(p.name, *agv);
      return OkStatus();
    }
  }

  // Packed struct/array assignment pattern.
  if (const auto* pat = std::get_if<AssignPatternExpr>(&p.default_value->node); pat != nullptr) {
    const ResolvedType* rt_ptr = resolved_rt.has_value() ? &(*resolved_rt) : nullptr;
    if (resolved_rt.has_value()) {
      bind_param_type(*resolved_rt);
    }
    SV_ASSIGN_OR_RETURN(ConstValue cv, EvalElabAssignPattern(*pat, rt_ptr, env, pkg_envs, p.loc));
    if (gen_ctx != nullptr) {
      gen_ctx->params.insert_or_assign(p.name, cv);
    }
    env.params.insert_or_assign(p.name, std::move(cv));
    return OkStatus();
  }

  if (resolved_rt.has_value() &&
      (!p.type.packed_dims.empty() || !resolved_rt->packed_dims.empty() ||
       !resolved_rt->struct_fields.empty() || resolved_rt->packed_elem_width > 0u ||
       resolved_rt->kind == BaseTypeKind::kEnum || resolved_rt->kind == BaseTypeKind::kNamed ||
       !resolved_rt->unpacked_dims.empty())) {
    bind_param_type(*resolved_rt);
  }

  auto scalar_res = EvalTypedParamElab(p, env, pkg_envs, resolve_type);
  if (scalar_res.has_value()) {
    if (gen_ctx != nullptr) {
      gen_ctx->params.insert_or_assign(p.name, *scalar_res);
    }
    env.params.insert_or_assign(p.name, std::move(*scalar_res));
    return OkStatus();
  }

  // Fallback for untyped parameters initialized by an aggregate-returning constant function/slice.
  const bool implicit_type = p.type.packed_dims.empty() && p.type.kind == BaseTypeKind::kLogic &&
                             !p.type.is_signed && !p.type.explicit_unsigned;
  if (implicit_type) {
    if (auto agg_res = EvalElabAggregateConst(*p.default_value, env, pkg_envs);
        agg_res.has_value() && !agg_res->IsScalar()) {
      if (gen_ctx != nullptr) {
        gen_ctx->aggregate_params.insert_or_assign(
            p.name, std::make_shared<const AggregateConstValue>(*agg_res));
      }
      env.AggregateParams().insert_or_assign(p.name, std::move(*agg_res));
      return OkStatus();
    }
  }
  return std::unexpected(std::move(scalar_res).error());
}

}  // namespace sv::sema::detail
