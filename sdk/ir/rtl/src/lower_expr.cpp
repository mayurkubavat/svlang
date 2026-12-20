/// @file
/// @brief Word-level expression, binary operator, assignment-pattern, and constant
///        array-parameter lowering (`sv::ir_rtl`).

#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "lower_internal.hpp"
#include "sv/base/format.hpp"
#include "sv/base/range_span.hpp"
#include "sv/ir_rtl/pass_manager.hpp"

namespace sv::ir_rtl::detail {

Result<ValueId> RtlLowerer::LowerExpr(const sema::ElaboratedInstance& inst, const Expr* e,
                                      const std::unordered_map<std::string, ValueId>& env) {
  if (e == nullptr) {
    return nl_.AddConstU64(1, 0);
  }
  return std::visit(
      [&](const auto& node) -> Result<ValueId> {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, IntLiteralExpr>) {
          auto parsed = Logic4::ParseSvLiteral(node.raw);
          if (!parsed.has_value()) {
            return nl_.AddConstU64(32, 0, true, e->loc);
          }
          return nl_.AddConst(std::move(*parsed), e->loc);
        } else if constexpr (std::is_same_v<T, IdentExpr>) {
          if (!node.package_scope.empty()) {
            if (auto pit = design_.package_params.find(node.package_scope);
                pit != design_.package_params.end()) {
              if (auto vit = pit->second.find(node.name); vit != pit->second.end()) {
                if (const auto* lv = std::get_if<Logic4>(&vit->second); lv != nullptr) {
                  return nl_.AddConst(*lv, e->loc);
                }
              }
            }
            if (auto eit = design_.package_enums.find(node.package_scope);
                eit != design_.package_enums.end()) {
              if (auto vit = eit->second.find(node.name); vit != eit->second.end()) {
                return nl_.AddConst(vit->second, e->loc);
              }
            }
          }
          if (auto eit = env.find(node.name); eit != env.end()) {
            return eit->second;
          }
          if (cur_gen_ctx_ != nullptr) {
            if (auto git = cur_gen_ctx_->params.find(node.name);
                git != cur_gen_ctx_->params.end()) {
              if (const auto* lv = std::get_if<Logic4>(&git->second); lv != nullptr) {
                return nl_.AddConst(*lv, e->loc);
              }
            }
          }
          const std::string key = ResolveScopedKey(inst, node.name);
          if (auto eit = env.find(key); eit != env.end()) {
            return eit->second;
          }
          if (signals_.contains(key)) {
            return ResolveSignalValue(key, e->loc);
          }
          if (auto pit = inst.params.find(node.name); pit != inst.params.end()) {
            if (const auto* lv = std::get_if<Logic4>(&pit->second); lv != nullptr) {
              return nl_.AddConst(*lv, e->loc);
            }
          }
          if (auto enit = inst.enum_constants.find(node.name); enit != inst.enum_constants.end()) {
            return nl_.AddConst(enit->second, e->loc);
          }
          // IEEE §11.12 zero-arg `let` declarations (represented as single-return subprograms).
          for (const SubprogramDecl* sub : inst.subprograms) {
            if (sub != nullptr && sub->name == node.name && sub->args.empty() &&
                sub->body.size() == 1 && sub->body[0] != nullptr) {
              if (const auto* ret = std::get_if<ReturnStmt>(&sub->body[0]->node);
                  ret != nullptr && ret->value != nullptr) {
                return LowerExpr(inst, ret->value.get(), env);
              }
            }
          }
          return Fail(sv::Format("use of undeclared identifier '{}'", node.name), e->loc);
        } else if constexpr (std::is_same_v<T, UnaryExpr>) {
          SV_ASSIGN_OR_RETURN(ValueId opv, LowerExpr(inst, node.operand.get(), env));
          const uint32_t w = nl_.values[opv.Index()].width;
          const bool is_s = nl_.values[opv.Index()].is_signed;
          switch (node.op) {
            case UnaryOp::kPlus:
              return opv;
            case UnaryOp::kMinus:
              return nl_.AddOp(NetOp::kSub, w, is_s, {nl_.AddConstU64(w, 0, is_s, e->loc), opv},
                               e->loc);
            case UnaryOp::kBitNot:
              return nl_.AddOp(NetOp::kBitNot, w, is_s, {opv}, e->loc);
            case UnaryOp::kLogNot:
              return nl_.AddOp(NetOp::kLogNot, 1u, false, {nl_.ToBool(opv, e->loc)}, e->loc);
            case UnaryOp::kRedOr:
              return nl_.AddOp(NetOp::kRedOr, 1u, false, {opv}, e->loc);
            case UnaryOp::kRedAnd:
              return nl_.AddOp(NetOp::kRedAnd, 1u, false, {opv}, e->loc);
            case UnaryOp::kRedXor:
              return nl_.AddOp(NetOp::kRedXor, 1u, false, {opv}, e->loc);
            case UnaryOp::kRedNor:
              return nl_.AddOp(NetOp::kLogNot, 1u, false,
                               {nl_.AddOp(NetOp::kRedOr, 1u, false, {opv}, e->loc)}, e->loc);
            case UnaryOp::kRedNand:
              return nl_.AddOp(NetOp::kLogNot, 1u, false,
                               {nl_.AddOp(NetOp::kRedAnd, 1u, false, {opv}, e->loc)}, e->loc);
            case UnaryOp::kRedXnor:
              return nl_.AddOp(NetOp::kLogNot, 1u, false,
                               {nl_.AddOp(NetOp::kRedXor, 1u, false, {opv}, e->loc)}, e->loc);
            default:
              return opv;
          }
        } else if constexpr (std::is_same_v<T, BinaryExpr>) {
          SV_ASSIGN_OR_RETURN(ValueId lv, LowerExpr(inst, node.lhs.get(), env));
          SV_ASSIGN_OR_RETURN(ValueId rv, LowerExpr(inst, node.rhs.get(), env));
          return LowerBinaryOp(node.op, lv, rv, e->loc);
        } else if constexpr (std::is_same_v<T, TernaryExpr>) {
          SV_ASSIGN_OR_RETURN(ValueId cv, LowerExpr(inst, node.cond.get(), env));
          SV_ASSIGN_OR_RETURN(ValueId tv, LowerExpr(inst, node.then_expr.get(), env));
          SV_ASSIGN_OR_RETURN(ValueId fv, LowerExpr(inst, node.else_expr.get(), env));
          return nl_.AddMux(cv, tv, fv, e->loc);
        } else if constexpr (std::is_same_v<T, ConcatExpr>) {
          std::vector<ValueId> parts;
          parts.reserve(node.elements.size());
          for (const ExprPtr& el : node.elements) {
            SV_ASSIGN_OR_RETURN(ValueId ev, LowerExpr(inst, el.get(), env));
            parts.push_back(ev);
          }
          return nl_.AddConcat(std::move(parts), e->loc);
        } else if constexpr (std::is_same_v<T, ReplicateExpr>) {
          const int64_t cnt = TryEvalConstI64(inst, node.count.get()).value_or(1);
          std::vector<ValueId> inner;
          for (const ExprPtr& el : node.elements) {
            SV_ASSIGN_OR_RETURN(ValueId ev, LowerExpr(inst, el.get(), env));
            inner.push_back(ev);
          }
          const ValueId unit = nl_.AddConcat(std::move(inner), e->loc);
          std::vector<ValueId> rep;
          const auto n = static_cast<size_t>(std::max<int64_t>(1, cnt));
          rep.reserve(n);
          for (size_t i = 0; i < n; ++i) {
            rep.push_back(unit);
          }
          return nl_.AddConcat(std::move(rep), e->loc);
        } else if constexpr (std::is_same_v<T, IndexExpr>) {
          // Check multi-dimensional or single-dimensional unpacked memory reads first.
          {
            std::vector<const Expr*> idx_chain;
            const Expr* cur = e;
            while (cur != nullptr) {
              if (const auto* ix = std::get_if<IndexExpr>(&cur->node); ix != nullptr) {
                idx_chain.push_back(ix->index.get());
                cur = ix->base.get();
              } else {
                break;
              }
            }
            if (cur != nullptr) {
              if (const auto* bid = std::get_if<IdentExpr>(&cur->node); bid != nullptr) {
                const std::string key = ResolveScopedKey(inst, bid->name);
                if (auto it = signals_.find(key);
                    it != signals_.end() && it->second.mem_id.has_value()) {
                  const SignalInfo& si = it->second;
                  std::ranges::reverse(idx_chain);
                  const size_t n_unpacked = std::min(idx_chain.size(), si.unpacked_dims.size());
                  const Memory& mem = nl_.memories[si.mem_id->Index()];
                  ValueId flat_addr = ValueId::Invalid();
                  if (n_unpacked == 1u && si.unpacked_dims[0].left == 0 &&
                      si.unpacked_dims[0].right >= 0) {
                    SV_ASSIGN_OR_RETURN(flat_addr, LowerExpr(inst, idx_chain[0], env));
                  } else {
                    const uint32_t aw = std::max<uint32_t>(mem.addr_width, 32u);
                    flat_addr = nl_.AddConstU64(aw, 0u, false, e->loc);
                    for (size_t d = 0; d < n_unpacked; ++d) {
                      const sema::ResolvedUnpackedDim& ud = si.unpacked_dims[d];
                      SV_ASSIGN_OR_RETURN(ValueId iv, LowerExpr(inst, idx_chain[d], env));
                      const ValueId iv_w = nl_.Resize(iv, aw, false, e->loc);
                      ValueId norm = iv_w;
                      if (ud.left != 0 || ud.left > ud.right) {
                        const ValueId lc =
                            nl_.AddConstU64(aw, static_cast<uint64_t>(ud.left), false, e->loc);
                        norm = (ud.left <= ud.right)
                                   ? nl_.AddOp(NetOp::kSub, aw, false, {iv_w, lc}, e->loc)
                                   : nl_.AddOp(NetOp::kSub, aw, false, {lc, iv_w}, e->loc);
                      }
                      if (d > 0u) {
                        const ValueId cnt = nl_.AddConstU64(aw, ud.count, false, e->loc);
                        flat_addr = nl_.AddOp(NetOp::kMul, aw, false, {flat_addr, cnt}, e->loc);
                      }
                      flat_addr = nl_.AddOp(NetOp::kAdd, aw, false, {flat_addr, norm}, e->loc);
                    }
                  }
                  ValueId word = nl_.AddMemRead(*si.mem_id, flat_addr, e->loc);
                  // Handle any trailing packed bit/slice indices on the memory word.
                  for (size_t d = n_unpacked; d < idx_chain.size(); ++d) {
                    if (auto ci = TryEvalConstI64(inst, idx_chain[d]); ci.has_value() && *ci >= 0) {
                      const auto bit = static_cast<uint32_t>(*ci);
                      word = nl_.AddSlice(word, bit, bit, e->loc);
                    } else {
                      SV_ASSIGN_OR_RETURN(ValueId iv, LowerExpr(inst, idx_chain[d], env));
                      const uint32_t ww = nl_.values[word.Index()].width;
                      const ValueId sh =
                          nl_.AddOp(NetOp::kLShr, ww, false, {word, nl_.Resize(iv, ww)}, e->loc);
                      word = nl_.AddSlice(sh, 0u, 0u, e->loc);
                    }
                  }
                  return word;
                }
              }
            }
          }
          if (auto pr = ResolvePackedIndexRange(inst, e); pr.has_value()) {
            if (auto eit = env.find(pr->key); eit != env.end()) {
              return nl_.AddSlice(eit->second, pr->hi, pr->lo, e->loc);
            }
            auto dit = drivers_by_target_.find(pr->key);
            if (dit != drivers_by_target_.end() && !dit->second.empty() &&
                dit->second[0]->bit_slice.has_value()) {
              return ResolveSignalSlice(pr->key, pr->hi, pr->lo, e->loc);
            }
            SV_ASSIGN_OR_RETURN(ValueId sig_v, ResolveSignalValue(pr->key, e->loc));
            return nl_.AddSlice(sig_v, pr->hi, pr->lo, e->loc);
          }
          if (const auto* bid = std::get_if<IdentExpr>(&node.base->node); bid != nullptr) {
            if (auto tbl = LookupArrayParamTable(inst, bid->package_scope, bid->name);
                tbl.has_value() && !tbl->elements.empty()) {
              if (auto ci = TryEvalConstI64(inst, node.index.get()); ci.has_value()) {
                const int64_t rel = *ci - tbl->low_bound;
                if (rel >= 0 && static_cast<size_t>(rel) < tbl->elements.size()) {
                  return nl_.AddConst(tbl->elements[static_cast<size_t>(rel)], e->loc);
                }
                return nl_.AddConst(Logic4::Zero(tbl->elem_width), e->loc);
              }
              SV_ASSIGN_OR_RETURN(ValueId iv, LowerExpr(inst, node.index.get(), env));
              const uint32_t iw = std::max(nl_.values[iv.Index()].width, 32u);
              const ValueId idx_ext = nl_.Resize(iv, iw, false, e->loc);
              ValueId acc = nl_.AddConst(tbl->elements.back(), e->loc);
              for (size_t k = tbl->elements.size(); k > 0; --k) {
                const int64_t idx_val = tbl->low_bound + static_cast<int64_t>(k - 1);
                const ValueId target =
                    nl_.AddConstU64(iw, static_cast<uint64_t>(idx_val), false, e->loc);
                const ValueId eq = nl_.AddOp(NetOp::kEq, 1u, false, {idx_ext, target}, e->loc);
                const ValueId elem_v = nl_.AddConst(tbl->elements[k - 1], e->loc);
                acc = nl_.AddMux(eq, elem_v, acc, e->loc);
              }
              return acc;
            }
          }
          SV_ASSIGN_OR_RETURN(ValueId bv, LowerExpr(inst, node.base.get(), env));
          if (auto ci = TryEvalConstI64(inst, node.index.get()); ci.has_value() && *ci >= 0) {
            const auto bit = static_cast<uint32_t>(*ci);
            return nl_.AddSlice(bv, bit, bit, e->loc);
          }
          SV_ASSIGN_OR_RETURN(ValueId iv, LowerExpr(inst, node.index.get(), env));
          const uint32_t w = nl_.values[bv.Index()].width;
          const ValueId shifted =
              nl_.AddOp(NetOp::kLShr, w, false, {bv, nl_.Resize(iv, w)}, e->loc);
          return nl_.AddSlice(shifted, 0u, 0u, e->loc);
        } else if constexpr (std::is_same_v<T, SliceExpr>) {
          if (node.kind == SliceKind::kConstRange) {
            const auto hi = TryEvalConstI64(inst, node.lhs.get());
            const auto lo = TryEvalConstI64(inst, node.rhs.get());
            if (hi.has_value() && lo.has_value()) {
              if (*hi < *lo) {
                return Fail(sv::Format("part-select [{}:{}] is reversed", *hi, *lo), e->loc);
              }
              if (const auto* bid = std::get_if<IdentExpr>(&node.base->node); bid != nullptr) {
                const std::string key = ResolveScopedKey(inst, bid->name);
                if (!env.contains(key)) {
                  auto dit = drivers_by_target_.find(key);
                  if (dit != drivers_by_target_.end() && !dit->second.empty() &&
                      dit->second[0]->bit_slice.has_value()) {
                    return ResolveSignalSlice(key, static_cast<uint32_t>(*hi),
                                              static_cast<uint32_t>(*lo), e->loc);
                  }
                }
              }
              SV_ASSIGN_OR_RETURN(ValueId bv, LowerExpr(inst, node.base.get(), env));
              return nl_.AddSlice(bv, static_cast<uint32_t>(*hi), static_cast<uint32_t>(*lo),
                                  e->loc);
            }
          } else if (node.kind == SliceKind::kIndexedPlus ||
                     node.kind == SliceKind::kIndexedMinus) {
            const auto w_v = TryEvalConstI64(inst, node.rhs.get());
            const auto base_v = TryEvalConstI64(inst, node.lhs.get());
            if (w_v.has_value() && *w_v > 0 && base_v.has_value()) {
              const int64_t lo =
                  (node.kind == SliceKind::kIndexedPlus) ? *base_v : (*base_v - *w_v + 1);
              const int64_t hi =
                  (node.kind == SliceKind::kIndexedPlus) ? (*base_v + *w_v - 1) : *base_v;
              if (lo >= 0 && hi >= lo) {
                SV_ASSIGN_OR_RETURN(ValueId bv, LowerExpr(inst, node.base.get(), env));
                return nl_.AddSlice(bv, static_cast<uint32_t>(hi), static_cast<uint32_t>(lo),
                                    e->loc);
              }
            }
          }
          SV_ASSIGN_OR_RETURN(ValueId bv, LowerExpr(inst, node.base.get(), env));
          return bv;
        } else if constexpr (std::is_same_v<T, MemberExpr>) {
          // Walk arbitrarily nested packed struct member chains (`s.inner.field`).
          std::vector<std::string_view> chain;
          const Expr* root_e = e;
          while (root_e != nullptr) {
            if (const auto* me = std::get_if<MemberExpr>(&root_e->node); me != nullptr) {
              chain.push_back(me->member);
              root_e = me->base.get();
            } else {
              break;
            }
          }
          SV_ASSIGN_OR_RETURN(ValueId bv, LowerExpr(inst, root_e, env));
          if (root_e != nullptr) {
            if (const auto* bid = std::get_if<IdentExpr>(&root_e->node); bid != nullptr) {
              const std::string key = ResolveScopedKey(inst, bid->name);
              if (const auto it = signals_.find(key); it != signals_.end()) {
                std::ranges::reverse(chain);
                const std::vector<sema::ResolvedStructField>* fields = &it->second.struct_fields;
                uint32_t total_lsb = 0u;
                uint32_t field_w = 0u;
                bool matched = true;
                for (std::string_view mname : chain) {
                  const sema::ResolvedStructField* found = nullptr;
                  for (const auto& f : *fields) {
                    if (f.name == mname && f.width > 0) {
                      found = &f;
                      break;
                    }
                  }
                  if (found == nullptr) {
                    matched = false;
                    break;
                  }
                  total_lsb += found->lsb_offset;
                  field_w = found->width;
                  fields = &found->sub_fields;
                }
                if (matched && field_w > 0u) {
                  return nl_.AddSlice(bv, total_lsb + field_w - 1u, total_lsb, e->loc);
                }
              }
            }
          }
          return bv;
        } else if constexpr (std::is_same_v<T, CallExpr>) {
          if (const auto* cid = std::get_if<IdentExpr>(&node.callee->node); cid != nullptr) {
            if (cid->name == "$isunknown") {
              if (opts_.isunknown_is_false) {
                return nl_.AddConstU64(1, 0, false, e->loc);
              }
              if (opts_.allow_four_state_ops) {
                ValueId arg = nl_.AddConstU64(1, 0, false, e->loc);
                if (!node.args.empty()) {
                  SV_ASSIGN_OR_RETURN(arg, LowerExpr(inst, node.args[0].get(), env));
                }
                return nl_.AddOp(NetOp::kIsUnknown, 1u, false, {arg}, e->loc);
              }
              return Fail(
                  "$isunknown is unsupported in 2-state netlist mode (pass "
                  "--isunknown-is-false or --allow-four-state-ops)",
                  e->loc);
            }
            if (cid->name == "$anyseq") {
              return nl_.AddAny(ValueKind::kAnySeq,
                                sv::Format("{}.anyseq_{}", inst.full_path, nl_.values.size()), 32u,
                                false, e->loc);
            }
            if (cid->name == "$anyconst") {
              return nl_.AddAny(ValueKind::kAnyConst,
                                sv::Format("{}.anyconst_{}", inst.full_path, nl_.values.size()),
                                32u, false, e->loc);
            }
            if (cid->name == "$signed" && node.args.size() == 1) {
              SV_ASSIGN_OR_RETURN(ValueId v, LowerExpr(inst, node.args[0].get(), env));
              return nl_.Resize(v, nl_.values[v.Index()].width, true, e->loc);
            }
            if (cid->name == "$unsigned" && node.args.size() == 1) {
              SV_ASSIGN_OR_RETURN(ValueId v, LowerExpr(inst, node.args[0].get(), env));
              return nl_.Resize(v, nl_.values[v.Index()].width, false, e->loc);
            }
          }
          return nl_.AddConstU64(1, 0, false, e->loc);
        } else if constexpr (std::is_same_v<T, CastExpr>) {
          SV_ASSIGN_OR_RETURN(ValueId v, LowerExpr(inst, node.operand.get(), env));
          uint32_t dst_w = nl_.values[v.Index()].width;
          bool dst_sg = nl_.values[v.Index()].is_signed;
          bool has_target = false;
          if (node.target_data_type != nullptr) {
            const auto resolved = ResolveDataTypeWidthAndSign(inst, *node.target_data_type);
            dst_w = resolved.first;
            dst_sg = resolved.second;
            has_target = true;
          } else if (node.target_type == "signed") {
            dst_sg = true;
            has_target = true;
          } else if (node.target_type == "unsigned") {
            dst_sg = false;
            has_target = true;
          } else if (node.target_type == "byte") {
            dst_w = 8u;
            dst_sg = true;
            has_target = true;
          } else if (node.target_type == "shortint") {
            dst_w = 16u;
            dst_sg = true;
            has_target = true;
          } else if (node.target_type == "int" || node.target_type == "integer") {
            dst_w = 32u;
            dst_sg = true;
            has_target = true;
          } else if (node.target_type == "longint") {
            dst_w = 64u;
            dst_sg = true;
            has_target = true;
          } else if (node.target_type == "bit" || node.target_type == "logic") {
            dst_w = 1u;
            dst_sg = false;
            has_target = true;
          } else if (!node.target_type.empty()) {
            if (const auto* rt = LookupTypedef(inst, node.package_scope, node.target_type);
                rt != nullptr) {
              dst_w = std::max<uint32_t>(1u, rt->width);
              dst_sg = rt->is_signed;
              has_target = true;
            } else if (auto pw = LookupParamI64(inst, node.package_scope, node.target_type);
                       pw.has_value() && *pw > 0) {
              dst_w = static_cast<uint32_t>(*pw);
              has_target = true;
            }
          } else if (node.width_expr != nullptr) {
            if (auto w = TryEvalConstI64(inst, node.width_expr.get()); w.has_value() && *w > 0) {
              dst_w = static_cast<uint32_t>(*w);
              has_target = true;
            }
          }
          if (has_target) {
            return nl_.Resize(v, dst_w, dst_sg, e->loc);
          }
          return v;
        } else if constexpr (std::is_same_v<T, AssignPatternExpr>) {
          return LowerAssignPattern(inst, node, env, cur_target_sig_, e->loc);
        } else if constexpr (std::is_same_v<T, AssignExpr>) {
          SV_ASSIGN_OR_RETURN(ValueId rv, LowerExpr(inst, node.rhs.get(), env));
          if (node.compound_op.has_value()) {
            SV_ASSIGN_OR_RETURN(ValueId lv, LowerExpr(inst, node.lhs.get(), env));
            return LowerBinaryOp(*node.compound_op, lv, rv, e->loc);
          }
          return rv;
        }
        return nl_.AddConstU64(1, 0, false, e->loc);
      },
      e->node);
}

