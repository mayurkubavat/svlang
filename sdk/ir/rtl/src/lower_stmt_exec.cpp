/// @file
/// @brief Procedural statement symbolic execution, loop unrolling, and packed/unpacked
///        LHS assignment lowering (`sv::ir_rtl`).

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

Status RtlLowerer::ExecStmt(const sema::ElaboratedInstance& inst, const Stmt* stmt,
                            ValueId path_cond, std::unordered_map<std::string, ValueId>& env,
                            bool is_seq, std::optional<ClockSpec> clk) {
  if (stmt == nullptr) {
    return OkStatus();
  }
  return std::visit(
      [&](const auto& node) -> Status {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, EmptyStmt>) {
          return OkStatus();
        } else if constexpr (std::is_same_v<T, BlockStmt>) {
          for (const VarDecl& lv : node.local_vars) {
            const auto [lw, lsg] = ResolveDataTypeWidthAndSign(inst, lv.type);
            ValueId init_v = nl_.AddConstU64(lw, 0, lsg, lv.loc);
            if (lv.init != nullptr) {
              SV_ASSIGN_OR_RETURN(ValueId raw_init, LowerExpr(inst, lv.init.get(), env));
              init_v = nl_.Resize(raw_init, lw, lsg, lv.loc);
            }
            env[lv.name] = init_v;
          }
          for (const StmtPtr& s : node.stmts) {
            SV_RETURN_IF_ERROR(ExecStmt(inst, s.get(), path_cond, env, is_seq, clk));
          }
          return OkStatus();
        } else if constexpr (std::is_same_v<T, EventCtrlStmt>) {
          return ExecStmt(inst, node.body.get(), path_cond, env, is_seq, clk);
        } else if constexpr (std::is_same_v<T, AssignStmt>) {
          const SignalInfo* prev_tgt = cur_target_sig_;
          if (node.lhs != nullptr) {
            if (const auto* lid = std::get_if<IdentExpr>(&node.lhs->node); lid != nullptr) {
              if (const auto sit = signals_.find(ResolveScopedKey(inst, lid->name));
                  sit != signals_.end()) {
                cur_target_sig_ = &sit->second;
              }
            }
          }
          auto rhs_res = LowerExpr(inst, node.rhs.get(), env);
          cur_target_sig_ = prev_tgt;
          SV_ASSIGN_OR_RETURN(ValueId rhs_v, std::move(rhs_res));
          return AssignLhs(inst, node.lhs.get(), rhs_v, node.compound_op, path_cond, env, is_seq,
                           clk, stmt->loc);
        } else if constexpr (std::is_same_v<T, ExprStmt>) {
          if (node.expr != nullptr) {
            if (const auto* ae = std::get_if<AssignExpr>(&node.expr->node); ae != nullptr) {
              SV_ASSIGN_OR_RETURN(ValueId rhs_v, LowerExpr(inst, ae->rhs.get(), env));
              return AssignLhs(inst, ae->lhs.get(), rhs_v, ae->compound_op, path_cond, env, is_seq,
                               clk, stmt->loc);
            }
          }
          return OkStatus();
        } else if constexpr (std::is_same_v<T, IfStmt>) {
          SV_ASSIGN_OR_RETURN(ValueId c_raw, LowerExpr(inst, node.cond.get(), env));
          const ValueId cond = nl_.ToBool(c_raw, stmt->loc);
          auto then_env = env;
          auto else_env = env;
          const ValueId then_pc =
              nl_.AddOp(NetOp::kLogAnd, 1u, false, {path_cond, cond}, stmt->loc);
          const ValueId ncond = nl_.AddOp(NetOp::kLogNot, 1u, false, {cond}, stmt->loc);
          const ValueId else_pc =
              nl_.AddOp(NetOp::kLogAnd, 1u, false, {path_cond, ncond}, stmt->loc);
          SV_RETURN_IF_ERROR(
              ExecStmt(inst, node.then_branch.get(), then_pc, then_env, is_seq, clk));
          SV_RETURN_IF_ERROR(
              ExecStmt(inst, node.else_branch.get(), else_pc, else_env, is_seq, clk));
          for (auto& [k, cur_v] : env) {
            const ValueId tv = then_env.at(k);
            const ValueId ev = else_env.at(k);
            if (tv != ev) {
              cur_v = nl_.AddMux(cond, tv, ev, stmt->loc);
            } else {
              cur_v = tv;
            }
          }
          return OkStatus();
        } else if constexpr (std::is_same_v<T, CaseStmt>) {
          SV_ASSIGN_OR_RETURN(ValueId sel_v, LowerExpr(inst, node.selector.get(), env));
          const Stmt* default_body = nullptr;
          std::vector<std::pair<ValueId, std::unordered_map<std::string, ValueId>>> branches;
          ValueId any_matched = nl_.AddConstU64(1, 0, false, stmt->loc);

          for (const CaseItem& ci : node.items) {
            if (ci.is_default) {
              default_body = ci.body.get();
              continue;
            }
            ValueId match_i = nl_.AddConstU64(1, 0, false, stmt->loc);
            for (const ExprPtr& pat : ci.patterns) {
              SV_ASSIGN_OR_RETURN(ValueId pv, LowerExpr(inst, pat.get(), env));
              const uint32_t w =
                  std::max(nl_.values[sel_v.Index()].width, nl_.values[pv.Index()].width);
              const ValueId eq = nl_.AddOp(NetOp::kEq, 1u, false,
                                           {nl_.Resize(sel_v, w), nl_.Resize(pv, w)}, stmt->loc);
              match_i = nl_.AddOp(NetOp::kLogOr, 1u, false, {match_i, eq}, stmt->loc);
            }
            const ValueId not_prev = nl_.AddOp(NetOp::kLogNot, 1u, false, {any_matched}, stmt->loc);
            const ValueId active_i =
                nl_.AddOp(NetOp::kLogAnd, 1u, false, {not_prev, match_i}, stmt->loc);
            any_matched = nl_.AddOp(NetOp::kLogOr, 1u, false, {any_matched, match_i}, stmt->loc);
            auto b_env = env;
            const ValueId b_pc =
                nl_.AddOp(NetOp::kLogAnd, 1u, false, {path_cond, active_i}, stmt->loc);
            SV_RETURN_IF_ERROR(ExecStmt(inst, ci.body.get(), b_pc, b_env, is_seq, clk));
            branches.emplace_back(active_i, std::move(b_env));
          }

          auto def_env = env;
          if (default_body != nullptr) {
            const ValueId def_cond = nl_.AddOp(NetOp::kLogNot, 1u, false, {any_matched}, stmt->loc);
            const ValueId def_pc =
                nl_.AddOp(NetOp::kLogAnd, 1u, false, {path_cond, def_cond}, stmt->loc);
            SV_RETURN_IF_ERROR(ExecStmt(inst, default_body, def_pc, def_env, is_seq, clk));
          }
          for (auto& [k, cur_v] : env) {
            ValueId merged_v = cur_v;
            if (const auto dit = def_env.find(k); dit != def_env.end()) {
              merged_v = dit->second;
            }
            for (size_t bi = branches.size(); bi > 0; --bi) {
              const auto& [bcond, benv] = branches[bi - 1];
              if (const auto bit = benv.find(k); bit != benv.end() && bit->second != merged_v) {
                merged_v = nl_.AddMux(bcond, bit->second, merged_v, stmt->loc);
              }
            }
            cur_v = merged_v;
          }
          return OkStatus();
        } else if constexpr (std::is_same_v<T, ForStmt>) {
          // Static constant-bounded `for` unrolling.
          auto loop_env = env;
          const auto saved_loop_consts = active_loop_consts_;
          std::unordered_map<std::string, int64_t> loop_consts;
          for (const VarDecl& iv : node.init_vars) {
            const int64_t v = TryEvalConstI64(inst, iv.init.get()).value_or(0);
            loop_consts[iv.name] = v;
            active_loop_consts_[iv.name] = v;
            loop_env[iv.name] = nl_.AddConstU64(32, static_cast<uint64_t>(v), true, iv.loc);
          }
          for (const StmtPtr& is : node.init_stmts) {
            if (const auto* as = std::get_if<AssignStmt>(&is->node); as != nullptr) {
              if (const auto* id = std::get_if<IdentExpr>(&as->lhs->node); id != nullptr) {
                const int64_t v = TryEvalConstI64(inst, as->rhs.get()).value_or(0);
                loop_consts[id->name] = v;
                active_loop_consts_[id->name] = v;
                loop_env[id->name] = nl_.AddConstU64(32, static_cast<uint64_t>(v), true, is->loc);
              }
            }
          }
          for (uint32_t iter = 0; iter < opts_.max_loop_iters; ++iter) {
            if (node.cond != nullptr) {
              const auto cv = TryEvalConstI64WithVars(inst, node.cond.get(), loop_consts);
              if (!cv.has_value() || *cv == 0) {
                break;
              }
            }
            Status body_st = ExecStmt(inst, node.body.get(), path_cond, loop_env, is_seq, clk);
            if (!body_st.has_value()) {
              active_loop_consts_ = saved_loop_consts;
              return body_st;
            }
            for (const StmtPtr& ss : node.step_stmts) {
              ApplyLoopStep(inst, ss.get(), loop_consts, loop_env);
            }
            for (const auto& [k, v] : loop_consts) {
              active_loop_consts_[k] = v;
            }
          }
          active_loop_consts_ = saved_loop_consts;
          for (auto& [k, v] : env) {
            if (auto it = loop_env.find(k); it != loop_env.end()) {
              v = it->second;
            }
          }
          return OkStatus();
        } else if constexpr (std::is_same_v<T, ForeachStmt>) {
          // Static unrolling of `foreach (arr[i, j])` (IEEE §12.7.3).
          std::vector<std::pair<int64_t, int64_t>> dims;
          size_t leading_indices = 0;
          const Expr* base_e = node.array_expr.get();
          while (base_e != nullptr) {
            if (const auto* ix = std::get_if<IndexExpr>(&base_e->node); ix != nullptr) {
              ++leading_indices;
              base_e = ix->base.get();
            } else {
              break;
            }
          }
          if (base_e != nullptr) {
            if (const auto* id = std::get_if<IdentExpr>(&base_e->node); id != nullptr) {
              const std::string key = ResolveScopedKey(inst, id->name);
              if (const auto sit = signals_.find(key); sit != signals_.end()) {
                const SignalInfo& si = sit->second;
                for (const sema::ResolvedUnpackedDim& ud : si.unpacked_dims) {
                  if (ud.count > 0u) {
                    dims.emplace_back(ud.left, ud.right);
                  }
                }
                if (!si.packed_dims.empty()) {
                  for (const auto& [hi, lo] : si.packed_dims) {
                    dims.emplace_back(hi, lo);
                  }
                } else if (si.width > 1u) {
                  dims.emplace_back(si.msb, si.lsb);
                }
              } else if (auto tbl = LookupArrayParamTable(inst, id->package_scope, id->name);
                         tbl.has_value() && !tbl->elements.empty()) {
                dims.emplace_back(tbl->low_bound,
                                  tbl->low_bound + static_cast<int64_t>(tbl->elements.size()) - 1);
              }
            }
          }
          auto loop_env = env;
          const auto saved_loop_consts = active_loop_consts_;
          uint32_t total_iters = 0;
          auto run_dim = [&](const auto& self, size_t d) -> Status {
            if (d >= node.loop_vars.size()) {
              if (++total_iters > opts_.max_loop_iters) {
                return OkStatus();
              }
              return ExecStmt(inst, node.body.get(), path_cond, loop_env, is_seq, clk);
            }
            const std::string& lvar = node.loop_vars[d];
            if (lvar.empty()) {
              // IEEE §12.7.3: omitted loop variable performs no iteration for this dimension,
              // passing straight through to inner dimensions.
              return self(self, d + 1u);
            }
            const size_t dim_idx = leading_indices + d;
            if (dim_idx >= dims.size()) {
              return OkStatus();
            }
            const int64_t left = dims[dim_idx].first;
            const int64_t right = dims[dim_idx].second;
            const int64_t step = (left <= right) ? 1 : -1;
            for (int64_t v = left;; v += step) {
              if (total_iters >= opts_.max_loop_iters) {
                break;
              }
              active_loop_consts_[lvar] = v;
              loop_env[lvar] = nl_.AddConstU64(32, static_cast<uint64_t>(v), true, stmt->loc);
              SV_RETURN_IF_ERROR(self(self, d + 1u));
              if (v == right) {
                break;
              }
            }
            return OkStatus();
          };
          Status st = run_dim(run_dim, 0u);
          active_loop_consts_ = saved_loop_consts;
          if (!st.has_value()) {
            return st;
          }
          for (auto& [k, v] : env) {
            if (auto it = loop_env.find(k); it != loop_env.end()) {
              v = it->second;
            }
          }
          return OkStatus();
        } else if constexpr (std::is_same_v<T, ImmediateAssertStmt>) {
          SV_ASSIGN_OR_RETURN(ValueId c_raw, LowerExpr(inst, node.cond.get(), env));
          const ValueId cond = nl_.ToBool(c_raw, stmt->loc);
          Check chk;
          chk.kind = (node.kind == ImmediateAssertStmt::Kind::kAssume)
                         ? CheckKind::kAssume
                         : ((node.kind == ImmediateAssertStmt::Kind::kCover) ? CheckKind::kCover
                                                                             : CheckKind::kAssert);
          chk.name = node.label.empty() ? sv::Format("{}.chk_{}", inst.full_path, nl_.checks.size())
                                        : sv::Format("{}.{}", inst.full_path, node.label);
          chk.clock = clk;
          chk.enable = path_cond;
          chk.cond = cond;
          chk.is_concurrent = false;
          chk.loc = stmt->loc;
          nl_.checks.push_back(std::move(chk));
          return OkStatus();
        }
        return OkStatus();
      },
      stmt->node);
}

