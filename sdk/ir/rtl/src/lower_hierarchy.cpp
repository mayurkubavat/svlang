/// @file
/// @brief RTL lowering top-level driver, hierarchy registration, driver collection,
///        child port stitching, and `initial` value extraction (`sv::ir_rtl`).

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

Result<Netlist> RtlLowerer::Run() {
  if (design_.roots.empty()) {
    return std::unexpected(
        Error::Make(ErrorCode::kElaboration, "no top module to lower to netlist"));
  }
  const sema::ElaboratedInstance& root = design_.roots[0];
  nl_.top_name = root.module_name;

  // 1. Collect all signals, ports, memories, and state elements across the hierarchy.
  SV_RETURN_IF_ERROR(RegisterHierarchy(root, /*is_root=*/true));

  // 2. Stitch hierarchical child port bindings + continuous assigns + processes.
  SV_RETURN_IF_ERROR(CollectDrivers(root, /*is_root=*/true));

  // 3. Evaluate combinational drivers in topological order (detecting combinational loops).
  SV_RETURN_IF_ERROR(ResolveCombinationalDrivers());

  // 4. Lower sequential processes (`always_ff` / clocked `always`) and concurrent checks.
  SV_RETURN_IF_ERROR(LowerSequentialAndChecks(root));

  // 5. Bind top ports & named internal wires.
  for (const auto& [pname, sig_key] : top_ports_) {
    const SignalInfo& si = signals_.at(sig_key);
    SV_ASSIGN_OR_RETURN(ValueId vid, ResolveSignalValue(sig_key, si.loc));
    nl_.ports.push_back(TopPort{
        .name = pname,
        .dir = si.port_dir,
        .width = si.width,
        .is_signed = si.is_signed,
        .four_state = si.four_state,
        .value = nl_.Resize(vid, si.width, si.is_signed, si.loc),
        .loc = si.loc,
    });
  }

  for (const auto& key : signal_order_) {
    const SignalInfo& si = signals_.at(key);
    if (si.value.IsValid()) {
      nl_.wires.push_back(NamedWire{
          .name = si.full_name,
          .value = si.value,
          .width = si.width,
          .is_signed = si.is_signed,
      });
    }
  }

  // 6. Run PassManager pipeline (blast memories, constant fold, DCE, verify topology).
  PassManager pm(/*verify_each=*/true);
  if (opts_.blast_memories > 0) {
    SV_RETURN_IF_ERROR(pm.RunPass(BlastMemoriesPass{.max_words = opts_.blast_memories}, nl_));
  }
  if (opts_.run_opt_passes) {
    SV_RETURN_IF_ERROR(
        pm.RunPipeline(nl_, ConstantFoldPass{}, DeadCodeElimPass{}, VerifyTopologyPass{}));
  } else {
    SV_RETURN_IF_ERROR(nl_.VerifyTopology());
  }

  return std::move(nl_);
}

std::unexpected<Error> RtlLowerer::Fail(std::string msg, SourceLoc loc) const {
  if (diags_ != nullptr) {
    diags_->EmitError(DiagnosticCode::kElabGeneral, msg, DiagnosticSpan::FromSourceLoc(loc));
  }
  return std::unexpected(Error::Make(ErrorCode::kElaboration, std::move(msg), loc));
}

std::string RtlLowerer::QualKey(const sema::ElaboratedInstance& inst, std::string_view name) {
  return inst.full_path + "." + std::string(name);
}

std::string RtlLowerer::ResolveScopedKey(const sema::ElaboratedInstance& inst,
                                         std::string_view name) const {
  if (cur_gen_ctx_ != nullptr && !cur_gen_ctx_->prefix.empty()) {
    std::string_view pref = cur_gen_ctx_->prefix;
    while (!pref.empty()) {
      const std::string cand = inst.full_path + "." + std::string(pref) + "." + std::string(name);
      if (signals_.contains(cand)) {
        return cand;
      }
      const size_t dot = pref.rfind('.');
      if (dot == std::string_view::npos) {
        break;
      }
      pref = pref.substr(0, dot);
    }
  }
  return QualKey(inst, name);
}

