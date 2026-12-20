/// @file
/// @brief Synthesizable RTL static lint rules (`RTL-*`).
///
/// Invariant: uses `ClampedRangeSpan` for width comparisons.

// =============================================================================
// rules_rtl.cpp — Canonical `RTL-*` Static Lint Rules (16/16 testdata/rules)
// =============================================================================
// Covers:
//   RTL-CDC-001 (multi-bit unsynchronized CDC)
//   RTL-DAT-001 (case without default)
//   RTL-DAT-002 (casex prohibited)
//   RTL-DAT-003 (4-state == / != with X/Z literal)
//   RTL-DAT-004 (static bit-select out of declared bounds)
//   RTL-DAT-005 (unsized integer literal in concatenation)
//   RTL-DAT-006 (reversed part-select bounds)
//   RTL-FSM-001 (non-exhaustive enum case statement)
//   RTL-FSM-002 (unreachable FSM state)
//   RTL-FSM-003 (deadlock FSM state with no exit)
//   RTL-SYN-001 (mixed reset polarity across always_ff)
//   RTL-SYN-002 (partial async reset in always_ff)
//   RTL-SYN-003 (combinational clock gating driving always_ff)
//   RTL-SYN-004 (module instance port connection width mismatch)
//   RTL-SYN-005 (latch inference in always_comb)
//   RTL-SYN-007 (event trigger inside always_comb — handled in core walker too)
// =============================================================================

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <optional>
#include <queue>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "lint_internal.hpp"
#include "sv/base/format.hpp"
#include "sv/base/logic4.hpp"
#include "sv/base/range_span.hpp"

namespace sv::lint::detail {

namespace {

using syntax::AssignStmt;
using syntax::BaseTypeKind;
using syntax::BinaryExpr;
using syntax::BinaryOp;
using syntax::BlockStmt;
using syntax::CaseItem;
using syntax::CaseKind;
using syntax::CaseStmt;
using syntax::ClassDecl;
using syntax::ConcatExpr;
using syntax::ContinuousAssignDecl;
using syntax::DataType;
using syntax::EdgeKind;
using syntax::EventCtrlStmt;
using syntax::Expr;
using syntax::ExprStmt;
using syntax::ForStmt;
using syntax::IdentExpr;
using syntax::IfStmt;
using syntax::IndexExpr;
using syntax::IntLiteralExpr;
using syntax::ModuleDecl;
using syntax::ModuleInstDecl;
using syntax::ModuleItem;
using syntax::ProcessDecl;
using syntax::ProcessKind;
using syntax::RangeDim;
using syntax::ReturnStmt;
using syntax::SliceExpr;
using syntax::SliceKind;
using syntax::Stmt;
using syntax::SubprogramDecl;
using syntax::TypedefDecl;
using syntax::UnaryExpr;
using syntax::VarDecl;

struct DeclRange {
  int64_t msb = 0;
  int64_t lsb = 0;
  uint32_t width = 1;
  bool has_range = false;
  std::string type_name;
};

std::optional<int64_t> TryConstI64(const Expr* e) {
  if (e == nullptr) {
    return std::nullopt;
  }
  if (const auto* il = std::get_if<IntLiteralExpr>(&e->node); il != nullptr) {
    auto v = Logic4::ParseSvLiteral(il->raw);
    if (v.has_value()) {
      if (auto u = v->ToU64(); u.has_value()) {
        return static_cast<int64_t>(*u);
      }
    }
  }
  if (const auto* u = std::get_if<UnaryExpr>(&e->node); u != nullptr) {
    if (auto inner = TryConstI64(u->operand.get()); inner.has_value()) {
      if (u->op == syntax::UnaryOp::kMinus) {
        return -(*inner);
      }
      if (u->op == syntax::UnaryOp::kPlus) {
        return inner;
      }
    }
  }
  return std::nullopt;
}

DeclRange ExtractDeclRange(const DataType& dt) {
  DeclRange dr;
  dr.type_name = dt.type_name;
  if (!dt.packed_dims.empty()) {
    const RangeDim& d = dt.packed_dims[0];
    if (d.kind == RangeDim::Kind::kRange) {
      auto m = TryConstI64(d.msb.get());
      auto l = TryConstI64(d.lsb.get());
      if (m.has_value() && l.has_value()) {
        dr.msb = *m;
        dr.lsb = *l;
        dr.width = sv::base::ClampedRangeSpan(*m, *l);
        dr.has_range = true;
        return dr;
      }
    }
  }
  switch (dt.kind) {
    case BaseTypeKind::kByte:
      dr.width = 8;
      dr.msb = 7;
      dr.has_range = true;
      break;
    case BaseTypeKind::kShortint:
      dr.width = 16;
      dr.msb = 15;
      dr.has_range = true;
      break;
    case BaseTypeKind::kInt:
    case BaseTypeKind::kInteger:
      dr.width = 32;
      dr.msb = 31;
      dr.has_range = true;
      break;
    case BaseTypeKind::kLongint:
    case BaseTypeKind::kTime:
      dr.width = 64;
      dr.msb = 63;
      dr.has_range = true;
      break;
    default:
      dr.width = 1;
      break;
  }
  return dr;
}

bool LiteralHasXZ(std::string_view raw) {
  const size_t tick = raw.find('\'');
  if (tick == std::string_view::npos) {
    return false;
  }
  const std::string_view digits = raw.substr(tick + 1);
  for (size_t i = 0; i < digits.size(); ++i) {
    const char c = digits[i];
    if (i == 0 && (c == 's' || c == 'S' || c == 'b' || c == 'B' || c == 'o' || c == 'O' ||
                   c == 'd' || c == 'D' || c == 'h' || c == 'H')) {
      continue;
    }
    if (i == 1 && (c == 'b' || c == 'B' || c == 'o' || c == 'O' || c == 'd' || c == 'D' ||
                   c == 'h' || c == 'H')) {
      continue;
    }
    if (c == 'x' || c == 'X' || c == 'z' || c == 'Z' || c == '?') {
      return true;
    }
  }
  return false;
}

bool IsUnsizedIntLiteral(std::string_view raw) {
  if (raw.empty()) {
    return false;
  }
  // Unsized: plain decimal digits (`5`, `42`) or `'hFF`/`'b1` without leading width digits.
  if (raw[0] == '\'') {
    // `'0`, `'1`, `'x`, `'z` fill literals are valid self-sized fill in SV, while `'d1`/`'hA` are
    // unsized.
    return raw.size() > 2;
  }
  return raw.find('\'') == std::string_view::npos;
}

void CollectReadIdents(const Expr* e, std::set<std::string>& out) {
  if (e == nullptr) {
    return;
  }
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, IdentExpr>) {
          out.insert(node.name);
        } else if constexpr (std::is_same_v<T, UnaryExpr>) {
          CollectReadIdents(node.operand.get(), out);
        } else if constexpr (std::is_same_v<T, BinaryExpr>) {
          CollectReadIdents(node.lhs.get(), out);
          CollectReadIdents(node.rhs.get(), out);
        } else if constexpr (std::is_same_v<T, syntax::TernaryExpr>) {
          CollectReadIdents(node.cond.get(), out);
          CollectReadIdents(node.then_expr.get(), out);
          CollectReadIdents(node.else_expr.get(), out);
        } else if constexpr (std::is_same_v<T, IndexExpr>) {
          CollectReadIdents(node.base.get(), out);
          CollectReadIdents(node.index.get(), out);
        } else if constexpr (std::is_same_v<T, SliceExpr>) {
          CollectReadIdents(node.base.get(), out);
        } else if constexpr (std::is_same_v<T, ConcatExpr>) {
          for (const auto& el : node.elements) {
            CollectReadIdents(el.get(), out);
          }
        } else if constexpr (std::is_same_v<T, syntax::AssignExpr>) {
          CollectReadIdents(node.lhs.get(), out);
          CollectReadIdents(node.rhs.get(), out);
        }
      },
      e->node);
}

