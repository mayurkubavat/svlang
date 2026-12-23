/// @file
/// @brief Combinational driver resolution, sequential `always_ff`/reset lowering,
///        tristate contention checks, and concurrent SVA check lowering (`sv::ir_rtl`).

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

Status RtlLowerer::ResolveCombinationalDrivers() {
  for (const CombDriver& d : comb_drivers_) {
    drivers_by_target_[d.target_key].push_back(&d);
  }
  for (const CombProcess& cp : comb_processes_) {
    for (const std::string& tgt : cp.targets) {
      comb_procs_by_target_[tgt].push_back(&cp);
    }
  }

  // Resolve every signal lazily via DFS with active-recursion cycle detection.
  for (const std::string& key : signal_order_) {
    const SignalInfo& si = signals_.at(key);
    if (si.mem_id.has_value()) {
      continue;
    }
    SV_RETURN_IF_ERROR(ResolveSignalValue(key, si.loc));
  }

  // Execute assertion/check-only combinational processes that assign no signals.
  for (const CombProcess& cp : comb_processes_) {
    if (!cp.targets.empty() || cp.proc == nullptr) {
      continue;
    }
    std::unordered_map<std::string, ValueId> env;
    const ValueId one = nl_.AddConstU64(1, 1, false, cp.proc->loc);
    GenCtxGuard guard(cur_gen_ctx_, cp.gen_ctx);
    SV_RETURN_IF_ERROR(
        ExecStmt(*cp.inst, cp.proc->body.get(), one, env, /*is_seq=*/false, std::nullopt));
  }
  return OkStatus();
}

Result<ValueId> RtlLowerer::ResolveSignalBit(const std::string& key, uint32_t bit, SourceLoc loc) {
  const std::pair<std::string, uint32_t> bkey{key, bit};
  if (auto cit = resolved_bits_.find(bkey); cit != resolved_bits_.end()) {
    return cit->second;
  }
  if (resolving_bits_.contains(bkey)) {
    return Fail(sv::Format("combinational loop involving '{}[{}]'", key, bit), loc);
  }
  auto dit = drivers_by_target_.find(key);
  if (dit == drivers_by_target_.end()) {
    return nl_.AddConstU64(1, 0, false, loc);
  }
  const CombDriver* owner = nullptr;
  for (const CombDriver* drv : dit->second) {
    if (drv->bit_slice.has_value() && bit >= drv->bit_slice->second &&
        bit <= drv->bit_slice->first) {
      owner = drv;
      break;
    }
  }
  if (owner == nullptr || !owner->bit_slice.has_value()) {
    const ValueId z = nl_.AddConstU64(1, 0, false, loc);
    resolved_bits_[bkey] = z;
    return z;
  }
  const auto [hi, lo] = *owner->bit_slice;
  for (uint32_t b = lo; b <= hi; ++b) {
    resolving_bits_.insert({key, b});
  }
  ValueId rhs_v = ValueId::Invalid();
  if (!owner->source_key.empty()) {
    SV_ASSIGN_OR_RETURN(rhs_v, ResolveSignalValue(owner->source_key, owner->loc));
  } else {
    GenCtxGuard guard(cur_gen_ctx_, owner->gen_ctx);
    SV_ASSIGN_OR_RETURN(rhs_v, LowerExpr(*owner->inst, owner->rhs, {}));
  }
  const uint32_t sw = hi - lo + 1u;
  const ValueId sized = nl_.Resize(rhs_v, sw, false, owner->loc);
  for (uint32_t b = 0; b < sw; ++b) {
    const ValueId bv = nl_.AddSlice(sized, b, b, owner->loc);
    resolved_bits_[{key, lo + b}] = bv;
    resolving_bits_.erase({key, lo + b});
  }
  return resolved_bits_.at(bkey);
}

Result<ValueId> RtlLowerer::ResolveSignalSlice(const std::string& key, uint32_t hi, uint32_t lo,
                                               SourceLoc loc) {
  std::vector<ValueId> msb_first;
  msb_first.reserve(hi - lo + 1u);
  for (uint32_t b = hi + 1u; b > lo; --b) {
    SV_ASSIGN_OR_RETURN(ValueId bv, ResolveSignalBit(key, b - 1u, loc));
    msb_first.push_back(bv);
  }
  return nl_.AddConcat(std::move(msb_first), loc);
}

