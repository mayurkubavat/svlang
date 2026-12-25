/// @file
/// @brief IEEE 1800-2023 Clause 35 DPI-C, Clauses 14/17/24 clocking/checker/program,
///        and §6.21 implicit-static variable initializer conformance validators.

#include <algorithm>
#include <charconv>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "elab_conformance_internal.hpp"
#include "sv/base/format.hpp"
#include "sv/sema/design_index.hpp"
#include "sv/sema/type_resolver.hpp"

namespace sv::sema::detail {

using namespace sv::syntax;
using sv::syntax::NetKind;

namespace {

// =============================================================================
// 3. IEEE 1800-2023 Clause 35 DPI-C Validation
// =============================================================================

Status ValidateDpiSubTypes(const DataType& ret_type, const std::vector<SubprogramArg>& args,
                           bool is_task, bool is_pure, SourceLoc loc,
                           const EmitConformanceErrorFn& emit_error) {
  if (!is_task) {
    if (is_pure && ret_type.kind == BaseTypeKind::kVoid) {
      SV_RETURN_IF_ERROR(emit_error("'pure' DPI function cannot have 'void' return type", loc));
    }
    if (ret_type.kind == BaseTypeKind::kInteger) {
      SV_RETURN_IF_ERROR(emit_error("invalid DPI function return type 'integer'", loc));
    } else if (ret_type.kind == BaseTypeKind::kTime) {
      SV_RETURN_IF_ERROR(emit_error("invalid DPI function return type 'time'", loc));
    } else if (ret_type.kind == BaseTypeKind::kReal && ret_type.is_realtime) {
      SV_RETURN_IF_ERROR(emit_error("invalid DPI function return type 'realtime'", loc));
    } else if (ret_type.kind == BaseTypeKind::kEvent) {
      SV_RETURN_IF_ERROR(emit_error("invalid DPI function return type 'event'", loc));
    } else if (is_pure && ret_type.kind == BaseTypeKind::kChandle) {
      SV_RETURN_IF_ERROR(emit_error("invalid DPI function return type 'chandle'", loc));
    }
  }
  for (const SubprogramArg& arg : args) {
    if (arg.dir == PortDir::kRef) {
      SV_RETURN_IF_ERROR(emit_error("'ref' argument is not allowed on a DPI subroutine", loc));
    } else if (is_pure && (arg.dir == PortDir::kOutput || arg.dir == PortDir::kInout)) {
      SV_RETURN_IF_ERROR(emit_error(sv::Format("'pure' DPI function cannot have '{}' argument",
                                               arg.dir == PortDir::kOutput ? "output" : "inout"),
                                    loc));
    }
    if (arg.type.kind == BaseTypeKind::kEvent) {
      SV_RETURN_IF_ERROR(emit_error("invalid DPI argument type 'event'", loc));
    } else if (is_pure && arg.type.kind == BaseTypeKind::kChandle) {
      SV_RETURN_IF_ERROR(emit_error("invalid DPI argument type 'chandle'", loc));
    }
  }
  return OkStatus();
}

// =============================================================================
// 4. Clauses 14, 17 & 24: Clocking, Checker & Program Restrictions
// =============================================================================

std::string_view ProcessKindKeyword(ProcessKind k) noexcept {
  switch (k) {
    case ProcessKind::kAlways:
      return "always";
    case ProcessKind::kAlwaysComb:
      return "always_comb";
    case ProcessKind::kAlwaysFf:
      return "always_ff";
    case ProcessKind::kAlwaysLatch:
      return "always_latch";
    case ProcessKind::kInitial:
      return "initial";
    case ProcessKind::kFinal:
      return "final";
  }
  return "always";
}

struct ScopeCheckCtx {
  bool in_design_elem = false;
  bool in_checker = false;
  std::string_view own_checker_name;
  const std::unordered_set<std::string>& checker_decls;
  const std::unordered_set<std::string>& program_decls;
  std::unordered_set<std::string> checker_insts;
  std::unordered_set<std::string> program_insts;
  std::unordered_set<std::string> local_decls;
  std::unordered_map<std::string, std::unordered_set<std::string>> clocking_inputs;
};

Status CheckClockingInputDrive(const Expr* lhs, SourceLoc loc, const ScopeCheckCtx& ctx,
                               const std::unordered_set<std::string>& shadowed,
                               const EmitConformanceErrorFn& emit_error) {
  if (ctx.clocking_inputs.empty() || lhs == nullptr) {
    return OkStatus();
  }
  const Expr* target = StripSelectBase(lhs);
  if (target == nullptr) {
    return OkStatus();
  }
  const auto* mem = std::get_if<MemberExpr>(&target->node);
  if (mem == nullptr || mem->base == nullptr) {
    return OkStatus();
  }
  const auto* base_id = std::get_if<IdentExpr>(&mem->base->node);
  if (base_id == nullptr || !base_id->package_scope.empty() || !base_id->scope_chain.empty()) {
    return OkStatus();
  }
  if (shadowed.contains(base_id->name)) {
    return OkStatus();
  }
  const auto cit = ctx.clocking_inputs.find(base_id->name);
  if (cit != ctx.clocking_inputs.end() && cit->second.contains(mem->member)) {
    return emit_error(
        sv::Format("cannot drive clocking input signal '{}.{}'", base_id->name, mem->member), loc);
  }
  return OkStatus();
}

Status ValidateScopeExpr(const Expr* e, bool in_procedural, const ScopeCheckCtx& ctx,
                         const std::unordered_set<std::string>& shadowed,
                         const EmitConformanceErrorFn& emit_error) {
  if (e == nullptr) {
    return OkStatus();
  }
  return std::visit(
      [&](const auto& node) -> Status {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, MemberExpr>) {
          if (node.base != nullptr) {
            if (const auto* base_id = std::get_if<IdentExpr>(&node.base->node);
                base_id != nullptr && base_id->package_scope.empty() &&
                base_id->scope_chain.empty()) {
              const std::string& bname = base_id->name;
              if (!shadowed.contains(bname) && !ctx.local_decls.contains(bname)) {
                const bool same_checker = ctx.in_checker && bname == ctx.own_checker_name;
                if (!same_checker &&
                    (ctx.checker_decls.contains(bname) || ctx.checker_insts.contains(bname))) {
                  SV_RETURN_IF_ERROR(emit_error(
                      sv::Format("hierarchical lookup into checker '{}' is not allowed", bname),
                      e->loc));
                  return OkStatus();
                }
                if (ctx.in_design_elem && !ctx.in_checker &&
                    (ctx.program_decls.contains(bname) || ctx.program_insts.contains(bname))) {
                  SV_RETURN_IF_ERROR(emit_error(
                      sv::Format("design element cannot reference program '{}'", bname), e->loc));
                  return OkStatus();
                }
              }
            }
          }
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.base.get(), in_procedural, ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, AssignExpr>) {
          if (in_procedural) {
            SV_RETURN_IF_ERROR(
                CheckClockingInputDrive(node.lhs.get(), e->loc, ctx, shadowed, emit_error));
          }
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.lhs.get(), in_procedural, ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.rhs.get(), in_procedural, ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, UnaryExpr>) {
          if (in_procedural && (node.op == UnaryOp::kPreInc || node.op == UnaryOp::kPreDec ||
                                node.op == UnaryOp::kPostInc || node.op == UnaryOp::kPostDec)) {
            SV_RETURN_IF_ERROR(
                CheckClockingInputDrive(node.operand.get(), e->loc, ctx, shadowed, emit_error));
          }
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.operand.get(), in_procedural, ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, IndexExpr>) {
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.base.get(), in_procedural, ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.index.get(), in_procedural, ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, SliceExpr>) {
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.base.get(), in_procedural, ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.lhs.get(), in_procedural, ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.rhs.get(), in_procedural, ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, BinaryExpr>) {
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.lhs.get(), in_procedural, ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.rhs.get(), in_procedural, ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, TernaryExpr>) {
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.cond.get(), in_procedural, ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.then_expr.get(), in_procedural, ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.else_expr.get(), in_procedural, ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, CallExpr>) {
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.callee.get(), in_procedural, ctx, shadowed, emit_error));
          for (const ExprPtr& arg : node.args) {
            SV_RETURN_IF_ERROR(
                ValidateScopeExpr(arg.get(), in_procedural, ctx, shadowed, emit_error));
          }
        } else if constexpr (std::is_same_v<T, ConcatExpr>) {
          for (const ExprPtr& el : node.elements) {
            SV_RETURN_IF_ERROR(
                ValidateScopeExpr(el.get(), in_procedural, ctx, shadowed, emit_error));
          }
        } else if constexpr (std::is_same_v<T, ReplicateExpr>) {
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.count.get(), in_procedural, ctx, shadowed, emit_error));
          for (const ExprPtr& el : node.elements) {
            SV_RETURN_IF_ERROR(
                ValidateScopeExpr(el.get(), in_procedural, ctx, shadowed, emit_error));
          }
        } else if constexpr (std::is_same_v<T, AssignPatternExpr>) {
          for (const PatternItem& it : node.items) {
            SV_RETURN_IF_ERROR(
                ValidateScopeExpr(it.value.get(), in_procedural, ctx, shadowed, emit_error));
          }
        } else if constexpr (std::is_same_v<T, CastExpr>) {
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.operand.get(), in_procedural, ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, NewExpr>) {
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.array_size.get(), in_procedural, ctx, shadowed, emit_error));
          for (const ExprPtr& arg : node.args) {
            SV_RETURN_IF_ERROR(
                ValidateScopeExpr(arg.get(), in_procedural, ctx, shadowed, emit_error));
          }
        } else if constexpr (std::is_same_v<T, InsideExpr>) {
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.value.get(), in_procedural, ctx, shadowed, emit_error));
          for (const InsideRange& r : node.ranges) {
            SV_RETURN_IF_ERROR(
                ValidateScopeExpr(r.low.get(), in_procedural, ctx, shadowed, emit_error));
            SV_RETURN_IF_ERROR(
                ValidateScopeExpr(r.high.get(), in_procedural, ctx, shadowed, emit_error));
          }
        } else if constexpr (std::is_same_v<T, TaggedExpr>) {
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.value.get(), in_procedural, ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, MatchesExpr>) {
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.expr.get(), in_procedural, ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, StreamExpr>) {
          for (const ExprPtr& el : node.elements) {
            SV_RETURN_IF_ERROR(
                ValidateScopeExpr(el.get(), in_procedural, ctx, shadowed, emit_error));
          }
        }
        return OkStatus();
      },
      e->node);
}