void CollectStmtReads(const Stmt* s, std::set<std::string>& reads) {
  if (s == nullptr) {
    return;
  }
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, BlockStmt>) {
          for (const auto& st : node.stmts) {
            CollectStmtReads(st.get(), reads);
          }
        } else if constexpr (std::is_same_v<T, AssignStmt>) {
          CollectReadIdents(node.rhs.get(), reads);
        } else if constexpr (std::is_same_v<T, IfStmt>) {
          CollectReadIdents(node.cond.get(), reads);
          CollectStmtReads(node.then_branch.get(), reads);
          CollectStmtReads(node.else_branch.get(), reads);
        } else if constexpr (std::is_same_v<T, CaseStmt>) {
          CollectReadIdents(node.selector.get(), reads);
          for (const CaseItem& ci : node.items) {
            CollectStmtReads(ci.body.get(), reads);
          }
        } else if constexpr (std::is_same_v<T, EventCtrlStmt>) {
          CollectStmtReads(node.body.get(), reads);
        }
      },
      s->node);
}

void CollectAssignedVars(const Stmt* s, std::set<std::string>& writes) {
  if (s == nullptr) {
    return;
  }
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, BlockStmt>) {
          for (const auto& st : node.stmts) {
            CollectAssignedVars(st.get(), writes);
          }
        } else if constexpr (std::is_same_v<T, AssignStmt>) {
          if (node.lhs != nullptr) {
            if (const auto* id = std::get_if<IdentExpr>(&node.lhs->node); id != nullptr) {
              writes.insert(id->name);
            } else if (const auto* ix = std::get_if<IndexExpr>(&node.lhs->node); ix != nullptr) {
              if (const auto* bid = std::get_if<IdentExpr>(&ix->base->node); bid != nullptr) {
                writes.insert(bid->name);
              }
            } else if (const auto* sl = std::get_if<SliceExpr>(&node.lhs->node); sl != nullptr) {
              if (const auto* bid = std::get_if<IdentExpr>(&sl->base->node); bid != nullptr) {
                writes.insert(bid->name);
              }
            }
          }
        } else if constexpr (std::is_same_v<T, IfStmt>) {
          CollectAssignedVars(node.then_branch.get(), writes);
          CollectAssignedVars(node.else_branch.get(), writes);
        } else if constexpr (std::is_same_v<T, CaseStmt>) {
          for (const CaseItem& ci : node.items) {
            CollectAssignedVars(ci.body.get(), writes);
          }
        } else if constexpr (std::is_same_v<T, ForStmt>) {
          CollectAssignedVars(node.body.get(), writes);
        } else if constexpr (std::is_same_v<T, EventCtrlStmt>) {
          CollectAssignedVars(node.body.get(), writes);
        }
      },
      s->node);
}