Result<ValueId> RtlLowerer::ResolveSignalValue(const std::string& key, SourceLoc loc) {
  auto it = signals_.find(key);
  if (it == signals_.end()) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, sv::Format("undeclared signal '{}'", key), loc));
  }
  SignalInfo& si = it->second;
  if (si.value.IsValid()) {
    return si.value;
  }
  if (resolving_.contains(key)) {
    return Fail(sv::Format("combinational loop involving '{}'", si.full_name), loc);
  }
  resolving_.insert(key);

  ValueId resolved = ValueId::Invalid();
  const auto dit = drivers_by_target_.find(key);
  const bool has_drivers = (dit != drivers_by_target_.end() && !dit->second.empty());
  const auto pit = comb_procs_by_target_.find(key);
  const bool has_comb_procs = (pit != comb_procs_by_target_.end() && !pit->second.empty());

  if (const auto lit = child_output_links_.find(key); lit != child_output_links_.end()) {
    SV_ASSIGN_OR_RETURN(resolved, ResolveSignalValue(lit->second, loc));
    resolved = nl_.Resize(resolved, si.width, si.is_signed, loc);
  } else if (has_drivers || has_comb_procs) {
    ValueId base_val = nl_.AddConstU64(si.width, 0, si.is_signed, si.loc);
    if (has_drivers) {
      if (dit->second.size() == 1 && !dit->second[0]->bit_slice.has_value()) {
        const CombDriver* drv = dit->second[0];
        ValueId rhs_v = ValueId::Invalid();
        if (!drv->source_key.empty()) {
          SV_ASSIGN_OR_RETURN(rhs_v, ResolveSignalValue(drv->source_key, drv->loc));
        } else {
          GenCtxGuard guard(cur_gen_ctx_, drv->gen_ctx);
          const SignalInfo* prev_tgt = cur_target_sig_;
          cur_target_sig_ = &si;
          auto rv = LowerExpr(*drv->inst, drv->rhs, {});
          cur_target_sig_ = prev_tgt;
          SV_ASSIGN_OR_RETURN(rhs_v, std::move(rv));
        }
        base_val = nl_.Resize(rhs_v, si.width, si.is_signed, drv->loc);
      } else {
        // Slice-assembled continuous assignment vector (lazy per-bit resolution).
        SV_ASSIGN_OR_RETURN(base_val, ResolveSignalSlice(key, si.width - 1u, 0u, loc));
      }
    }
    if (has_comb_procs) {
      std::unordered_map<std::string, ValueId> env;
      env[key] = base_val;
      for (const CombProcess* cp : pit->second) {
        for (const std::string& tgt : cp->targets) {
          if (!env.contains(tgt)) {
            const SignalInfo& tsi = signals_.at(tgt);
            env[tgt] = tsi.value.IsValid() ? tsi.value
                                           : nl_.AddConstU64(tsi.width, 0, tsi.is_signed, tsi.loc);
          }
        }
        const ValueId one = nl_.AddConstU64(1, 1, false, cp->proc->loc);
        GenCtxGuard guard(cur_gen_ctx_, cp->gen_ctx);
        SV_RETURN_IF_ERROR(
            ExecStmt(*cp->inst, cp->proc->body.get(), one, env, /*is_seq=*/false, std::nullopt));
        for (const std::string& tgt : cp->targets) {
          if (auto eit = env.find(tgt); eit != env.end()) {
            SignalInfo& tsi = signals_.at(tgt);
            tsi.value = nl_.Resize(eit->second, tsi.width, tsi.is_signed, tsi.loc);
          }
        }
      }
      resolved = si.value;
    } else {
      resolved = base_val;
    }
  } else if (const auto iit = initial_values_.find(key); iit != initial_values_.end()) {
    resolved = nl_.AddConst(iit->second, si.loc);
  } else {
    resolved = nl_.AddConstU64(si.width, 0, si.is_signed, si.loc);
  }

  resolving_.erase(key);
  si.value = resolved;
  return resolved;
}

Status RtlLowerer::LowerSequentialAndChecks(const sema::ElaboratedInstance& root) {
  // Apply any initial values collected from `initial` blocks onto flip-flops.
  for (const auto& [key, val] : initial_values_) {
    if (auto it = signals_.find(key); it != signals_.end()) {
      if (const auto sid = it->second.state_id; sid.has_value()) {
        nl_.states[sid->Index()].init = val;
      }
    }
  }

  for (const SeqProcess& sp : seq_processes_) {
    GenCtxGuard guard(cur_gen_ctx_, sp.gen_ctx);
    SV_RETURN_IF_ERROR(LowerClockedProcess(*sp.inst, *sp.proc));
  }

  if (opts_.tristate_checks) {
    SV_RETURN_IF_ERROR(EmitTristateContentionChecks());
  }

  // Lower simple concurrent assertions (`assert/assume/cover property`).
  return LowerConcurrentChecksRec(root);
}