const sema::ResolvedType* RtlLowerer::LookupTypedef(const sema::ElaboratedInstance& inst,
                                                    std::string_view pkg_scope,
                                                    std::string_view name) const {
  if (!pkg_scope.empty()) {
    if (const auto pit = design_.package_typedefs.find(std::string(pkg_scope));
        pit != design_.package_typedefs.end()) {
      if (const auto tit = pit->second.find(std::string(name)); tit != pit->second.end()) {
        return &tit->second;
      }
    }
    return nullptr;
  }
  if (const auto tit = inst.typedefs.find(std::string(name)); tit != inst.typedefs.end()) {
    return &tit->second;
  }
  return nullptr;
}

std::optional<int64_t> RtlLowerer::LookupParamI64(const sema::ElaboratedInstance& inst,
                                                  std::string_view pkg_scope,
                                                  std::string_view name) const {
  if (!pkg_scope.empty()) {
    if (const auto pit = design_.package_params.find(std::string(pkg_scope));
        pit != design_.package_params.end()) {
      if (const auto vit = pit->second.find(std::string(name)); vit != pit->second.end()) {
        if (const auto* lv = std::get_if<Logic4>(&vit->second); lv != nullptr) {
          if (const auto u = lv->ToU64(); u.has_value()) {
            return static_cast<int64_t>(*u);
          }
        }
      }
    }
    return std::nullopt;
  }
  if (const auto pit = inst.params.find(std::string(name)); pit != inst.params.end()) {
    if (const auto* lv = std::get_if<Logic4>(&pit->second); lv != nullptr) {
      if (const auto u = lv->ToU64(); u.has_value()) {
        return static_cast<int64_t>(*u);
      }
    }
  }
  return std::nullopt;
}