void RtlLowerer::ApplyLoopStep(const sema::ElaboratedInstance& inst, const Stmt* step,
                               std::unordered_map<std::string, int64_t>& loop_consts,
                               std::unordered_map<std::string, ValueId>& loop_env) {
  if (step == nullptr) {
    return;
  }
  if (const auto* as = std::get_if<AssignStmt>(&step->node); as != nullptr) {
    if (const auto* id = std::get_if<IdentExpr>(&as->lhs->node); id != nullptr) {
      if (as->compound_op.has_value()) {
        const int64_t rhs = TryEvalConstI64WithVars(inst, as->rhs.get(), loop_consts).value_or(1);
        if (*as->compound_op == BinaryOp::kAdd) {
          loop_consts[id->name] += rhs;
        } else if (*as->compound_op == BinaryOp::kSub) {
          loop_consts[id->name] -= rhs;
        }
      } else if (auto nv = TryEvalConstI64WithVars(inst, as->rhs.get(), loop_consts);
                 nv.has_value()) {
        loop_consts[id->name] = *nv;
      }
      loop_env[id->name] =
          nl_.AddConstU64(32, static_cast<uint64_t>(loop_consts[id->name]), true, step->loc);
    }
  } else if (const auto* es = std::get_if<ExprStmt>(&step->node);
             es != nullptr && es->expr != nullptr) {
    if (const auto* u = std::get_if<UnaryExpr>(&es->expr->node); u != nullptr) {
      if (const auto* id = std::get_if<IdentExpr>(&u->operand->node); id != nullptr) {
        if (u->op == UnaryOp::kPostInc || u->op == UnaryOp::kPreInc) {
          loop_consts[id->name] += 1;
        } else if (u->op == UnaryOp::kPostDec || u->op == UnaryOp::kPreDec) {
          loop_consts[id->name] -= 1;
        }
        loop_env[id->name] =
            nl_.AddConstU64(32, static_cast<uint64_t>(loop_consts[id->name]), true, step->loc);
      }
    }
  }
}

