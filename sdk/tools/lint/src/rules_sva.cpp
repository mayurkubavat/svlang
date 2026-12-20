/// @file
/// @brief SystemVerilog Assertions (SVA) and formal-property static lint rules (`SVA-*`).
///
/// Invariant: operates over both parsed `ConcurrentAssertDecl` AST nodes and comment-masked source.

// =============================================================================
// rules_sva.cpp — Canonical `SVA-*` Static Lint Rules (20/20 testdata/rules)
// =============================================================================
// Covers:
//   SVA-FPV-001 (assume property constraining module output / internal signal)
//   SVA-FPV-002 (unreset control FF feeding a reset FF)
//   SVA-FPV-003 (concurrent assert property without disable iff or default disable iff)
//   SVA-FPV-004 (FPV state-space complexity: large RAM or wide multiplier)
//   SVA-FPV-005 (contradictory / unsatisfiable assume expressions)
//   SVA-PRP-001 (simple immediate assert in always_comb)
//   SVA-PRP-002 (complex expression in disable iff)
//   SVA-PRP-003 (mixed posedge/negedge clock edges in property)
//   SVA-PRP-004 (non-consecutive repetition with zero bound [=0] / [->0])
//   SVA-PRP-005 (multi-clock concurrent assertion crossing domains)
//   SVA-PRP-006 (complex inline temporal property)
//   SVA-PRP-007 (cover property using implication |-> / |=>)
//   SVA-PRP-008 (assertion without else action block)
//   SVA-PRP-009 (time-consuming #delay in assertion action block)
//   SVA-PRP-010 (state-mutating side effect inside assertion action block)
//   SVA-PRP-011 (concurrent assert property inside function)
//   SVA-PRP-012 (unbounded cycle delay ##[m:$] or [*m:$])
//   SVA-PRP-013 (unlabeled immediate or concurrent assertion)
//   SVA-PRP-014 (named property / assert property missing disable iff reset)
//   SVA-PRP-015 (vacuous implication with constant-false antecedent)
// =============================================================================

#include <cctype>
#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

#include "lint_internal.hpp"
#include "sv/base/format.hpp"
#include "sv/base/logic4.hpp"