std::pair<uint32_t, bool> RtlLowerer::ResolveDataTypeWidthAndSign(
    const sema::ElaboratedInstance& inst, const DataType& dt) const {
  uint32_t base_w = 1u;
  bool sg = dt.is_signed;
  switch (dt.kind) {
    case BaseTypeKind::kLogic:
    case BaseTypeKind::kBit:
      base_w = 1u;
      break;
    case BaseTypeKind::kByte:
      base_w = 8u;
      break;
    case BaseTypeKind::kShortint:
      base_w = 16u;
      break;
    case BaseTypeKind::kInt:
    case BaseTypeKind::kInteger:
      base_w = 32u;
      break;
    case BaseTypeKind::kLongint:
    case BaseTypeKind::kTime:
    case BaseTypeKind::kReal:
      base_w = 64u;
      break;
    case BaseTypeKind::kNamed:
      if (const auto* rt = LookupTypedef(inst, dt.package_name, dt.type_name); rt != nullptr) {
        base_w = std::max<uint32_t>(1u, rt->width);
        sg = rt->is_signed;
      }
      break;
    default:
      base_w = 32u;
      break;
  }
  uint32_t total = base_w;
  if (!dt.packed_dims.empty()) {
    if (dt.kind == BaseTypeKind::kLogic || dt.kind == BaseTypeKind::kBit) {
      total = 1u;
    }
    for (const RangeDim& d : dt.packed_dims) {
      if (d.kind == RangeDim::Kind::kRange && d.msb != nullptr && d.lsb != nullptr) {
        const auto hi = TryEvalConstI64(inst, d.msb.get());
        const auto lo = TryEvalConstI64(inst, d.lsb.get());
        if (hi.has_value() && lo.has_value()) {
          total *= sv::base::ClampedRangeSpan(*hi, *lo);
        }
      } else if (d.kind == RangeDim::Kind::kSize && d.msb != nullptr) {
        if (const auto sz = TryEvalConstI64(inst, d.msb.get()); sz.has_value() && *sz > 0) {
          total *= static_cast<uint32_t>(*sz);
        }
      }
    }
  }
  return {std::max<uint32_t>(1u, total), sg};
}