bool RtlLowerer::IsHighZExpr(const Expr* e) {
  if (e == nullptr) {
    return false;
  }
  if (const auto* lit = std::get_if<IntLiteralExpr>(&e->node); lit != nullptr) {
    return lit->raw.find('z') != std::string::npos || lit->raw.find('Z') != std::string::npos;
  }
  return false;
}

std::string RtlLowerer::TraceInoutRoot(std::string key) const {
  for (int hop = 0; hop < 32; ++hop) {
    auto it = inout_links_.find(key);
    if (it == inout_links_.end()) {
      break;
    }
    key = it->second;
  }
  return key;
}

Status RtlLowerer::EmitTristateContentionChecks() {
  std::map<std::string, std::vector<std::pair<ValueId, SourceLoc>>> tri_oes;
  for (const CombDriver& drv : comb_drivers_) {
    if (drv.rhs == nullptr) {
      continue;
    }
    if (const auto* tern = std::get_if<TernaryExpr>(&drv.rhs->node); tern != nullptr) {
      const bool else_z = IsHighZExpr(tern->else_expr.get());
      const bool then_z = IsHighZExpr(tern->then_expr.get());
      if (else_z || then_z) {
        SV_ASSIGN_OR_RETURN(ValueId cond_raw, LowerExpr(*drv.inst, tern->cond.get(), {}));
        ValueId oe = nl_.ToBool(cond_raw, drv.loc);
        if (then_z && !else_z) {
          oe = nl_.AddOp(NetOp::kLogNot, 1u, false, {oe}, drv.loc);
        }
        const std::string root_net = TraceInoutRoot(drv.target_key);
        tri_oes[root_net].emplace_back(oe, drv.loc);
      }
    }
  }
  for (const auto& [net_name, oes] : tri_oes) {
    if (oes.size() < 2) {
      continue;
    }
    ValueId no_conflict = nl_.AddConstU64(1, 1, false, oes[0].second);
    for (size_t i = 0; i < oes.size(); ++i) {
      for (size_t j = i + 1; j < oes.size(); ++j) {
        const ValueId both =
            nl_.AddOp(NetOp::kLogAnd, 1u, false, {oes[i].first, oes[j].first}, oes[i].second);
        const ValueId ok = nl_.AddOp(NetOp::kLogNot, 1u, false, {both}, oes[i].second);
        no_conflict = nl_.AddOp(NetOp::kLogAnd, 1u, false, {no_conflict, ok}, oes[i].second);
      }
    }
    nl_.checks.push_back(Check{
        .kind = CheckKind::kAssert,
        .name = sv::Format("{}._tri_contention", net_name),
        .clock = std::nullopt,
        .enable = nl_.AddConstU64(1, 1, false, oes[0].second),
        .cond = no_conflict,
        .is_concurrent = false,
        .loc = oes[0].second,
    });
  }
  return OkStatus();
}

bool RtlLowerer::SameResetTargetExpr(const sema::ElaboratedInstance& inst, const Expr* a,
                                     const Expr* b) const {
  if (a == nullptr || b == nullptr) {
    return false;
  }
  if (const auto* ia = std::get_if<IdentExpr>(&a->node); ia != nullptr) {
    const auto* ib = std::get_if<IdentExpr>(&b->node);
    return ib != nullptr && ia->package_scope == ib->package_scope && ia->name == ib->name &&
           ia->scope_chain.empty() && ib->scope_chain.empty();
  }
  if (const auto* ma = std::get_if<MemberExpr>(&a->node); ma != nullptr) {
    const auto* mb = std::get_if<MemberExpr>(&b->node);
    return mb != nullptr && ma->member == mb->member &&
           SameResetTargetExpr(inst, ma->base.get(), mb->base.get());
  }
  if (const auto* xa = std::get_if<IndexExpr>(&a->node); xa != nullptr) {
    const auto* xb = std::get_if<IndexExpr>(&b->node);
    if (xb == nullptr || !SameResetTargetExpr(inst, xa->base.get(), xb->base.get())) {
      return false;
    }
    const auto ca = TryEvalConstI64(inst, xa->index.get());
    const auto cb = TryEvalConstI64(inst, xb->index.get());
    return ca.has_value() && cb.has_value() && *ca == *cb;
  }
  return false;
}