Result<std::optional<RtlLowerer::PackedTarget>> RtlLowerer::ResolvePackedTarget(
    const sema::ElaboratedInstance& inst, const Expr* e,
    const std::unordered_map<std::string, ValueId>& env, SourceLoc loc) const {
  if (e == nullptr) {
    return std::optional<PackedTarget>{std::nullopt};
  }
  if (const auto* id = std::get_if<IdentExpr>(&e->node); id != nullptr) {
    const std::string key = ResolveScopedKey(inst, id->name);
    if (const auto sit = signals_.find(key); sit != signals_.end()) {
      const SignalInfo& si = sit->second;
      if (si.mem_id.has_value()) {
        return std::optional<PackedTarget>{std::nullopt};
      }
      const uint32_t w = si.width == 0 ? 1u : si.width;
      return std::optional<PackedTarget>{PackedTarget{
          .env_key = key,
          .total_width = w,
          .total_signed = si.is_signed,
          .lo = 0u,
          .hi = w - 1u,
          .fields = &si.struct_fields,
          .logical_msb = si.msb,
          .logical_lsb = si.lsb,
          .out_of_bounds = false,
      }};
    }
    if (const auto eit = env.find(id->name); eit != env.end()) {
      const ValueNode& vn = nl_.values[eit->second.Index()];
      const uint32_t w = vn.width == 0 ? 1u : vn.width;
      return std::optional<PackedTarget>{PackedTarget{
          .env_key = id->name,
          .total_width = w,
          .total_signed = vn.is_signed,
          .lo = 0u,
          .hi = w - 1u,
          .fields = nullptr,
          .logical_msb = static_cast<int32_t>(w) - 1,
          .logical_lsb = 0,
          .out_of_bounds = false,
      }};
    }
    return std::optional<PackedTarget>{std::nullopt};
  }
  if (const auto* mem = std::get_if<MemberExpr>(&e->node); mem != nullptr) {
    SV_ASSIGN_OR_RETURN(auto base_opt, ResolvePackedTarget(inst, mem->base.get(), env, loc));
    if (!base_opt.has_value()) {
      return std::optional<PackedTarget>{std::nullopt};
    }
    if (base_opt->fields == nullptr) {
      return Fail(sv::Format("cannot select member '{}' on non-struct target", mem->member), loc);
    }
    for (const sema::ResolvedStructField& f : *base_opt->fields) {
      if (f.name == mem->member && f.width > 0) {
        PackedTarget out = *base_opt;
        out.lo = base_opt->lo + f.lsb_offset;
        out.hi = out.lo + f.width - 1u;
        out.fields = &f.sub_fields;
        out.logical_msb = static_cast<int32_t>(f.width) - 1;
        out.logical_lsb = 0;
        return std::optional<PackedTarget>{std::move(out)};
      }
    }
    return Fail(sv::Format("unknown packed struct member '{}'", mem->member), loc);
  }
  if (const auto* sl = std::get_if<SliceExpr>(&e->node); sl != nullptr) {
    SV_ASSIGN_OR_RETURN(auto base_opt, ResolvePackedTarget(inst, sl->base.get(), env, loc));
    if (!base_opt.has_value()) {
      return std::optional<PackedTarget>{std::nullopt};
    }
    const bool descending = (base_opt->logical_msb >= base_opt->logical_lsb);
    std::optional<int64_t> hi_v;
    std::optional<int64_t> lo_v;
    if (sl->kind == SliceKind::kConstRange) {
      hi_v = TryEvalConstI64(inst, sl->lhs.get());
      lo_v = TryEvalConstI64(inst, sl->rhs.get());
      if (!hi_v.has_value() || !lo_v.has_value()) {
        return Fail("non-constant part-select range on assignment LHS", loc);
      }
    } else if (sl->kind == SliceKind::kIndexedPlus || sl->kind == SliceKind::kIndexedMinus) {
      const auto w_v = TryEvalConstI64(inst, sl->rhs.get());
      if (!w_v.has_value() || *w_v <= 0) {
        return Fail("non-constant or non-positive indexed part-select width", loc);
      }
      const auto base_v = TryEvalConstI64(inst, sl->lhs.get());
      if (!base_v.has_value()) {
        // Dynamic indexed part-select handled separately by WriteDynamicPackedSlice.
        return std::optional<PackedTarget>{std::nullopt};
      }
      const bool is_plus = (sl->kind == SliceKind::kIndexedPlus);
      if (descending) {
        lo_v = is_plus ? *base_v : (*base_v - *w_v + 1);
        hi_v = is_plus ? (*base_v + *w_v - 1) : *base_v;
      } else {
        hi_v = is_plus ? *base_v : (*base_v - *w_v + 1);
        lo_v = is_plus ? (*base_v + *w_v - 1) : *base_v;
      }
    }
    if (!hi_v.has_value() || !lo_v.has_value()) {
      return Fail("unsupported part-select form on assignment LHS", loc);
    }
    const uint32_t parent_w = base_opt->hi - base_opt->lo + 1u;
    int64_t rel_lo = 0;
    int64_t rel_hi = 0;
    if (descending) {
      if (*hi_v < *lo_v) {
        return Fail(sv::Format("part-select [{}:{}] is reversed", *hi_v, *lo_v), loc);
      }
      rel_lo = *lo_v - base_opt->logical_lsb;
      rel_hi = *hi_v - base_opt->logical_lsb;
    } else {
      if (*hi_v > *lo_v) {
        return Fail(sv::Format("part-select [{}:{}] is reversed", *hi_v, *lo_v), loc);
      }
      rel_hi = base_opt->logical_lsb - *hi_v;
      rel_lo = base_opt->logical_lsb - *lo_v;
    }
    if (rel_lo < 0 || rel_hi < 0 || std::cmp_greater_equal(rel_hi, parent_w)) {
      if (rel_hi < 0 || std::cmp_greater_equal(rel_lo, parent_w)) {
        PackedTarget out = *base_opt;
        out.out_of_bounds = true;
        return std::optional<PackedTarget>{std::move(out)};
      }
      return Fail(sv::Format("part-select [{}:{}] is out of range for target width {}", *hi_v,
                             *lo_v, parent_w),
                  loc);
    }
    PackedTarget out = *base_opt;
    out.lo = base_opt->lo + static_cast<uint32_t>(rel_lo);
    out.hi = base_opt->lo + static_cast<uint32_t>(rel_hi);
    out.fields = nullptr;
    out.logical_msb = static_cast<int32_t>(out.hi - out.lo);
    out.logical_lsb = 0;
    return std::optional<PackedTarget>{std::move(out)};
  }
  if (const auto* idx = std::get_if<IndexExpr>(&e->node); idx != nullptr) {
    if (auto pr = ResolvePackedIndexRange(inst, e); pr.has_value()) {
      const SignalInfo& si = signals_.at(pr->key);
      const uint32_t w = si.width == 0 ? 1u : si.width;
      return std::optional<PackedTarget>{PackedTarget{
          .env_key = pr->key,
          .total_width = w,
          .total_signed = si.is_signed,
          .lo = pr->lo,
          .hi = pr->hi,
          .fields = nullptr,
          .logical_msb = static_cast<int32_t>(pr->hi - pr->lo),
          .logical_lsb = 0,
          .out_of_bounds = false,
      }};
    }
    SV_ASSIGN_OR_RETURN(auto base_opt, ResolvePackedTarget(inst, idx->base.get(), env, loc));
    if (!base_opt.has_value()) {
      return std::optional<PackedTarget>{std::nullopt};
    }
    if (const auto cv = TryEvalConstI64(inst, idx->index.get()); cv.has_value()) {
      const uint32_t parent_w = base_opt->hi - base_opt->lo + 1u;
      const int64_t norm = (base_opt->logical_msb >= base_opt->logical_lsb)
                               ? (*cv - base_opt->logical_lsb)
                               : (base_opt->logical_lsb - *cv);
      if (norm < 0 || std::cmp_greater_equal(norm, parent_w)) {
        PackedTarget out = *base_opt;
        out.out_of_bounds = true;
        return std::optional<PackedTarget>{std::move(out)};
      }
      PackedTarget out = *base_opt;
      out.lo = base_opt->lo + static_cast<uint32_t>(norm);
      out.hi = out.lo;
      out.fields = nullptr;
      out.logical_msb = 0;
      out.logical_lsb = 0;
      return std::optional<PackedTarget>{std::move(out)};
    }
    return std::optional<PackedTarget>{std::nullopt};
  }
  return std::optional<PackedTarget>{std::nullopt};
}