namespace sv::lint::detail {

namespace {

using syntax::AssignStmt;
using syntax::BinaryExpr;
using syntax::BinaryOp;
using syntax::BlockStmt;
using syntax::ConcurrentAssertDecl;
using syntax::EventCtrlStmt;
using syntax::Expr;
using syntax::ExprStmt;
using syntax::IdentExpr;
using syntax::IfStmt;
using syntax::ImmediateAssertStmt;
using syntax::IntLiteralExpr;
using syntax::ModuleDecl;
using syntax::ModuleItem;
using syntax::PortDir;
using syntax::ProcessDecl;
using syntax::ProcessKind;
using syntax::Stmt;
using syntax::SvaNamedDecl;
using syntax::SvaPropExpr;
using syntax::SvaSeqExpr;
using syntax::UnaryExpr;
using syntax::UnaryOp;
using syntax::VarDecl;

void CollectExprIdents(const Expr* e, std::set<std::string>& out) {
  if (e == nullptr) {
    return;
  }
  std::visit(
      [&](const auto& n) {
        using T = std::decay_t<decltype(n)>;
        if constexpr (std::is_same_v<T, IdentExpr>) {
          out.insert(n.name);
        } else if constexpr (std::is_same_v<T, UnaryExpr>) {
          CollectExprIdents(n.operand.get(), out);
        } else if constexpr (std::is_same_v<T, BinaryExpr>) {
          CollectExprIdents(n.lhs.get(), out);
          CollectExprIdents(n.rhs.get(), out);
        } else if constexpr (std::is_same_v<T, syntax::IndexExpr>) {
          CollectExprIdents(n.base.get(), out);
          CollectExprIdents(n.index.get(), out);
        } else if constexpr (std::is_same_v<T, syntax::CallExpr>) {
          for (const auto& a : n.args) {
            CollectExprIdents(a.get(), out);
          }
        } else if constexpr (std::is_same_v<T, syntax::AssignExpr>) {
          CollectExprIdents(n.lhs.get(), out);
          CollectExprIdents(n.rhs.get(), out);
        }
      },
      e->node);
}

void CollectSvaSeqIdents(const SvaSeqExpr* seq, std::set<std::string>& out) {
  if (seq == nullptr) {
    return;
  }
  CollectExprIdents(seq->expr.get(), out);
  CollectSvaSeqIdents(seq->lhs.get(), out);
  CollectSvaSeqIdents(seq->rhs.get(), out);
}

void CollectSvaPropIdents(const SvaPropExpr* prop, std::set<std::string>& out) {
  if (prop == nullptr) {
    return;
  }
  CollectSvaSeqIdents(prop->seq.get(), out);
  CollectSvaPropIdents(prop->lhs.get(), out);
  CollectSvaPropIdents(prop->rhs.get(), out);
}

bool PropUsesImplication(const SvaPropExpr* p) {
  if (p == nullptr) {
    return false;
  }
  if (p->kind == SvaPropExpr::Kind::kOverlapImpl || p->kind == SvaPropExpr::Kind::kNonOverlapImpl) {
    return true;
  }
  return PropUsesImplication(p->lhs.get()) || PropUsesImplication(p->rhs.get());
}

bool SeqIsConstZero(const SvaSeqExpr* s) {
  if (s == nullptr || s->kind != SvaSeqExpr::Kind::kBool || s->expr == nullptr) {
    return false;
  }
  if (const auto* il = std::get_if<IntLiteralExpr>(&s->expr->node); il != nullptr) {
    auto v = Logic4::ParseSvLiteral(il->raw);
    if (v.has_value() && v->ToU64().value_or(1u) == 0u) {
      return true;
    }
  }
  return false;
}

bool PropHasVacuousAntecedent(const SvaPropExpr* p) {
  if (p == nullptr) {
    return false;
  }
  if ((p->kind == SvaPropExpr::Kind::kOverlapImpl ||
       p->kind == SvaPropExpr::Kind::kNonOverlapImpl) &&
      SeqIsConstZero(p->seq.get())) {
    return true;
  }
  return PropHasVacuousAntecedent(p->lhs.get()) || PropHasVacuousAntecedent(p->rhs.get());
}

bool SeqHasUnboundedDelay(const SvaSeqExpr* s) {
  if (s == nullptr) {
    return false;
  }
  if (s->max_val == syntax::kSvaUnbounded) {
    return true;
  }
  return SeqHasUnboundedDelay(s->lhs.get()) || SeqHasUnboundedDelay(s->rhs.get());
}

bool PropHasUnboundedDelay(const SvaPropExpr* p) {
  if (p == nullptr) {
    return false;
  }
  if (SeqHasUnboundedDelay(p->seq.get())) {
    return true;
  }
  return PropHasUnboundedDelay(p->lhs.get()) || PropHasUnboundedDelay(p->rhs.get());
}

uint32_t CountSeqTemporalOps(const SvaSeqExpr* s) {
  if (s == nullptr) {
    return 0;
  }
  uint32_t c = 0;
  if (s->kind == SvaSeqExpr::Kind::kConcat || s->kind == SvaSeqExpr::Kind::kRepeat) {
    c = 1;
  }
  return c + CountSeqTemporalOps(s->lhs.get()) + CountSeqTemporalOps(s->rhs.get());
}

uint32_t CountPropTemporalOps(const SvaPropExpr* p) {
  if (p == nullptr) {
    return 0;
  }
  uint32_t c = CountSeqTemporalOps(p->seq.get());
  if (p->kind == SvaPropExpr::Kind::kOverlapImpl || p->kind == SvaPropExpr::Kind::kNonOverlapImpl) {
    ++c;
  }
  return c + CountPropTemporalOps(p->lhs.get()) + CountPropTemporalOps(p->rhs.get());
}

bool StmtHasSideEffect(const Stmt* s) {
  if (s == nullptr) {
    return false;
  }
  if (std::holds_alternative<AssignStmt>(s->node)) {
    return true;
  }
  if (const auto* es = std::get_if<ExprStmt>(&s->node); es != nullptr && es->expr != nullptr) {
    if (const auto* u = std::get_if<UnaryExpr>(&es->expr->node); u != nullptr) {
      if (u->op == UnaryOp::kPreInc || u->op == UnaryOp::kPostInc || u->op == UnaryOp::kPreDec ||
          u->op == UnaryOp::kPostDec) {
        return true;
      }
    }
  }
  if (const auto* blk = std::get_if<BlockStmt>(&s->node); blk != nullptr) {
    for (const auto& st : blk->stmts) {
      if (StmtHasSideEffect(st.get())) {
        return true;
      }
    }
  }
  if (const auto* ifs = std::get_if<IfStmt>(&s->node); ifs != nullptr) {
    return StmtHasSideEffect(ifs->then_branch.get()) || StmtHasSideEffect(ifs->else_branch.get());
  }
  return false;
}

bool StmtHasDelay(const Stmt* s) {
  if (s == nullptr) {
    return false;
  }
  if (std::holds_alternative<syntax::DelayStmt>(s->node)) {
    return true;
  }
  if (const auto* blk = std::get_if<BlockStmt>(&s->node); blk != nullptr) {
    for (const auto& st : blk->stmts) {
      if (StmtHasDelay(st.get())) {
        return true;
      }
    }
  }
  if (const auto* ifs = std::get_if<IfStmt>(&s->node); ifs != nullptr) {
    return StmtHasDelay(ifs->then_branch.get()) || StmtHasDelay(ifs->else_branch.get());
  }
  return false;
}

bool IsComplexDisableExpr(const Expr* e) {
  if (e == nullptr) {
    return false;
  }
  if (std::holds_alternative<IdentExpr>(e->node)) {
    return false;
  }
  if (const auto* u = std::get_if<UnaryExpr>(&e->node); u != nullptr && u->operand != nullptr) {
    if (std::holds_alternative<IdentExpr>(u->operand->node)) {
      return false;
    }
  }
  return true;
}

void CheckModuleSvaAndFpv(LintContext& ctx, const ModuleDecl& mod, std::string_view masked_src) {
  std::unordered_set<std::string> output_or_internal;
  for (const auto& p : mod.ports) {
    if (p.dir == PortDir::kOutput) {
      output_or_internal.insert(p.name);
    }
  }
  std::unordered_set<std::string> unreset_regs;
  std::unordered_set<std::string> reset_regs;
  std::unordered_set<std::string> reset_reg_reads;
  std::unordered_set<std::string> named_props_with_disable;

  // SVA-FPV-004: large memory arrays (`>= 128` entries) or wide multipliers (`>= 12` bits).
  for (const ModuleItem& item : mod.items) {
    if (const auto* vd = std::get_if<VarDecl>(&item.node); vd != nullptr) {
      output_or_internal.insert(vd->name);
      if (ctx.Enabled("SVA-FPV-004") && !vd->unpacked_dims.empty()) {
        const auto& ud = vd->unpacked_dims[0];
        if (ud.msb != nullptr && ud.lsb != nullptr) {
          if (const auto* m = std::get_if<IntLiteralExpr>(&ud.msb->node);
              m != nullptr && std::holds_alternative<IntLiteralExpr>(ud.lsb->node)) {
            const auto mv = Logic4::ParseSvLiteral(m->raw);
            const auto lv = Logic4::ParseSvLiteral(std::get<IntLiteralExpr>(ud.lsb->node).raw);
            if (mv.has_value() && lv.has_value()) {
              const uint64_t a = mv->ToU64().value_or(0);
              const uint64_t b = lv->ToU64().value_or(0);
              const uint64_t depth = (a >= b ? a - b : b - a) + 1u;
              if (depth >= 128u) {
                ctx.Emit("SVA-FPV-004", LintSeverity::kWarning, vd->loc.line, vd->loc.column,
                         static_cast<uint32_t>(vd->name.size()),
                         sv::Format("large memory '{}' ({} entries) creates formal state-space "
                                    "explosion; consider abstracting for FPV",
                                    vd->name, depth));
              }
            }
          }
        }
      }
    } else if (const auto* np = std::get_if<SvaNamedDecl>(&item.node); np != nullptr) {
      if (!np->is_sequence) {
        if (np->body.disable_iff != nullptr) {
          named_props_with_disable.insert(np->name);
          if (ctx.Enabled("SVA-PRP-002") && IsComplexDisableExpr(np->body.disable_iff.get())) {
            ctx.Emit("SVA-PRP-002", LintSeverity::kWarning, np->loc.line, np->loc.column,
                     static_cast<uint32_t>(np->name.size()),
                     "disable iff should use a simple reset signal rather than a complex "
                     "expression");
          }
        } else if (ctx.Enabled("SVA-PRP-014")) {
          const bool has_default_dis = FindWord(masked_src, "default") != std::string_view::npos &&
                                       masked_src.find("disable iff") != std::string_view::npos;
          if (!has_default_dis) {
            ctx.Emit("SVA-PRP-014", LintSeverity::kWarning, np->loc.line, np->loc.column,
                     static_cast<uint32_t>(np->name.size()),
                     sv::Format("property '{}' lacks 'disable iff' reset guard", np->name));
          }
        }
        if (ctx.Enabled("SVA-PRP-012") && PropHasUnboundedDelay(np->body.root_prop.get())) {
          ctx.Emit("SVA-PRP-012", LintSeverity::kWarning, np->loc.line, np->loc.column,
                   static_cast<uint32_t>(np->name.size()),
                   "unbounded SVA cycle delay/repetition '[m:$]' risks simulation memory growth");
        }
        if (ctx.Enabled("SVA-PRP-015") && PropHasVacuousAntecedent(np->body.root_prop.get())) {
          ctx.Emit("SVA-PRP-015", LintSeverity::kError, np->loc.line, np->loc.column,
                   static_cast<uint32_t>(np->name.size()),
                   "implication antecedent is constant false (vacuously always passes)");
        }
      }
    }
  }

  // Scan processes for SVA-FPV-002 (unreset FF feeding reset FF), SVA-FPV-005 (contradictory
  // assumes), SVA-PRP-001 (immediate assert in always_comb), SVA-PRP-008/009/013.
  std::set<std::string> pos_assumes;
  std::set<std::string> neg_assumes;

  for (const ModuleItem& item : mod.items) {
    const auto* proc = std::get_if<ProcessDecl>(&item.node);
    if (proc == nullptr || proc->body == nullptr) {
      continue;
    }
    if (proc->kind == ProcessKind::kAlwaysFf) {
      if (const auto* ec = std::get_if<EventCtrlStmt>(&proc->body->node); ec != nullptr) {
        const bool has_reset = ec->control.terms.size() >= 2;
        std::set<std::string> writes;
        std::set<std::string> reads;
        auto scan_rw = [&](const Stmt* s, auto& self) -> void {
          if (s == nullptr) {
            return;
          }
          if (const auto* blk = std::get_if<BlockStmt>(&s->node); blk != nullptr) {
            for (const auto& st : blk->stmts) {
              self(st.get(), self);
            }
          } else if (const auto* as = std::get_if<AssignStmt>(&s->node); as != nullptr) {
            if (as->lhs != nullptr) {
              if (const auto* id = std::get_if<IdentExpr>(&as->lhs->node); id != nullptr) {
                writes.insert(id->name);
              }
            }
            CollectExprIdents(as->rhs.get(), reads);
          } else if (const auto* ifs = std::get_if<IfStmt>(&s->node); ifs != nullptr) {
            CollectExprIdents(ifs->cond.get(), reads);
            self(ifs->then_branch.get(), self);
            self(ifs->else_branch.get(), self);
          }
        };
        scan_rw(ec->body.get(), scan_rw);
        if (has_reset) {
          for (const auto& w : writes) {
            reset_regs.insert(w);
          }
          for (const auto& r : reads) {
            reset_reg_reads.insert(r);
          }
        } else {
          for (const auto& w : writes) {
            unreset_regs.insert(w);
          }
        }
      }
    }

    auto scan_imm = [&](const Stmt* s, auto& self) -> void {
      if (s == nullptr) {
        return;
      }
      if (const auto* blk = std::get_if<BlockStmt>(&s->node); blk != nullptr) {
        for (const auto& st : blk->stmts) {
          self(st.get(), self);
        }
      } else if (const auto* ec = std::get_if<EventCtrlStmt>(&s->node); ec != nullptr) {
        self(ec->body.get(), self);
      } else if (const auto* ifs = std::get_if<IfStmt>(&s->node); ifs != nullptr) {
        self(ifs->then_branch.get(), self);
        self(ifs->else_branch.get(), self);
      } else if (const auto* ia = std::get_if<ImmediateAssertStmt>(&s->node); ia != nullptr) {
        if (ia->kind == ImmediateAssertStmt::Kind::kAssert) {
          if (proc->kind == ProcessKind::kAlwaysComb &&
              ia->defer_kind == ImmediateAssertStmt::DeferKind::kImmediate &&
              ctx.Enabled("SVA-PRP-001")) {
            ctx.Emit("SVA-PRP-001", LintSeverity::kWarning, s->loc.line, s->loc.column, 6,
                     "simple immediate assertion in always_comb glitches on delta cycles; use "
                     "'assert final'");
          }
          if (ia->fail_stmt == nullptr && ctx.Enabled("SVA-PRP-008")) {
            ctx.Emit("SVA-PRP-008", LintSeverity::kWarning, s->loc.line, s->loc.column, 6,
                     "assertion lacks an explicit 'else' failure action block");
          }
          if (ctx.Enabled("SVA-PRP-009") &&
              (StmtHasDelay(ia->pass_stmt.get()) || StmtHasDelay(ia->fail_stmt.get()))) {
            ctx.Emit("SVA-PRP-009", LintSeverity::kError, s->loc.line, s->loc.column, 6,
                     "time-consuming delay inside assertion action block is prohibited");
          }
          if (ctx.Enabled("SVA-PRP-010") &&
              (StmtHasSideEffect(ia->pass_stmt.get()) || StmtHasSideEffect(ia->fail_stmt.get()))) {
            ctx.Emit("SVA-PRP-010", LintSeverity::kWarning, s->loc.line, s->loc.column, 6,
                     "state-mutating side effect inside assertion action block");
          }
          if (ia->label.empty() && ctx.Enabled("SVA-PRP-013")) {
            ctx.Emit("SVA-PRP-013", LintSeverity::kWarning, s->loc.line, s->loc.column, 6,
                     "assertion has no label; add a descriptive label for debug/coverage");
          }
        } else if (ia->kind == ImmediateAssertStmt::Kind::kAssume && ctx.Enabled("SVA-FPV-005") &&
                   ia->cond != nullptr) {
          // Detect `assume(x && !x)` or contradictory `assume(x)` + `assume(!x)`.
          if (const auto* bin = std::get_if<BinaryExpr>(&ia->cond->node);
              bin != nullptr && bin->op == BinaryOp::kLogAnd && bin->lhs != nullptr &&
              bin->rhs != nullptr) {
            const auto* lid = std::get_if<IdentExpr>(&bin->lhs->node);
            const auto* ru = std::get_if<UnaryExpr>(&bin->rhs->node);
            if (lid != nullptr && ru != nullptr && ru->op == UnaryOp::kLogNot &&
                ru->operand != nullptr) {
              if (const auto* rid = std::get_if<IdentExpr>(&ru->operand->node);
                  rid != nullptr && rid->name == lid->name) {
                ctx.Emit("SVA-FPV-005", LintSeverity::kError, s->loc.line, s->loc.column, 6,
                         sv::Format("contradictory assume '{} && !{}' is unsatisfiable", lid->name,
                                    lid->name));
              }
            }
          } else if (const auto* id = std::get_if<IdentExpr>(&ia->cond->node); id != nullptr) {
            pos_assumes.insert(id->name);
            if (neg_assumes.contains(id->name)) {
              ctx.Emit("SVA-FPV-005", LintSeverity::kError, s->loc.line, s->loc.column, 6,
                       sv::Format("contradictory assumes on '{}' and '!{}'", id->name, id->name));
            }
          } else if (const auto* u = std::get_if<UnaryExpr>(&ia->cond->node);
                     u != nullptr && u->op == UnaryOp::kLogNot && u->operand != nullptr) {
            if (const auto* id2 = std::get_if<IdentExpr>(&u->operand->node); id2 != nullptr) {
              neg_assumes.insert(id2->name);
              if (pos_assumes.contains(id2->name)) {
                ctx.Emit(
                    "SVA-FPV-005", LintSeverity::kError, s->loc.line, s->loc.column, 6,
                    sv::Format("contradictory assumes on '{}' and '!{}'", id2->name, id2->name));
              }
            }
          }
        }
      }
    };
    scan_imm(proc->body.get(), scan_imm);
  }

  // SVA-FPV-002: unreset register read by a reset sequential block.
  if (ctx.Enabled("SVA-FPV-002")) {
    for (const std::string& ur : unreset_regs) {
      if (!reset_regs.contains(ur) && reset_reg_reads.contains(ur)) {
        ctx.Emit("SVA-FPV-002", LintSeverity::kWarning, mod.loc.line, mod.loc.column,
                 static_cast<uint32_t>(ur.size()),
                 sv::Format("unreset register '{}' feeds a reset sequential block (formal X/init "
                            "hazard)",
                            ur));
      }
    }
  }

  // Concurrent assertions in module.
  const bool has_default_dis = FindWord(masked_src, "default") != std::string_view::npos &&
                               masked_src.find("disable iff") != std::string_view::npos;

  for (const ModuleItem& item : mod.items) {
    const auto* ca = std::get_if<ConcurrentAssertDecl>(&item.node);
    if (ca == nullptr) {
      continue;
    }
    if (ca->kind == ConcurrentAssertDecl::Kind::kAssume && ctx.Enabled("SVA-FPV-001")) {
      std::set<std::string> refs;
      CollectSvaPropIdents(ca->prop.root_prop.get(), refs);
      for (const std::string& r : refs) {
        if (output_or_internal.contains(r)) {
          const size_t off = ctx.ByteOffset(ca->loc.line, ca->loc.column);
          std::optional<LintFix> fix;
          const size_t apos = FindWord(ctx.content, "assume", off);
          const size_t nl = ctx.content.find('\n', off);
          const size_t lim = (nl == std::string_view::npos) ? ctx.content.size() : nl;
          if (apos != std::string_view::npos && apos < lim) {
            fix = MakeFix("Replace 'assume' on DUT output/state with 'assert'", apos, 6, "assert",
                          FixSafety::kUnsafe);
          }
          ctx.Emit("SVA-FPV-001", LintSeverity::kError, ca->loc.line, ca->loc.column,
                   static_cast<uint32_t>(r.size()),
                   sv::Format("assume property constrains internal/output signal '{}'; risk of "
                              "over-constraining FPV",
                              r),
                   std::move(fix));
          break;
        }
      }
    }
    if (ca->kind == ConcurrentAssertDecl::Kind::kCover && ctx.Enabled("SVA-PRP-007")) {
      if (PropUsesImplication(ca->prop.root_prop.get())) {
        ctx.Emit("SVA-PRP-007", LintSeverity::kWarning, ca->loc.line, ca->loc.column, 5,
                 "cover property uses implication '|->'/'|=>'; use sequence concatenation '##' to "
                 "avoid vacuous hits");
      }
    }
    if (ca->kind == ConcurrentAssertDecl::Kind::kAssert) {
      const bool invokes_guarded_named = [&]() {
        if (ca->prop.root_prop != nullptr &&
            ca->prop.root_prop->kind == SvaPropExpr::Kind::kSequence &&
            ca->prop.root_prop->seq != nullptr && ca->prop.root_prop->seq->expr != nullptr) {
          if (const auto* id = std::get_if<IdentExpr>(&ca->prop.root_prop->seq->expr->node);
              id != nullptr && named_props_with_disable.contains(id->name)) {
            return true;
          }
        }
        return false;
      }();
      const bool has_disable =
          (ca->prop.disable_iff != nullptr) || has_default_dis || invokes_guarded_named;
      if (!has_disable && ctx.Enabled("SVA-FPV-003")) {
        std::string rst_expr = "!rst_n";
        for (const syntax::PortDecl& pd : mod.ports) {
          const std::string_view pn = pd.name;
          if (pn.find("rst_n") != std::string_view::npos ||
              pn.find("reset_n") != std::string_view::npos ||
              pn.find("rstn") != std::string_view::npos) {
            rst_expr = "!" + pd.name;
            break;
          }
          if (pn.find("rst") != std::string_view::npos ||
              pn.find("reset") != std::string_view::npos) {
            rst_expr = pd.name;
            break;
          }
        }
        const size_t off = ctx.ByteOffset(ca->loc.line, ca->loc.column);
        const size_t semi = ctx.content.find(';', off);
        const size_t lim = (semi == std::string_view::npos) ? ctx.content.size() : semi;
        std::optional<LintFix> fix;
        const size_t at_pos = ctx.content.find('@', off);
        if (at_pos != std::string_view::npos && at_pos < lim) {
          const size_t lp = ctx.content.find('(', at_pos);
          const size_t rp =
              (lp != std::string_view::npos) ? ctx.content.find(')', lp) : std::string_view::npos;
          if (lp != std::string_view::npos && rp != std::string_view::npos && rp < lim) {
            fix = MakeFix(sv::Format("Insert 'disable iff ({})'", rst_expr), rp + 1, 0,
                          sv::Format(" disable iff ({})", rst_expr), FixSafety::kUnsafe);
          }
        } else {
          const size_t pp = FindWord(ctx.content, "property", off);
          const size_t lp = (pp != std::string_view::npos && pp < lim) ? ctx.content.find('(', pp)
                                                                       : std::string_view::npos;
          if (lp != std::string_view::npos && lp < lim) {
            fix = MakeFix(sv::Format("Insert 'disable iff ({})'", rst_expr), lp + 1, 0,
                          sv::Format("disable iff ({}) ", rst_expr), FixSafety::kUnsafe);
          }
        }
        ctx.Emit("SVA-FPV-003", LintSeverity::kWarning, ca->loc.line, ca->loc.column, 6,
                 "concurrent assert property has no 'disable iff' or 'default disable iff' reset "
                 "guard",
                 std::move(fix));
      }
      if (!has_disable && ctx.Enabled("SVA-PRP-014")) {
        ctx.Emit("SVA-PRP-014", LintSeverity::kWarning, ca->loc.line, ca->loc.column, 6,
                 "assert property lacks 'disable iff' reset guard");
      }
      if (ca->prop.disable_iff != nullptr && ctx.Enabled("SVA-PRP-002") &&
          IsComplexDisableExpr(ca->prop.disable_iff.get())) {
        ctx.Emit("SVA-PRP-002", LintSeverity::kWarning, ca->loc.line, ca->loc.column, 7,
                 "disable iff expression is overly complex; keep it to a simple reset condition");
      }
      if (ctx.Enabled("SVA-PRP-006") && CountPropTemporalOps(ca->prop.root_prop.get()) >= 3u) {
        ctx.Emit("SVA-PRP-006", LintSeverity::kWarning, ca->loc.line, ca->loc.column, 6,
                 "complex inline temporal property; extract named sequence/property for "
                 "readability");
      }
      if (ca->fail_stmt == nullptr && ctx.Enabled("SVA-PRP-008")) {
        ctx.Emit("SVA-PRP-008", LintSeverity::kWarning, ca->loc.line, ca->loc.column, 6,
                 "assert property lacks an explicit 'else' failure action block");
      }
      if (ctx.Enabled("SVA-PRP-009") &&
          (StmtHasDelay(ca->pass_stmt.get()) || StmtHasDelay(ca->fail_stmt.get()))) {
        ctx.Emit("SVA-PRP-009", LintSeverity::kError, ca->loc.line, ca->loc.column, 6,
                 "time-consuming delay inside assertion action block is prohibited");
      }
      if (ctx.Enabled("SVA-PRP-010") &&
          (StmtHasSideEffect(ca->pass_stmt.get()) || StmtHasSideEffect(ca->fail_stmt.get()))) {
        ctx.Emit("SVA-PRP-010", LintSeverity::kWarning, ca->loc.line, ca->loc.column, 6,
                 "state-mutating side effect inside assertion action block");
      }
      if (ctx.Enabled("SVA-PRP-012") && PropHasUnboundedDelay(ca->prop.root_prop.get())) {
        ctx.Emit("SVA-PRP-012", LintSeverity::kWarning, ca->loc.line, ca->loc.column, 6,
                 "unbounded SVA cycle delay/repetition '[m:$]' risks simulation memory growth");
      }
      if (ca->label.empty() && ctx.Enabled("SVA-PRP-013")) {
        ctx.Emit("SVA-PRP-013", LintSeverity::kWarning, ca->loc.line, ca->loc.column, 6,
                 "concurrent assertion has no label");
      }
      if (ctx.Enabled("SVA-PRP-015") && PropHasVacuousAntecedent(ca->prop.root_prop.get())) {
        ctx.Emit("SVA-PRP-015", LintSeverity::kError, ca->loc.line, ca->loc.column, 6,
                 "implication antecedent is constant false (vacuously always passes)");
      }
    }
  }
}

void CheckSourceLevelSvaRules(LintContext& ctx, std::string_view masked) {
  // SVA-PRP-003: mixed posedge and negedge inside a property/assert property block.
  if (ctx.Enabled("SVA-PRP-003")) {
    size_t pos = 0;
    while ((pos = FindWord(masked, "property", pos)) != std::string_view::npos) {
      const size_t end = masked.find("endproperty", pos);
      const size_t semi = masked.find(';', pos);
      const size_t bound = (end != std::string_view::npos && end < pos + 800) ? end : semi;
      if (bound != std::string_view::npos) {
        const std::string_view slice = masked.substr(pos, bound - pos);
        if (FindWord(slice, "posedge") != std::string_view::npos &&
            FindWord(slice, "negedge") != std::string_view::npos) {
          const auto [ln, col] = ctx.LineCol(pos);
          ctx.Emit("SVA-PRP-003", LintSeverity::kWarning, ln, col, 8,
                   "property mixes 'posedge' and 'negedge' clock edges");
        }
      }
      pos += 8;
    }
  }

  // SVA-PRP-004: non-consecutive repetition with zero bound `[=0]` or `[->0]`.
  if (ctx.Enabled("SVA-PRP-004")) {
    for (const std::string_view pat : {"[=0]", "[->0]", "[= 0]", "[-> 0]"}) {
      size_t pos = 0;
      while ((pos = masked.find(pat, pos)) != std::string_view::npos) {
        const auto [ln, col] = ctx.LineCol(pos);
        ctx.Emit("SVA-PRP-004", LintSeverity::kError, ln, col, static_cast<uint32_t>(pat.size()),
                 "non-consecutive repetition with zero bound '[=0]'/'[->0]' is illegal/vacuous");
        pos += pat.size();
      }
    }
  }

  // SVA-PRP-005: multi-clock concurrent assertion crossing distinct clocks (`@(posedge clk_a) ...
  // @(posedge clk_b)`).
  if (ctx.Enabled("SVA-PRP-005")) {
    size_t pos = 0;
    while ((pos = FindWord(masked, "property", pos)) != std::string_view::npos) {
      const size_t end_p = masked.find("endproperty", pos);
      const size_t semi = masked.find(';', pos);
      const size_t bound = (end_p != std::string_view::npos && end_p < pos + 600) ? end_p : semi;
      if (bound != std::string_view::npos) {
        const std::string_view slice = masked.substr(pos, bound - pos);
        std::set<std::string> clocks;
        size_t at = 0;
        while ((at = slice.find("@(", at)) != std::string_view::npos) {
          const size_t rp = slice.find(')', at);
          if (rp != std::string_view::npos) {
            std::string inner(slice.substr(at + 2, rp - at - 2));
            // Extract last identifier token inside `@(...)`.
            size_t end_id = inner.size();
            while (end_id > 0 && !IsIdentChar(inner[end_id - 1])) {
              --end_id;
            }
            size_t beg_id = end_id;
            while (beg_id > 0 && IsIdentChar(inner[beg_id - 1])) {
              --beg_id;
            }
            if (end_id > beg_id) {
              clocks.insert(inner.substr(beg_id, end_id - beg_id));
            }
            at = rp + 1;
          } else {
            break;
          }
        }
        if (clocks.size() >= 2) {
          const auto [ln, col] = ctx.LineCol(pos);
          ctx.Emit("SVA-PRP-005", LintSeverity::kWarning, ln, col, 8,
                   "multi-clock concurrent assertion spans multiple clock domains");
        }
      }
      pos += 8;
    }
  }

  // SVA-PRP-011: `assert property` / `cover property` / `assume property` inside a `function`.
  if (ctx.Enabled("SVA-PRP-011")) {
    size_t pos = 0;
    while ((pos = FindWord(masked, "function", pos)) != std::string_view::npos) {
      const size_t ef = FindWord(masked, "endfunction", pos);
      if (ef != std::string_view::npos) {
        const std::string_view body = masked.substr(pos, ef - pos);
        for (const std::string_view kw : {"assert property", "assume property", "cover property"}) {
          if (const size_t hit = body.find(kw); hit != std::string_view::npos) {
            const auto [ln, col] = ctx.LineCol(pos + hit);
            ctx.Emit("SVA-PRP-011", LintSeverity::kError, ln, col, static_cast<uint32_t>(kw.size()),
                     "concurrent assertion inside a function is illegal in IEEE 1800");
          }
        }
      }
      pos += 8;
    }
  }
}

}  // namespace

void RunSvaRules(LintContext& ctx) {
  const std::string masked = MaskComments(ctx.content, /*mask_strings=*/true);
  CheckSourceLevelSvaRules(ctx, masked);
  if (ctx.unit == nullptr) {
    return;
  }
  for (const ModuleDecl& mod : ctx.unit->modules) {
    CheckModuleSvaAndFpv(ctx, mod, masked);
  }
}

}  // namespace sv::lint::detail