std::optional<bool> RtlLowerer::TryMatchBoolLiteral(const Expr* e) {
  if (e == nullptr) {
    return std::nullopt;
  }
  if (const auto* lit = std::get_if<IntLiteralExpr>(&e->node); lit != nullptr) {
    const auto lv = Logic4::ParseSvLiteral(lit->raw);
    if (!lv.has_value() || !lv->IsKnown()) {
      return std::nullopt;
    }
    const auto u64 = lv->ToU64();
    if (!u64.has_value()) {
      return std::nullopt;
    }
    if (*u64 == 0u) {
      return false;
    }
    if (*u64 == 1u) {
      return true;
    }
  }
  return std::nullopt;
}

bool RtlLowerer::MatchesAsyncResetCond(const sema::ElaboratedInstance& inst, const Expr* cond,
                                       const Expr* rst_expr, bool expected_active_high) const {
  if (cond == nullptr || rst_expr == nullptr) {
    return false;
  }
  bool active_high = true;
  const Expr* cur = cond;
  while (cur != nullptr) {
    if (SameResetTargetExpr(inst, cur, rst_expr)) {
      return active_high == expected_active_high;
    }
    if (const auto* u = std::get_if<UnaryExpr>(&cur->node); u != nullptr) {
      if (u->op == UnaryOp::kLogNot || u->op == UnaryOp::kBitNot) {
        active_high = !active_high;
        cur = u->operand.get();
        continue;
      }
      if (u->op == UnaryOp::kRedOr) {
        cur = u->operand.get();
        continue;
      }
      return false;
    }
    if (const auto* b = std::get_if<BinaryExpr>(&cur->node); b != nullptr) {
      const bool is_eq = (b->op == BinaryOp::kEq || b->op == BinaryOp::kCaseEq);
      const bool is_neq = (b->op == BinaryOp::kNeq || b->op == BinaryOp::kCaseNeq);
      if (!is_eq && !is_neq) {
        return false;
      }
      if (const auto rbit = TryMatchBoolLiteral(b->rhs.get()); rbit.has_value()) {
        const bool branch_high = is_eq ? *rbit : !*rbit;
        if (!branch_high) {
          active_high = !active_high;
        }
        cur = b->lhs.get();
        continue;
      }
      if (const auto lbit = TryMatchBoolLiteral(b->lhs.get()); lbit.has_value()) {
        const bool branch_high = is_eq ? *lbit : !*lbit;
        if (!branch_high) {
          active_high = !active_high;
        }
        cur = b->rhs.get();
        continue;
      }
      return false;
    }
    return false;
  }
  return false;
}