Result<uint32_t> RtlLowerer::ResolveLhsWidth(const sema::ElaboratedInstance& inst, const Expr* e,
                                             const std::unordered_map<std::string, ValueId>& env,
                                             SourceLoc loc) const {
  if (e == nullptr) {
    return Fail("null expression in assignment LHS", loc);
  }
  if (const auto* cat = std::get_if<ConcatExpr>(&e->node); cat != nullptr) {
    if (cat->elements.empty()) {
      return Fail("empty concatenation on assignment LHS", loc);
    }
    uint32_t total = 0u;
    for (const ExprPtr& el : cat->elements) {
      SV_ASSIGN_OR_RETURN(uint32_t ew, ResolveLhsWidth(inst, el.get(), env, loc));
      total += ew;
    }
    if (total == 0u) {
      return Fail("zero-width concatenation on assignment LHS", loc);
    }
    return total;
  }
  if (const auto* idx = std::get_if<IndexExpr>(&e->node); idx != nullptr) {
    const Expr* cur = e;
    while (cur != nullptr) {
      if (const auto* ix = std::get_if<IndexExpr>(&cur->node); ix != nullptr) {
        cur = ix->base.get();
      } else {
        break;
      }
    }
    if (cur != nullptr) {
      if (const auto* bid = std::get_if<IdentExpr>(&cur->node); bid != nullptr) {
        const std::string key = ResolveScopedKey(inst, bid->name);
        if (const auto sit = signals_.find(key); sit != signals_.end()) {
          if (const auto mid = sit->second.mem_id; mid.has_value()) {
            return nl_.memories[mid->Index()].data_width;
          }
        }
      }
    }
    SV_ASSIGN_OR_RETURN(auto pt, ResolvePackedTarget(inst, e, env, loc));
    if (pt.has_value()) {
      return pt->out_of_bounds ? 1u : (pt->hi - pt->lo + 1u);
    }
    return 1u;
  }
  if (const auto* sl = std::get_if<SliceExpr>(&e->node); sl != nullptr) {
    SV_ASSIGN_OR_RETURN(auto pt, ResolvePackedTarget(inst, e, env, loc));
    if (pt.has_value()) {
      return pt->hi - pt->lo + 1u;
    }
    if (sl->kind == SliceKind::kIndexedPlus || sl->kind == SliceKind::kIndexedMinus) {
      if (const auto w_v = TryEvalConstI64(inst, sl->rhs.get()); w_v.has_value() && *w_v > 0) {
        return static_cast<uint32_t>(*w_v);
      }
    }
    return Fail("cannot determine width of part-select on assignment LHS", loc);
  }
  SV_ASSIGN_OR_RETURN(auto pt, ResolvePackedTarget(inst, e, env, loc));
  if (pt.has_value()) {
    return pt->hi - pt->lo + 1u;
  }
  return Fail("unsupported expression in assignment LHS", loc);
}