std::optional<RtlLowerer::PackedRangeTarget> RtlLowerer::ResolvePackedIndexRange(
    const sema::ElaboratedInstance& inst, const Expr* e) const {
  std::vector<const Expr*> idx_exprs;
  const Expr* cur = e;
  while (cur != nullptr) {
    if (const auto* ix = std::get_if<IndexExpr>(&cur->node); ix != nullptr) {
      idx_exprs.push_back(ix->index.get());
      cur = ix->base.get();
    } else {
      break;
    }
  }
  if (idx_exprs.empty() || cur == nullptr) {
    return std::nullopt;
  }
  const auto* bid = std::get_if<IdentExpr>(&cur->node);
  if (bid == nullptr) {
    return std::nullopt;
  }
  const std::string key = ResolveScopedKey(inst, bid->name);
  const auto it = signals_.find(key);
  if (it == signals_.end() || it->second.mem_id.has_value()) {
    return std::nullopt;
  }
  const SignalInfo& si = it->second;
  std::ranges::reverse(idx_exprs);

  // Compute bit offset outer-to-inner across `si.packed_dims`.
  uint32_t rem_width = si.width == 0 ? 1u : si.width;
  uint32_t offset = 0;
  for (size_t d = 0; d < idx_exprs.size(); ++d) {
    const auto cv = TryEvalConstI64(inst, idx_exprs[d]);
    if (!cv.has_value()) {
      return std::nullopt;
    }
    uint32_t span = rem_width;
    auto d_msb = static_cast<int32_t>(rem_width - 1u);
    int32_t d_lsb = 0;
    if (d < si.packed_dims.size()) {
      d_msb = si.packed_dims[d].first;
      d_lsb = si.packed_dims[d].second;
      span = sv::base::ClampedRangeSpan(d_msb, d_lsb);
    } else if (d == 0 && si.packed_elem_width > 0 && si.width >= si.packed_elem_width) {
      span = si.width / si.packed_elem_width;
    }
    if (span == 0) {
      return std::nullopt;
    }
    const uint32_t stride = std::max<uint32_t>(1u, rem_width / span);
    int64_t norm = (d_msb >= d_lsb) ? (*cv - d_lsb) : (d_lsb - *cv);
    if (norm < 0 || std::cmp_greater_equal(norm, span)) {
      return std::nullopt;
    }
    offset += static_cast<uint32_t>(norm) * stride;
    rem_width = stride;
  }
  return PackedRangeTarget{
      .base_name = bid->name,
      .key = key,
      .hi = offset + rem_width - 1u,
      .lo = offset,
  };
}

Status RtlLowerer::RegisterHierarchy(const sema::ElaboratedInstance& inst, bool is_root) {
  inst_by_path_[inst.full_path] = &inst;

  auto reg_sig = [&](const sema::ElaboratedSignal& s, bool is_port) -> Status {
    const std::string key = QualKey(inst, s.name);
    if (signals_.contains(key)) {
      return OkStatus();
    }
    SignalInfo info;
    info.full_name = key;
    info.owner = &inst;
    info.width = s.type.width == 0 ? 1u : s.type.width;
    info.msb = s.type.msb;
    info.lsb = s.type.lsb;
    info.is_signed = s.type.is_signed;
    info.four_state = s.type.four_state;
    info.is_net = (s.type.net_kind != syntax::NetKind::kNone);
    info.packed_elem_width = s.type.packed_elem_width;
    info.packed_dims = s.type.packed_dims;
    info.unpacked_dims = s.unpacked_dims;
    info.struct_fields = s.type.struct_fields;
    info.port_dir = s.port_dir;
    info.loc = s.loc;

    if (!s.unpacked_dims.empty() && s.unpacked_dims[0].count > 0) {
      uint64_t total_depth = 1u;
      for (const sema::ResolvedUnpackedDim& ud : s.unpacked_dims) {
        if (ud.count > 0u) {
          total_depth *= ud.count;
        }
      }
      const auto depth = static_cast<uint32_t>(std::max<uint64_t>(1u, total_depth));
      const uint32_t aw = CeilLog2(depth);
      info.mem_id = nl_.AddMemory(key, aw, info.width, depth, s.loc);
      info.mem_depth = depth;
    } else if (is_root && is_port &&
               (s.port_dir == PortDir::kInput || s.port_dir == PortDir::kInout)) {
      info.value = nl_.AddInput(s.name, info.width, info.is_signed, info.four_state, s.loc);
    }

    signal_order_.push_back(key);
    signals_.emplace(key, std::move(info));
    if (is_root && is_port) {
      top_ports_.emplace_back(s.name, key);
    }
    return OkStatus();
  };

  for (const sema::ElaboratedSignal& p : inst.Ports()) {
    SV_RETURN_IF_ERROR(reg_sig(p, /*is_port=*/true));
  }
  for (const sema::ElaboratedSignal& s : inst.Signals()) {
    SV_RETURN_IF_ERROR(reg_sig(s, /*is_port=*/false));
  }
  for (const sema::ElaboratedInstance& child : inst.children) {
    SV_RETURN_IF_ERROR(RegisterHierarchy(child, /*is_root=*/false));
  }
  return OkStatus();
}