Result<ValueId> RtlLowerer::LowerAssignPatternFields(
    const sema::ElaboratedInstance& inst, const AssignPatternExpr& pat,
    const std::unordered_map<std::string, ValueId>& env,
    const std::vector<sema::ResolvedStructField>& fields, SourceLoc loc) {
  std::vector<ValueId> vals(fields.size(), ValueId::Invalid());
  // Apply `default:` first if present.
  for (const PatternItem& item : pat.items) {
    if (item.key.has_value() && *item.key == "default" && item.value != nullptr) {
      SV_ASSIGN_OR_RETURN(ValueId dv, LowerExpr(inst, item.value.get(), env));
      for (size_t i = 0; i < fields.size(); ++i) {
        const uint32_t fw = std::max<uint32_t>(1u, fields[i].width);
        vals[i] = nl_.Resize(dv, fw, fields[i].is_signed, loc);
      }
      break;
    }
  }
  size_t pos_idx = 0;
  for (const PatternItem& item : pat.items) {
    if (item.value == nullptr || (item.key.has_value() && *item.key == "default")) {
      continue;
    }
    std::optional<size_t> fidx;
    if (item.key.has_value()) {
      const std::string& key_name = item.key.value();
      for (size_t i = 0; i < fields.size(); ++i) {
        if (fields[i].name == key_name) {
          fidx = i;
          break;
        }
      }
    } else if (pos_idx < fields.size()) {
      fidx = pos_idx++;
    }
    if (!fidx.has_value()) {
      continue;
    }
    const sema::ResolvedStructField& f = fields[*fidx];
    const uint32_t fw = std::max<uint32_t>(1u, f.width);
    ValueId fv = ValueId::Invalid();
    if (const auto* nested = std::get_if<AssignPatternExpr>(&item.value->node);
        nested != nullptr && !f.sub_fields.empty()) {
      SV_ASSIGN_OR_RETURN(fv, LowerAssignPatternFields(inst, *nested, env, f.sub_fields, loc));
    } else {
      SV_ASSIGN_OR_RETURN(fv, LowerExpr(inst, item.value.get(), env));
    }
    vals[*fidx] = nl_.Resize(fv, fw, f.is_signed, loc);
  }
  for (size_t i = 0; i < fields.size(); ++i) {
    if (!vals[i].IsValid()) {
      vals[i] =
          nl_.AddConstU64(std::max<uint32_t>(1u, fields[i].width), 0u, fields[i].is_signed, loc);
    }
  }
  return vals.size() == 1u ? vals[0] : nl_.AddConcat(std::move(vals), loc);
}