Status RtlLowerer::WritePackedTarget(const PackedTarget& pt, ValueId rhs_v,
                                     std::optional<BinaryOp> compound_op,
                                     std::unordered_map<std::string, ValueId>& env, SourceLoc loc) {
  if (pt.out_of_bounds) {
    return OkStatus();
  }
  const uint32_t w = pt.total_width == 0 ? 1u : pt.total_width;
  ValueId cur_val = ValueId::Invalid();
  if (const auto eit = env.find(pt.env_key); eit != env.end()) {
    cur_val = eit->second;
  } else if (const auto sit = signals_.find(pt.env_key);
             sit != signals_.end() && sit->second.value.IsValid()) {
    cur_val = sit->second.value;
  } else {
    cur_val = nl_.AddConstU64(w, 0, pt.total_signed, loc);
  }
  cur_val = nl_.Resize(cur_val, w, pt.total_signed, loc);
  const uint32_t sw = pt.hi - pt.lo + 1u;
  ValueId final_rhs = rhs_v;
  if (compound_op.has_value()) {
    const ValueId old_slice = nl_.AddSlice(cur_val, pt.hi, pt.lo, loc);
    SV_ASSIGN_OR_RETURN(final_rhs, LowerBinaryOp(*compound_op, old_slice, rhs_v, loc));
  }
  if (pt.lo == 0u && pt.hi + 1u == w) {
    env[pt.env_key] = nl_.Resize(final_rhs, w, pt.total_signed, loc);
    return OkStatus();
  }
  const ValueId piece = nl_.Resize(final_rhs, sw, false, loc);
  std::vector<ValueId> parts;
  if (pt.hi + 1u < w) {
    parts.push_back(nl_.AddSlice(cur_val, w - 1u, pt.hi + 1u, loc));
  }
  parts.push_back(piece);
  if (pt.lo > 0u) {
    parts.push_back(nl_.AddSlice(cur_val, pt.lo - 1u, 0u, loc));
  }
  env[pt.env_key] = (parts.size() == 1u) ? parts[0] : nl_.AddConcat(std::move(parts), loc);
  return OkStatus();
}

