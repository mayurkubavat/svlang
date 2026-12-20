//! Sensitivity-list edge parsing and asynchronous reset / synchronous clear
//! pattern recognition for clocked procedural blocks (`always_ff`, `always @(...)`).
//!
//! # Invariants
//!
//! - Matches `if (rst)` / `if (!rst)` and top-level ternary `q <= rst ? val : next`
//!   against declared edge-sensitive async reset signals in the event control list.
//! - Distinguishes pure asynchronous resets from combined async-reset + sync-clear
//!   disjunctions (`if (!arst_n || sclr)`) so only the async event triggers
//!   [`crate::AsyncReset`] while the synchronous clear remains gated by the clock.

use sv_semantic::{BinaryOp, ExprArena, ExprId, ExprKind, Loc, UnaryOp};
use sv_syntax::{NodeId, SyntaxKind, Tree};

use crate::ir::{Edge, ValueId};

use super::{own_toks, ResetTarget};

pub(super) fn has_edge_kw(t: &Tree, ev: NodeId) -> bool {
    own_toks(t, ev).iter().any(|k| matches!(*k, "posedge" | "negedge" | "edge"))
}

pub(super) fn event_edge(t: &Tree, ev: NodeId) -> Option<Edge> {
    let toks = own_toks(t, ev);
    if toks.contains(&"posedge") {
        Some(Edge::Posedge)
    } else if toks.contains(&"negedge") {
        Some(Edge::Negedge)
    } else {
        None
    }
}

pub(super) fn extract_root_symbol(arena: &ExprArena, mut eid: ExprId) -> Option<ResetTarget> {
    loop {
        match &arena.get(eid).kind {
            ExprKind::Symbol(sid) => return Some(ResetTarget::Symbol(*sid)),
            ExprKind::Member { base, field, .. } => {
                let inner = extract_root_symbol(arena, *base)?;
                return Some(ResetTarget::Member { base: Box::new(inner), field: field.clone() });
            }
            ExprKind::BitSelect { base, index, .. } => {
                let icv = arena.get(*index).cval.as_ref()?;
                if !icv.known() {
                    return None;
                }
                let inner = extract_root_symbol(arena, *base)?;
                return Some(ResetTarget::Bit { base: Box::new(inner), index: icv.i() });
            }
            ExprKind::Unary { op: UnaryOp::RedOr, arg }
            | ExprKind::Resize { arg, .. }
            | ExprKind::CastSign { arg, .. }
            | ExprKind::CastFourState { arg, .. } => eid = *arg,
            _ => return None,
        }
    }
}

/// The one `if` a block comes down to, through nested `begin`/`end`, ignoring labels
/// and local declarations (`begin : reg_update integer i; if (!rst_n) ... end`).
pub(crate) fn unwrap_single_if_stmt(t: &Tree, stmt: NodeId) -> Option<NodeId> {
    match unwrap_if_or_async_ternary(t, stmt) {
        Some((_, AsyncTop::If(top_if))) => Some(top_if),
        _ => None,
    }
}

/// As [`unwrap_single_if_stmt`], with the local declarations met on the way, in order.
pub(crate) enum AsyncTop<'t> {
    If(NodeId),
    Ternary { lhs: NodeId, op: &'t str, cond: NodeId, rst_val: NodeId, sync_val: NodeId, loc_node: NodeId },
}

pub(super) enum AsyncBranch<'t> {
    Stmts { rst_stmt: NodeId, clk_stmt_opt: Option<NodeId> },
    Ternary { lhs: NodeId, op: &'t str, rst_val: NodeId, sync_val: NodeId, loc_node: NodeId },
}