Result<ValueId> RtlLowerer::LowerAssignPattern(const sema::ElaboratedInstance& inst,
                                               const AssignPatternExpr& pat,
                                               const std::unordered_map<std::string, ValueId>& env,
                                               const SignalInfo* hint_sig, SourceLoc loc) {
  const std::vector<sema::ResolvedStructField>* fields = nullptr;
  uint32_t target_w = 0u;
  uint32_t elem_w = 0u;
  bool target_sg = false;

  if (!pat.target_type.empty()) {
    if (const auto* rt = LookupTypedef(inst, pat.package_scope, pat.target_type); rt != nullptr) {
      target_w = rt->width;
      elem_w = rt->packed_elem_width;
      target_sg = rt->is_signed;
      if (!rt->struct_fields.empty()) {
        fields = &rt->struct_fields;
      }
    }
  } else if (pat.target_data_type != nullptr) {
    const auto resolved = ResolveDataTypeWidthAndSign(inst, *pat.target_data_type);
    target_w = resolved.first;
    target_sg = resolved.second;
  } else if (hint_sig != nullptr) {
    target_w = hint_sig->width;
    elem_w = hint_sig->packed_elem_width;
    target_sg = hint_sig->is_signed;
    if (!hint_sig->struct_fields.empty()) {
      fields = &hint_sig->struct_fields;
    }
  }

  if (fields != nullptr && !fields->empty()) {
    return LowerAssignPatternFields(inst, pat, env, *fields, loc);
  }

  if (elem_w > 0u && target_w >= elem_w) {
    const uint32_t count = target_w / elem_w;
    std::vector<ValueId> elems(count, ValueId::Invalid());
    for (const PatternItem& item : pat.items) {
      if (item.key.has_value() && *item.key == "default" && item.value != nullptr) {
        SV_ASSIGN_OR_RETURN(ValueId dv, LowerExpr(inst, item.value.get(), env));
        const ValueId sized = nl_.Resize(dv, elem_w, target_sg, loc);
        for (uint32_t i = 0; i < count; ++i) {
          elems[i] = sized;
        }
        break;
      }
    }
    size_t pos_idx = 0;
    for (const PatternItem& item : pat.items) {
      if (item.value == nullptr || (item.key.has_value() && *item.key == "default")) {
        continue;
      }
      if (pos_idx >= count) {
        break;
      }
      SV_ASSIGN_OR_RETURN(ValueId ev, LowerExpr(inst, item.value.get(), env));
      elems[pos_idx++] = nl_.Resize(ev, elem_w, target_sg, loc);
    }
    for (uint32_t i = 0; i < count; ++i) {
      if (!elems[i].IsValid()) {
        elems[i] = nl_.AddConstU64(elem_w, 0u, target_sg, loc);
      }
    }
    return elems.size() == 1u ? elems[0] : nl_.AddConcat(std::move(elems), loc);
  }

  // Check for `default:` on a scalar/vector pattern (`'{default: '0}`, `logic [7:0]'{default:
  // 1'b1}`).
  const uint32_t fill_w =
      target_w > 0u
          ? target_w
          : static_cast<uint32_t>(std::max<int64_t>(
                1, pat.size_expr != nullptr ? TryEvalConstI64(inst, pat.size_expr.get()).value_or(1)
                                            : 1));
  for (const PatternItem& item : pat.items) {
    if (item.key.has_value() && *item.key == "default" && item.value != nullptr) {
      SV_ASSIGN_OR_RETURN(ValueId dv, LowerExpr(inst, item.value.get(), env));
      if (nl_.values[dv.Index()].width == 1u && fill_w > 1u) {
        if (nl_.values[dv.Index()].kind == ValueKind::kConst) {
          const Bit4 fill_b = nl_.values[dv.Index()].const_val.Bit(0);
          Logic4 out(fill_w, target_sg);
          for (uint32_t b = 0; b < fill_w; ++b) {
            out.SetBit(b, fill_b);
          }
          return nl_.AddConst(std::move(out), loc);
        }
        std::vector<ValueId> rep(fill_w, dv);
        return nl_.AddConcat(std::move(rep), loc);
      }
      return nl_.Resize(dv, fill_w, target_sg, loc);
    }
  }

  std::vector<ValueId> parts;
  parts.reserve(pat.items.size());
  for (const PatternItem& item : pat.items) {
    if (item.value == nullptr) {
      continue;
    }
    SV_ASSIGN_OR_RETURN(ValueId ev, LowerExpr(inst, item.value.get(), env));
    parts.push_back(ev);
  }
  if (parts.empty()) {
    return nl_.AddConstU64(fill_w, 0u, target_sg, loc);
  }
  ValueId cat = parts.size() == 1u ? parts[0] : nl_.AddConcat(std::move(parts), loc);
  if (target_w > 0u) {
    cat = nl_.Resize(cat, target_w, target_sg, loc);
  }
  return cat;
}