Status RtlLowerer::WriteDynamicPackedSlice(const PackedTarget& base_pt, ValueId idx_v,
                                           uint32_t slice_w, bool minus_dir, ValueId rhs_v,
                                           std::optional<BinaryOp> compound_op,
                                           std::unordered_map<std::string, ValueId>& env,
                                           SourceLoc loc) {
  const uint32_t w = base_pt.total_width == 0 ? 1u : base_pt.total_width;
  const uint32_t base_w = base_pt.hi - base_pt.lo + 1u;
  ValueId cur_val = ValueId::Invalid();
  if (const auto eit = env.find(base_pt.env_key); eit != env.end()) {
    cur_val = eit->second;
  } else if (const auto sit = signals_.find(base_pt.env_key);
             sit != signals_.end() && sit->second.value.IsValid()) {
    cur_val = sit->second.value;
  } else {
    cur_val = nl_.AddConstU64(w, 0, base_pt.total_signed, loc);
  }
  cur_val = nl_.Resize(cur_val, w, base_pt.total_signed, loc);

  const uint32_t iw = std::max<uint32_t>(nl_.values[idx_v.Index()].width, 32u);
  const ValueId idx_ext = nl_.Resize(idx_v, iw, nl_.values[idx_v.Index()].is_signed, loc);
  const ValueId lsb_c = nl_.AddConstU64(
      iw, static_cast<uint64_t>(static_cast<int64_t>(base_pt.logical_lsb)), true, loc);
  const bool descending = (base_pt.logical_msb >= base_pt.logical_lsb);
  ValueId base_off = descending ? nl_.AddOp(NetOp::kSub, iw, false, {idx_ext, lsb_c}, loc)
                                : nl_.AddOp(NetOp::kSub, iw, false, {lsb_c, idx_ext}, loc);
  ValueId norm = base_off;
  if (slice_w > 1u && ((descending && minus_dir) || (!descending && !minus_dir))) {
    const ValueId delta = nl_.AddConstU64(iw, slice_w - 1u, false, loc);
    norm = nl_.AddOp(NetOp::kSub, iw, false, {base_off, delta}, loc);
  }
  const ValueId phys_lo = (base_pt.lo == 0u)
                              ? norm
                              : nl_.AddOp(NetOp::kAdd, iw, false,
                                          {norm, nl_.AddConstU64(iw, base_pt.lo, false, loc)}, loc);
  const ValueId in_bounds =
      nl_.AddOp(NetOp::kULt, 1u, false, {norm, nl_.AddConstU64(iw, base_w, false, loc)}, loc);

  Logic4 ones_w(w, false);
  const uint32_t eff_sw = std::min(slice_w, w);
  for (uint32_t b = 0; b < eff_sw; ++b) {
    ones_w.SetBit(b, Bit4::kOne);
  }
  ValueId raw_mask =
      nl_.AddOp(NetOp::kShl, w, false, {nl_.AddConst(std::move(ones_w), loc), phys_lo}, loc);
  if (base_pt.lo > 0u || base_pt.hi + 1u < w) {
    Logic4 field_mask(w, false);
    for (uint32_t b = base_pt.lo; b <= base_pt.hi && b < w; ++b) {
      field_mask.SetBit(b, Bit4::kOne);
    }
    raw_mask = nl_.AddOp(NetOp::kBitAnd, w, false,
                         {raw_mask, nl_.AddConst(std::move(field_mask), loc)}, loc);
  }
  const ValueId eff_mask = nl_.AddMux(in_bounds, raw_mask, nl_.AddConstU64(w, 0, false, loc), loc);

  ValueId final_rhs = rhs_v;
  if (compound_op.has_value()) {
    const ValueId shifted_cur = nl_.AddOp(NetOp::kLShr, w, false, {cur_val, phys_lo}, loc);
    const ValueId old_slice = nl_.AddSlice(shifted_cur, eff_sw - 1u, 0u, loc);
    SV_ASSIGN_OR_RETURN(final_rhs, LowerBinaryOp(*compound_op, old_slice, rhs_v, loc));
  }
  const ValueId piece = nl_.Resize(final_rhs, eff_sw, false, loc);
  const ValueId shifted_val =
      nl_.AddOp(NetOp::kShl, w, false, {nl_.Resize(piece, w, false, loc), phys_lo}, loc);
  const ValueId inv_mask = nl_.AddOp(NetOp::kBitNot, w, false, {eff_mask}, loc);
  const ValueId keep_bits = nl_.AddOp(NetOp::kBitAnd, w, false, {cur_val, inv_mask}, loc);
  const ValueId new_bits = nl_.AddOp(NetOp::kBitAnd, w, false, {shifted_val, eff_mask}, loc);
  env[base_pt.env_key] =
      nl_.AddOp(NetOp::kBitOr, w, base_pt.total_signed, {keep_bits, new_bits}, loc);
  return OkStatus();
}