Status ValidateScopeStmt(const Stmt* s, const ScopeCheckCtx& ctx,
                         const std::unordered_set<std::string>& shadowed,
                         const EmitConformanceErrorFn& emit_error) {
  if (s == nullptr) {
    return OkStatus();
  }
  return std::visit(
      [&](const auto& node) -> Status {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, BlockStmt>) {
          auto inner = shadowed;
          for (const VarDecl& lv : node.local_vars) {
            SV_RETURN_IF_ERROR(ValidateScopeExpr(lv.init.get(), true, ctx, inner, emit_error));
            inner.insert(lv.name);
          }
          for (const StmtPtr& sub : node.stmts) {
            SV_RETURN_IF_ERROR(ValidateScopeStmt(sub.get(), ctx, inner, emit_error));
          }
        } else if constexpr (std::is_same_v<T, ForkStmt>) {
          auto inner = shadowed;
          for (const VarDecl& lv : node.locals) {
            SV_RETURN_IF_ERROR(ValidateScopeExpr(lv.init.get(), true, ctx, inner, emit_error));
            inner.insert(lv.name);
          }
          for (const StmtPtr& br : node.branches) {
            SV_RETURN_IF_ERROR(ValidateScopeStmt(br.get(), ctx, inner, emit_error));
          }
        } else if constexpr (std::is_same_v<T, AssignStmt>) {
          SV_RETURN_IF_ERROR(CheckClockingInputDrive(node.lhs.get(),
                                                     node.lhs != nullptr ? node.lhs->loc : s->loc,
                                                     ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(ValidateScopeExpr(node.lhs.get(), true, ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(ValidateScopeExpr(node.rhs.get(), true, ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, ForceReleaseStmt>) {
          if (node.kind == ForceReleaseStmt::Kind::kForce ||
              node.kind == ForceReleaseStmt::Kind::kAssign) {
            SV_RETURN_IF_ERROR(CheckClockingInputDrive(node.lhs.get(),
                                                       node.lhs != nullptr ? node.lhs->loc : s->loc,
                                                       ctx, shadowed, emit_error));
          }
          SV_RETURN_IF_ERROR(ValidateScopeExpr(node.lhs.get(), true, ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(ValidateScopeExpr(node.rhs.get(), true, ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, ExprStmt>) {
          SV_RETURN_IF_ERROR(ValidateScopeExpr(node.expr.get(), true, ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, IfStmt>) {
          SV_RETURN_IF_ERROR(ValidateScopeExpr(node.cond.get(), true, ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(ValidateScopeStmt(node.then_branch.get(), ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(ValidateScopeStmt(node.else_branch.get(), ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, CaseStmt>) {
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.selector.get(), true, ctx, shadowed, emit_error));
          for (const CaseItem& ci : node.items) {
            SV_RETURN_IF_ERROR(ValidateScopeStmt(ci.body.get(), ctx, shadowed, emit_error));
          }
        } else if constexpr (std::is_same_v<T, ForStmt>) {
          auto inner = shadowed;
          for (const VarDecl& iv : node.init_vars) {
            SV_RETURN_IF_ERROR(ValidateScopeExpr(iv.init.get(), true, ctx, inner, emit_error));
            inner.insert(iv.name);
          }
          for (const StmtPtr& st : node.init_stmts) {
            SV_RETURN_IF_ERROR(ValidateScopeStmt(st.get(), ctx, inner, emit_error));
          }
          SV_RETURN_IF_ERROR(ValidateScopeExpr(node.cond.get(), true, ctx, inner, emit_error));
          for (const StmtPtr& st : node.step_stmts) {
            SV_RETURN_IF_ERROR(ValidateScopeStmt(st.get(), ctx, inner, emit_error));
          }
          SV_RETURN_IF_ERROR(ValidateScopeStmt(node.body.get(), ctx, inner, emit_error));
        } else if constexpr (std::is_same_v<T, ForeachStmt>) {
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.array_expr.get(), true, ctx, shadowed, emit_error));
          auto inner = shadowed;
          for (const std::string& lv : node.loop_vars) {
            if (!lv.empty()) {
              inner.insert(lv);
            }
          }
          SV_RETURN_IF_ERROR(ValidateScopeStmt(node.body.get(), ctx, inner, emit_error));
        } else if constexpr (std::is_same_v<T, WhileStmt>) {
          SV_RETURN_IF_ERROR(ValidateScopeExpr(node.cond.get(), true, ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(ValidateScopeStmt(node.body.get(), ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, RepeatStmt>) {
          SV_RETURN_IF_ERROR(ValidateScopeExpr(node.count.get(), true, ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(ValidateScopeStmt(node.body.get(), ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, ForeverStmt> || std::is_same_v<T, DelayStmt> ||
                             std::is_same_v<T, EventCtrlStmt> ||
                             std::is_same_v<T, CycleDelayStmt>) {
          SV_RETURN_IF_ERROR(ValidateScopeStmt(node.body.get(), ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, WaitStmt>) {
          SV_RETURN_IF_ERROR(ValidateScopeExpr(node.cond.get(), true, ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(ValidateScopeStmt(node.body.get(), ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, WaitOrderStmt>) {
          for (const ExprPtr& ev : node.events) {
            SV_RETURN_IF_ERROR(ValidateScopeExpr(ev.get(), true, ctx, shadowed, emit_error));
          }
          SV_RETURN_IF_ERROR(ValidateScopeStmt(node.pass_stmt.get(), ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(ValidateScopeStmt(node.fail_stmt.get(), ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, TriggerStmt>) {
          SV_RETURN_IF_ERROR(ValidateScopeExpr(node.delay.get(), true, ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(
              ValidateScopeExpr(node.event_expr.get(), true, ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, ReturnStmt>) {
          SV_RETURN_IF_ERROR(ValidateScopeExpr(node.value.get(), true, ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, ImmediateAssertStmt>) {
          SV_RETURN_IF_ERROR(ValidateScopeExpr(node.cond.get(), true, ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(ValidateScopeStmt(node.pass_stmt.get(), ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(ValidateScopeStmt(node.fail_stmt.get(), ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, ExpectStmt>) {
          SV_RETURN_IF_ERROR(ValidateScopeStmt(node.pass_stmt.get(), ctx, shadowed, emit_error));
          SV_RETURN_IF_ERROR(ValidateScopeStmt(node.fail_stmt.get(), ctx, shadowed, emit_error));
        } else if constexpr (std::is_same_v<T, CheckerInstStmt>) {
          for (const auto& [_, pe] : node.port_conns) {
            SV_RETURN_IF_ERROR(ValidateScopeExpr(pe.get(), true, ctx, shadowed, emit_error));
          }
        }
        return OkStatus();
      },
      s->node);
}

Status ValidateScopeSubprogram(const SubprogramDecl& sub, const ScopeCheckCtx& ctx,
                               const std::unordered_set<std::string>& shadowed,
                               const EmitConformanceErrorFn& emit_error) {
  auto inner = shadowed;
  for (const SubprogramArg& arg : sub.args) {
    inner.insert(arg.name);
  }
  for (const VarDecl& lv : sub.local_vars) {
    SV_RETURN_IF_ERROR(ValidateScopeExpr(lv.init.get(), true, ctx, inner, emit_error));
    inner.insert(lv.name);
  }
  for (const StmtPtr& st : sub.body) {
    SV_RETURN_IF_ERROR(ValidateScopeStmt(st.get(), ctx, inner, emit_error));
  }
  return OkStatus();
}

Status ValidateScopeClass(const ClassDecl& cls, const ScopeCheckCtx& ctx,
                          const std::unordered_set<std::string>& shadowed,
                          const EmitConformanceErrorFn& emit_error) {
  auto inner = shadowed;
  for (const VarDecl& f : cls.fields) {
    inner.insert(f.name);
  }
  for (const VarDecl& f : cls.fields) {
    SV_RETURN_IF_ERROR(ValidateScopeExpr(f.init.get(), false, ctx, inner, emit_error));
  }
  for (const SubprogramDecl& m : cls.methods) {
    SV_RETURN_IF_ERROR(ValidateScopeSubprogram(m, ctx, inner, emit_error));
  }
  for (const ClassDecl& nested : cls.nested_classes) {
    SV_RETURN_IF_ERROR(ValidateScopeClass(nested, ctx, inner, emit_error));
  }
  return OkStatus();
}

void PreScanScopeItems(const std::vector<ModuleItem>& items, ScopeCheckCtx& ctx) {
  for (const ModuleItem& item : items) {
    if (const auto* vd = std::get_if<VarDecl>(&item.node); vd != nullptr) {
      ctx.local_decls.insert(vd->name);
    } else if (const auto* pd = std::get_if<ParamDecl>(&item.node); pd != nullptr) {
      ctx.local_decls.insert(pd->name);
    } else if (const auto* gv = std::get_if<GenvarDecl>(&item.node); gv != nullptr) {
      for (const std::string& nm : gv->names) {
        ctx.local_decls.insert(nm);
      }
    } else if (const auto* inst = std::get_if<ModuleInstDecl>(&item.node); inst != nullptr) {
      if (ctx.checker_decls.contains(inst->module_type)) {
        ctx.checker_insts.insert(inst->inst_name);
      } else if (ctx.program_decls.contains(inst->module_type)) {
        ctx.program_insts.insert(inst->inst_name);
      }
    } else if (const auto* cb = std::get_if<ClockingDecl>(&item.node); cb != nullptr) {
      if (!cb->is_default_ref && !cb->name.empty()) {
        for (const ClockingSignalDecl& sig : cb->signals) {
          if (sig.dir == PortDir::kInput) {
            ctx.clocking_inputs[cb->name].insert(sig.name);
          }
        }
      }
    } else if (const auto* gif = std::get_if<GenerateIfDecl>(&item.node); gif != nullptr) {
      PreScanScopeItems(gif->then_items, ctx);
      PreScanScopeItems(gif->else_items, ctx);
    } else if (const auto* gfor = std::get_if<GenerateForDecl>(&item.node); gfor != nullptr) {
      PreScanScopeItems(gfor->body_items, ctx);
    }
  }
}

Status ValidateScopeItemsWalk(const std::vector<ModuleItem>& items, const ScopeCheckCtx& ctx,
                              const std::unordered_set<std::string>& shadowed,
                              const EmitConformanceErrorFn& emit_error) {
  for (const ModuleItem& item : items) {
    Status st = std::visit(
        [&](const auto& node) -> Status {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, VarDecl>) {
            return ValidateScopeExpr(node.init.get(), false, ctx, shadowed, emit_error);
          } else if constexpr (std::is_same_v<T, ContinuousAssignDecl>) {
            SV_RETURN_IF_ERROR(ValidateScopeExpr(node.lhs.get(), false, ctx, shadowed, emit_error));
            return ValidateScopeExpr(node.rhs.get(), false, ctx, shadowed, emit_error);
          } else if constexpr (std::is_same_v<T, ProcessDecl>) {
            return ValidateScopeStmt(node.body.get(), ctx, shadowed, emit_error);
          } else if constexpr (std::is_same_v<T, SubprogramDecl>) {
            return ValidateScopeSubprogram(node, ctx, shadowed, emit_error);
          } else if constexpr (std::is_same_v<T, ClassDecl>) {
            return ValidateScopeClass(node, ctx, shadowed, emit_error);
          } else if constexpr (std::is_same_v<T, GenerateIfDecl>) {
            SV_RETURN_IF_ERROR(ValidateScopeItemsWalk(node.then_items, ctx, shadowed, emit_error));
            return ValidateScopeItemsWalk(node.else_items, ctx, shadowed, emit_error);
          } else if constexpr (std::is_same_v<T, GenerateForDecl>) {
            return ValidateScopeItemsWalk(node.body_items, ctx, shadowed, emit_error);
          }
          return OkStatus();
        },
        item.node);
    SV_RETURN_IF_ERROR(st);
  }
  return OkStatus();
}

void CollectNettypeNamesFromItems(const std::vector<ModuleItem>& items,
                                  std::unordered_set<std::string>& out) {
  for (const ModuleItem& item : items) {
    if (const auto* td = std::get_if<TypedefDecl>(&item.node); td != nullptr && td->is_nettype) {
      out.insert(td->name);
    } else if (const auto* gif = std::get_if<GenerateIfDecl>(&item.node); gif != nullptr) {
      CollectNettypeNamesFromItems(gif->then_items, out);
      CollectNettypeNamesFromItems(gif->else_items, out);
    } else if (const auto* gfor = std::get_if<GenerateForDecl>(&item.node); gfor != nullptr) {
      CollectNettypeNamesFromItems(gfor->body_items, out);
    }
  }
}

Status ValidateCheckerItems(const std::vector<ModuleItem>& items,
                            const std::unordered_set<std::string>& nettypes,
                            const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
                            const EmitConformanceErrorFn& emit_error) {
  for (const ModuleItem& item : items) {
    if (const auto* td = std::get_if<TypedefDecl>(&item.node); td != nullptr && td->is_nettype) {
      SV_RETURN_IF_ERROR(
          emit_error("user-defined nettype declaration is not allowed in a checker", td->loc));
    } else if (const auto* vd = std::get_if<VarDecl>(&item.node); vd != nullptr) {
      if (vd->type.kind == BaseTypeKind::kNamed) {
        bool is_udnt = false;
        if (!vd->type.package_name.empty()) {
          if (const auto pit = pkg_envs.find(vd->type.package_name); pit != pkg_envs.end()) {
            if (const auto* rt = pit->second.FindTypedef(vd->type.type_name);
                rt != nullptr && rt->is_user_nettype) {
              is_udnt = true;
            }
          }
        } else if (nettypes.contains(vd->type.type_name)) {
          is_udnt = true;
        }
        if (is_udnt) {
          SV_RETURN_IF_ERROR(
              emit_error(sv::Format("user-defined nettype '{}' is not allowed in a checker",
                                    vd->type.type_name),
                         vd->loc));
        }
      }
    } else if (const auto* gif = std::get_if<GenerateIfDecl>(&item.node); gif != nullptr) {
      SV_RETURN_IF_ERROR(ValidateCheckerItems(gif->then_items, nettypes, pkg_envs, emit_error));
      SV_RETURN_IF_ERROR(ValidateCheckerItems(gif->else_items, nettypes, pkg_envs, emit_error));
    } else if (const auto* gfor = std::get_if<GenerateForDecl>(&item.node); gfor != nullptr) {
      SV_RETURN_IF_ERROR(ValidateCheckerItems(gfor->body_items, nettypes, pkg_envs, emit_error));
    }
  }
  return OkStatus();
}

Status ValidateProgramItems(const std::vector<ModuleItem>& items,
                            const EmitConformanceErrorFn& emit_error) {
  for (const ModuleItem& item : items) {
    if (const auto* proc = std::get_if<ProcessDecl>(&item.node); proc != nullptr) {
      if (proc->kind == ProcessKind::kAlways || proc->kind == ProcessKind::kAlwaysComb ||
          proc->kind == ProcessKind::kAlwaysFf || proc->kind == ProcessKind::kAlwaysLatch) {
        SV_RETURN_IF_ERROR(emit_error(sv::Format("'{}' procedure is not allowed inside a program",
                                                 ProcessKindKeyword(proc->kind)),
                                      proc->loc));
      }
    } else if (const auto* gif = std::get_if<GenerateIfDecl>(&item.node); gif != nullptr) {
      SV_RETURN_IF_ERROR(ValidateProgramItems(gif->then_items, emit_error));
      SV_RETURN_IF_ERROR(ValidateProgramItems(gif->else_items, emit_error));
    } else if (const auto* gfor = std::get_if<GenerateForDecl>(&item.node); gfor != nullptr) {
      SV_RETURN_IF_ERROR(ValidateProgramItems(gfor->body_items, emit_error));
    }
  }
  return OkStatus();
}

// =============================================================================
// 6. IEEE 1800-2023 §6.21 Implicit Static Variable Initializer Validation
// =============================================================================

Status CheckImplicitStaticVarList(const std::vector<VarDecl>& vars, bool scope_is_automatic,
                                  const EmitConformanceErrorFn& emit_error) {
  if (scope_is_automatic) {
    return OkStatus();
  }
  for (const VarDecl& lv : vars) {
    if (lv.init != nullptr && !lv.is_static && !lv.is_automatic && !lv.is_const) {
      SV_RETURN_IF_ERROR(emit_error(
          sv::Format("variable '{}' with an initializer in a static procedural context must "
                     "explicitly specify 'static' or 'automatic' lifetime (IEEE 1800-2023 §6.21)",
                     lv.name),
          lv.loc));
    }
  }
  return OkStatus();
}

Status ValidateImplicitStaticStmt(const Stmt* s, bool scope_is_automatic,
                                  const EmitConformanceErrorFn& emit_error) {
  if (s == nullptr || scope_is_automatic) {
    return OkStatus();
  }
  return std::visit(
      [&](const auto& node) -> Status {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, BlockStmt>) {
          SV_RETURN_IF_ERROR(
              CheckImplicitStaticVarList(node.local_vars, scope_is_automatic, emit_error));
          for (const StmtPtr& sub : node.stmts) {
            SV_RETURN_IF_ERROR(
                ValidateImplicitStaticStmt(sub.get(), scope_is_automatic, emit_error));
          }
        } else if constexpr (std::is_same_v<T, ForkStmt>) {
          SV_RETURN_IF_ERROR(
              CheckImplicitStaticVarList(node.locals, scope_is_automatic, emit_error));
          for (const StmtPtr& br : node.branches) {
            SV_RETURN_IF_ERROR(
                ValidateImplicitStaticStmt(br.get(), scope_is_automatic, emit_error));
          }
        } else if constexpr (std::is_same_v<T, IfStmt>) {
          SV_RETURN_IF_ERROR(
              ValidateImplicitStaticStmt(node.then_branch.get(), scope_is_automatic, emit_error));
          SV_RETURN_IF_ERROR(
              ValidateImplicitStaticStmt(node.else_branch.get(), scope_is_automatic, emit_error));
        } else if constexpr (std::is_same_v<T, CaseStmt>) {
          for (const CaseItem& ci : node.items) {
            SV_RETURN_IF_ERROR(
                ValidateImplicitStaticStmt(ci.body.get(), scope_is_automatic, emit_error));
          }
        } else if constexpr (std::is_same_v<T, ForStmt>) {
          // Per IEEE 1800-2023 §12.7.1, `for (int i = 0; ...)` init_vars are implicitly automatic.
          SV_RETURN_IF_ERROR(
              ValidateImplicitStaticStmt(node.body.get(), scope_is_automatic, emit_error));
        } else if constexpr (std::is_same_v<T, ForeachStmt> || std::is_same_v<T, WhileStmt> ||
                             std::is_same_v<T, RepeatStmt> || std::is_same_v<T, ForeverStmt> ||
                             std::is_same_v<T, DelayStmt> || std::is_same_v<T, EventCtrlStmt> ||
                             std::is_same_v<T, WaitStmt> || std::is_same_v<T, CycleDelayStmt>) {
          SV_RETURN_IF_ERROR(
              ValidateImplicitStaticStmt(node.body.get(), scope_is_automatic, emit_error));
        } else if constexpr (std::is_same_v<T, ImmediateAssertStmt> ||
                             std::is_same_v<T, WaitOrderStmt> || std::is_same_v<T, ExpectStmt>) {
          SV_RETURN_IF_ERROR(
              ValidateImplicitStaticStmt(node.pass_stmt.get(), scope_is_automatic, emit_error));
          SV_RETURN_IF_ERROR(
              ValidateImplicitStaticStmt(node.fail_stmt.get(), scope_is_automatic, emit_error));
        }
        return OkStatus();
      },
      s->node);
}

Status ValidateImplicitStaticSubprogram(const SubprogramDecl& sub, bool default_automatic,
                                        const EmitConformanceErrorFn& emit_error) {
  // Out-of-block class methods (`ClassName::method`) have automatic lifetime (§8.24 / §6.21).
  if (sub.name.find("::") != std::string::npos) {
    return OkStatus();
  }
  bool sub_auto = default_automatic;
  if (sub.is_automatic) {
    sub_auto = true;
  } else if (sub.has_explicit_static_lifetime) {
    sub_auto = false;
  }
  if (sub_auto) {
    return OkStatus();
  }
  SV_RETURN_IF_ERROR(CheckImplicitStaticVarList(sub.local_vars, false, emit_error));
  for (const StmtPtr& st : sub.body) {
    SV_RETURN_IF_ERROR(ValidateImplicitStaticStmt(st.get(), false, emit_error));
  }
  return OkStatus();
}

Status ValidateImplicitStaticItems(const std::vector<ModuleItem>& items, bool default_automatic,
                                   const EmitConformanceErrorFn& emit_error) {
  for (const ModuleItem& item : items) {
    Status st = std::visit(
        [&](const auto& node) -> Status {
          using T = std::decay_t<decltype(node)>;
          if constexpr (std::is_same_v<T, ProcessDecl>) {
            return ValidateImplicitStaticStmt(node.body.get(), default_automatic, emit_error);
          } else if constexpr (std::is_same_v<T, SubprogramDecl>) {
            return ValidateImplicitStaticSubprogram(node, default_automatic, emit_error);
          } else if constexpr (std::is_same_v<T, GenerateIfDecl>) {
            SV_RETURN_IF_ERROR(
                ValidateImplicitStaticItems(node.then_items, default_automatic, emit_error));
            return ValidateImplicitStaticItems(node.else_items, default_automatic, emit_error);
          } else if constexpr (std::is_same_v<T, GenerateForDecl>) {
            return ValidateImplicitStaticItems(node.body_items, default_automatic, emit_error);
          }
          // ClassDecl fields/methods and module/package-level VarDecl are exempt per §6.21.
          return OkStatus();
        },
        item.node);
    SV_RETURN_IF_ERROR(st);
  }
  return OkStatus();
}

}  // namespace

Status ValidateDpiScope(const std::vector<ModuleItem>& items,
                        const EmitConformanceErrorFn& emit_error) {
  std::unordered_map<std::string, const SubprogramDecl*> local_subs;
  std::unordered_set<std::string> local_imports;
  std::unordered_set<std::string> local_non_subs;

  for (const ModuleItem& item : items) {
    if (const auto* sub = std::get_if<SubprogramDecl>(&item.node); sub != nullptr) {
      local_subs.emplace(sub->name, sub);
    } else if (const auto* dpi = std::get_if<DpiImportDecl>(&item.node);
               dpi != nullptr && !dpi->is_export) {
      local_imports.insert(dpi->sv_name);
    } else if (const auto* vd = std::get_if<VarDecl>(&item.node); vd != nullptr) {
      local_non_subs.insert(vd->name);
    } else if (const auto* pd = std::get_if<ParamDecl>(&item.node); pd != nullptr) {
      local_non_subs.insert(pd->name);
    } else if (const auto* td = std::get_if<TypedefDecl>(&item.node); td != nullptr) {
      local_non_subs.insert(td->name);
    }
  }

  std::unordered_set<std::string> exported_names;
  for (const ModuleItem& item : items) {
    if (const auto* gif = std::get_if<GenerateIfDecl>(&item.node); gif != nullptr) {
      SV_RETURN_IF_ERROR(ValidateDpiScope(gif->then_items, emit_error));
      SV_RETURN_IF_ERROR(ValidateDpiScope(gif->else_items, emit_error));
      continue;
    }
    if (const auto* gfor = std::get_if<GenerateForDecl>(&item.node); gfor != nullptr) {
      SV_RETURN_IF_ERROR(ValidateDpiScope(gfor->body_items, emit_error));
      continue;
    }
    const auto* dpi = std::get_if<DpiImportDecl>(&item.node);
    if (dpi == nullptr) {
      continue;
    }
    if (dpi->spec_string == "DPI") {
      SV_RETURN_IF_ERROR(
          emit_error("deprecated '\"DPI\"' spec string is not allowed; use '\"DPI-C\"'", dpi->loc));
    } else if (!dpi->spec_string.empty() && dpi->spec_string != "DPI-C") {
      SV_RETURN_IF_ERROR(emit_error(
          sv::Format("invalid DPI spec string \"{}\"; expected '\"DPI-C\"'", dpi->spec_string),
          dpi->loc));
    }

    if (!dpi->is_export) {
      if (dpi->is_pure && dpi->is_task) {
        SV_RETURN_IF_ERROR(emit_error("DPI task cannot be declared 'pure'", dpi->loc));
      }
      SV_RETURN_IF_ERROR(ValidateDpiSubTypes(dpi->return_type, dpi->args, dpi->is_task,
                                             dpi->is_pure, dpi->loc, emit_error));
      continue;
    }

    if (const auto sit = local_subs.find(dpi->sv_name); sit != local_subs.end()) {
      const SubprogramDecl& target = *sit->second;
      if (target.is_task != dpi->is_task) {
        SV_RETURN_IF_ERROR(
            emit_error(sv::Format("DPI export kind mismatch for '{}'", dpi->sv_name), dpi->loc));
        continue;
      }
      if (!exported_names.insert(dpi->sv_name).second) {
        SV_RETURN_IF_ERROR(
            emit_error(sv::Format("duplicate DPI export of '{}'", dpi->sv_name), dpi->loc));
        continue;
      }
      SV_RETURN_IF_ERROR(ValidateDpiSubTypes(target.return_type, target.args, target.is_task, false,
                                             dpi->loc, emit_error));
    } else if (local_imports.contains(dpi->sv_name)) {
      SV_RETURN_IF_ERROR(emit_error(
          sv::Format("cannot DPI-export imported subroutine '{}'", dpi->sv_name), dpi->loc));
    } else if (local_non_subs.contains(dpi->sv_name)) {
      SV_RETURN_IF_ERROR(
          emit_error(sv::Format("'{}' is not a subroutine", dpi->sv_name), dpi->loc));
    } else {
      SV_RETURN_IF_ERROR(
          emit_error(sv::Format("DPI export '{}' must be declared in the same scope", dpi->sv_name),
                     dpi->loc));
    }
  }
  return OkStatus();
}

Status ValidateClauses14_17_24(const CompilationUnit& unit,
                               const std::unordered_map<std::string, ElabScopeEnv>& pkg_envs,
                               const ElabScopeEnv& unit_scope,
                               const EmitConformanceErrorFn& emit_error) {
  std::unordered_set<std::string> nettypes;
  if (const auto* ur = unit_scope.RareOrNull(); ur != nullptr) {
    for (const auto& [tname, rt] : ur->typedefs) {
      if (rt.is_user_nettype) {
        nettypes.insert(tname);
      }
    }
  }
  for (const auto& [pname, penv] : pkg_envs) {
    (void)pname;
    if (const auto* pr = penv.RareOrNull(); pr != nullptr) {
      for (const auto& [tname, rt] : pr->typedefs) {
        if (rt.is_user_nettype) {
          nettypes.insert(tname);
        }
      }
    }
  }
  CollectNettypeNamesFromItems(unit.unit_items, nettypes);
  for (const PackageDecl& pkg : unit.packages) {
    CollectNettypeNamesFromItems(pkg.items, nettypes);
  }

  std::unordered_set<std::string> checker_decls;
  std::unordered_set<std::string> program_decls;
  for (const ModuleDecl& mod : unit.modules) {
    if (mod.is_checker) {
      checker_decls.insert(mod.name);
    } else if (mod.is_program) {
      program_decls.insert(mod.name);
    }
  }

  const std::unordered_set<std::string> empty_shadowed;
  for (const ModuleDecl& mod : unit.modules) {
    // 1. Clause 17 checker UDNT restriction.
    if (mod.is_checker) {
      SV_RETURN_IF_ERROR(ValidateCheckerItems(mod.items, nettypes, pkg_envs, emit_error));
    }
    // 2. Clause 24 program `always*` restriction.
    if (mod.is_program) {
      SV_RETURN_IF_ERROR(ValidateProgramItems(mod.items, emit_error));
    }
    // 3. Clause 14.14 duplicate `global clocking` in the same scope.
    bool seen_global_clocking = false;
    for (const ModuleItem& item : mod.items) {
      if (const auto* cb = std::get_if<ClockingDecl>(&item.node); cb != nullptr && cb->is_global) {
        if (seen_global_clocking) {
          SV_RETURN_IF_ERROR(
              emit_error("duplicate 'global clocking' declaration in the same scope", cb->loc));
        }
        seen_global_clocking = true;
      }
    }
    // 4. Clause 14.16 clocking input drive + Clause 17/24 hierarchical ref checks.
    ScopeCheckCtx ctx{
        .in_design_elem = !mod.is_program && !mod.is_checker,
        .in_checker = mod.is_checker,
        .own_checker_name = mod.is_checker ? std::string_view(mod.name) : std::string_view{},
        .checker_decls = checker_decls,
        .program_decls = program_decls,
    };
    for (const PortDecl& p : mod.ports) {
      ctx.local_decls.insert(p.name);
    }
    for (const ParamDecl& p : mod.params) {
      ctx.local_decls.insert(p.name);
    }
    PreScanScopeItems(mod.items, ctx);
    SV_RETURN_IF_ERROR(ValidateScopeItemsWalk(mod.items, ctx, empty_shadowed, emit_error));
  }

  // Also check package bodies for illegal references into checkers/programs.
  for (const PackageDecl& pkg : unit.packages) {
    ScopeCheckCtx ctx{
        .in_design_elem = true,
        .in_checker = false,
        .own_checker_name = {},
        .checker_decls = checker_decls,
        .program_decls = program_decls,
    };
    PreScanScopeItems(pkg.items, ctx);
    SV_RETURN_IF_ERROR(ValidateScopeItemsWalk(pkg.items, ctx, empty_shadowed, emit_error));
  }
  return OkStatus();
}

Status ValidateImplicitStaticUnit(const CompilationUnit& unit,
                                  const EmitConformanceErrorFn& emit_error) {
  SV_RETURN_IF_ERROR(ValidateImplicitStaticItems(unit.unit_items, false, emit_error));
  for (const PackageDecl& pkg : unit.packages) {
    SV_RETURN_IF_ERROR(ValidateImplicitStaticItems(pkg.items, pkg.is_automatic, emit_error));
  }
  for (const ModuleDecl& mod : unit.modules) {
    SV_RETURN_IF_ERROR(ValidateImplicitStaticItems(mod.items, mod.is_automatic, emit_error));
  }
  return OkStatus();
}

}  // namespace sv::sema::detail

namespace sv::sema {

void CheckImplicitStaticInit(const syntax::CompilationUnit& unit, DiagnosticBag& diags,
                             uint32_t filter_file_id) {
  const detail::EmitConformanceErrorFn emit_fn = [&](std::string msg, SourceLoc loc) -> Status {
    if (filter_file_id == 0u || loc.file == 0u || loc.file == filter_file_id) {
      diags.EmitError(DiagnosticCode::kElabGeneral, std::move(msg),
                      DiagnosticSpan{.line = loc.line, .column = loc.column, .length = 1u});
    }
    return OkStatus();
  };
  const Status st = detail::ValidateImplicitStaticUnit(unit, emit_fn);
  (void)st;
}

}  // namespace sv::sema