void WalkExprDataRules(LintContext& ctx, const Expr* e,
                       const std::unordered_map<std::string, DeclRange>& vars) {
  if (e == nullptr) {
    return;
  }
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, BinaryExpr>) {
          // RTL-DAT-003: 4-state `==` or `!=` with X/Z literal.
          if ((node.op == BinaryOp::kEq || node.op == BinaryOp::kNeq) &&
              ctx.Enabled("RTL-DAT-003")) {
            bool hit_xz = false;
            if (node.lhs != nullptr) {
              if (const auto* il = std::get_if<IntLiteralExpr>(&node.lhs->node);
                  il != nullptr && LiteralHasXZ(il->raw)) {
                hit_xz = true;
              }
            }
            if (node.rhs != nullptr) {
              if (const auto* il = std::get_if<IntLiteralExpr>(&node.rhs->node);
                  il != nullptr && LiteralHasXZ(il->raw)) {
                hit_xz = true;
              }
            }
            if (hit_xz) {
              const std::string_view op_str = (node.op == BinaryOp::kEq) ? "==" : "!=";
              const std::string repl = (node.op == BinaryOp::kEq) ? "===" : "!==";
              const size_t base_off = ctx.ByteOffset(e->loc.line, e->loc.column);
              const size_t nl = ctx.content.find('\n', base_off);
              const size_t line_end = (nl == std::string_view::npos) ? ctx.content.size() : nl;
              std::optional<LintFix> fix;
              if (const size_t op_pos = ctx.content.find(op_str, base_off);
                  op_pos != std::string_view::npos && op_pos + 2 <= line_end &&
                  (op_pos + 2 >= ctx.content.size() || ctx.content[op_pos + 2] != '=')) {
                fix = MakeFix(sv::Format("Replace '{}' with case equality '{}'", op_str, repl),
                              op_pos, 2, repl, FixSafety::kUnsafe);
              }
              ctx.Emit("RTL-DAT-003", LintSeverity::kError, e->loc.line, e->loc.column, 2,
                       "4-state equality '=='/'!=' with X/Z literal always yields X; use '===' or "
                       "'!=='",
                       std::move(fix));
            }
          }
          WalkExprDataRules(ctx, node.lhs.get(), vars);
          WalkExprDataRules(ctx, node.rhs.get(), vars);
        } else if constexpr (std::is_same_v<T, UnaryExpr>) {
          WalkExprDataRules(ctx, node.operand.get(), vars);
        } else if constexpr (std::is_same_v<T, syntax::TernaryExpr>) {
          WalkExprDataRules(ctx, node.cond.get(), vars);
          WalkExprDataRules(ctx, node.then_expr.get(), vars);
          WalkExprDataRules(ctx, node.else_expr.get(), vars);
        } else if constexpr (std::is_same_v<T, IndexExpr>) {
          // RTL-DAT-004: static bit-select outside declared packed range.
          if (ctx.Enabled("RTL-DAT-004") && node.base != nullptr) {
            if (const auto* id = std::get_if<IdentExpr>(&node.base->node); id != nullptr) {
              if (auto it = vars.find(id->name); it != vars.end() && it->second.has_range) {
                if (auto idx = TryConstI64(node.index.get()); idx.has_value()) {
                  const int64_t lo = std::min(it->second.msb, it->second.lsb);
                  const int64_t hi = std::max(it->second.msb, it->second.lsb);
                  if (*idx < lo || *idx > hi) {
                    ctx.Emit("RTL-DAT-004", LintSeverity::kError, e->loc.line, e->loc.column,
                             static_cast<uint32_t>(id->name.size()),
                             sv::Format("bit-select '{}[{}]' is outside declared range [{}:{}]",
                                        id->name, *idx, it->second.msb, it->second.lsb));
                  }
                }
              }
            }
          }
          WalkExprDataRules(ctx, node.base.get(), vars);
          WalkExprDataRules(ctx, node.index.get(), vars);
        } else if constexpr (std::is_same_v<T, SliceExpr>) {
          // RTL-DAT-006: reversed part-select bounds relative to declared vector direction.
          if (ctx.Enabled("RTL-DAT-006") && node.kind == SliceKind::kConstRange &&
              node.base != nullptr) {
            if (const auto* id = std::get_if<IdentExpr>(&node.base->node); id != nullptr) {
              if (auto it = vars.find(id->name); it != vars.end() && it->second.has_range) {
                auto lhs_v = TryConstI64(node.lhs.get());
                auto rhs_v = TryConstI64(node.rhs.get());
                if (lhs_v.has_value() && rhs_v.has_value()) {
                  const bool decl_desc = it->second.msb >= it->second.lsb;
                  const bool slice_rev =
                      (decl_desc && *lhs_v < *rhs_v) || (!decl_desc && *lhs_v > *rhs_v);
                  if (slice_rev) {
                    const size_t base_off = ctx.ByteOffset(e->loc.line, e->loc.column);
                    const size_t nl = ctx.content.find('\n', base_off);
                    const size_t line_end =
                        (nl == std::string_view::npos) ? ctx.content.size() : nl;
                    std::optional<LintFix> fix;
                    const size_t lb = ctx.content.find('[', base_off);
                    const size_t rb = (lb != std::string_view::npos) ? ctx.content.find(']', lb)
                                                                     : std::string_view::npos;
                    if (lb != std::string_view::npos && rb != std::string_view::npos &&
                        rb < line_end) {
                      const std::string_view inner = ctx.content.substr(lb + 1, rb - lb - 1);
                      if (inner.find(':') != std::string_view::npos) {
                        const std::string repl = sv::Format("{}:{}", *rhs_v, *lhs_v);
                        fix = MakeFix(sv::Format("Invert part-select bounds to [{}]", repl), lb + 1,
                                      rb - lb - 1, repl, FixSafety::kUnsafe);
                      }
                    }
                    ctx.Emit("RTL-DAT-006", LintSeverity::kError, e->loc.line, e->loc.column,
                             static_cast<uint32_t>(id->name.size()),
                             sv::Format("part-select '{}[{}:{}]' is reversed relative to [{}:{}]",
                                        id->name, *lhs_v, *rhs_v, it->second.msb, it->second.lsb),
                             std::move(fix));
                  }
                }
              }
            }
          }
          WalkExprDataRules(ctx, node.base.get(), vars);
          WalkExprDataRules(ctx, node.lhs.get(), vars);
          WalkExprDataRules(ctx, node.rhs.get(), vars);
        } else if constexpr (std::is_same_v<T, ConcatExpr>) {
          // RTL-DAT-005: unsized integer literal inside concatenation `{...}`.
          if (ctx.Enabled("RTL-DAT-005")) {
            for (const auto& el : node.elements) {
              if (el != nullptr) {
                if (const auto* il = std::get_if<IntLiteralExpr>(&el->node);
                    il != nullptr && IsUnsizedIntLiteral(il->raw)) {
                  const size_t off = ctx.ByteOffset(el->loc.line, el->loc.column);
                  std::optional<LintFix> fix;
                  if (off + il->raw.size() <= ctx.content.size() &&
                      ctx.content.substr(off, il->raw.size()) == il->raw) {
                    std::string repl;
                    if (il->raw == "0") {
                      repl = "1'b0";
                    } else if (il->raw == "1") {
                      repl = "1'b1";
                    } else if (il->raw.starts_with('\'')) {
                      repl = "32" + il->raw;
                    } else {
                      repl = "32'd" + il->raw;
                    }
                    const std::string title =
                        sv::Format("Replace unsized literal with explicitly sized '{}'", repl);
                    fix = MakeFix(title, off, il->raw.size(), std::move(repl), FixSafety::kUnsafe);
                  }
                  ctx.Emit("RTL-DAT-005", LintSeverity::kError, el->loc.line, el->loc.column,
                           static_cast<uint32_t>(il->raw.size()),
                           sv::Format("unsized literal '{}' inside concatenation expands to 32 "
                                      "bits; specify explicit width",
                                      il->raw),
                           std::move(fix));
                }
              }
            }
          }
          for (const auto& el : node.elements) {
            WalkExprDataRules(ctx, el.get(), vars);
          }
        } else if constexpr (std::is_same_v<T, syntax::CallExpr>) {
          for (const auto& a : node.args) {
            WalkExprDataRules(ctx, a.get(), vars);
          }
        }
      },
      e->node);
}