Status RtlLowerer::AssignLhs(const sema::ElaboratedInstance& inst, const Expr* lhs, ValueId rhs_v,
                             std::optional<BinaryOp> compound_op, ValueId path_cond,
                             std::unordered_map<std::string, ValueId>& env, bool is_seq,
                             std::optional<ClockSpec> clk, SourceLoc loc) {
  if (lhs == nullptr) {
    return OkStatus();
  }
  if (const auto* id = std::get_if<IdentExpr>(&lhs->node); id != nullptr) {
    const std::string key = ResolveScopedKey(inst, id->name);
    const bool is_sig = signals_.contains(key);
    const std::string env_key = is_sig ? key : id->name;
    ValueId final_rhs = rhs_v;
    if (compound_op.has_value() && env.contains(env_key)) {
      SV_ASSIGN_OR_RETURN(final_rhs, LowerBinaryOp(*compound_op, env.at(env_key), rhs_v, loc));
    }
    if (is_sig) {
      const SignalInfo& si = signals_.at(key);
      env[key] = nl_.Resize(final_rhs, si.width, si.is_signed, loc);
    } else {
      env[env_key] = final_rhs;
    }
    return OkStatus();
  }
  if (const auto* cat = std::get_if<ConcatExpr>(&lhs->node); cat != nullptr) {
    if (cat->elements.empty()) {
      return Fail("empty concatenation on procedural assignment LHS", loc);
    }
    std::vector<uint32_t> elem_widths;
    elem_widths.reserve(cat->elements.size());
    uint32_t total_w = 0u;
    for (const ExprPtr& el : cat->elements) {
      SV_ASSIGN_OR_RETURN(uint32_t ew, ResolveLhsWidth(inst, el.get(), env, loc));
      elem_widths.push_back(ew);
      total_w += ew;
    }
    ValueId final_rhs = rhs_v;
    if (compound_op.has_value()) {
      SV_ASSIGN_OR_RETURN(ValueId cur_cat, LowerExpr(inst, lhs, env));
      SV_ASSIGN_OR_RETURN(final_rhs, LowerBinaryOp(*compound_op, cur_cat, rhs_v, loc));
    }
    const ValueId sized_rhs = nl_.Resize(final_rhs, total_w, false, loc);
    uint32_t bit_off = 0u;
    for (size_t i = cat->elements.size(); i > 0; --i) {
      const uint32_t ew = elem_widths[i - 1u];
      const ValueId slice_v = nl_.AddSlice(sized_rhs, bit_off + ew - 1u, bit_off, loc);
      SV_RETURN_IF_ERROR(AssignLhs(inst, cat->elements[i - 1u].get(), slice_v, std::nullopt,
                                   path_cond, env, is_seq, clk, loc));
      bit_off += ew;
    }
    return OkStatus();
  }
  if (const auto* idx = std::get_if<IndexExpr>(&lhs->node); idx != nullptr) {
    // Handle single- and multi-dimensional unpacked memory writes (`mem[i]` or `mem[i][j]`).
    std::vector<const Expr*> idx_chain;
    const Expr* cur = lhs;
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
        auto it = signals_.find(key);
        if (it != signals_.end()) {
          const SignalInfo& si = it->second;
          if (const auto mid = si.mem_id; mid.has_value()) {
            std::ranges::reverse(idx_chain);
            const size_t n_unpacked = std::min(idx_chain.size(), si.unpacked_dims.size());
            Memory& mem = nl_.memories[mid->Index()];
            ValueId flat_addr = ValueId::Invalid();
            if (n_unpacked == 1u && si.unpacked_dims[0].left == 0 &&
                si.unpacked_dims[0].right >= 0) {
              SV_ASSIGN_OR_RETURN(flat_addr, LowerExpr(inst, idx_chain[0], env));
            } else {
              const uint32_t aw = std::max<uint32_t>(mem.addr_width, 32u);
              flat_addr = nl_.AddConstU64(aw, 0u, false, loc);
              for (size_t d = 0; d < n_unpacked; ++d) {
                const sema::ResolvedUnpackedDim& ud = si.unpacked_dims[d];
                SV_ASSIGN_OR_RETURN(ValueId iv, LowerExpr(inst, idx_chain[d], env));
                const ValueId iv_w = nl_.Resize(iv, aw, false, loc);
                ValueId norm = iv_w;
                if (ud.left != 0 || ud.left > ud.right) {
                  const ValueId lc =
                      nl_.AddConstU64(aw, static_cast<uint64_t>(ud.left), false, loc);
                  norm = (ud.left <= ud.right) ? nl_.AddOp(NetOp::kSub, aw, false, {iv_w, lc}, loc)
                                               : nl_.AddOp(NetOp::kSub, aw, false, {lc, iv_w}, loc);
                }
                if (d > 0u) {
                  const ValueId cnt = nl_.AddConstU64(aw, ud.count, false, loc);
                  flat_addr = nl_.AddOp(NetOp::kMul, aw, false, {flat_addr, cnt}, loc);
                }
                flat_addr = nl_.AddOp(NetOp::kAdd, aw, false, {flat_addr, norm}, loc);
              }
            }
            ValueId write_data = nl_.Resize(rhs_v, mem.data_width, false, loc);
            if (idx_chain.size() > n_unpacked) {
              // Dynamic or constant bit-select inside an unpacked array element
              // (`arr[idx][b] <= v;`, IEEE 1800-2023 §10.4.2): read-modify-write word.
              const ValueId addr_sized = nl_.Resize(flat_addr, mem.addr_width, false, loc);
              const ValueId old_word = nl_.AddMemRead(*mid, addr_sized, loc);
              SV_ASSIGN_OR_RETURN(ValueId bit_idx, LowerExpr(inst, idx_chain[n_unpacked], env));
              const uint32_t dw = mem.data_width;
              const ValueId shift = nl_.Resize(bit_idx, dw, false, loc);
              const ValueId one_mask = nl_.AddConstU64(dw, 1u, false, loc);
              const ValueId bit_mask = nl_.AddOp(NetOp::kShl, dw, false, {one_mask, shift}, loc);
              const ValueId inv_mask = nl_.AddOp(NetOp::kBitNot, dw, false, {bit_mask}, loc);
              const ValueId cleared =
                  nl_.AddOp(NetOp::kBitAnd, dw, false, {old_word, inv_mask}, loc);
              const ValueId rhs_bit = nl_.Resize(nl_.Resize(rhs_v, 1u, false, loc), dw, false, loc);
              const ValueId ins_val = nl_.AddOp(NetOp::kShl, dw, false, {rhs_bit, shift}, loc);
              write_data = nl_.AddOp(NetOp::kBitOr, dw, false, {cleared, ins_val}, loc);
            }
            mem.writes.push_back(MemWritePort{
                .clock = clk,
                .enable = path_cond,
                .addr = nl_.Resize(flat_addr, mem.addr_width, false, loc),
                .data = write_data,
                .loc = loc,
            });
            return OkStatus();
          }
        }
      }
    }
    SV_ASSIGN_OR_RETURN(auto pt, ResolvePackedTarget(inst, lhs, env, loc));
    if (pt.has_value()) {
      return WritePackedTarget(*pt, rhs_v, compound_op, env, loc);
    }
    // Dynamic packed bit-select write (`q[idx] = val`).
    SV_ASSIGN_OR_RETURN(auto base_pt, ResolvePackedTarget(inst, idx->base.get(), env, loc));
    if (base_pt.has_value()) {
      SV_ASSIGN_OR_RETURN(ValueId iv, LowerExpr(inst, idx->index.get(), env));
      return WriteDynamicPackedSlice(*base_pt, iv, 1u, /*minus_dir=*/false, rhs_v, compound_op, env,
                                     loc);
    }
    return Fail("unsupported indexed assignment LHS expression", loc);
  }
  if (const auto* sl = std::get_if<SliceExpr>(&lhs->node); sl != nullptr) {
    // Unpacked array element part-select write (`arr[idx][pos +: 4] <= nib;`,
    // `arr[idx][pos -: 4] <= nib;`, `arr[idx][7:4] <= nib;`, IEEE 1800-2023 §10.4.2).
    if (sl->base != nullptr && std::holds_alternative<IndexExpr>(sl->base->node)) {
      std::vector<const Expr*> idx_chain;
      const Expr* cur = sl->base.get();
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
          auto it = signals_.find(key);
          if (it != signals_.end() && it->second.mem_id.has_value()) {
            const SignalInfo& si = it->second;
            std::ranges::reverse(idx_chain);
            const size_t n_unpacked = std::min(idx_chain.size(), si.unpacked_dims.size());
            Memory& mem = nl_.memories[si.mem_id->Index()];
            ValueId flat_addr = ValueId::Invalid();
            if (n_unpacked == 1u && si.unpacked_dims[0].left == 0 &&
                si.unpacked_dims[0].right >= 0) {
              SV_ASSIGN_OR_RETURN(flat_addr, LowerExpr(inst, idx_chain[0], env));
            } else {
              const uint32_t aw = std::max<uint32_t>(mem.addr_width, 32u);
              flat_addr = nl_.AddConstU64(aw, 0u, false, loc);
              for (size_t d = 0; d < n_unpacked; ++d) {
                const sema::ResolvedUnpackedDim& ud = si.unpacked_dims[d];
                SV_ASSIGN_OR_RETURN(ValueId iv, LowerExpr(inst, idx_chain[d], env));
                const ValueId iv_w = nl_.Resize(iv, aw, false, loc);
                ValueId norm = iv_w;
                if (ud.left != 0 || ud.left > ud.right) {
                  const ValueId lc =
                      nl_.AddConstU64(aw, static_cast<uint64_t>(ud.left), false, loc);
                  norm = (ud.left <= ud.right) ? nl_.AddOp(NetOp::kSub, aw, false, {iv_w, lc}, loc)
                                               : nl_.AddOp(NetOp::kSub, aw, false, {lc, iv_w}, loc);
                }
                if (d > 0u) {
                  const ValueId cnt = nl_.AddConstU64(aw, ud.count, false, loc);
                  flat_addr = nl_.AddOp(NetOp::kMul, aw, false, {flat_addr, cnt}, loc);
                }
                flat_addr = nl_.AddOp(NetOp::kAdd, aw, false, {flat_addr, norm}, loc);
              }
            }
            const uint32_t dw = mem.data_width;
            const ValueId addr_sized = nl_.Resize(flat_addr, mem.addr_width, false, loc);
            const ValueId old_word = nl_.AddMemRead(*si.mem_id, addr_sized, loc);
            uint32_t slice_w = 1u;
            ValueId lo_shift = ValueId::Invalid();
            if (sl->kind == SliceKind::kConstRange) {
              const auto hi_v = TryEvalConstI64(inst, sl->lhs.get());
              const auto lo_v = TryEvalConstI64(inst, sl->rhs.get());
              if (!hi_v.has_value() || !lo_v.has_value() || *hi_v < *lo_v) {
                return Fail("invalid constant part-select bounds on unpacked array element LHS",
                            loc);
              }
              slice_w = static_cast<uint32_t>(*hi_v - *lo_v + 1);
              lo_shift = nl_.AddConstU64(dw, static_cast<uint64_t>(*lo_v), false, loc);
            } else {
              const auto w_v = TryEvalConstI64(inst, sl->rhs.get());
              if (!w_v.has_value() || *w_v <= 0) {
                return Fail(
                    "non-constant or non-positive indexed part-select width on assignment LHS",
                    loc);
              }
              slice_w = static_cast<uint32_t>(*w_v);
              SV_ASSIGN_OR_RETURN(ValueId base_v, LowerExpr(inst, sl->lhs.get(), env));
              const ValueId base_dw = nl_.Resize(base_v, dw, false, loc);
              if (sl->kind == SliceKind::kIndexedMinus) {
                const ValueId sub_c = nl_.AddConstU64(dw, slice_w - 1u, false, loc);
                lo_shift = nl_.AddOp(NetOp::kSub, dw, false, {base_dw, sub_c}, loc);
              } else {
                lo_shift = base_dw;
              }
            }
            const ValueId all_ones = nl_.AddConst(Logic4::FromI64(slice_w, -1, false), loc);
            const ValueId raw_mask = nl_.Resize(all_ones, dw, false, loc);
            const ValueId sh_mask = nl_.AddOp(NetOp::kShl, dw, false, {raw_mask, lo_shift}, loc);
            const ValueId inv_mask = nl_.AddOp(NetOp::kBitNot, dw, false, {sh_mask}, loc);
            const ValueId cleared = nl_.AddOp(NetOp::kBitAnd, dw, false, {old_word, inv_mask}, loc);
            const ValueId rhs_trunc =
                nl_.Resize(nl_.Resize(rhs_v, slice_w, false, loc), dw, false, loc);
            const ValueId ins_val = nl_.AddOp(NetOp::kShl, dw, false, {rhs_trunc, lo_shift}, loc);
            const ValueId new_word = nl_.AddOp(NetOp::kBitOr, dw, false, {cleared, ins_val}, loc);
            mem.writes.push_back(MemWritePort{
                .clock = clk,
                .enable = path_cond,
                .addr = addr_sized,
                .data = new_word,
                .loc = loc,
            });
            return OkStatus();
          }
        }
      }
    }
    SV_ASSIGN_OR_RETURN(auto pt, ResolvePackedTarget(inst, lhs, env, loc));
    if (pt.has_value()) {
      return WritePackedTarget(*pt, rhs_v, compound_op, env, loc);
    }
    if (sl->kind == SliceKind::kIndexedPlus || sl->kind == SliceKind::kIndexedMinus) {
      const auto w_v = TryEvalConstI64(inst, sl->rhs.get());
      if (!w_v.has_value() || *w_v <= 0) {
        return Fail("non-constant or non-positive indexed part-select width on assignment LHS",
                    loc);
      }
      SV_ASSIGN_OR_RETURN(auto base_pt, ResolvePackedTarget(inst, sl->base.get(), env, loc));
      if (base_pt.has_value()) {
        SV_ASSIGN_OR_RETURN(ValueId iv, LowerExpr(inst, sl->lhs.get(), env));
        return WriteDynamicPackedSlice(*base_pt, iv, static_cast<uint32_t>(*w_v),
                                       sl->kind == SliceKind::kIndexedMinus, rhs_v, compound_op,
                                       env, loc);
      }
    }
    return Fail("unsupported part-select assignment LHS expression", loc);
  }
  if (std::holds_alternative<MemberExpr>(lhs->node)) {
    SV_ASSIGN_OR_RETURN(auto pt, ResolvePackedTarget(inst, lhs, env, loc));
    if (pt.has_value()) {
      return WritePackedTarget(*pt, rhs_v, compound_op, env, loc);
    }
    return Fail("unsupported struct member assignment LHS expression", loc);
  }
  return Fail("unsupported procedural assignment LHS expression", loc);
}

}  // namespace sv::ir_rtl::detail