Status RtlLowerer::LowerClockedProcess(const sema::ElaboratedInstance& inst,
                                       const ProcessDecl& proc) {
  struct AsyncResetEvent {
    ValueId signal = ValueId::Invalid();
    bool active_high = false;
    const Expr* expr = nullptr;
  };

  const Stmt* body = proc.body.get();
  std::optional<ClockSpec> clk;
  std::optional<AsyncResetEvent> async_rst_sig;

  if (body != nullptr) {
    if (const auto* ec = std::get_if<EventCtrlStmt>(&body->node); ec != nullptr) {
      for (const EventTerm& term : ec->control.terms) {
        if (term.expr == nullptr) {
          continue;
        }
        SV_ASSIGN_OR_RETURN(ValueId sig, LowerExpr(inst, term.expr.get(), {}));
        const ValueId sig1 = nl_.ToBool(sig, term.expr->loc);
        const Edge edge = (term.edge == EdgeKind::kNegedge) ? Edge::kNegedge : Edge::kPosedge;
        if (!clk.has_value()) {
          clk = ClockSpec{.signal = sig1, .edge = edge};
        } else {
          async_rst_sig = AsyncResetEvent{
              .signal = sig1,
              .active_high = (edge == Edge::kPosedge),
              .expr = term.expr.get(),
          };
        }
      }
      body = ec->body.get();
    }
  }

  std::unordered_map<std::string, ValueId> env;
  std::set<std::string> targets;
  CollectAssignedLhsNames(body, targets);
  for (const std::string& t : targets) {
    const std::string key = ResolveScopedKey(inst, t);
    if (auto it = signals_.find(key); it != signals_.end()) {
      if (const auto sid = it->second.state_id; sid.has_value()) {
        env[key] = nl_.states[sid->Index()].value_id;
      }
    }
  }

  // Detect standard async-reset `if (rst) ... else ...` wrapper when sensitivity list has 2
  // edges AND `if` condition matches the async-reset signal with matching polarity.
  if (async_rst_sig.has_value() && body != nullptr) {
    const Stmt* inner = body;
    if (const auto* blk = std::get_if<BlockStmt>(&inner->node);
        blk != nullptr && blk->stmts.size() == 1) {
      inner = blk->stmts[0].get();
    }
    if (inner != nullptr) {
      if (const auto* ifs = std::get_if<IfStmt>(&inner->node);
          ifs != nullptr && ifs->then_branch != nullptr && ifs->else_branch != nullptr &&
          MatchesAsyncResetCond(inst, ifs->cond.get(), async_rst_sig->expr,
                                async_rst_sig->active_high)) {
        std::unordered_map<std::string, ValueId> rst_env = env;
        std::unordered_map<std::string, ValueId> sync_env = env;
        const ValueId one = nl_.AddConstU64(1, 1, false, proc.loc);
        SV_RETURN_IF_ERROR(ExecStmt(inst, ifs->then_branch.get(), one, rst_env, true, clk));
        SV_RETURN_IF_ERROR(ExecStmt(inst, ifs->else_branch.get(), one, sync_env, true, clk));
        for (const std::string& t : targets) {
          const std::string key = ResolveScopedKey(inst, t);
          auto it = signals_.find(key);
          if (it == signals_.end()) {
            continue;
          }
          const auto sid = it->second.state_id;
          if (!sid.has_value()) {
            continue;
          }
          State& st = nl_.states[sid->Index()];
          st.clock = clk;
          st.next = nl_.Resize(sync_env[key], st.width, st.is_signed, proc.loc);
          st.async_reset = AsyncReset{
              .signal = async_rst_sig->signal,
              .active_high = async_rst_sig->active_high,
              .value = nl_.Resize(rst_env[key], st.width, st.is_signed, proc.loc),
          };
        }
        return OkStatus();
      }
    }
  }

  const ValueId one = nl_.AddConstU64(1, 1, false, proc.loc);
  SV_RETURN_IF_ERROR(ExecStmt(inst, body, one, env, /*is_seq=*/true, clk));
  for (const std::string& t : targets) {
    const std::string key = ResolveScopedKey(inst, t);
    auto it = signals_.find(key);
    if (it == signals_.end()) {
      continue;
    }
    const auto sid = it->second.state_id;
    if (!sid.has_value()) {
      continue;
    }
    State& st = nl_.states[sid->Index()];
    st.clock = clk;
    st.next = nl_.Resize(env[key], st.width, st.is_signed, proc.loc);
  }
  return OkStatus();
}

Status RtlLowerer::LowerConcurrentChecksRec(const sema::ElaboratedInstance& inst) {
  for (const ConcurrentAssertDecl* ca : inst.ConcurrentAsserts()) {
    if (ca == nullptr || ca->prop.root_prop == nullptr) {
      continue;
    }
    // Extract basic single-cycle boolean / implication safety condition when representable.
    const SvaPropExpr& root_p = *ca->prop.root_prop;
    ValueId cond = ValueId::Invalid();
    if (root_p.kind == SvaPropExpr::Kind::kSequence && root_p.seq != nullptr &&
        root_p.seq->kind == SvaSeqExpr::Kind::kBool && root_p.seq->expr != nullptr) {
      SV_ASSIGN_OR_RETURN(ValueId c, LowerExpr(inst, root_p.seq->expr.get(), {}));
      cond = nl_.ToBool(c, ca->loc);
    }
    if (cond.IsValid()) {
      Check chk;
      chk.kind = (ca->kind == ConcurrentAssertDecl::Kind::kAssume)
                     ? CheckKind::kAssume
                     : ((ca->kind == ConcurrentAssertDecl::Kind::kCover) ? CheckKind::kCover
                                                                         : CheckKind::kAssert);
      chk.name = ca->label.empty() ? sv::Format("{}.sva_{}", inst.full_path, nl_.checks.size())
                                   : sv::Format("{}.{}", inst.full_path, ca->label);
      chk.enable = nl_.AddConstU64(1, 1, false, ca->loc);
      chk.cond = cond;
      chk.is_concurrent = true;
      chk.loc = ca->loc;
      nl_.checks.push_back(std::move(chk));
    }
  }
  for (const sema::ElaboratedInstance& ch : inst.children) {
    SV_RETURN_IF_ERROR(LowerConcurrentChecksRec(ch));
  }
  return OkStatus();
}

}  // namespace sv::ir_rtl::detail