void WalkStmtDataAndCaseRules(
    LintContext& ctx, const Stmt* s, const std::unordered_map<std::string, DeclRange>& vars,
    const std::unordered_map<std::string, std::vector<std::string>>& enum_types,
    bool in_always_comb) {
  if (s == nullptr) {
    return;
  }
  std::visit(
      [&](const auto& node) {
        using T = std::decay_t<decltype(node)>;
        if constexpr (std::is_same_v<T, BlockStmt>) {
          std::unordered_map<std::string, DeclRange> local_vars = vars;
          for (const VarDecl& lv : node.local_vars) {
            local_vars[lv.name] = ExtractDeclRange(lv.type);
            WalkExprDataRules(ctx, lv.init.get(), local_vars);
          }
          // RTL-SYN-005: latch inference check inside `always_comb` block.
          if (in_always_comb && ctx.Enabled("RTL-SYN-005")) {
            std::set<std::string> unconditional_assigned;
            for (const auto& st : node.stmts) {
              if (st == nullptr) {
                continue;
              }
              if (const auto* as = std::get_if<AssignStmt>(&st->node); as != nullptr) {
                if (as->lhs != nullptr) {
                  if (const auto* id = std::get_if<IdentExpr>(&as->lhs->node); id != nullptr) {
                    unconditional_assigned.insert(id->name);
                  }
                }
              } else if (const auto* ifs = std::get_if<IfStmt>(&st->node); ifs != nullptr) {
                if (ifs->else_branch == nullptr) {
                  std::set<std::string> then_assigned;
                  CollectAssignedVars(ifs->then_branch.get(), then_assigned);
                  for (const std::string& v : then_assigned) {
                    if (!unconditional_assigned.contains(v)) {
                      ctx.Emit("RTL-SYN-005", LintSeverity::kError, st->loc.line, st->loc.column, 2,
                               sv::Format("variable '{}' is not assigned on all paths in "
                                          "always_comb (infers latch)",
                                          v));
                    }
                  }
                }
              }
            }
          }
          for (const auto& st : node.stmts) {
            WalkStmtDataAndCaseRules(ctx, st.get(), local_vars, enum_types, false);
          }
        } else if constexpr (std::is_same_v<T, AssignStmt>) {
          WalkExprDataRules(ctx, node.lhs.get(), vars);
          WalkExprDataRules(ctx, node.rhs.get(), vars);
        } else if constexpr (std::is_same_v<T, ExprStmt>) {
          WalkExprDataRules(ctx, node.expr.get(), vars);
        } else if constexpr (std::is_same_v<T, ReturnStmt>) {
          WalkExprDataRules(ctx, node.value.get(), vars);
        } else if constexpr (std::is_same_v<T, IfStmt>) {
          if (in_always_comb && ctx.Enabled("RTL-SYN-005") && node.else_branch == nullptr) {
            std::set<std::string> then_assigned;
            CollectAssignedVars(node.then_branch.get(), then_assigned);
            for (const std::string& v : then_assigned) {
              ctx.Emit("RTL-SYN-005", LintSeverity::kError, s->loc.line, s->loc.column, 2,
                       sv::Format("variable '{}' is not assigned on all paths in always_comb "
                                  "(infers latch)",
                                  v));
            }
          }
          WalkExprDataRules(ctx, node.cond.get(), vars);
          WalkStmtDataAndCaseRules(ctx, node.then_branch.get(), vars, enum_types, false);
          WalkStmtDataAndCaseRules(ctx, node.else_branch.get(), vars, enum_types, false);
        } else if constexpr (std::is_same_v<T, CaseStmt>) {
          WalkExprDataRules(ctx, node.selector.get(), vars);
          // RTL-DAT-002: casex prohibited.
          if (node.kind == CaseKind::kCasex && ctx.Enabled("RTL-DAT-002")) {
            const size_t off = ctx.ByteOffset(s->loc.line, s->loc.column);
            std::optional<LintFix> fix;
            if (off + 5 <= ctx.content.size() && ctx.content.substr(off, 5) == "casex") {
              fix = MakeFix("Replace 'casex' with 'casez'", off, 5, "casez", FixSafety::kUnsafe);
            }
            ctx.Emit("RTL-DAT-002", LintSeverity::kError, s->loc.line, s->loc.column, 5,
                     "'casex' treats X/Z as wildcards and masks bugs; use 'casez' or 'case "
                     "inside'",
                     std::move(fix));
          }
          bool has_default = false;
          std::set<std::string> covered_labels;
          for (const CaseItem& ci : node.items) {
            if (ci.is_default) {
              has_default = true;
            }
            for (const auto& ce : ci.patterns) {
              if (ce != nullptr) {
                if (const auto* id = std::get_if<IdentExpr>(&ce->node); id != nullptr) {
                  covered_labels.insert(id->name);
                }
              }
            }
            WalkStmtDataAndCaseRules(ctx, ci.body.get(), vars, enum_types, false);
          }
          // RTL-DAT-001: case without default.
          if (!has_default && ctx.Enabled("RTL-DAT-001")) {
            ctx.Emit("RTL-DAT-001", LintSeverity::kWarning, s->loc.line, s->loc.column, 4,
                     "case statement has no 'default' branch");
          }
          // RTL-FSM-001: non-exhaustive enum case (even with default).
          if (ctx.Enabled("RTL-FSM-001") && node.selector != nullptr) {
            if (const auto* id = std::get_if<IdentExpr>(&node.selector->node); id != nullptr) {
              if (auto vit = vars.find(id->name); vit != vars.end()) {
                if (auto eit = enum_types.find(vit->second.type_name); eit != enum_types.end()) {
                  for (const std::string& mem : eit->second) {
                    if (!covered_labels.contains(mem)) {
                      ctx.Emit(
                          "RTL-FSM-001", LintSeverity::kWarning, s->loc.line, s->loc.column, 4,
                          sv::Format("enum case on '{}' omits enumerator '{}'", id->name, mem));
                      break;
                    }
                  }
                }
              }
            }
          }
        } else if constexpr (std::is_same_v<T, ForStmt>) {
          WalkStmtDataAndCaseRules(ctx, node.body.get(), vars, enum_types, false);
        } else if constexpr (std::is_same_v<T, EventCtrlStmt>) {
          WalkStmtDataAndCaseRules(ctx, node.body.get(), vars, enum_types, in_always_comb);
        }
      },
      s->node);
}