Result<ValueId> RtlLowerer::LowerBinaryOp(BinaryOp op, ValueId lv, ValueId rv, SourceLoc loc) {
  const uint32_t lw = nl_.values[lv.Index()].width;
  const uint32_t rw = nl_.values[rv.Index()].width;

  if (op == BinaryOp::kLogAnd) {
    return nl_.AddOp(NetOp::kLogAnd, 1u, false, {nl_.ToBool(lv, loc), nl_.ToBool(rv, loc)}, loc);
  }
  if (op == BinaryOp::kLogOr) {
    return nl_.AddOp(NetOp::kLogOr, 1u, false, {nl_.ToBool(lv, loc), nl_.ToBool(rv, loc)}, loc);
  }

  // IEEE 1800-2023 §11.4.10 & §11.6.1: shift result takes the LHS width and signedness,
  // while the RHS shift amount is self-determined and treated as unsigned.
  if (op == BinaryOp::kShl || op == BinaryOp::kAShl || op == BinaryOp::kShr ||
      op == BinaryOp::kAShr) {
    const bool lhs_signed = nl_.values[lv.Index()].is_signed;
    NetOp nop = NetOp::kShl;
    if (op == BinaryOp::kShr) {
      nop = NetOp::kLShr;
    } else if (op == BinaryOp::kAShr) {
      nop = lhs_signed ? NetOp::kAShr : NetOp::kLShr;
    }
    return nl_.AddOp(nop, lw, lhs_signed, {lv, rv}, loc);
  }

  const uint32_t w = std::max(lw, rw);
  const bool is_s = nl_.values[lv.Index()].is_signed && nl_.values[rv.Index()].is_signed;
  const ValueId a = nl_.Resize(lv, w, is_s, loc);
  const ValueId b = nl_.Resize(rv, w, is_s, loc);
  switch (op) {
    case BinaryOp::kAdd:
      return nl_.AddOp(NetOp::kAdd, w, is_s, {a, b}, loc);
    case BinaryOp::kSub:
      return nl_.AddOp(NetOp::kSub, w, is_s, {a, b}, loc);
    case BinaryOp::kMul:
      return nl_.AddOp(NetOp::kMul, w, is_s, {a, b}, loc);
    case BinaryOp::kDiv:
      return nl_.AddOp(is_s ? NetOp::kSDiv : NetOp::kUDiv, w, is_s, {a, b}, loc);
    case BinaryOp::kMod:
      return nl_.AddOp(is_s ? NetOp::kSMod : NetOp::kUMod, w, is_s, {a, b}, loc);
    case BinaryOp::kBitAnd:
      return nl_.AddOp(NetOp::kBitAnd, w, is_s, {a, b}, loc);
    case BinaryOp::kBitOr:
      return nl_.AddOp(NetOp::kBitOr, w, is_s, {a, b}, loc);
    case BinaryOp::kBitXor:
      return nl_.AddOp(NetOp::kBitXor, w, is_s, {a, b}, loc);
    case BinaryOp::kBitXnor:
      return nl_.AddOp(NetOp::kBitNot, w, is_s, {nl_.AddOp(NetOp::kBitXor, w, is_s, {a, b}, loc)},
                       loc);
    case BinaryOp::kEq:
      return nl_.AddOp(NetOp::kEq, 1u, false, {a, b}, loc);
    case BinaryOp::kNeq:
      return nl_.AddOp(NetOp::kNeq, 1u, false, {a, b}, loc);
    case BinaryOp::kWildEq:
    case BinaryOp::kWildNeq: {
      // IEEE 1800-2023 §11.4.6: mask out x/z/? don't-care bit positions from a constant RHS,
      // and fail closed on non-constant RHS where runtime wildcards cannot be represented.
      const ValueNode& b_node = nl_.values[b.Index()];
      if (b_node.kind != ValueKind::kConst) {
        return Fail("wildcard equality ('==?' / '!=?') requires a constant right-hand pattern",
                    loc);
      }
      const Logic4& pat = b_node.const_val;
      Logic4 care_mask(w, false);
      Logic4 expected_val(w, false);
      bool any_care = false;
      bool any_wild = false;
      for (uint32_t bit = 0; bit < w; ++bit) {
        const Bit4 pb = pat.Bit(bit);
        if (pb == Bit4::kX || pb == Bit4::kZ) {
          any_wild = true;
          care_mask.SetBit(bit, Bit4::kZero);
          expected_val.SetBit(bit, Bit4::kZero);
        } else {
          any_care = true;
          care_mask.SetBit(bit, Bit4::kOne);
          expected_val.SetBit(bit, pb);
        }
      }
      if (!any_care) {
        return nl_.AddConstU64(1u, (op == BinaryOp::kWildEq) ? 1u : 0u, false, loc);
      }
      if (!any_wild) {
        return nl_.AddOp(op == BinaryOp::kWildEq ? NetOp::kEq : NetOp::kNeq, 1u, false, {a, b},
                         loc);
      }
      const ValueId mask_v = nl_.AddConst(std::move(care_mask), loc);
      const ValueId exp_v = nl_.AddConst(std::move(expected_val), loc);
      const ValueId masked_a = nl_.AddOp(NetOp::kBitAnd, w, false, {a, mask_v}, loc);
      return nl_.AddOp(op == BinaryOp::kWildEq ? NetOp::kEq : NetOp::kNeq, 1u, false,
                       {masked_a, exp_v}, loc);
    }
    case BinaryOp::kCaseEq:
      return nl_.AddOp(NetOp::kCaseEq, 1u, false, {a, b}, loc);
    case BinaryOp::kCaseNeq:
      return nl_.AddOp(NetOp::kCaseNeq, 1u, false, {a, b}, loc);
    case BinaryOp::kLt:
      return nl_.AddOp(is_s ? NetOp::kSLt : NetOp::kULt, 1u, false, {a, b}, loc);
    case BinaryOp::kLe:
      return nl_.AddOp(is_s ? NetOp::kSLe : NetOp::kULe, 1u, false, {a, b}, loc);
    case BinaryOp::kGt:
      return nl_.AddOp(is_s ? NetOp::kSGt : NetOp::kUGt, 1u, false, {a, b}, loc);
    case BinaryOp::kGe:
      return nl_.AddOp(is_s ? NetOp::kSGe : NetOp::kUGe, 1u, false, {a, b}, loc);
    default:
      return a;
  }
}