bool RtlLowerer::IsClockedProcess(const ProcessDecl& proc) {
  if (proc.kind == ProcessKind::kAlwaysFf) {
    return true;
  }
  if (proc.kind == ProcessKind::kAlways && proc.body != nullptr) {
    if (const auto* ec = std::get_if<EventCtrlStmt>(&proc.body->node); ec != nullptr) {
      if (!ec->control.is_star) {
        for (const EventTerm& term : ec->control.terms) {
          if (term.edge == EdgeKind::kPosedge || term.edge == EdgeKind::kNegedge) {
            return true;
          }
        }
      }
    }
  }
  return false;
}

void RtlLowerer::CollectAssignedLhsNames(const Stmt* stmt, std::set<std::string>& out) const {
  if (stmt == nullptr) {
    return;
  }
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, BlockStmt>) {
          for (const StmtPtr& s : node.stmts) {
            CollectAssignedLhsNames(s.get(), out);
          }
        } else if constexpr (std::is_same_v<T, AssignStmt>) {
          CollectLhsBaseNames(node.lhs.get(), out);
        } else if constexpr (std::is_same_v<T, ExprStmt>) {
          if (node.expr != nullptr) {
            if (const auto* ae = std::get_if<AssignExpr>(&node.expr->node); ae != nullptr) {
              CollectLhsBaseNames(ae->lhs.get(), out);
            }
          }
        } else if constexpr (std::is_same_v<T, IfStmt>) {
          CollectAssignedLhsNames(node.then_branch.get(), out);
          CollectAssignedLhsNames(node.else_branch.get(), out);
        } else if constexpr (std::is_same_v<T, CaseStmt>) {
          for (const CaseItem& ci : node.items) {
            CollectAssignedLhsNames(ci.body.get(), out);
          }
        } else if constexpr (std::is_same_v<T, ForStmt> || std::is_same_v<T, ForeachStmt>) {
          CollectAssignedLhsNames(node.body.get(), out);
        } else if constexpr (std::is_same_v<T, EventCtrlStmt>) {
          CollectAssignedLhsNames(node.body.get(), out);
        } else if constexpr (std::is_same_v<T, RepeatStmt>) {
          CollectAssignedLhsNames(node.body.get(), out);
        }
      },
      stmt->node);
}

void RtlLowerer::CollectLhsBaseNames(const Expr* e, std::set<std::string>& out) const {
  if (e == nullptr) {
    return;
  }
  if (const auto* id = std::get_if<IdentExpr>(&e->node); id != nullptr) {
    out.insert(id->name);
  } else if (const auto* sl = std::get_if<SliceExpr>(&e->node); sl != nullptr) {
    CollectLhsBaseNames(sl->base.get(), out);
  } else if (const auto* idx = std::get_if<IndexExpr>(&e->node); idx != nullptr) {
    CollectLhsBaseNames(idx->base.get(), out);
  } else if (const auto* mem = std::get_if<MemberExpr>(&e->node); mem != nullptr) {
    CollectLhsBaseNames(mem->base.get(), out);
  } else if (const auto* cat = std::get_if<ConcatExpr>(&e->node); cat != nullptr) {
    for (const ExprPtr& el : cat->elements) {
      CollectLhsBaseNames(el.get(), out);
    }
  }
}