pub(crate) fn unwrap_if_or_async_ternary(t: &Tree, mut stmt: NodeId) -> Option<(Vec<NodeId>, AsyncTop<'_>)> {
    let mut decls = Vec::new();
    while t.kind(stmt) == SyntaxKind::SeqBlock {
        let mut rest = Vec::new();
        for c in t.children(stmt) {
            match t.kind(c) {
                SyntaxKind::Attribute | SyntaxKind::StmtLabel | SyntaxKind::Name | SyntaxKind::EndLabel => {}
                SyntaxKind::DataDecl | SyntaxKind::ParamDecl | SyntaxKind::TypedefDecl => decls.push(c),
                _ => rest.push(c),
            }
        }
        if rest.len() == 1 {
            stmt = rest[0];
        } else {
            return None;
        }
    }
    if t.kind(stmt) == SyntaxKind::IfStmt {
        return Some((decls, AsyncTop::If(stmt)));
    }
    if t.kind(stmt) == SyntaxKind::ExprStmt {
        let expr_node =
            t.children(stmt).find(|&c| !matches!(t.kind(c), SyntaxKind::Attribute | SyntaxKind::StmtLabel))?;
        if t.kind(expr_node) == SyntaxKind::BinaryExpr {
            let op = own_toks(t, expr_node).into_iter().next()?;
            if matches!(op, "<=" | "=") {
                let kids: Vec<NodeId> = t.children(expr_node).filter(|&c| t.kind(c) != SyntaxKind::Attribute).collect();
                let [lhs, mut rhs] = kids[..] else { return None };
                while t.kind(rhs) == SyntaxKind::ParenExpr {
                    rhs = t.children(rhs).find(|&c| t.kind(c) != SyntaxKind::Attribute)?;
                }
                if t.kind(rhs) == SyntaxKind::CondExpr {
                    let ckids: Vec<NodeId> = t.children(rhs).filter(|&c| t.kind(c) != SyntaxKind::Attribute).collect();
                    let [cond, rst_val, sync_val] = ckids[..] else { return None };
                    return Some((decls, AsyncTop::Ternary { lhs, op, cond, rst_val, sync_val, loc_node: expr_node }));
                }
            }
        }
    }
    None
}

pub(super) fn top_if_else_stmt(t: &Tree, if_node: NodeId, kids: &[NodeId]) -> Option<NodeId> {
    if let Some(ec) = t.child(if_node, SyntaxKind::ElseClause) {
        return t.children(ec).find(|&c| t.kind(c) != SyntaxKind::Attribute);
    }
    kids.get(2).copied().filter(|&c| t.kind(c) != SyntaxKind::ElseClause)
}

/// Checks whether `cond_eid` is an active-high (`posedge rst` with `if (rst)`) or active-low
/// (`negedge rst_n` with `if (!rst_n)` / `if (rst_n == 0)`) test of one of `events`, or a
/// top-level `||` disjunction combining exactly one async-reset test with one or more purely
/// synchronous clear terms (`if (!rst_n || sync_clear)`), returning
/// `(rst_event_index, active_high, sync_clear_eids)`.
pub(super) fn match_async_reset_or_sync_clear(
    arena: &ExprArena,
    cond_eid: ExprId,
    events: &[(Edge, ValueId, Option<ResetTarget>, Loc)],
) -> Option<(usize, bool, Vec<ExprId>)> {
    if let Some((idx, ah)) = match_async_reset_event(arena, cond_eid, events) {
        return Some((idx, ah, Vec::new()));
    }
    let mut disjuncts = Vec::new();
    collect_or_disjuncts(arena, cond_eid, &mut disjuncts);
    if disjuncts.len() < 2 {
        return None;
    }
    let mut matched: Option<(usize, usize, bool, ResetTarget)> = None;
    for (di, &deid) in disjuncts.iter().enumerate() {
        if let Some((idx, ah)) = match_async_reset_event(arena, deid, events) {
            let rt = events[idx].2.clone()?;
            if matched.is_some() {
                return None;
            }
            matched = Some((di, idx, ah, rt));
        }
    }
    let (rst_di, rst_idx, active_high, rst_target) = matched?;
    let mut sync_eids = Vec::with_capacity(disjuncts.len() - 1);
    for (di, &deid) in disjuncts.iter().enumerate() {
        if di == rst_di {
            continue;
        }
        if expr_mentions_reset_target(arena, deid, &rst_target) {
            return None;
        }
        sync_eids.push(deid);
    }
    Some((rst_idx, active_high, sync_eids))
}

