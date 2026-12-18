#include "sv/ir_rtl/lower.hpp"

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

#include "sv/base/format.hpp"
#include "sv/ir_rtl/pass_manager.hpp"

namespace sv::ir_rtl {

namespace {

using namespace sv::syntax;

uint32_t CeilLog2(uint32_t n) noexcept {
  if (n <= 1u) {
    return 1u;
  }
  uint32_t bits = 0;
  uint32_t v = n - 1u;
  while (v > 0) {
    ++bits;
    v >>= 1u;
  }
  return bits;
}

class RtlLowerer {
 public:
  RtlLowerer(const sema::ElaboratedDesign& design, const LowerOptions& opts, DiagnosticBag* diags)
      : design_(design), opts_(opts), diags_(diags) {}

  Result<Netlist> Run() {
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

 private:
  struct SignalInfo {
    std::string full_name;
    const sema::ElaboratedInstance* owner = nullptr;
    uint32_t width = 1;
    int32_t msb = 0;
    int32_t lsb = 0;
    bool is_signed = false;
    bool four_state = true;
    bool is_net = false;
    uint32_t packed_elem_width = 0;
    std::vector<std::pair<int32_t, int32_t>> packed_dims;
    std::vector<sema::ResolvedUnpackedDim> unpacked_dims;
    std::vector<sema::ResolvedStructField> struct_fields;
    PortDir port_dir = PortDir::kNone;
    ValueId value = ValueId::Invalid();
    std::optional<StateId> state_id;
    std::optional<MemId> mem_id;
    uint32_t mem_depth = 0;
    SourceLoc loc = SourceLoc::Unknown();

    // Driver accounting (for fail-closed multi-driver / mixed-driver checks).
    uint32_t cont_assign_count = 0;
    uint32_t proc_assign_count = 0;
    std::vector<std::pair<uint32_t, uint32_t>> driven_ranges;
  };

  struct CombDriver {
    const sema::ElaboratedInstance* inst = nullptr;
    const sema::GenerateContext* gen_ctx = nullptr;
    std::string target_key;
    const Expr* rhs = nullptr;
    std::string source_key;  ///< Direct signal-to-signal link (e.g., child output port slice).
    std::optional<std::pair<uint32_t, uint32_t>> bit_slice;
    SourceLoc loc = SourceLoc::Unknown();
  };

  struct CombProcess {
    const sema::ElaboratedInstance* inst = nullptr;
    const sema::GenerateContext* gen_ctx = nullptr;
    const ProcessDecl* proc = nullptr;
    std::vector<std::string> targets;
  };

  struct SeqProcess {
    const sema::ElaboratedInstance* inst = nullptr;
    const sema::GenerateContext* gen_ctx = nullptr;
    const ProcessDecl* proc = nullptr;
  };

  struct PackedRangeTarget {
    std::string base_name;
    std::string key;
    uint32_t hi = 0;
    uint32_t lo = 0;
  };

  std::unexpected<Error> Fail(std::string msg, SourceLoc loc = SourceLoc::Unknown()) const {
    if (diags_ != nullptr) {
      diags_->EmitError(DiagnosticCode::kElabGeneral, msg, DiagnosticSpan::FromSourceLoc(loc));
    }
    return std::unexpected(Error::Make(ErrorCode::kElaboration, std::move(msg), loc));
  }

  static std::string QualKey(const sema::ElaboratedInstance& inst, std::string_view name) {
    return inst.full_path + "." + std::string(name);
  }

  /// Resolves an unqualified signal name inside the active `generate` scope hierarchy first,
  /// falling back to the module-level signal key.
  [[nodiscard]] std::string ResolveScopedKey(const sema::ElaboratedInstance& inst,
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

  /// Resolves a chained constant `IndexExpr` (`sig[i]`, `sig[i][k]`, ...) into its exact
  /// flat bit range `[hi:lo]` on a packed vector or multi-dimensional packed array.
  [[nodiscard]] std::optional<PackedRangeTarget> ResolvePackedIndexRange(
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
        span = static_cast<uint32_t>(std::abs(d_msb - d_lsb) + 1);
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

  Status RegisterHierarchy(const sema::ElaboratedInstance& inst, bool is_root) {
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

    for (const sema::ElaboratedSignal& p : inst.ports) {
      SV_RETURN_IF_ERROR(reg_sig(p, /*is_port=*/true));
    }
    for (const sema::ElaboratedSignal& s : inst.signals) {
      SV_RETURN_IF_ERROR(reg_sig(s, /*is_port=*/false));
    }
    for (const sema::ElaboratedInstance& child : inst.children) {
      SV_RETURN_IF_ERROR(RegisterHierarchy(child, /*is_root=*/false));
    }
    return OkStatus();
  }

  static bool IsClockedProcess(const ProcessDecl& proc) {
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

  void CollectAssignedLhsNames(const Stmt* stmt, std::set<std::string>& out) const {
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

  void CollectLhsBaseNames(const Expr* e, std::set<std::string>& out) const {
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

  void CollectAssignedLhsRanges(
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

  void CollectLhsExprRanges(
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
            const int64_t lo =
                (sl->kind == SliceKind::kIndexedPlus) ? *base_v : (*base_v - *w_v + 1);
            const int64_t hi =
                (sl->kind == SliceKind::kIndexedPlus) ? (*base_v + *w_v - 1) : *base_v;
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

  Status RecordBitRangeDriver(SignalInfo& si, uint32_t hi, uint32_t lo, SourceLoc loc) const {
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

  struct GenCtxGuard {
    const sema::GenerateContext*& slot;
    const sema::GenerateContext* prev;
    GenCtxGuard(const sema::GenerateContext*& s, const sema::GenerateContext* next)
        : slot(s), prev(s) {
      slot = next;
    }
    ~GenCtxGuard() { slot = prev; }
  };

  Status CollectDrivers(const sema::ElaboratedInstance& inst, bool /*is_root*/) {
    // 1. Continuous assignments.
    for (size_t ai = 0; ai < inst.assigns.size(); ++ai) {
      const ContinuousAssignDecl* ca = inst.assigns[ai];
      const sema::GenerateContext* gctx =
          (ai < inst.assign_gen_ctxs.size()) ? inst.assign_gen_ctxs[ai].get() : nullptr;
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
    for (size_t pi = 0; pi < inst.processes.size(); ++pi) {
      const ProcessDecl* proc = inst.processes[pi];
      const sema::GenerateContext* gctx =
          (pi < inst.process_gen_ctxs.size()) ? inst.process_gen_ctxs[pi].get() : nullptr;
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
              sv::Format("cannot mix continuous and procedural assignments to variable '{}'",
                         lname),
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

  Status StitchChildPorts(const sema::ElaboratedInstance& parent,
                          const sema::ElaboratedInstance& child, const ModuleInstDecl& inst_ast) {
    const sema::GenerateContext* gctx = child.gen_ctx.get();
    GenCtxGuard guard(cur_gen_ctx_, gctx);
    for (size_t i = 0; i < inst_ast.port_conns.size(); ++i) {
      const NamedConn& conn = inst_ast.port_conns[i];
      if (conn.is_unconnected || conn.is_wildcard) {
        continue;
      }
      const sema::ElaboratedSignal* cport = nullptr;
      if (!conn.port_name.empty()) {
        for (const auto& p : child.ports) {
          if (p.name == conn.port_name) {
            cport = &p;
            break;
          }
        }
      } else if (i < child.ports.size()) {
        cport = &child.ports[i];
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

  Status LowerInitialProcess(const sema::ElaboratedInstance& inst, const ProcessDecl& proc) {
    if (proc.body == nullptr) {
      return OkStatus();
    }
    return WalkInitialStmt(inst, proc.body.get());
  }

  static bool IsNonFatalSeverityAction(const Stmt* stmt) {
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

  Status WalkInitialStmt(const sema::ElaboratedInstance& inst, const Stmt* stmt) {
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

  Status ResolveCombinationalDrivers() {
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

  Result<ValueId> ResolveSignalBit(const std::string& key, uint32_t bit, SourceLoc loc) {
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

  Result<ValueId> ResolveSignalSlice(const std::string& key, uint32_t hi, uint32_t lo,
                                     SourceLoc loc) {
    std::vector<ValueId> msb_first;
    msb_first.reserve(hi - lo + 1u);
    for (uint32_t b = hi + 1u; b > lo; --b) {
      SV_ASSIGN_OR_RETURN(ValueId bv, ResolveSignalBit(key, b - 1u, loc));
      msb_first.push_back(bv);
    }
    return nl_.AddConcat(std::move(msb_first), loc);
  }

  Result<ValueId> ResolveSignalValue(const std::string& key, SourceLoc loc) {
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
              env[tgt] = tsi.value.IsValid()
                             ? tsi.value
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

  Status LowerSequentialAndChecks(const sema::ElaboratedInstance& root) {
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

  static bool IsHighZExpr(const Expr* e) {
    if (e == nullptr) {
      return false;
    }
    if (const auto* lit = std::get_if<IntLiteralExpr>(&e->node); lit != nullptr) {
      return lit->raw.find('z') != std::string::npos || lit->raw.find('Z') != std::string::npos;
    }
    return false;
  }

  std::string TraceInoutRoot(std::string key) const {
    for (int hop = 0; hop < 32; ++hop) {
      auto it = inout_links_.find(key);
      if (it == inout_links_.end()) {
        break;
      }
      key = it->second;
    }
    return key;
  }

  Status EmitTristateContentionChecks() {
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

  bool SameResetTargetExpr(const sema::ElaboratedInstance& inst, const Expr* a,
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

  static std::optional<bool> TryMatchBoolLiteral(const Expr* e) {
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

  bool MatchesAsyncResetCond(const sema::ElaboratedInstance& inst, const Expr* cond,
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

  Status LowerClockedProcess(const sema::ElaboratedInstance& inst, const ProcessDecl& proc) {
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

  Status ExecStmt(const sema::ElaboratedInstance& inst, const Stmt* stmt, ValueId path_cond,
                  std::unordered_map<std::string, ValueId>& env, bool is_seq,
                  std::optional<ClockSpec> clk) {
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
                return AssignLhs(inst, ae->lhs.get(), rhs_v, ae->compound_op, path_cond, env,
                                 is_seq, clk, stmt->loc);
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
              const ValueId not_prev =
                  nl_.AddOp(NetOp::kLogNot, 1u, false, {any_matched}, stmt->loc);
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
              const ValueId def_cond =
                  nl_.AddOp(NetOp::kLogNot, 1u, false, {any_matched}, stmt->loc);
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
                  dims.emplace_back(
                      tbl->low_bound,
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
            chk.kind =
                (node.kind == ImmediateAssertStmt::Kind::kAssume)
                    ? CheckKind::kAssume
                    : ((node.kind == ImmediateAssertStmt::Kind::kCover) ? CheckKind::kCover
                                                                        : CheckKind::kAssert);
            chk.name = node.label.empty()
                           ? sv::Format("{}.chk_{}", inst.full_path, nl_.checks.size())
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

  void ApplyLoopStep(const sema::ElaboratedInstance& inst, const Stmt* step,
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

  struct PackedTarget {
    std::string env_key;
    uint32_t total_width = 1;
    bool total_signed = false;
    uint32_t lo = 0;
    uint32_t hi = 0;
    const std::vector<sema::ResolvedStructField>* fields = nullptr;
    int32_t logical_msb = 0;
    int32_t logical_lsb = 0;
    bool out_of_bounds = false;
  };

  Result<std::optional<PackedTarget>> ResolvePackedTarget(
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

  Result<uint32_t> ResolveLhsWidth(const sema::ElaboratedInstance& inst, const Expr* e,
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

  Status WritePackedTarget(const PackedTarget& pt, ValueId rhs_v,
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

  Status WriteDynamicPackedSlice(const PackedTarget& base_pt, ValueId idx_v, uint32_t slice_w,
                                 bool minus_dir, ValueId rhs_v, std::optional<BinaryOp> compound_op,
                                 std::unordered_map<std::string, ValueId>& env, SourceLoc loc) {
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
    const ValueId phys_lo =
        (base_pt.lo == 0u) ? norm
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
    const ValueId eff_mask =
        nl_.AddMux(in_bounds, raw_mask, nl_.AddConstU64(w, 0, false, loc), loc);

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

  Status AssignLhs(const sema::ElaboratedInstance& inst, const Expr* lhs, ValueId rhs_v,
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
                    norm = (ud.left <= ud.right)
                               ? nl_.AddOp(NetOp::kSub, aw, false, {iv_w, lc}, loc)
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
                const ValueId rhs_bit =
                    nl_.Resize(nl_.Resize(rhs_v, 1u, false, loc), dw, false, loc);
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
        return WriteDynamicPackedSlice(*base_pt, iv, 1u, /*minus_dir=*/false, rhs_v, compound_op,
                                       env, loc);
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
                    norm = (ud.left <= ud.right)
                               ? nl_.AddOp(NetOp::kSub, aw, false, {iv_w, lc}, loc)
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
              const ValueId cleared =
                  nl_.AddOp(NetOp::kBitAnd, dw, false, {old_word, inv_mask}, loc);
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

  Status LowerConcurrentChecksRec(const sema::ElaboratedInstance& inst) {
    for (const ConcurrentAssertDecl* ca : inst.concurrent_asserts) {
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

  Result<ValueId> LowerExpr(const sema::ElaboratedInstance& inst, const Expr* e,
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
            if (auto enit = inst.enum_constants.find(node.name);
                enit != inst.enum_constants.end()) {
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
                      if (auto ci = TryEvalConstI64(inst, idx_chain[d]);
                          ci.has_value() && *ci >= 0) {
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
                                  sv::Format("{}.anyseq_{}", inst.full_path, nl_.values.size()),
                                  32u, false, e->loc);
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

  const sema::ResolvedType* LookupTypedef(const sema::ElaboratedInstance& inst,
                                          std::string_view pkg_scope, std::string_view name) const {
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

  std::optional<int64_t> LookupParamI64(const sema::ElaboratedInstance& inst,
                                        std::string_view pkg_scope, std::string_view name) const {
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

  std::pair<uint32_t, bool> ResolveDataTypeWidthAndSign(const sema::ElaboratedInstance& inst,
                                                        const DataType& dt) const {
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
            total *= static_cast<uint32_t>(std::abs(*hi - *lo) + 1);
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

  Result<ValueId> LowerAssignPatternFields(const sema::ElaboratedInstance& inst,
                                           const AssignPatternExpr& pat,
                                           const std::unordered_map<std::string, ValueId>& env,
                                           const std::vector<sema::ResolvedStructField>& fields,
                                           SourceLoc loc) {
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

  Result<ValueId> LowerAssignPattern(const sema::ElaboratedInstance& inst,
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
        target_w > 0u ? target_w
                      : static_cast<uint32_t>(std::max<int64_t>(
                            1, pat.size_expr != nullptr
                                   ? TryEvalConstI64(inst, pat.size_expr.get()).value_or(1)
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

  Result<ValueId> LowerBinaryOp(BinaryOp op, ValueId lv, ValueId rv, SourceLoc loc) {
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

  struct ArrayParamTable {
    int64_t low_bound = 0;
    uint32_t elem_width = 32;
    std::vector<Logic4> elements;
  };

  std::optional<ArrayParamTable> ExtractArrayParamFromDecl(const sema::ElaboratedInstance& inst,
                                                           const ParamDecl& pd) const {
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

  std::optional<ArrayParamTable> LookupArrayParamTable(const sema::ElaboratedInstance& inst,
                                                       std::string_view pkg_scope,
                                                       std::string_view name) const {
    if (pkg_scope.empty() && inst.decl != nullptr) {
      for (const ParamDecl& pd : inst.decl->params) {
        if (pd.name == name) {
          if (auto t = ExtractArrayParamFromDecl(inst, pd); t.has_value()) {
            return t;
          }
        }
      }
      for (const ModuleItem& item : inst.decl->items) {
        if (const auto* pd = std::get_if<ParamDecl>(&item.node);
            pd != nullptr && pd->name == name) {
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
        if (const auto* pd = std::get_if<ParamDecl>(&item.node);
            pd != nullptr && pd->name == name) {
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
            if (auto pit = design_.packages.find(imp->package_name);
                pit != design_.packages.end()) {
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

  std::optional<Logic4> TryEvalConstLogic4(const sema::ElaboratedInstance& inst,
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

  std::optional<int64_t> TryEvalConstI64(const sema::ElaboratedInstance& inst,
                                         const Expr* e) const {
    static const std::unordered_map<std::string, int64_t> kEmpty;
    return TryEvalConstI64WithVars(inst, e, kEmpty);
  }

  std::optional<int64_t> TryEvalConstI64WithVars(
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

  const sema::ElaboratedDesign& design_;
  const LowerOptions& opts_;
  DiagnosticBag* diags_ = nullptr;
  Netlist nl_;

  std::unordered_map<std::string, const sema::ElaboratedInstance*> inst_by_path_;
  std::vector<std::string> signal_order_;
  std::unordered_map<std::string, SignalInfo> signals_;
  std::vector<std::pair<std::string, std::string>> top_ports_;
  std::unordered_map<std::string, Logic4> initial_values_;

  std::vector<CombDriver> comb_drivers_;
  std::unordered_map<std::string, std::vector<const CombDriver*>> drivers_by_target_;
  std::unordered_map<std::string, std::string> child_output_links_;
  std::unordered_map<std::string, std::string> inout_links_;
  std::vector<CombProcess> comb_processes_;
  std::unordered_map<std::string, std::vector<const CombProcess*>> comb_procs_by_target_;
  std::vector<SeqProcess> seq_processes_;
  std::unordered_set<std::string> resolving_;
  std::map<std::pair<std::string, uint32_t>, ValueId> resolved_bits_;
  std::set<std::pair<std::string, uint32_t>> resolving_bits_;
  const sema::GenerateContext* cur_gen_ctx_ = nullptr;
  const SignalInfo* cur_target_sig_ = nullptr;
  std::unordered_map<std::string, int64_t> active_loop_consts_;
};

}  // namespace

Result<Netlist> LowerToNetlist(const sema::ElaboratedDesign& design, const LowerOptions& options,
                               DiagnosticBag* diags) {
  RtlLowerer lowerer(design, options, diags);
  return lowerer.Run();
}

}  // namespace sv::ir_rtl