void RtlLowerer::CollectAssignedLhsRanges(
    const sema::ElaboratedInstance& inst, const Stmt* stmt,
    std::map<std::string, std::vector<std::pair<uint32_t, uint32_t>>>& out) const {
  if (stmt == nullptr) {
    return;
  }
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, BlockStmt>) {
          for (const StmtPtr& s : node.stmts) {
            CollectAssignedLhsRanges(inst, s.get(), out);
          }
        } else if constexpr (std::is_same_v<T, AssignStmt>) {
          CollectLhsExprRanges(inst, node.lhs.get(), out);
        } else if constexpr (std::is_same_v<T, ExprStmt>) {
          if (node.expr != nullptr) {
            if (const auto* ae = std::get_if<AssignExpr>(&node.expr->node); ae != nullptr) {
              CollectLhsExprRanges(inst, ae->lhs.get(), out);
            }
          }
        } else if constexpr (std::is_same_v<T, IfStmt>) {
          CollectAssignedLhsRanges(inst, node.then_branch.get(), out);
          CollectAssignedLhsRanges(inst, node.else_branch.get(), out);
        } else if constexpr (std::is_same_v<T, CaseStmt>) {
          for (const CaseItem& ci : node.items) {
            CollectAssignedLhsRanges(inst, ci.body.get(), out);
          }
        } else if constexpr (std::is_same_v<T, ForStmt> || std::is_same_v<T, ForeachStmt>) {
          CollectAssignedLhsRanges(inst, node.body.get(), out);
        } else if constexpr (std::is_same_v<T, EventCtrlStmt>) {
          CollectAssignedLhsRanges(inst, node.body.get(), out);
        } else if constexpr (std::is_same_v<T, RepeatStmt>) {
          CollectAssignedLhsRanges(inst, node.body.get(), out);
        }
      },
      stmt->node);
}

void RtlLowerer::CollectLhsExprRanges(
    const sema::ElaboratedInstance& inst, const Expr* e,
    std::map<std::string, std::vector<std::pair<uint32_t, uint32_t>>>& out) const {
  if (e == nullptr) {
    return;
  }
  if (const auto* id = std::get_if<IdentExpr>(&e->node); id != nullptr) {
    const std::string key = ResolveScopedKey(inst, id->name);
    uint32_t hi = 0;
    if (auto it = signals_.find(key); it != signals_.end() && it->second.width > 0) {
      hi = it->second.width - 1u;
    }
    out[id->name].emplace_back(hi, 0u);
  } else if (const auto* sl = std::get_if<SliceExpr>(&e->node); sl != nullptr) {
    if (const auto* bid = std::get_if<IdentExpr>(&sl->base->node); bid != nullptr) {
      if (sl->kind == SliceKind::kConstRange) {
        auto hi_v = TryEvalConstI64(inst, sl->lhs.get());
        auto lo_v = TryEvalConstI64(inst, sl->rhs.get());
        if (hi_v.has_value() && lo_v.has_value() && *hi_v >= *lo_v && *lo_v >= 0) {
          out[bid->name].emplace_back(static_cast<uint32_t>(*hi_v), static_cast<uint32_t>(*lo_v));
          return;
        }
      } else if (sl->kind == SliceKind::kIndexedPlus || sl->kind == SliceKind::kIndexedMinus) {
        auto base_v = TryEvalConstI64(inst, sl->lhs.get());
        auto w_v = TryEvalConstI64(inst, sl->rhs.get());
        if (base_v.has_value() && w_v.has_value() && *w_v > 0) {
          const int64_t lo = (sl->kind == SliceKind::kIndexedPlus) ? *base_v : (*base_v - *w_v + 1);
          const int64_t hi = (sl->kind == SliceKind::kIndexedPlus) ? (*base_v + *w_v - 1) : *base_v;
          if (lo >= 0 && hi >= lo) {
            out[bid->name].emplace_back(static_cast<uint32_t>(hi), static_cast<uint32_t>(lo));
            return;
          }
        }
      }
    }
    CollectLhsExprRanges(inst, sl->base.get(), out);
  } else if (const auto* idx = std::get_if<IndexExpr>(&e->node); idx != nullptr) {
    if (auto pr = ResolvePackedIndexRange(inst, e); pr.has_value()) {
      out[pr->base_name].emplace_back(pr->hi, pr->lo);
      return;
    }
    if (const auto* bid = std::get_if<IdentExpr>(&idx->base->node); bid != nullptr) {
      const std::string key = ResolveScopedKey(inst, bid->name);
      if (auto it = signals_.find(key); it != signals_.end() && it->second.mem_id.has_value()) {
        out[bid->name].emplace_back(it->second.width > 0 ? it->second.width - 1u : 0u, 0u);
        return;
      }
    }
    CollectLhsExprRanges(inst, idx->base.get(), out);
  } else if (const auto* mem = std::get_if<MemberExpr>(&e->node); mem != nullptr) {
    if (const auto* bid = std::get_if<IdentExpr>(&mem->base->node); bid != nullptr) {
      const std::string key = ResolveScopedKey(inst, bid->name);
      if (auto it = signals_.find(key); it != signals_.end()) {
        for (const auto& f : it->second.struct_fields) {
          if (f.name == mem->member && f.width > 0) {
            out[bid->name].emplace_back(f.lsb_offset + f.width - 1u, f.lsb_offset);
            return;
          }
        }
      }
    }
    CollectLhsExprRanges(inst, mem->base.get(), out);
  } else if (const auto* cat = std::get_if<ConcatExpr>(&e->node); cat != nullptr) {
    for (const ExprPtr& el : cat->elements) {
      CollectLhsExprRanges(inst, el.get(), out);
    }
  }
}