void CheckModuleStructuralRtlRules(
    LintContext& ctx, const ModuleDecl& mod,
    const std::unordered_map<std::string, std::unordered_map<std::string, uint32_t>>& mod_ports,
    const std::unordered_map<std::string, std::vector<std::string>>& global_enums) {
  std::unordered_map<std::string, DeclRange> vars;
  std::unordered_map<std::string, std::vector<std::string>> enum_types = global_enums;
  for (const auto& p : mod.ports) {
    vars[p.name] = ExtractDeclRange(p.type);
  }
  for (const ModuleItem& item : mod.items) {
    if (const auto* td = std::get_if<TypedefDecl>(&item.node); td != nullptr) {
      if (td->type.kind == BaseTypeKind::kEnum) {
        std::vector<std::string> members;
        members.reserve(td->type.enum_members.size());
        for (const auto& em : td->type.enum_members) {
          members.push_back(em.name);
        }
        enum_types[td->name] = std::move(members);
      }
    } else if (const auto* vd = std::get_if<VarDecl>(&item.node); vd != nullptr) {
      vars[vd->name] = ExtractDeclRange(vd->type);
    }
  }

  // Track continuous-assign combinational nets (for RTL-SYN-003 gated clock detection).
  std::unordered_set<std::string> comb_derived_nets;
  for (const ModuleItem& item : mod.items) {
    if (const auto* ca = std::get_if<ContinuousAssignDecl>(&item.node);
        ca != nullptr && ca->lhs != nullptr && ca->rhs != nullptr) {
      WalkExprDataRules(ctx, ca->rhs.get(), vars);
      if (const auto* lhs_id = std::get_if<IdentExpr>(&ca->lhs->node); lhs_id != nullptr) {
        if (std::holds_alternative<BinaryExpr>(ca->rhs->node) ||
            std::holds_alternative<syntax::TernaryExpr>(ca->rhs->node)) {
          comb_derived_nets.insert(lhs_id->name);
        }
      }
    }
  }

  // Track reset polarities (RTL-SYN-001) and FF clock domains (RTL-CDC-001) and FSM transitions.
  std::unordered_map<std::string, EdgeKind> reset_polarity;
  std::unordered_map<std::string, std::string> reg_clock_domain;
  struct FfBlockInfo {
    std::string clk;
    const Stmt* body = nullptr;
    SourceLoc loc;
  };
  std::vector<FfBlockInfo> ff_blocks;
  std::unordered_set<std::string> fsm_state_regs;
  std::map<std::string, std::set<std::string>> fsm_reset_states;
  std::map<std::string, std::map<std::string, std::set<std::string>>> fsm_edges;

  for (const ModuleItem& item : mod.items) {
    if (const auto* proc = std::get_if<ProcessDecl>(&item.node);
        proc != nullptr && proc->body != nullptr) {
      WalkStmtDataAndCaseRules(ctx, proc->body.get(), vars, enum_types,
                               proc->kind == ProcessKind::kAlwaysComb);

      if (proc->kind == ProcessKind::kAlwaysFf) {
        if (const auto* ec = std::get_if<EventCtrlStmt>(&proc->body->node); ec != nullptr) {
          std::string clk_name;
          std::optional<std::pair<std::string, EdgeKind>> rst_term;
          for (const auto& term : ec->control.terms) {
            if (term.expr == nullptr) {
              continue;
            }
            if (const auto* tid = std::get_if<IdentExpr>(&term.expr->node); tid != nullptr) {
              if (clk_name.empty()) {
                clk_name = tid->name;
              } else {
                rst_term = {tid->name, term.edge};
              }
            }
          }
          // RTL-SYN-003: combinational clock gating.
          if (ctx.Enabled("RTL-SYN-003") && !clk_name.empty() &&
              comb_derived_nets.contains(clk_name)) {
            ctx.Emit(
                "RTL-SYN-003", LintSeverity::kError, proc->loc.line, proc->loc.column,
                static_cast<uint32_t>(clk_name.size()),
                sv::Format("always_ff clocked by combinationally gated signal '{}'", clk_name));
          }
          // RTL-SYN-001: mixed reset polarity.
          if (ctx.Enabled("RTL-SYN-001") && rst_term.has_value()) {
            const auto& [rname, redge] = *rst_term;
            if (auto it = reset_polarity.find(rname); it != reset_polarity.end()) {
              if (it->second != redge) {
                ctx.Emit(
                    "RTL-SYN-001", LintSeverity::kError, proc->loc.line, proc->loc.column,
                    static_cast<uint32_t>(rname.size()),
                    sv::Format("reset signal '{}' used with inconsistent edge polarities", rname));
              }
            } else {
              reset_polarity[rname] = redge;
            }
          }
          // RTL-SYN-002: partial async reset in same always_ff block.
          if (ctx.Enabled("RTL-SYN-002") && rst_term.has_value() && ec->body != nullptr) {
            const Stmt* inner = ec->body.get();
            if (const auto* blk = std::get_if<BlockStmt>(&inner->node);
                blk != nullptr && blk->stmts.size() == 1) {
              inner = blk->stmts[0].get();
            }
            if (const auto* ifs = std::get_if<IfStmt>(&inner->node);
                ifs != nullptr && ifs->then_branch != nullptr && ifs->else_branch != nullptr) {
              std::set<std::string> rst_written;
              std::set<std::string> run_written;
              CollectAssignedVars(ifs->then_branch.get(), rst_written);
              CollectAssignedVars(ifs->else_branch.get(), run_written);
              for (const std::string& w : run_written) {
                if (!rst_written.contains(w)) {
                  ctx.Emit("RTL-SYN-002", LintSeverity::kWarning, proc->loc.line, proc->loc.column,
                           static_cast<uint32_t>(w.size()),
                           sv::Format("register '{}' is missing from async reset branch in "
                                      "always_ff",
                                      w));
                }
              }
              // Capture FSM reset state for RTL-FSM-002.
              std::set<std::string> rst_reads;
              CollectStmtReads(ifs->then_branch.get(), rst_reads);
              for (const std::string& rw : rst_written) {
                if (auto vit = vars.find(rw);
                    vit != vars.end() && enum_types.contains(vit->second.type_name)) {
                  fsm_state_regs.insert(rw);
                  for (const std::string& rr : rst_reads) {
                    fsm_reset_states[rw].insert(rr);
                  }
                }
              }
            }
          }
          std::set<std::string> ff_writes;
          CollectAssignedVars(ec->body.get(), ff_writes);
          for (const std::string& w : ff_writes) {
            if (!clk_name.empty()) {
              reg_clock_domain[w] = clk_name;
            }
            if (auto vit = vars.find(w);
                vit != vars.end() && enum_types.contains(vit->second.type_name)) {
              fsm_state_regs.insert(w);
            }
          }
          ff_blocks.push_back(
              FfBlockInfo{.clk = clk_name, .body = ec->body.get(), .loc = proc->loc});
        }
      }
    } else if (const auto* inst = std::get_if<ModuleInstDecl>(&item.node); inst != nullptr) {
      // RTL-SYN-004: port width mismatch on module instance.
      if (ctx.Enabled("RTL-SYN-004")) {
        if (auto mit = mod_ports.find(inst->module_type); mit != mod_ports.end()) {
          for (const auto& conn : inst->port_conns) {
            if (conn.port_name.empty() || conn.expr == nullptr) {
              continue;
            }
            auto pit = mit->second.find(conn.port_name);
            if (pit == mit->second.end()) {
              continue;
            }
            const uint32_t formal_w = pit->second;
            std::optional<uint32_t> actual_w;
            if (const auto* aid = std::get_if<IdentExpr>(&conn.expr->node); aid != nullptr) {
              if (auto vit = vars.find(aid->name); vit != vars.end()) {
                actual_w = vit->second.width;
              }
            } else if (const auto* sl = std::get_if<SliceExpr>(&conn.expr->node);
                       sl != nullptr && sl->kind == SliceKind::kConstRange) {
              auto hi = TryConstI64(sl->lhs.get());
              auto lo = TryConstI64(sl->rhs.get());
              if (hi.has_value() && lo.has_value()) {
                actual_w = sv::base::ClampedRangeSpan(*hi, *lo);
              }
            }
            if (actual_w.has_value() && *actual_w != formal_w) {
              ctx.Emit("RTL-SYN-004", LintSeverity::kError, inst->loc.line, inst->loc.column,
                       static_cast<uint32_t>(conn.port_name.size()),
                       sv::Format("port '.{}' width mismatch: formal is {} bits, actual is {} bits",
                                  conn.port_name, formal_w, *actual_w));
            }
          }
        }
      }
    } else if (const auto* cls = std::get_if<ClassDecl>(&item.node); cls != nullptr) {
      std::unordered_map<std::string, DeclRange> cls_vars = vars;
      for (const VarDecl& f : cls->fields) {
        cls_vars[f.name] = ExtractDeclRange(f.type);
      }
      for (const SubprogramDecl& m : cls->methods) {
        std::unordered_map<std::string, DeclRange> mvars = cls_vars;
        for (const auto& a : m.args) {
          mvars[a.name] = ExtractDeclRange(a.type);
        }
        for (const auto& st : m.body) {
          WalkStmtDataAndCaseRules(ctx, st.get(), mvars, enum_types, false);
        }
      }
    } else if (const auto* sub = std::get_if<SubprogramDecl>(&item.node); sub != nullptr) {
      std::unordered_map<std::string, DeclRange> svars = vars;
      for (const auto& a : sub->args) {
        svars[a.name] = ExtractDeclRange(a.type);
      }
      for (const auto& st : sub->body) {
        WalkStmtDataAndCaseRules(ctx, st.get(), svars, enum_types, false);
      }
    }
  }

  // RTL-CDC-001: multi-bit bus sampled across different clocks without synchronizer.
  if (ctx.Enabled("RTL-CDC-001")) {
    for (const FfBlockInfo& fb : ff_blocks) {
      if (fb.clk.empty()) {
        continue;
      }
      std::set<std::string> reads;
      CollectStmtReads(fb.body, reads);
      for (const std::string& r : reads) {
        auto dit = reg_clock_domain.find(r);
        if (dit == reg_clock_domain.end() || dit->second == fb.clk) {
          continue;
        }
        const uint32_t rw = vars.contains(r) ? vars.at(r).width : 1u;
        if (rw > 1u) {
          ctx.Emit("RTL-CDC-001", LintSeverity::kError, fb.loc.line, fb.loc.column,
                   static_cast<uint32_t>(r.size()),
                   sv::Format("multi-bit signal '{}' ({}-bit) crosses clock domain '{}' -> '{}' "
                              "without synchronization",
                              r, rw, dit->second, fb.clk));
        }
      }
    }
  }

  // RTL-FSM-002 (unreachable state) & RTL-FSM-003 (deadlock state).
  if ((ctx.Enabled("RTL-FSM-002") || ctx.Enabled("RTL-FSM-003")) && !fsm_state_regs.empty()) {
    for (const ModuleItem& item : mod.items) {
      const auto* proc = std::get_if<ProcessDecl>(&item.node);
      if (proc == nullptr || proc->body == nullptr || proc->kind != ProcessKind::kAlwaysComb) {
        continue;
      }
      auto scan_case = [&](const Stmt* st, auto& self) -> void {
        if (st == nullptr) {
          return;
        }
        if (const auto* blk = std::get_if<BlockStmt>(&st->node); blk != nullptr) {
          for (const auto& s2 : blk->stmts) {
            self(s2.get(), self);
          }
        } else if (const auto* cs = std::get_if<CaseStmt>(&st->node); cs != nullptr) {
          if (cs->selector != nullptr) {
            if (const auto* cid = std::get_if<IdentExpr>(&cs->selector->node);
                cid != nullptr && fsm_state_regs.contains(cid->name)) {
              const std::string& sreg = cid->name;
              const std::string& etype = vars[sreg].type_name;
              const auto& all_states = enum_types[etype];
              const std::set<std::string> state_set(all_states.begin(), all_states.end());
              for (const CaseItem& ci : cs->items) {
                std::set<std::string> arm_targets;
                CollectStmtReads(ci.body.get(), arm_targets);
                for (const auto& ce : ci.patterns) {
                  if (ce != nullptr) {
                    if (const auto* lid = std::get_if<IdentExpr>(&ce->node);
                        lid != nullptr && state_set.contains(lid->name)) {
                      auto& dsts = fsm_edges[sreg][lid->name];
                      for (const std::string& t : arm_targets) {
                        if (state_set.contains(t)) {
                          dsts.insert(t);
                        }
                      }
                    }
                  }
                }
              }
            }
          }
        }
      };
      scan_case(proc->body.get(), scan_case);
    }

    for (const std::string& sreg : fsm_state_regs) {
      const auto& all_states = enum_types[vars[sreg].type_name];
      if (all_states.size() < 2 || !fsm_edges.contains(sreg)) {
        continue;
      }
      const auto& adj = fsm_edges[sreg];
      std::set<std::string> seeds = fsm_reset_states[sreg];
      if (seeds.empty()) {
        seeds.insert(all_states.front());
      }
      // BFS reachability from reset state(s).
      std::set<std::string> reachable = seeds;
      std::queue<std::string> q;
      for (const std::string& s : seeds) {
        q.push(s);
      }
      while (!q.empty()) {
        const std::string cur = q.front();
        q.pop();
        if (auto it = adj.find(cur); it != adj.end()) {
          for (const std::string& nxt : it->second) {
            if (reachable.insert(nxt).second) {
              q.push(nxt);
            }
          }
        }
      }
      if (ctx.Enabled("RTL-FSM-002")) {
        for (const std::string& st : all_states) {
          if (!reachable.contains(st)) {
            ctx.Emit("RTL-FSM-002", LintSeverity::kWarning, mod.loc.line, mod.loc.column,
                     static_cast<uint32_t>(st.size()),
                     sv::Format("FSM '{}' state '{}' is unreachable from reset", sreg, st));
          }
        }
      }
      if (ctx.Enabled("RTL-FSM-003")) {
        for (const std::string& st : reachable) {
          bool has_exit = false;
          if (auto it = adj.find(st); it != adj.end()) {
            for (const std::string& nxt : it->second) {
              if (nxt != st) {
                has_exit = true;
                break;
              }
            }
          }
          if (!has_exit) {
            ctx.Emit("RTL-FSM-003", LintSeverity::kError, mod.loc.line, mod.loc.column,
                     static_cast<uint32_t>(st.size()),
                     sv::Format("FSM '{}' state '{}' is a deadlock state with no exit transition",
                                sreg, st));
          }
        }
      }
    }
  }
}

}  // namespace