fn collect_or_disjuncts(arena: &ExprArena, eid: ExprId, out: &mut Vec<ExprId>) {
    match &arena.get(eid).kind {
        ExprKind::Unary { op: UnaryOp::RedOr, arg }
        | ExprKind::Resize { arg, .. }
        | ExprKind::CastSign { arg, .. }
        | ExprKind::CastFourState { arg, .. } => collect_or_disjuncts(arena, *arg, out),
        ExprKind::Binary { op: BinaryOp::LogOr, lhs, rhs } => {
            collect_or_disjuncts(arena, *lhs, out);
            collect_or_disjuncts(arena, *rhs, out);
        }
        ExprKind::Binary { op: BinaryOp::BitOr, lhs, rhs } if arena.get(eid).ty.bit_width() == Some(1) => {
            collect_or_disjuncts(arena, *lhs, out);
            collect_or_disjuncts(arena, *rhs, out);
        }
        _ => out.push(eid),
    }
}

fn reset_targets_overlap(a: &ResetTarget, b: &ResetTarget) -> bool {
    fn is_ancestor(anc: &ResetTarget, mut cur: &ResetTarget) -> bool {
        loop {
            if anc == cur {
                return true;
            }
            match cur {
                ResetTarget::Member { base, .. } | ResetTarget::Bit { base, .. } => cur = base,
                ResetTarget::Symbol(_) => return false,
            }
        }
    }
    is_ancestor(a, b) || is_ancestor(b, a)
}

fn expr_mentions_reset_target(arena: &ExprArena, eid: ExprId, target: &ResetTarget) -> bool {
    if let Some(nt) = extract_root_symbol(arena, eid) {
        if reset_targets_overlap(&nt, target) {
            return true;
        }
        if let ExprKind::BitSelect { index, .. } = &arena.get(eid).kind {
            return expr_mentions_reset_target(arena, *index, target);
        }
        return false;
    }
    match &arena.get(eid).kind {
        ExprKind::Symbol(_) | ExprKind::Local(_) | ExprKind::Const(_) | ExprKind::UnbasedUnsized(_) => false,
        ExprKind::Unary { arg, .. }
        | ExprKind::Replicate { expr: arg, .. }
        | ExprKind::Member { base: arg, .. }
        | ExprKind::PartSelect { base: arg, .. }
        | ExprKind::Resize { arg, .. }
        | ExprKind::CastSign { arg, .. }
        | ExprKind::CastFourState { arg, .. } => expr_mentions_reset_target(arena, *arg, target),
        ExprKind::Binary { lhs, rhs, .. }
        | ExprKind::BitSelect { base: lhs, index: rhs, .. }
        | ExprKind::IndexedPartSelect { base: lhs, base_idx: rhs, .. }
        | ExprKind::ArrayIndex { base: lhs, index: rhs, .. } => {
            expr_mentions_reset_target(arena, *lhs, target) || expr_mentions_reset_target(arena, *rhs, target)
        }
        ExprKind::Cond { cond, then_val, else_val } => {
            expr_mentions_reset_target(arena, *cond, target)
                || expr_mentions_reset_target(arena, *then_val, target)
                || expr_mentions_reset_target(arena, *else_val, target)
        }
        ExprKind::Inside { expr, items } => {
            expr_mentions_reset_target(arena, *expr, target)
                || items.iter().any(|it| match it {
                    sv_semantic::InsideItem::Single(x) => expr_mentions_reset_target(arena, *x, target),
                    sv_semantic::InsideItem::Range(lo, hi) => {
                        expr_mentions_reset_target(arena, *lo, target) || expr_mentions_reset_target(arena, *hi, target)
                    }
                })
        }
        ExprKind::Concat(args) | ExprKind::SysCall { args, .. } => {
            args.iter().any(|a| expr_mentions_reset_target(arena, *a, target))
        }
        ExprKind::Sampled { expr, gate, clock, .. } => {
            expr_mentions_reset_target(arena, *expr, target)
                || gate.is_some_and(|g| expr_mentions_reset_target(arena, g, target))
                || clock.is_some_and(|c| expr_mentions_reset_target(arena, c, target))
        }
        ExprKind::FuncCall { callee_inst, args, .. } => {
            callee_inst.is_some() || args.iter().any(|a| expr_mentions_reset_target(arena, *a, target))
        }
        ExprKind::AssignPattern(entries) => entries.iter().any(|(_, x)| expr_mentions_reset_target(arena, *x, target)),
        ExprKind::Tagged { value, .. } => value.is_some_and(|v| expr_mentions_reset_target(arena, v, target)),
        ExprKind::Matches { expr, guard, .. } => {
            expr_mentions_reset_target(arena, *expr, target)
                || guard.is_some_and(|g| expr_mentions_reset_target(arena, g, target))
        }
    }
}