Status RtlLowerer::RecordBitRangeDriver(SignalInfo& si, uint32_t hi, uint32_t lo,
                                        SourceLoc loc) const {
  for (const auto& [ehi, elo] : si.driven_ranges) {
    if (hi >= elo && lo <= ehi) {
      return Fail(sv::Format("overlapping drivers on '{}' bits [{}:{}] and [{}:{}]", si.full_name,
                             hi, lo, ehi, elo),
                  loc);
    }
  }
  si.driven_ranges.emplace_back(hi, lo);
  return OkStatus();
}

Status RtlLowerer::CollectDrivers(const sema::ElaboratedInstance& inst, bool /*is_root*/) {
  // 1. Continuous assignments.
  for (size_t ai = 0; ai < inst.Assigns().size(); ++ai) {
    const ContinuousAssignDecl* ca = inst.Assigns()[ai];
    const sema::GenerateContext* gctx =
        (ai < inst.AssignGenCtxs().size()) ? inst.AssignGenCtxs()[ai].get() : nullptr;
    GenCtxGuard guard(cur_gen_ctx_, gctx);
    if (ca == nullptr || ca->lhs == nullptr || ca->rhs == nullptr) {
      continue;
    }
    if (const auto* id = std::get_if<IdentExpr>(&ca->lhs->node); id != nullptr) {
      const std::string key = ResolveScopedKey(inst, id->name);
      auto it = signals_.find(key);
      if (it == signals_.end()) {
        return Fail(sv::Format("undeclared signal '{}' in continuous assign", id->name), ca->loc);
      }
      SignalInfo& si = it->second;
      ++si.cont_assign_count;
      if (!si.is_net && si.cont_assign_count > 1) {
        return Fail(
            sv::Format("cannot have multiple continuous assignments to variable '{}'", id->name),
            ca->loc);
      }
      if (si.is_net && si.cont_assign_count > 1) {
        return Fail(sv::Format("net '{}' has more than one driver", id->name), ca->loc);
      }
      SV_RETURN_IF_ERROR(RecordBitRangeDriver(si, si.width - 1u, 0u, ca->loc));
      comb_drivers_.push_back(CombDriver{
          .inst = &inst,
          .gen_ctx = gctx,
          .target_key = key,
          .rhs = ca->rhs.get(),
          .bit_slice = std::nullopt,
          .loc = ca->loc,
      });
    } else if (const auto* sl = std::get_if<SliceExpr>(&ca->lhs->node); sl != nullptr) {
      if (const auto* bid = std::get_if<IdentExpr>(&sl->base->node); bid != nullptr) {
        const std::string key = ResolveScopedKey(inst, bid->name);
        auto it = signals_.find(key);
        if (it == signals_.end()) {
          return Fail(sv::Format("undeclared signal '{}' in slice assign", bid->name), ca->loc);
        }
        auto hi_v = TryEvalConstI64(inst, sl->lhs.get());
        auto lo_v = TryEvalConstI64(inst, sl->rhs.get());
        if (!hi_v.has_value() || !lo_v.has_value()) {
          return Fail("non-constant bit-select range on continuous assign LHS", ca->loc);
        }
        if (*hi_v < *lo_v) {
          return Fail(sv::Format("part-select [{}:{}] is reversed", *hi_v, *lo_v), ca->loc);
        }
        SignalInfo& si = it->second;
        SV_RETURN_IF_ERROR(RecordBitRangeDriver(si, static_cast<uint32_t>(*hi_v),
                                                static_cast<uint32_t>(*lo_v), ca->loc));
        comb_drivers_.push_back(CombDriver{
            .inst = &inst,
            .gen_ctx = gctx,
            .target_key = key,
            .rhs = ca->rhs.get(),
            .bit_slice = std::pair<uint32_t, uint32_t>{static_cast<uint32_t>(*hi_v),
                                                       static_cast<uint32_t>(*lo_v)},
            .loc = ca->loc,
        });
      }
    } else if (const auto* idx = std::get_if<IndexExpr>(&ca->lhs->node); idx != nullptr) {
      if (auto pr = ResolvePackedIndexRange(inst, ca->lhs.get()); pr.has_value()) {
        SignalInfo& si = signals_.at(pr->key);
        SV_RETURN_IF_ERROR(RecordBitRangeDriver(si, pr->hi, pr->lo, ca->loc));
        comb_drivers_.push_back(CombDriver{
            .inst = &inst,
            .gen_ctx = gctx,
            .target_key = pr->key,
            .rhs = ca->rhs.get(),
            .bit_slice = std::pair<uint32_t, uint32_t>{pr->hi, pr->lo},
            .loc = ca->loc,
        });
      } else if (const auto* bid = std::get_if<IdentExpr>(&idx->base->node); bid != nullptr) {
        const std::string key = ResolveScopedKey(inst, bid->name);
        auto it = signals_.find(key);
        if (it == signals_.end()) {
          return Fail(sv::Format("undeclared signal '{}' in index assign", bid->name), ca->loc);
        }
        if (!it->second.mem_id.has_value()) {
          return Fail("non-constant bit index on continuous assign LHS", ca->loc);
        }
      }
    }
  }

  // 2. Processes (classify initial / clocked / combinational + allocate States).
  for (size_t pi = 0; pi < inst.Processes().size(); ++pi) {
    const ProcessDecl* proc = inst.Processes()[pi];
    const sema::GenerateContext* gctx =
        (pi < inst.ProcessGenCtxs().size()) ? inst.ProcessGenCtxs()[pi].get() : nullptr;
    GenCtxGuard guard(cur_gen_ctx_, gctx);
    if (proc == nullptr) {
      continue;
    }
    if (proc->kind == ProcessKind::kInitial) {
      SV_RETURN_IF_ERROR(LowerInitialProcess(inst, *proc));
      continue;
    }
    if (proc->kind == ProcessKind::kFinal) {
      continue;
    }
    std::map<std::string, std::vector<std::pair<uint32_t, uint32_t>>> lhs_ranges;
    CollectAssignedLhsRanges(inst, proc->body.get(), lhs_ranges);
    const bool clocked = IsClockedProcess(*proc);
    for (const auto& [lname, ranges] : lhs_ranges) {
      const std::string key = ResolveScopedKey(inst, lname);
      auto it = signals_.find(key);
      if (it == signals_.end()) {
        continue;  // Local variable inside block.
      }
      SignalInfo& si = it->second;
      ++si.proc_assign_count;
      if (!si.is_net && si.cont_assign_count > 0) {
        return Fail(
            sv::Format("cannot mix continuous and procedural assignments to variable '{}'", lname),
            proc->loc);
      }
      if (!si.mem_id.has_value()) {
        // Check cross-process bit-range driver overlap (within one process is legal).
        for (const auto& [hi, lo] : ranges) {
          for (const auto& [ehi, elo] : si.driven_ranges) {
            if (hi >= elo && lo <= ehi) {
              return Fail(sv::Format("overlapping drivers on '{}' bits [{}:{}] and [{}:{}]",
                                     si.full_name, hi, lo, ehi, elo),
                          proc->loc);
            }
          }
        }
        for (const auto& r : ranges) {
          si.driven_ranges.push_back(r);
        }
      }
      if (clocked && !si.mem_id.has_value() && !si.state_id.has_value()) {
        const StateId sid =
            nl_.AddState(si.full_name, si.width, si.is_signed, si.four_state, si.loc);
        si.state_id = sid;
        si.value = nl_.states[sid.Index()].value_id;
      }
    }
    if (clocked) {
      seq_processes_.push_back(SeqProcess{.inst = &inst, .gen_ctx = gctx, .proc = proc});
    } else {
      CombProcess cp;
      cp.inst = &inst;
      cp.gen_ctx = gctx;
      cp.proc = proc;
      for (const auto& [lname, _] : lhs_ranges) {
        const std::string key = ResolveScopedKey(inst, lname);
        if (signals_.contains(key)) {
          cp.targets.push_back(key);
        }
      }
      comb_processes_.push_back(std::move(cp));
    }
  }

  // 3. Stitch child module port connections.
  for (const sema::ElaboratedInstance& child : inst.children) {
    if (child.inst_ast != nullptr) {
      SV_RETURN_IF_ERROR(StitchChildPorts(inst, child, *child.inst_ast));
    }
    SV_RETURN_IF_ERROR(CollectDrivers(child, /*is_root=*/false));
  }

  return OkStatus();
}