std::optional<RtlLowerer::ArrayParamTable> RtlLowerer::ExtractArrayParamFromDecl(
    const sema::ElaboratedInstance& inst, const ParamDecl& pd) const {
  if (pd.unpacked_dims.empty() || pd.default_value == nullptr) {
    return std::nullopt;
  }
  ArrayParamTable tbl;
  if (pd.unpacked_dims[0].kind == RangeDim::Kind::kRange && pd.unpacked_dims[0].msb != nullptr &&
      pd.unpacked_dims[0].lsb != nullptr) {
    const auto l = TryEvalConstI64(inst, pd.unpacked_dims[0].msb.get());
    const auto r = TryEvalConstI64(inst, pd.unpacked_dims[0].lsb.get());
    if (l.has_value() && r.has_value()) {
      tbl.low_bound = std::min(*l, *r);
    }
  }
  if (!pd.type.packed_dims.empty() && pd.type.packed_dims[0].kind == RangeDim::Kind::kRange) {
    const auto msb = TryEvalConstI64(inst, pd.type.packed_dims[0].msb.get());
    const auto lsb = TryEvalConstI64(inst, pd.type.packed_dims[0].lsb.get());
    if (msb.has_value() && lsb.has_value() && *msb >= *lsb) {
      tbl.elem_width = static_cast<uint32_t>(*msb - *lsb + 1);
    }
  }
  if (const auto* pat = std::get_if<AssignPatternExpr>(&pd.default_value->node); pat != nullptr) {
    for (const PatternItem& item : pat->items) {
      if (auto lv = TryEvalConstLogic4(inst, item.value.get()); lv.has_value()) {
        tbl.elements.push_back(lv->Resize(tbl.elem_width, false));
      } else if (auto iv = TryEvalConstI64(inst, item.value.get()); iv.has_value()) {
        tbl.elements.push_back(Logic4::FromU64(tbl.elem_width, static_cast<uint64_t>(*iv)));
      }
    }
  }
  if (tbl.elements.empty()) {
    return std::nullopt;
  }
  return tbl;
}

std::optional<RtlLowerer::ArrayParamTable> RtlLowerer::LookupArrayParamTable(
    const sema::ElaboratedInstance& inst, std::string_view pkg_scope, std::string_view name) const {
  if (pkg_scope.empty() && inst.decl != nullptr) {
    for (const ParamDecl& pd : inst.decl->params) {
      if (pd.name == name) {
        if (auto t = ExtractArrayParamFromDecl(inst, pd); t.has_value()) {
          return t;
        }
      }
    }
    for (const ModuleItem& item : inst.decl->items) {
      if (const auto* pd = std::get_if<ParamDecl>(&item.node); pd != nullptr && pd->name == name) {
        if (auto t = ExtractArrayParamFromDecl(inst, *pd); t.has_value()) {
          return t;
        }
      }
    }
  }
  auto search_pkg = [&](const PackageDecl* pkg) -> std::optional<ArrayParamTable> {
    if (pkg == nullptr) {
      return std::nullopt;
    }
    for (const ModuleItem& item : pkg->items) {
      if (const auto* pd = std::get_if<ParamDecl>(&item.node); pd != nullptr && pd->name == name) {
        if (auto t = ExtractArrayParamFromDecl(inst, *pd); t.has_value()) {
          return t;
        }
      }
    }
    return std::nullopt;
  };
  if (!pkg_scope.empty()) {
    if (auto pit = design_.packages.find(std::string(pkg_scope)); pit != design_.packages.end()) {
      return search_pkg(pit->second);
    }
    return std::nullopt;
  }
  if (inst.decl != nullptr) {
    for (const ModuleItem& item : inst.decl->items) {
      if (const auto* imp = std::get_if<ImportDecl>(&item.node); imp != nullptr) {
        if (imp->symbol_name == "*" || imp->symbol_name == name) {
          if (auto pit = design_.packages.find(imp->package_name); pit != design_.packages.end()) {
            if (auto t = search_pkg(pit->second); t.has_value()) {
              return t;
            }
          }
        }
      }
    }
  }
  for (const ImportDecl& imp : design_.unit_imports) {
    if (imp.symbol_name == "*" || imp.symbol_name == name) {
      if (auto pit = design_.packages.find(imp.package_name); pit != design_.packages.end()) {
        if (auto t = search_pkg(pit->second); t.has_value()) {
          return t;
        }
      }
    }
  }
  return std::nullopt;
}