pub(super) fn match_async_reset_event(
    arena: &ExprArena,
    cond_eid: ExprId,
    events: &[(Edge, ValueId, Option<ResetTarget>, Loc)],
) -> Option<(usize, bool)> {
    let (tested_target, cond_active_high) = analyze_reset_condition(arena, cond_eid)?;
    // Prefer matching `events[1]` first (`@(posedge clk or negedge rst_n)`), then `events[0]`.
    for &idx in &[1usize, 0usize] {
        if let Some((edge, _, Some(ev_target), _)) = events.get(idx) {
            let edge_high = *edge == Edge::Posedge;
            if *ev_target == tested_target && edge_high == cond_active_high {
                return Some((idx, cond_active_high));
            }
        }
    }
    None
}

fn analyze_reset_condition(arena: &ExprArena, mut eid: ExprId) -> Option<(ResetTarget, bool)> {
    let mut active_high = true;
    loop {
        match &arena.get(eid).kind {
            ExprKind::Symbol(_) | ExprKind::Member { .. } | ExprKind::BitSelect { .. } => {
                if arena.get(eid).ty.bit_width() != Some(1) {
                    return None;
                }
                return Some((extract_root_symbol(arena, eid)?, active_high));
            }
            ExprKind::Unary { op: UnaryOp::LogNot | UnaryOp::BitNot, arg } => {
                active_high = !active_high;
                eid = *arg;
            }
            ExprKind::Unary { op: UnaryOp::RedOr, arg }
            | ExprKind::Resize { arg, .. }
            | ExprKind::CastSign { arg, .. }
            | ExprKind::CastFourState { arg, .. } => {
                eid = *arg;
            }
            ExprKind::Binary { op: BinaryOp::Eq | BinaryOp::Neq | BinaryOp::CaseEq | BinaryOp::CaseNeq, lhs, rhs } => {
                let op = match &arena.get(eid).kind {
                    ExprKind::Binary { op, .. } => *op,
                    _ => unreachable!(),
                };
                let is_eq = matches!(op, BinaryOp::Eq | BinaryOp::CaseEq);
                if let Some(rc) = &arena.get(*rhs).cval {
                    if rc.known() {
                        let rhs_nonzero = match rc.i() {
                            0 => false,
                            1 | -1 => true,
                            _ => return None,
                        };
                        let branch_high = if is_eq { rhs_nonzero } else { !rhs_nonzero };
                        if !branch_high {
                            active_high = !active_high;
                        }
                        eid = *lhs;
                        continue;
                    }
                }
                if let Some(lc) = &arena.get(*lhs).cval {
                    if lc.known() {
                        let lhs_nonzero = match lc.i() {
                            0 => false,
                            1 | -1 => true,
                            _ => return None,
                        };
                        let branch_high = if is_eq { lhs_nonzero } else { !lhs_nonzero };
                        if !branch_high {
                            active_high = !active_high;
                        }
                        eid = *rhs;
                        continue;
                    }
                }
                return None;
            }
            _ => return None,
        }
    }
}