Status RtlLowerer::StitchChildPorts(const sema::ElaboratedInstance& parent,
                                    const sema::ElaboratedInstance& child,
                                    const ModuleInstDecl& inst_ast) {
  const sema::GenerateContext* gctx = child.gen_ctx.get();
  GenCtxGuard guard(cur_gen_ctx_, gctx);
  for (size_t i = 0; i < inst_ast.port_conns.size(); ++i) {
    const NamedConn& conn = inst_ast.port_conns[i];
    if (conn.is_unconnected || conn.is_wildcard) {
      continue;
    }
    const sema::ElaboratedSignal* cport = nullptr;
    if (!conn.port_name.empty()) {
      for (const auto& p : child.Ports()) {
        if (p.name == conn.port_name) {
          cport = &p;
          break;
        }
      }
    } else if (i < child.Ports().size()) {
      cport = &child.Ports()[i];
    }
    if (cport == nullptr) {
      continue;
    }
    const Expr* actual = conn.expr.get();
    if (actual == nullptr) {
      continue;
    }
    const std::string ckey = QualKey(child, cport->name);
    if (cport->port_dir == PortDir::kInput) {
      comb_drivers_.push_back(CombDriver{
          .inst = &parent,
          .gen_ctx = gctx,
          .target_key = ckey,
          .rhs = actual,
          .source_key = {},
          .bit_slice = std::nullopt,
          .loc = inst_ast.loc,
      });
    } else if (cport->port_dir == PortDir::kOutput) {
      if (const auto* pid = std::get_if<IdentExpr>(&actual->node); pid != nullptr) {
        const std::string pkey = ResolveScopedKey(parent, pid->name);
        if (signals_.contains(pkey)) {
          child_output_links_[pkey] = ckey;
        }
      } else if (auto pr = ResolvePackedIndexRange(parent, actual); pr.has_value()) {
        SignalInfo& si = signals_.at(pr->key);
        SV_RETURN_IF_ERROR(RecordBitRangeDriver(si, pr->hi, pr->lo, inst_ast.loc));
        comb_drivers_.push_back(CombDriver{
            .inst = &parent,
            .gen_ctx = gctx,
            .target_key = pr->key,
            .rhs = nullptr,
            .source_key = ckey,
            .bit_slice = std::pair<uint32_t, uint32_t>{pr->hi, pr->lo},
            .loc = inst_ast.loc,
        });
      } else if (const auto* sl = std::get_if<SliceExpr>(&actual->node); sl != nullptr) {
        if (const auto* bid = std::get_if<IdentExpr>(&sl->base->node); bid != nullptr) {
          const std::string pkey = ResolveScopedKey(parent, bid->name);
          auto hi_v = TryEvalConstI64(parent, sl->lhs.get());
          auto lo_v = TryEvalConstI64(parent, sl->rhs.get());
          if (signals_.contains(pkey) && hi_v.has_value() && lo_v.has_value() && *hi_v >= *lo_v &&
              *lo_v >= 0) {
            const auto hi = static_cast<uint32_t>(*hi_v);
            const auto lo = static_cast<uint32_t>(*lo_v);
            SignalInfo& si = signals_.at(pkey);
            SV_RETURN_IF_ERROR(RecordBitRangeDriver(si, hi, lo, inst_ast.loc));
            comb_drivers_.push_back(CombDriver{
                .inst = &parent,
                .gen_ctx = gctx,
                .target_key = pkey,
                .rhs = nullptr,
                .source_key = ckey,
                .bit_slice = std::pair<uint32_t, uint32_t>{hi, lo},
                .loc = inst_ast.loc,
            });
          }
        }
      }
    } else if (cport->port_dir == PortDir::kInout) {
      if (const auto* pid = std::get_if<IdentExpr>(&actual->node); pid != nullptr) {
        const std::string pkey = ResolveScopedKey(parent, pid->name);
        if (signals_.contains(pkey)) {
          inout_links_[ckey] = pkey;
        }
      }
    }
  }
  return OkStatus();
}