void RunRtlRules(LintContext& ctx) {
  if (ctx.unit == nullptr) {
    return;
  }
  // Collect global enums & module port widths for cross-module checks (RTL-SYN-004, RTL-FSM-001).
  std::unordered_map<std::string, std::vector<std::string>> global_enums;
  auto scan_enums = [&](const std::vector<ModuleItem>& items) {
    for (const ModuleItem& it : items) {
      if (const auto* td = std::get_if<TypedefDecl>(&it.node);
          td != nullptr && td->type.kind == BaseTypeKind::kEnum) {
        std::vector<std::string> mems;
        mems.reserve(td->type.enum_members.size());
        for (const auto& em : td->type.enum_members) {
          mems.push_back(em.name);
        }
        global_enums[td->name] = std::move(mems);
      }
    }
  };
  scan_enums(ctx.unit->unit_items);
  for (const auto& pkg : ctx.unit->packages) {
    scan_enums(pkg.items);
  }

  std::unordered_map<std::string, std::unordered_map<std::string, uint32_t>> mod_ports;
  for (const ModuleDecl& mod : ctx.unit->modules) {
    auto& pm = mod_ports[mod.name];
    for (const auto& p : mod.ports) {
      pm[p.name] = ExtractDeclRange(p.type).width;
    }
  }

  // Also check top-level `$unit` / package classes & subprograms for RTL-DAT-001..006 /
  // RTL-FSM-001.
  auto check_items = [&](const std::vector<ModuleItem>& items) {
    std::unordered_map<std::string, DeclRange> scope_vars;
    for (const ModuleItem& it : items) {
      if (const auto* vd = std::get_if<VarDecl>(&it.node); vd != nullptr) {
        scope_vars[vd->name] = ExtractDeclRange(vd->type);
      } else if (const auto* cls = std::get_if<ClassDecl>(&it.node); cls != nullptr) {
        std::unordered_map<std::string, DeclRange> cvars = scope_vars;
        for (const VarDecl& f : cls->fields) {
          cvars[f.name] = ExtractDeclRange(f.type);
        }
        for (const SubprogramDecl& m : cls->methods) {
          std::unordered_map<std::string, DeclRange> mvars = cvars;
          for (const auto& a : m.args) {
            mvars[a.name] = ExtractDeclRange(a.type);
          }
          for (const auto& st : m.body) {
            WalkStmtDataAndCaseRules(ctx, st.get(), mvars, global_enums, false);
          }
        }
      } else if (const auto* sub = std::get_if<SubprogramDecl>(&it.node); sub != nullptr) {
        std::unordered_map<std::string, DeclRange> svars = scope_vars;
        for (const auto& a : sub->args) {
          svars[a.name] = ExtractDeclRange(a.type);
        }
        for (const auto& st : sub->body) {
          WalkStmtDataAndCaseRules(ctx, st.get(), svars, global_enums, false);
        }
      }
    }
  };
  check_items(ctx.unit->unit_items);
  for (const auto& pkg : ctx.unit->packages) {
    check_items(pkg.items);
  }
  for (const ModuleDecl& mod : ctx.unit->modules) {
    CheckModuleStructuralRtlRules(ctx, mod, mod_ports, global_enums);
  }
}

}  // namespace sv::lint::detail