std::optional<Logic4> RtlLowerer::TryEvalConstLogic4(const sema::ElaboratedInstance& inst,
                                                     const Expr* e) const {
  if (e == nullptr) {
    return std::nullopt;
  }
  if (const auto* lit = std::get_if<IntLiteralExpr>(&e->node); lit != nullptr) {
    return Logic4::ParseSvLiteral(lit->raw);
  }
  if (const auto* id = std::get_if<IdentExpr>(&e->node); id != nullptr) {
    if (auto it = inst.params.find(id->name); it != inst.params.end()) {
      if (const auto* lv = std::get_if<Logic4>(&it->second); lv != nullptr) {
        return *lv;
      }
    }
    if (auto it = inst.enum_constants.find(id->name); it != inst.enum_constants.end()) {
      return it->second;
    }
  }
  return std::nullopt;
}

std::optional<int64_t> RtlLowerer::TryEvalConstI64(const sema::ElaboratedInstance& inst,
                                                   const Expr* e) const {
  static const std::unordered_map<std::string, int64_t> kEmpty;
  return TryEvalConstI64WithVars(inst, e, kEmpty);
}

std::optional<int64_t> RtlLowerer::TryEvalConstI64WithVars(
    const sema::ElaboratedInstance& inst, const Expr* e,
    const std::unordered_map<std::string, int64_t>& vars) const {
  if (e == nullptr) {
    return std::nullopt;
  }
  if (const auto* lit = std::get_if<IntLiteralExpr>(&e->node); lit != nullptr) {
    if (auto lv = Logic4::ParseSvLiteral(lit->raw); lv.has_value()) {
      if (auto u = lv->ToU64(); u.has_value()) {
        return static_cast<int64_t>(*u);
      }
    }
    return std::nullopt;
  }
  if (const auto* id = std::get_if<IdentExpr>(&e->node); id != nullptr) {
    if (!id->package_scope.empty()) {
      return LookupParamI64(inst, id->package_scope, id->name);
    }
    if (auto vit = vars.find(id->name); vit != vars.end()) {
      return vit->second;
    }
    if (auto ait = active_loop_consts_.find(id->name); ait != active_loop_consts_.end()) {
      return ait->second;
    }
    if (cur_gen_ctx_ != nullptr) {
      if (auto git = cur_gen_ctx_->params.find(id->name); git != cur_gen_ctx_->params.end()) {
        if (const auto* lv = std::get_if<Logic4>(&git->second); lv != nullptr) {
          if (auto u = lv->ToU64(); u.has_value()) {
            return static_cast<int64_t>(*u);
          }
        }
      }
    }
    if (auto pit = inst.params.find(id->name); pit != inst.params.end()) {
      if (const auto* lv = std::get_if<Logic4>(&pit->second); lv != nullptr) {
        if (auto u = lv->ToU64(); u.has_value()) {
          return static_cast<int64_t>(*u);
        }
      }
    }
    return std::nullopt;
  }
  if (const auto* u = std::get_if<UnaryExpr>(&e->node); u != nullptr) {
    auto v = TryEvalConstI64WithVars(inst, u->operand.get(), vars);
    if (!v.has_value()) {
      return std::nullopt;
    }
    if (u->op == UnaryOp::kMinus) {
      return -*v;
    }
    if (u->op == UnaryOp::kLogNot) {
      return (*v == 0) ? 1 : 0;
    }
    return v;
  }
  if (const auto* b = std::get_if<BinaryExpr>(&e->node); b != nullptr) {
    auto l = TryEvalConstI64WithVars(inst, b->lhs.get(), vars);
    auto r = TryEvalConstI64WithVars(inst, b->rhs.get(), vars);
    if (!l.has_value() || !r.has_value()) {
      return std::nullopt;
    }
    switch (b->op) {
      case BinaryOp::kAdd:
        return *l + *r;
      case BinaryOp::kSub:
        return *l - *r;
      case BinaryOp::kMul:
        return *l * *r;
      case BinaryOp::kEq:
        return (*l == *r) ? 1 : 0;
      case BinaryOp::kNeq:
        return (*l != *r) ? 1 : 0;
      case BinaryOp::kLt:
        return (*l < *r) ? 1 : 0;
      case BinaryOp::kLe:
        return (*l <= *r) ? 1 : 0;
      case BinaryOp::kGt:
        return (*l > *r) ? 1 : 0;
      case BinaryOp::kGe:
        return (*l >= *r) ? 1 : 0;
      default:
        return std::nullopt;
    }
  }
  if (const auto* c = std::get_if<CastExpr>(&e->node); c != nullptr) {
    auto v = TryEvalConstI64WithVars(inst, c->operand.get(), vars);
    if (!v.has_value()) {
      return std::nullopt;
    }
    if (c->width_expr != nullptr) {
      if (auto w = TryEvalConstI64WithVars(inst, c->width_expr.get(), vars);
          w.has_value() && *w > 0 && *w < 64) {
        const uint64_t mask = (uint64_t{1} << static_cast<uint32_t>(*w)) - 1u;
        return static_cast<int64_t>(static_cast<uint64_t>(*v) & mask);
      }
    }
    return v;
  }
  return std::nullopt;
}

}  // namespace sv::ir_rtl::detail