Status RtlLowerer::LowerInitialProcess(const sema::ElaboratedInstance& inst,
                                       const ProcessDecl& proc) {
  if (proc.body == nullptr) {
    return OkStatus();
  }
  return WalkInitialStmt(inst, proc.body.get());
}

bool RtlLowerer::IsNonFatalSeverityAction(const Stmt* stmt) {
  if (stmt == nullptr) {
    return false;
  }
  if (const auto* es = std::get_if<ExprStmt>(&stmt->node); es != nullptr && es->expr != nullptr) {
    if (const auto* call = std::get_if<CallExpr>(&es->expr->node);
        call != nullptr && call->callee != nullptr) {
      if (const auto* cid = std::get_if<IdentExpr>(&call->callee->node); cid != nullptr) {
        return cid->name == "$warning" || cid->name == "$info";
      }
    }
  }
  if (const auto* blk = std::get_if<BlockStmt>(&stmt->node); blk != nullptr) {
    if (blk->stmts.empty()) {
      return true;
    }
    for (const StmtPtr& s : blk->stmts) {
      if (!IsNonFatalSeverityAction(s.get())) {
        return false;
      }
    }
    return true;
  }
  return false;
}

Status RtlLowerer::WalkInitialStmt(const sema::ElaboratedInstance& inst, const Stmt* stmt) {
  if (stmt == nullptr) {
    return OkStatus();
  }
  return std::visit(
      [&](const auto& node) -> Status {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, BlockStmt>) {
          for (const StmtPtr& s : node.stmts) {
            SV_RETURN_IF_ERROR(WalkInitialStmt(inst, s.get()));
          }
        } else if constexpr (std::is_same_v<T, ImmediateAssertStmt>) {
          if (opts_.skip_initial_checks || node.kind != ImmediateAssertStmt::Kind::kAssert) {
            return OkStatus();
          }
          const auto cv = TryEvalConstI64(inst, node.cond.get());
          if (!cv.has_value()) {
            return Fail("immediate assertion on a non-constant value inside initial block",
                        stmt->loc);
          }
          if (*cv == 0) {
            if (IsNonFatalSeverityAction(node.fail_stmt.get())) {
              if (diags_ != nullptr) {
                diags_->EmitWarning(DiagnosticCode::kElabGeneral,
                                    "immediate assertion in initial block is false (warning)",
                                    DiagnosticSpan::FromSourceLoc(stmt->loc));
              }
              return OkStatus();
            }
            return Fail("immediate assertion in initial block is false", stmt->loc);
          }
        } else if constexpr (std::is_same_v<T, AssignStmt>) {
          if (const auto* id = std::get_if<IdentExpr>(&node.lhs->node); id != nullptr) {
            const std::string key = QualKey(inst, id->name);
            if (auto it = signals_.find(key); it != signals_.end()) {
              if (auto cv = TryEvalConstLogic4(inst, node.rhs.get()); cv.has_value()) {
                initial_values_[key] = cv->Resize(it->second.width, it->second.is_signed);
              }
            }
          }
        }
        return OkStatus();
      },
      stmt->node);
}

}  // namespace sv::ir_rtl::detail

namespace sv::ir_rtl {

Result<Netlist> LowerToNetlist(const sema::ElaboratedDesign& design, const LowerOptions& options,
                               DiagnosticBag* diags) {
  detail::RtlLowerer lowerer(design, options, diags);
  return lowerer.Run();
}

}  // namespace sv::ir_rtl
