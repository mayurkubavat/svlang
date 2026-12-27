//! Lowering of IEEE 1800-2023 §16.10 SVA sequence and property local variables.
//!
//! Three exact strategies work together:
//! 1. **Bounded `$past` path substitution (`try_desugar_bounded_locals`)**: enumerates
//!    the bounded cycle paths (`<= 32` threads, `<= 64` cycles) of sequences carrying
//!    [`SeqExpr::MatchItems`], propagating an `env: FxMap<LocalId, ExprId>` of `$past`-shifted
//!    expressions. Handles `assert`, `assume`, `cover`, and `restrict`, declaration
//!    initializers, multiple reassignments (`v = a`, `v += b`, `v++`), and overlapping
//!    in-flight transactions with zero extra state registers beyond `$past`.
//! 2. **Symbolic prophecy constants (`try_desugar_prophecy_locals`)**: for unbounded
//!    temporal operators (`##[1:$]`, `[*0:$]`, `[->1]`, `until`, `s_eventually`, `always`),
//!    verifies single-assignment existential/universal polarity (`Assert` antecedent or
//!    positive `Cover` sequence) and rewrites `(seq, v = rhs)` into `seq ##0 (v_sym == rhs)`
//!    backed by a free constant register (`init: None, next: v_sym`), proving arbitrary-depth
//!    and out-of-order pipelined scoreboards soundly and completely.
//! 3. **Stateful single-thread local counters (`try_desugar_stateful_local_counters`)**:
//!    for `Assert` / `Cover` properties with initialized integral counters (`longint cnt = 0;`)
//!    and deterministic per-tick updates inside `[*m:$]` / `[->1]` / `##[0:$]` / `s_until` /
//!    `s_eventually` patterns, allocates a single-attempt witness picker (`pick` / `picked` / `take`)
//!    and stateful counter register(s) so overlapping attempts never alias while preserving exact
//!    single-thread cycle semantics. Fails closed on `Assume`/`Restrict`, multiclock locals,
//!    or non-deterministic conflicting updates.

use std::collections::{HashMap, HashSet};

use sv_semantic::elab_ir::RtlType;
use sv_semantic::expr::{BinaryOp, ExprArena, ExprId, ExprKind, InsideItem, LocalId, SampledKind, UnaryOp};
use sv_semantic::model::Loc;
use sv_semantic::sva_ir::{BoundProperty, CycleBound, CycleRange, PropExpr, PropKind, RepeatKind, SeqExpr};
use sv_semantic::CVal;

use crate::builder::{BuildKind, NetBuilder};
use crate::expr_lower::ObjVal;
use crate::ir::{State, StateId};

const MAX_LOCAL_THREADS: usize = 32;
const MAX_LOCAL_DELAY: u32 = 64;

#[derive(Clone)]
struct SeqThread {
    delay: u32,
    guard: ExprId,
    env: HashMap<LocalId, ExprId>,
}

/// Allocates a free symbolic constant register (`next(s) = s`, uninitialized `init`) in `builder`
/// for each `(LocalId, RtlType)` returned by [`try_desugar_prophecy_locals`].
pub(crate) fn alloc_prophecy_states(
    builder: &mut NetBuilder,
    vars: &[(LocalId, RtlType)],
    loc: Loc,
    out_map: &mut sv_semantic::fx::FxMap<LocalId, ObjVal>,
) -> Vec<StateId> {
    let mut created = Vec::with_capacity(vars.len());
    for (lid, ty) in vars {
        let Some((w, signed, four)) = ty.integral_shape() else { continue };
        let sid = StateId(builder.states.len() as u32);
        let name = format!("{}._sva_loc_{}", builder.top, lid.0);
        let out_val = builder.alloc_raw(w, signed, four, BuildKind::StateOut(sid), Some(name.clone()), loc);
        builder.states.push(State {
            id: sid,
            name,
            width: w,
            signed,
            four_state: four,
            clock: None,
            async_reset: None,
            init: None,
            next: out_val,
            latch_enable: None,
            model_step: false,
            out: out_val,
            loc,
        });
        out_map.insert(*lid, ObjVal::Packed(out_val));
        created.push(sid);
    }
    created
}

/// One stateful local variable register synthesized by Pass C.
#[derive(Clone, Debug)]
pub(crate) struct StatefulLocalVar {
    pub(crate) local_id: LocalId,
    pub(crate) ty: RtlType,
    /// Synthetic `LocalId` representing the post-update value (`cnt_after`) on the current tick
    /// (and the frozen value on all subsequent ticks when `freeze_on` is `Some`).
    pub(crate) after_local_id: LocalId,
    /// Initial value expression evaluated at attempt start `take`.
    pub(crate) init_expr: ExprId,
    /// Update guard expression (evaluated each tick; `None` means unconditional `1'b1`).
    pub(crate) upd_cond: Option<ExprId>,
    /// Update RHS expression (may reference `Local(local_id)` meaning `cnt_before`).
    pub(crate) upd_rhs: ExprId,
    /// When `Some(fc)`, updates stop permanently after `fc` first fires in the picked attempt
    /// (exact for `[->1]` followed by arbitrary post-match temporal properties).
    pub(crate) freeze_on: Option<ExprId>,
}

/// Witness-picked single-thread stateful counter lowering plan synthesized by Pass C.
#[derive(Clone, Debug)]
pub(crate) struct StatefulLocalPlan {
    /// Synthetic `LocalId` for `take = !picked & pick & start_cond & !dis`.
    pub(crate) take_local_id: LocalId,
    /// Attempt-start boolean guard expression.
    pub(crate) start_cond: ExprId,
    /// `true` when the counting loop begins on `t_0 + 1` (`|=>` or `##1` after start),
    /// `false` when it begins on `t_0` (`|->` or `##0` after start).
    pub(crate) loop_starts_next_tick: bool,
    /// Stateful counter variables allocated for the picked attempt.
    pub(crate) vars: Vec<StatefulLocalVar>,
}

/// Result of desugaring SVA local variables on a [`BoundProperty`].
#[derive(Clone, Debug)]
pub(crate) enum LocalDesugar {
    /// Completely desugared in `ExprArena` (Pass 0 read-only const or Pass A `$past`).
    Desugared,
    /// Pass B: symbolic constant prophecy registers (`next = self`).
    Prophecy(Vec<(LocalId, RtlType)>),
    /// Pass C: single-thread witness-picked stateful counter registers.
    Stateful(StatefulLocalPlan),
    /// Unsupported local-variable shape; `prop.sva_locals` left intact so compilation fails per-property.
    Unsupported,
}

/// Desugars SVA local variables on `prop` if present, returning the required [`LocalDesugar`]
/// backing plan. Leaves `prop.sva_locals` intact when returning [`LocalDesugar::Unsupported`]
/// so property compilation reports a clean per-property `Unsupported` reason.
pub(crate) fn desugar_property_locals(arena: &mut ExprArena, prop: &mut BoundProperty) -> LocalDesugar {
    if prop.sva_locals.is_empty() {
        return LocalDesugar::Desugared;
    }
    let sva_ids: HashSet<LocalId> = prop.sva_locals.iter().map(|(id, _, _)| *id).collect();
    if try_desugar_readonly_const_locals(arena, prop, &sva_ids) {
        prop.sva_locals.clear();
        return LocalDesugar::Desugared;
    }
    if try_desugar_bounded_locals(arena, prop, &sva_ids) {
        prop.sva_locals.clear();
        return LocalDesugar::Desugared;
    }
    if let Some(vars) = try_desugar_prophecy_locals(arena, prop) {
        prop.sva_locals.clear();
        return LocalDesugar::Prophecy(vars);
    }
    if let Some(plan) = try_desugar_stateful_local_counters(arena, prop, &sva_ids) {
        prop.sva_locals.clear();
        return LocalDesugar::Stateful(plan);
    }
    LocalDesugar::Unsupported
}

/// Pass 0: if there are no match-item assignments and every SVA local has a compile-time
/// constant initializer, substitute those constants directly across the property.
fn try_desugar_readonly_const_locals(
    arena: &mut ExprArena,
    prop: &mut BoundProperty,
    sva_ids: &HashSet<LocalId>,
) -> bool {
    if prop_has_match_items(&prop.expr) {
        return false;
    }
    let mut env = HashMap::new();
    for (lid, _, init_opt) in &prop.sva_locals {
        let Some(ie) = init_opt else { return false };
        if arena.get(*ie).cval.is_none() || expr_mentions_locals(arena, *ie, sva_ids) {
            return false;
        }
        env.insert(*lid, *ie);
    }
    let mut candidate = prop.expr.clone();
    if !subst_prop_direct(arena, &mut candidate, &env, sva_ids) {
        return false;
    }
    prop.expr = candidate;
    true
}

fn subst_prop_direct(
    arena: &mut ExprArena,
    prop: &mut PropExpr,
    env: &HashMap<LocalId, ExprId>,
    sva_ids: &HashSet<LocalId>,
) -> bool {
    match prop {
        PropExpr::Seq(s) | PropExpr::Strong(s) | PropExpr::Weak(s) => subst_seq_direct(arena, s, env, sva_ids),
        PropExpr::Not(p)
        | PropExpr::Nexttime { prop: p, .. }
        | PropExpr::Always { prop: p, .. }
        | PropExpr::Eventually { prop: p, .. }
        | PropExpr::Clocked { prop: p, .. } => subst_prop_direct(arena, p, env, sva_ids),
        PropExpr::AcceptOn { cond, prop: p, .. } => {
            let Some(c) = subst_expr(arena, *cond, env, sva_ids, 0) else { return false };
            *cond = c;
            subst_prop_direct(arena, p, env, sva_ids)
        }
        PropExpr::And(a, b)
        | PropExpr::Or(a, b)
        | PropExpr::Implies(a, b)
        | PropExpr::Iff(a, b)
        | PropExpr::Until { lhs: a, rhs: b, .. } => {
            subst_prop_direct(arena, a, env, sva_ids) && subst_prop_direct(arena, b, env, sva_ids)
        }
        PropExpr::OverlappedImplication { lhs, rhs }
        | PropExpr::NonOverlappedImplication { lhs, rhs }
        | PropExpr::FollowedBy { lhs, rhs, .. } => {
            subst_seq_direct(arena, lhs, env, sva_ids) && subst_prop_direct(arena, rhs, env, sva_ids)
        }
        PropExpr::IfElse { cond, then_prop, else_prop } => {
            let Some(c) = subst_expr(arena, *cond, env, sva_ids, 0) else { return false };
            *cond = c;
            subst_prop_direct(arena, then_prop, env, sva_ids)
                && else_prop.as_mut().is_none_or(|e| subst_prop_direct(arena, e, env, sva_ids))
        }
    }
}

fn subst_seq_direct(
    arena: &mut ExprArena,
    seq: &mut SeqExpr,
    env: &HashMap<LocalId, ExprId>,
    sva_ids: &HashSet<LocalId>,
) -> bool {
    match seq {
        SeqExpr::Bool(e) => {
            let Some(ne) = subst_expr(arena, *e, env, sva_ids, 0) else { return false };
            *e = ne;
            true
        }
        SeqExpr::Delay { lhs, rhs, .. } => {
            lhs.as_mut().is_none_or(|l| subst_seq_direct(arena, l, env, sva_ids))
                && subst_seq_direct(arena, rhs, env, sva_ids)
        }
        SeqExpr::Fusion(a, b)
        | SeqExpr::And(a, b)
        | SeqExpr::Or(a, b)
        | SeqExpr::Intersect(a, b)
        | SeqExpr::Within(a, b) => subst_seq_direct(arena, a, env, sva_ids) && subst_seq_direct(arena, b, env, sva_ids),
        SeqExpr::Repeat { seq: inner, .. } | SeqExpr::FirstMatch(inner) | SeqExpr::Clocked { seq: inner, .. } => {
            subst_seq_direct(arena, inner, env, sva_ids)
        }
        SeqExpr::Throughout { cond, seq: inner } => {
            let Some(nc) = subst_expr(arena, *cond, env, sva_ids, 0) else { return false };
            *cond = nc;
            subst_seq_direct(arena, inner, env, sva_ids)
        }
        SeqExpr::MatchItems { .. } => false,
    }
}

fn try_desugar_bounded_locals(arena: &mut ExprArena, prop: &mut BoundProperty, sva_ids: &HashSet<LocalId>) -> bool {
    let mut env0 = HashMap::new();
    for (lid, _, init_opt) in &prop.sva_locals {
        if let Some(ie) = init_opt {
            env0.insert(*lid, *ie);
        }
    }
    let mut candidate = prop.expr.clone();
    if !rewrite_bounded_prop(arena, &mut candidate, prop.kind, &env0, sva_ids, prop.loc) {
        return false;
    }
    prop.expr = candidate;
    true
}

fn rewrite_bounded_prop(
    arena: &mut ExprArena,
    prop: &mut PropExpr,
    kind: PropKind,
    env0: &HashMap<LocalId, ExprId>,
    sva_ids: &HashSet<LocalId>,
    loc: Loc,
) -> bool {
    match prop {
        PropExpr::Clocked { prop: inner, .. } | PropExpr::AcceptOn { prop: inner, .. } => {
            rewrite_bounded_prop(arena, inner, kind, env0, sva_ids, loc)
        }
        PropExpr::Always { range, prop: inner, .. } => {
            // Even under unbounded `always (ant |-> cons)`, a bounded inner implication
            // desugars locally per attempt!
            let _ = range;
            rewrite_bounded_prop(arena, inner, kind, env0, sva_ids, loc)
        }
        PropExpr::OverlappedImplication { lhs, rhs } => {
            let (l, r) = (lhs.clone(), (**rhs).clone());
            desugar_implication(arena, prop, kind, l, r, 0, env0, sva_ids, loc)
        }
        PropExpr::NonOverlappedImplication { lhs, rhs } => {
            let (l, r) = (lhs.clone(), (**rhs).clone());
            desugar_implication(arena, prop, kind, l, r, 1, env0, sva_ids, loc)
        }
        PropExpr::Seq(s) | PropExpr::Strong(s) | PropExpr::Weak(s) => {
            let s_cloned = s.clone();
            let is_strong = matches!(prop, PropExpr::Strong(_));
            let is_weak = matches!(prop, PropExpr::Weak(_));
            let one = arena.alloc_const(CVal::new(1, false, 1), false, loc);
            let init = vec![SeqThread { delay: 0, guard: one, env: env0.clone() }];
            let Some(threads) = enum_seq_threads(arena, &s_cloned, init, sva_ids, loc) else {
                return false;
            };
            if threads.is_empty() {
                return false;
            }
            let mut acc: Option<SeqExpr> = None;
            for th in threads {
                let term = delayed_bool_seq(th.delay, th.guard);
                acc = Some(match acc {
                    None => term,
                    Some(prev) => SeqExpr::Or(Box::new(prev), Box::new(term)),
                });
            }
            let built = acc.unwrap();
            *prop = if is_strong {
                PropExpr::Strong(built)
            } else if is_weak {
                PropExpr::Weak(built)
            } else {
                PropExpr::Seq(built)
            };
            true
        }
        PropExpr::And(a, b) => {
            rewrite_bounded_prop(arena, a, kind, env0, sva_ids, loc)
                && rewrite_bounded_prop(arena, b, kind, env0, sva_ids, loc)
        }
        PropExpr::Or(a, b) => {
            rewrite_bounded_prop(arena, a, kind, env0, sva_ids, loc)
                && rewrite_bounded_prop(arena, b, kind, env0, sva_ids, loc)
        }
        PropExpr::IfElse { cond, then_prop, else_prop } => {
            let Some(c_sub) = subst_expr(arena, *cond, env0, sva_ids, 0) else {
                return false;
            };
            *cond = c_sub;
            if !rewrite_bounded_prop(arena, then_prop, kind, env0, sva_ids, loc) {
                return false;
            }
            if let Some(ep) = else_prop {
                if !rewrite_bounded_prop(arena, ep, kind, env0, sva_ids, loc) {
                    return false;
                }
            }
            true
        }
        _ => false,
    }
}

#[allow(clippy::too_many_arguments)]
fn desugar_implication(
    arena: &mut ExprArena,
    out_prop: &mut PropExpr,
    kind: PropKind,
    lhs: SeqExpr,
    rhs: PropExpr,
    rhs_offset: u32,
    env0: &HashMap<LocalId, ExprId>,
    sva_ids: &HashSet<LocalId>,
    loc: Loc,
) -> bool {
    let one = arena.alloc_const(CVal::new(1, false, 1), false, loc);
    let init = vec![SeqThread { delay: 0, guard: one, env: env0.clone() }];
    let Some(threads) = enum_seq_threads(arena, &lhs, init, sva_ids, loc) else {
        return false;
    };
    if threads.is_empty() {
        return false;
    }
    let is_cover = kind == PropKind::Cover;
    let mut combined: Option<PropExpr> = None;
    for th in threads {
        let Some(rhs_sub) = subst_consequent_prop(arena, &rhs, kind, &th.env, sva_ids, rhs_offset, loc) else {
            return false;
        };
        let ant_seq = delayed_bool_seq(th.delay, th.guard);
        let term = if is_cover {
            // IEEE 1800-2023 §16.14.3: cover of an implication requires non-vacuous
            // antecedent+consequent satisfaction (`#-#` for `|->`, `#=#` for `|=>`).
            PropExpr::FollowedBy { overlapped: rhs_offset == 0, lhs: ant_seq, rhs: Box::new(rhs_sub) }
        } else if rhs_offset == 0 {
            PropExpr::OverlappedImplication { lhs: ant_seq, rhs: Box::new(rhs_sub) }
        } else {
            PropExpr::NonOverlappedImplication { lhs: ant_seq, rhs: Box::new(rhs_sub) }
        };
        combined = Some(match combined {
            None => term,
            Some(prev) => {
                if is_cover {
                    PropExpr::Or(Box::new(prev), Box::new(term))
                } else {
                    PropExpr::And(Box::new(prev), Box::new(term))
                }
            }
        });
    }
    *out_prop = combined.unwrap();
    true
}

fn delayed_bool_seq(delay: u32, guard: ExprId) -> SeqExpr {
    if delay == 0 {
        SeqExpr::Bool(guard)
    } else {
        SeqExpr::Delay { range: CycleRange::exact(delay), lhs: None, rhs: Box::new(SeqExpr::Bool(guard)) }
    }
}

#[allow(clippy::too_many_arguments)]
fn subst_consequent_prop(
    arena: &mut ExprArena,
    prop: &PropExpr,
    kind: PropKind,
    env: &HashMap<LocalId, ExprId>,
    sva_ids: &HashSet<LocalId>,
    offset: u32,
    loc: Loc,
) -> Option<PropExpr> {
    if offset > MAX_LOCAL_DELAY {
        return None;
    }
    match prop {
        PropExpr::Seq(s) => Some(PropExpr::Seq(subst_consequent_seq(arena, s, env, sva_ids, offset, loc)?)),
        PropExpr::Strong(s) => Some(PropExpr::Strong(subst_consequent_seq(arena, s, env, sva_ids, offset, loc)?)),
        PropExpr::Weak(s) => Some(PropExpr::Weak(subst_consequent_seq(arena, s, env, sva_ids, offset, loc)?)),
        PropExpr::Not(inner) => {
            let inner_kind = if kind == PropKind::Cover { PropKind::Assert } else { kind };
            Some(PropExpr::Not(Box::new(subst_consequent_prop(arena, inner, inner_kind, env, sva_ids, offset, loc)?)))
        }
        PropExpr::And(a, b) => Some(PropExpr::And(
            Box::new(subst_consequent_prop(arena, a, kind, env, sva_ids, offset, loc)?),
            Box::new(subst_consequent_prop(arena, b, kind, env, sva_ids, offset, loc)?),
        )),
        PropExpr::Or(a, b) => Some(PropExpr::Or(
            Box::new(subst_consequent_prop(arena, a, kind, env, sva_ids, offset, loc)?),
            Box::new(subst_consequent_prop(arena, b, kind, env, sva_ids, offset, loc)?),
        )),
        PropExpr::Implies(a, b) => Some(PropExpr::Implies(
            Box::new(subst_consequent_prop(arena, a, kind, env, sva_ids, offset, loc)?),
            Box::new(subst_consequent_prop(arena, b, kind, env, sva_ids, offset, loc)?),
        )),
        PropExpr::Iff(a, b) => Some(PropExpr::Iff(
            Box::new(subst_consequent_prop(arena, a, kind, env, sva_ids, offset, loc)?),
            Box::new(subst_consequent_prop(arena, b, kind, env, sva_ids, offset, loc)?),
        )),
        PropExpr::Nexttime { strong, cycles, prop: inner } => Some(PropExpr::Nexttime {
            strong: *strong,
            cycles: *cycles,
            prop: Box::new(subst_consequent_prop(arena, inner, kind, env, sva_ids, offset.checked_add(*cycles)?, loc)?),
        }),
        PropExpr::IfElse { cond, then_prop, else_prop } => {
            let c_sub = subst_expr(arena, *cond, env, sva_ids, offset)?;
            let tp = subst_consequent_prop(arena, then_prop, kind, env, sva_ids, offset, loc)?;
            let ep = match else_prop {
                Some(e) => Some(Box::new(subst_consequent_prop(arena, e, kind, env, sva_ids, offset, loc)?)),
                None => None,
            };
            Some(PropExpr::IfElse { cond: c_sub, then_prop: Box::new(tp), else_prop: ep })
        }
        PropExpr::OverlappedImplication { lhs, rhs } => {
            // Nested bounded implication inside consequent (`##[1:4] (rsp && id == tag) |-> (data == d)`).
            let shifted_env = shift_env(arena, env, offset, loc);
            let mut tmp = prop.clone();
            if desugar_implication(arena, &mut tmp, kind, lhs.clone(), (**rhs).clone(), 0, &shifted_env, sva_ids, loc) {
                Some(tmp)
            } else {
                None
            }
        }
        PropExpr::NonOverlappedImplication { lhs, rhs } => {
            let shifted_env = shift_env(arena, env, offset, loc);
            let mut tmp = prop.clone();
            if desugar_implication(arena, &mut tmp, kind, lhs.clone(), (**rhs).clone(), 1, &shifted_env, sva_ids, loc) {
                Some(tmp)
            } else {
                None
            }
        }
        _ => None,
    }
}

fn subst_consequent_seq(
    arena: &mut ExprArena,
    seq: &SeqExpr,
    env: &HashMap<LocalId, ExprId>,
    sva_ids: &HashSet<LocalId>,
    offset: u32,
    loc: Loc,
) -> Option<SeqExpr> {
    if !seq_mentions_locals(arena, seq, sva_ids) {
        return Some(seq.clone());
    }
    let shifted_env = shift_env(arena, env, offset, loc);
    let one = arena.alloc_const(CVal::new(1, false, 1), false, loc);
    let init = vec![SeqThread { delay: 0, guard: one, env: shifted_env }];
    let threads = enum_seq_threads(arena, seq, init, sva_ids, loc)?;
    if threads.is_empty() {
        return None;
    }
    let mut acc: Option<SeqExpr> = None;
    for th in threads {
        let term = delayed_bool_seq(th.delay, th.guard);
        acc = Some(match acc {
            None => term,
            Some(prev) => SeqExpr::Or(Box::new(prev), Box::new(term)),
        });
    }
    acc
}

fn enum_seq_threads(
    arena: &mut ExprArena,
    seq: &SeqExpr,
    in_threads: Vec<SeqThread>,
    sva_ids: &HashSet<LocalId>,
    loc: Loc,
) -> Option<Vec<SeqThread>> {
    if in_threads.len() > MAX_LOCAL_THREADS {
        return None;
    }
    match seq {
        SeqExpr::Bool(b) => {
            let mut out = Vec::with_capacity(in_threads.len());
            for mut th in in_threads {
                let b_sub = subst_expr(arena, *b, &th.env, sva_ids, 0)?;
                th.guard = and_bool_expr(arena, th.guard, b_sub, loc);
                out.push(th);
            }
            Some(out)
        }
        SeqExpr::MatchItems { seq: inner, assigns, .. } => {
            let mut mid = enum_seq_threads(arena, inner, in_threads, sva_ids, loc)?;
            for th in &mut mid {
                for (lid, rhs) in assigns {
                    let val = subst_expr(arena, *rhs, &th.env, sva_ids, 0)?;
                    th.env.insert(*lid, val);
                }
            }
            Some(mid)
        }
        SeqExpr::Fusion(a, b) => {
            let mid = enum_seq_threads(arena, a, in_threads, sva_ids, loc)?;
            enum_seq_threads(arena, b, mid, sva_ids, loc)
        }
        SeqExpr::Delay { range, lhs, rhs } => {
            let CycleBound::Const(max_d) = range.max else { return None };
            if max_d < range.min || max_d > MAX_LOCAL_DELAY {
                return None;
            }
            let lhs_threads = match lhs {
                Some(l) => enum_seq_threads(arena, l, in_threads, sva_ids, loc)?,
                None => in_threads,
            };
            let mut out = Vec::new();
            for th in &lhs_threads {
                for d in range.min..=max_d {
                    let next_delay = th.delay.checked_add(d)?;
                    if next_delay > MAX_LOCAL_DELAY {
                        return None;
                    }
                    let shifted = SeqThread {
                        delay: next_delay,
                        guard: shift_past(arena, th.guard, d, loc),
                        env: shift_env(arena, &th.env, d, loc),
                    };
                    let mut branch = enum_seq_threads(arena, rhs, vec![shifted], sva_ids, loc)?;
                    if out.len() + branch.len() > MAX_LOCAL_THREADS {
                        return None;
                    }
                    out.append(&mut branch);
                }
            }
            Some(out)
        }
        SeqExpr::Or(a, b) => {
            let mut la = enum_seq_threads(arena, a, in_threads.clone(), sva_ids, loc)?;
            let mut lb = enum_seq_threads(arena, b, in_threads, sva_ids, loc)?;
            if la.len() + lb.len() > MAX_LOCAL_THREADS {
                return None;
            }
            la.append(&mut lb);
            Some(la)
        }
        SeqExpr::Repeat { kind: RepeatKind::Consecutive, range, seq: inner } => {
            let CycleBound::Const(max_r) = range.max else { return None };
            if max_r < range.min || range.min == 0 || max_r > 16 {
                return None;
            }
            let mut out = Vec::new();
            for reps in range.min..=max_r {
                let mut cur = in_threads.clone();
                for step in 0..reps {
                    if step > 0 {
                        for th in &mut cur {
                            th.delay = th.delay.checked_add(1)?;
                            if th.delay > MAX_LOCAL_DELAY {
                                return None;
                            }
                            th.guard = shift_past(arena, th.guard, 1, loc);
                            th.env = shift_env(arena, &th.env, 1, loc);
                        }
                    }
                    cur = enum_seq_threads(arena, inner, cur, sva_ids, loc)?;
                }
                if out.len() + cur.len() > MAX_LOCAL_THREADS {
                    return None;
                }
                out.append(&mut cur);
            }
            Some(out)
        }
        SeqExpr::FirstMatch(inner) => {
            let mut out = Vec::new();
            for base_th in in_threads {
                let base_delay = base_th.delay;
                let mut sub = enum_seq_threads(arena, inner, vec![base_th], sva_ids, loc)?;
                sub.sort_by_key(|t| t.delay);
                let mut earlier: Vec<(u32, ExprId)> = Vec::new();
                for mut th in sub {
                    let rel = th.delay.saturating_sub(base_delay);
                    let mut g = th.guard;
                    for &(e_rel, e_guard) in &earlier {
                        if e_rel < rel {
                            let prev_at_now = shift_past(arena, e_guard, rel - e_rel, loc);
                            let not_prev = arena.alloc(
                                ExprKind::Unary { op: UnaryOp::LogNot, arg: prev_at_now },
                                RtlType::Integral { width: 1, signed: false, four_state: false },
                                None,
                                loc,
                            );
                            g = and_bool_expr(arena, g, not_prev, loc);
                        }
                    }
                    earlier.push((rel, th.guard));
                    th.guard = g;
                    if out.len() >= MAX_LOCAL_THREADS {
                        return None;
                    }
                    out.push(th);
                }
            }
            Some(out)
        }
        _ => None,
    }
}

fn shift_env(arena: &mut ExprArena, env: &HashMap<LocalId, ExprId>, d: u32, loc: Loc) -> HashMap<LocalId, ExprId> {
    if d == 0 {
        return env.clone();
    }
    env.iter().map(|(&k, &v)| (k, shift_past(arena, v, d, loc))).collect()
}

fn shift_past(arena: &mut ExprArena, eid: ExprId, k: u32, loc: Loc) -> ExprId {
    if k == 0 || arena.get(eid).cval.is_some() {
        return eid;
    }
    let e = arena.get(eid).clone();
    if let ExprKind::Sampled {
        kind: SampledKind::Past,
        expr: inner,
        depth,
        gate: None,
        clock: None,
        clock_posedge: None,
    } = e.kind
    {
        return arena.alloc(
            ExprKind::Sampled {
                kind: SampledKind::Past,
                expr: inner,
                depth: depth + k,
                gate: None,
                clock: None,
                clock_posedge: None,
            },
            e.ty,
            None,
            loc,
        );
    }
    arena.alloc(
        ExprKind::Sampled {
            kind: SampledKind::Past,
            expr: eid,
            depth: k,
            gate: None,
            clock: None,
            clock_posedge: None,
        },
        e.ty,
        None,
        loc,
    )
}

fn and_bool_expr(arena: &mut ExprArena, a: ExprId, b: ExprId, loc: Loc) -> ExprId {
    if arena.get(a).cval.as_ref().is_some_and(|c| c.known() && c.is_true()) {
        return b;
    }
    if arena.get(b).cval.as_ref().is_some_and(|c| c.known() && c.is_true()) {
        return a;
    }
    arena.alloc(
        ExprKind::Binary { op: BinaryOp::LogAnd, lhs: a, rhs: b },
        RtlType::Integral { width: 1, signed: false, four_state: false },
        None,
        loc,
    )
}

fn expr_mentions_locals(arena: &ExprArena, eid: ExprId, sva_ids: &HashSet<LocalId>) -> bool {
    match &arena.get(eid).kind {
        ExprKind::Local(lid) => sva_ids.contains(lid),
        ExprKind::Symbol(_) | ExprKind::Const(_) | ExprKind::UnbasedUnsized(_) => false,
        ExprKind::Unary { arg, .. }
        | ExprKind::Replicate { expr: arg, .. }
        | ExprKind::Member { base: arg, .. }
        | ExprKind::PartSelect { base: arg, .. }
        | ExprKind::Resize { arg, .. }
        | ExprKind::CastSign { arg, .. }
        | ExprKind::CastFourState { arg, .. } => expr_mentions_locals(arena, *arg, sva_ids),
        ExprKind::Binary { lhs, rhs, .. }
        | ExprKind::BitSelect { base: lhs, index: rhs, .. }
        | ExprKind::IndexedPartSelect { base: lhs, base_idx: rhs, .. }
        | ExprKind::ArrayIndex { base: lhs, index: rhs, .. } => {
            expr_mentions_locals(arena, *lhs, sva_ids) || expr_mentions_locals(arena, *rhs, sva_ids)
        }
        ExprKind::Cond { cond, then_val, else_val } => {
            expr_mentions_locals(arena, *cond, sva_ids)
                || expr_mentions_locals(arena, *then_val, sva_ids)
                || expr_mentions_locals(arena, *else_val, sva_ids)
        }
        ExprKind::Inside { expr, items } => {
            expr_mentions_locals(arena, *expr, sva_ids)
                || items.iter().any(|it| match it {
                    InsideItem::Single(x) => expr_mentions_locals(arena, *x, sva_ids),
                    InsideItem::Range(l, h) => {
                        expr_mentions_locals(arena, *l, sva_ids) || expr_mentions_locals(arena, *h, sva_ids)
                    }
                })
        }
        ExprKind::Concat(parts) | ExprKind::SysCall { args: parts, .. } | ExprKind::FuncCall { args: parts, .. } => {
            parts.iter().any(|&p| expr_mentions_locals(arena, p, sva_ids))
        }
        ExprKind::Sampled { expr, gate, clock, .. } => {
            expr_mentions_locals(arena, *expr, sva_ids)
                || gate.is_some_and(|g| expr_mentions_locals(arena, g, sva_ids))
                || clock.is_some_and(|c| expr_mentions_locals(arena, c, sva_ids))
        }
        ExprKind::AssignPattern(entries) => entries.iter().any(|(_, x)| expr_mentions_locals(arena, *x, sva_ids)),
        ExprKind::Tagged { value, .. } => value.is_some_and(|v| expr_mentions_locals(arena, v, sva_ids)),
        ExprKind::Matches { expr, guard, .. } => {
            expr_mentions_locals(arena, *expr, sva_ids)
                || guard.is_some_and(|g| expr_mentions_locals(arena, g, sva_ids))
        }
    }
}

fn seq_mentions_locals(arena: &ExprArena, seq: &SeqExpr, sva_ids: &HashSet<LocalId>) -> bool {
    match seq {
        SeqExpr::Bool(e) => expr_mentions_locals(arena, *e, sva_ids),
        SeqExpr::MatchItems { .. } => true,
        SeqExpr::Delay { lhs, rhs, .. } => {
            lhs.as_ref().is_some_and(|l| seq_mentions_locals(arena, l, sva_ids))
                || seq_mentions_locals(arena, rhs, sva_ids)
        }
        SeqExpr::Fusion(a, b)
        | SeqExpr::And(a, b)
        | SeqExpr::Or(a, b)
        | SeqExpr::Intersect(a, b)
        | SeqExpr::Within(a, b) => seq_mentions_locals(arena, a, sva_ids) || seq_mentions_locals(arena, b, sva_ids),
        SeqExpr::Repeat { seq: inner, .. } | SeqExpr::FirstMatch(inner) | SeqExpr::Clocked { seq: inner, .. } => {
            seq_mentions_locals(arena, inner, sva_ids)
        }
        SeqExpr::Throughout { cond, seq: inner } => {
            expr_mentions_locals(arena, *cond, sva_ids) || seq_mentions_locals(arena, inner, sva_ids)
        }
    }
}

fn subst_expr(
    arena: &mut ExprArena,
    eid: ExprId,
    env: &HashMap<LocalId, ExprId>,
    sva_ids: &HashSet<LocalId>,
    past_shift: u32,
) -> Option<ExprId> {
    let e = arena.get(eid).clone();
    if !expr_mentions_locals(arena, eid, sva_ids) {
        return Some(shift_past(arena, eid, past_shift, e.loc));
    }
    let loc = e.loc;
    let ty = e.ty.clone();
    match e.kind {
        ExprKind::Local(lid) => {
            if sva_ids.contains(&lid) {
                let bound = *env.get(&lid)?;
                Some(shift_past(arena, bound, past_shift, loc))
            } else {
                Some(eid)
            }
        }
        ExprKind::Symbol(_) | ExprKind::Const(_) | ExprKind::UnbasedUnsized(_) => {
            Some(shift_past(arena, eid, past_shift, loc))
        }
        ExprKind::Unary { op, arg } => {
            let a = subst_expr(arena, arg, env, sva_ids, past_shift)?;
            Some(arena.alloc(ExprKind::Unary { op, arg: a }, ty, None, loc))
        }
        ExprKind::Binary { op, lhs, rhs } => {
            let l = subst_expr(arena, lhs, env, sva_ids, past_shift)?;
            let r = subst_expr(arena, rhs, env, sva_ids, past_shift)?;
            Some(arena.alloc(ExprKind::Binary { op, lhs: l, rhs: r }, ty, None, loc))
        }
        ExprKind::Cond { cond, then_val, else_val } => {
            let c = subst_expr(arena, cond, env, sva_ids, past_shift)?;
            let tv = subst_expr(arena, then_val, env, sva_ids, past_shift)?;
            let ev = subst_expr(arena, else_val, env, sva_ids, past_shift)?;
            Some(arena.alloc(ExprKind::Cond { cond: c, then_val: tv, else_val: ev }, ty, None, loc))
        }
        ExprKind::Inside { expr, items } => {
            let x = subst_expr(arena, expr, env, sva_ids, past_shift)?;
            let mut ni = Vec::with_capacity(items.len());
            for it in items {
                ni.push(match it {
                    InsideItem::Single(v) => InsideItem::Single(subst_expr(arena, v, env, sva_ids, past_shift)?),
                    InsideItem::Range(l, h) => InsideItem::Range(
                        subst_expr(arena, l, env, sva_ids, past_shift)?,
                        subst_expr(arena, h, env, sva_ids, past_shift)?,
                    ),
                });
            }
            Some(arena.alloc(ExprKind::Inside { expr: x, items: ni }, ty, None, loc))
        }
        ExprKind::Concat(parts) => {
            let mut np = Vec::with_capacity(parts.len());
            for p in parts {
                np.push(subst_expr(arena, p, env, sva_ids, past_shift)?);
            }
            Some(arena.alloc(ExprKind::Concat(np), ty, None, loc))
        }
        ExprKind::Replicate { count, expr } => {
            let x = subst_expr(arena, expr, env, sva_ids, past_shift)?;
            Some(arena.alloc(ExprKind::Replicate { count, expr: x }, ty, None, loc))
        }
        ExprKind::Member { base, field, packed_slice } => {
            let b = subst_expr(arena, base, env, sva_ids, past_shift)?;
            Some(arena.alloc(ExprKind::Member { base: b, field, packed_slice }, ty, None, loc))
        }
        ExprKind::BitSelect { base, index, bounds, elem_width } => {
            let b = subst_expr(arena, base, env, sva_ids, past_shift)?;
            let i = subst_expr(arena, index, env, sva_ids, past_shift)?;
            Some(arena.alloc(ExprKind::BitSelect { base: b, index: i, bounds, elem_width }, ty, None, loc))
        }
        ExprKind::PartSelect { base, msb, lsb, bounds, elem_width } => {
            let b = subst_expr(arena, base, env, sva_ids, past_shift)?;
            Some(arena.alloc(ExprKind::PartSelect { base: b, msb, lsb, bounds, elem_width }, ty, None, loc))
        }
        ExprKind::IndexedPartSelect { base, base_idx, width, ascending, bounds, elem_width } => {
            let b = subst_expr(arena, base, env, sva_ids, past_shift)?;
            let idx = subst_expr(arena, base_idx, env, sva_ids, past_shift)?;
            Some(arena.alloc(
                ExprKind::IndexedPartSelect { base: b, base_idx: idx, width, ascending, bounds, elem_width },
                ty,
                None,
                loc,
            ))
        }
        ExprKind::ArrayIndex { base, index, dim } => {
            let b = subst_expr(arena, base, env, sva_ids, past_shift)?;
            let idx = subst_expr(arena, index, env, sva_ids, past_shift)?;
            Some(arena.alloc(ExprKind::ArrayIndex { base: b, index: idx, dim }, ty, None, loc))
        }
        ExprKind::Resize { arg, width, signed } => {
            let a = subst_expr(arena, arg, env, sva_ids, past_shift)?;
            Some(arena.alloc(ExprKind::Resize { arg: a, width, signed }, ty, None, loc))
        }
        ExprKind::CastSign { arg, signed } => {
            let a = subst_expr(arena, arg, env, sva_ids, past_shift)?;
            Some(arena.alloc(ExprKind::CastSign { arg: a, signed }, ty, None, loc))
        }
        ExprKind::CastFourState { arg, four_state } => {
            let a = subst_expr(arena, arg, env, sva_ids, past_shift)?;
            Some(arena.alloc(ExprKind::CastFourState { arg: a, four_state }, ty, None, loc))
        }
        ExprKind::SysCall { func, args } => {
            let mut na = Vec::with_capacity(args.len());
            for a in args {
                na.push(subst_expr(arena, a, env, sva_ids, past_shift)?);
            }
            Some(arena.alloc(ExprKind::SysCall { func, args: na }, ty, None, loc))
        }
        ExprKind::FuncCall { callee, callee_inst, callee_scope_prefix, name, args } => {
            let mut na = Vec::with_capacity(args.len());
            for a in args {
                na.push(subst_expr(arena, a, env, sva_ids, past_shift)?);
            }
            Some(arena.alloc(
                ExprKind::FuncCall { callee, callee_inst, callee_scope_prefix, name, args: na },
                ty,
                None,
                loc,
            ))
        }
        ExprKind::Sampled { kind: SampledKind::Past, expr, depth, gate: None, clock: None, clock_posedge: None } => {
            subst_expr(arena, expr, env, sva_ids, past_shift.checked_add(depth)?)
        }
        ExprKind::Sampled { .. } | ExprKind::AssignPattern(_) | ExprKind::Tagged { .. } | ExprKind::Matches { .. } => {
            None
        }
    }
}

/// Pass B: single-assignment symbolic constant prophecy reduction for unbounded temporal properties.
fn try_desugar_prophecy_locals(arena: &mut ExprArena, prop: &mut BoundProperty) -> Option<Vec<(LocalId, RtlType)>> {
    let init_ids: HashSet<LocalId> =
        prop.sva_locals.iter().filter_map(|(id, _, init)| init.is_some().then_some(*id)).collect();
    let mut write_counts: HashMap<LocalId, usize> = HashMap::new();
    let mut written_so_far: HashSet<LocalId> = HashSet::new();
    let loc = prop.loc;
    let ty_by_id: HashMap<LocalId, RtlType> = prop.sva_locals.iter().map(|(id, ty, _)| (*id, ty.clone())).collect();

    let mut expr_clone = prop.expr.clone();
    match prop.kind {
        PropKind::Assert => {
            if !rewrite_assert_prophecy(
                arena,
                &mut expr_clone,
                &ty_by_id,
                &init_ids,
                &mut written_so_far,
                &mut write_counts,
                loc,
            ) {
                return None;
            }
        }
        PropKind::Cover => {
            if !rewrite_cover_prophecy(
                arena,
                &mut expr_clone,
                &ty_by_id,
                &init_ids,
                &mut written_so_far,
                &mut write_counts,
                loc,
            ) {
                return None;
            }
        }
        PropKind::Assume | PropKind::Restrict => return None,
    }

    if write_counts.values().any(|&n| n != 1)
        || write_counts.len() != prop.sva_locals.len()
        || !init_ids.is_subset(&written_so_far)
    {
        return None;
    }
    prop.expr = expr_clone;
    Some(prop.sva_locals.iter().map(|(id, ty, _)| (*id, ty.clone())).collect())
}

fn rewrite_assert_prophecy(
    arena: &mut ExprArena,
    prop: &mut PropExpr,
    ty_by_id: &HashMap<LocalId, RtlType>,
    init_ids: &HashSet<LocalId>,
    written_so_far: &mut HashSet<LocalId>,
    writes: &mut HashMap<LocalId, usize>,
    loc: Loc,
) -> bool {
    match prop {
        PropExpr::Clocked { prop: inner, .. }
        | PropExpr::AcceptOn { prop: inner, .. }
        | PropExpr::Always { prop: inner, .. } => {
            rewrite_assert_prophecy(arena, inner, ty_by_id, init_ids, written_so_far, writes, loc)
        }
        PropExpr::OverlappedImplication { lhs, rhs } | PropExpr::NonOverlappedImplication { lhs, rhs } => {
            if prop_has_match_items(rhs) {
                return false;
            }
            rewrite_seq_prophecy(arena, lhs, ty_by_id, init_ids, written_so_far, writes, loc)
        }
        _ => false,
    }
}

fn rewrite_cover_prophecy(
    arena: &mut ExprArena,
    prop: &mut PropExpr,
    ty_by_id: &HashMap<LocalId, RtlType>,
    init_ids: &HashSet<LocalId>,
    written_so_far: &mut HashSet<LocalId>,
    writes: &mut HashMap<LocalId, usize>,
    loc: Loc,
) -> bool {
    match prop {
        PropExpr::Clocked { prop: inner, .. } | PropExpr::AcceptOn { prop: inner, .. } => {
            rewrite_cover_prophecy(arena, inner, ty_by_id, init_ids, written_so_far, writes, loc)
        }
        PropExpr::Seq(s) | PropExpr::Strong(s) | PropExpr::Weak(s) => {
            rewrite_seq_prophecy(arena, s, ty_by_id, init_ids, written_so_far, writes, loc)
        }
        PropExpr::FollowedBy { lhs, rhs, .. } => {
            rewrite_seq_prophecy(arena, lhs, ty_by_id, init_ids, written_so_far, writes, loc)
                && (!prop_has_match_items(rhs)
                    || rewrite_cover_prophecy(arena, rhs, ty_by_id, init_ids, written_so_far, writes, loc))
        }
        _ => false,
    }
}

pub(crate) fn prop_has_match_items(prop: &PropExpr) -> bool {
    match prop {
        PropExpr::Seq(s) | PropExpr::Strong(s) | PropExpr::Weak(s) => seq_has_match_items(s),
        PropExpr::Not(p)
        | PropExpr::Nexttime { prop: p, .. }
        | PropExpr::Always { prop: p, .. }
        | PropExpr::Eventually { prop: p, .. }
        | PropExpr::AcceptOn { prop: p, .. }
        | PropExpr::Clocked { prop: p, .. } => prop_has_match_items(p),
        PropExpr::And(a, b)
        | PropExpr::Or(a, b)
        | PropExpr::Implies(a, b)
        | PropExpr::Iff(a, b)
        | PropExpr::Until { lhs: a, rhs: b, .. } => prop_has_match_items(a) || prop_has_match_items(b),
        PropExpr::OverlappedImplication { lhs, rhs }
        | PropExpr::NonOverlappedImplication { lhs, rhs }
        | PropExpr::FollowedBy { lhs, rhs, .. } => seq_has_match_items(lhs) || prop_has_match_items(rhs),
        PropExpr::IfElse { then_prop, else_prop, .. } => {
            prop_has_match_items(then_prop) || else_prop.as_ref().is_some_and(|e| prop_has_match_items(e))
        }
    }
}

fn seq_has_match_items(seq: &SeqExpr) -> bool {
    match seq {
        SeqExpr::Bool(_) => false,
        SeqExpr::MatchItems { .. } => true,
        SeqExpr::Delay { lhs, rhs, .. } => {
            lhs.as_ref().is_some_and(|l| seq_has_match_items(l)) || seq_has_match_items(rhs)
        }
        SeqExpr::Fusion(a, b)
        | SeqExpr::And(a, b)
        | SeqExpr::Or(a, b)
        | SeqExpr::Intersect(a, b)
        | SeqExpr::Within(a, b) => seq_has_match_items(a) || seq_has_match_items(b),
        SeqExpr::Repeat { seq: inner, .. }
        | SeqExpr::FirstMatch(inner)
        | SeqExpr::Throughout { seq: inner, .. }
        | SeqExpr::Clocked { seq: inner, .. } => seq_has_match_items(inner),
    }
}

fn rewrite_seq_prophecy(
    arena: &mut ExprArena,
    seq: &mut SeqExpr,
    ty_by_id: &HashMap<LocalId, RtlType>,
    init_ids: &HashSet<LocalId>,
    written_so_far: &mut HashSet<LocalId>,
    writes: &mut HashMap<LocalId, usize>,
    loc: Loc,
) -> bool {
    let unread_inits =
        |written: &HashSet<LocalId>| -> HashSet<LocalId> { init_ids.difference(written).copied().collect() };
    match seq {
        SeqExpr::Bool(e) => {
            let unread = unread_inits(written_so_far);
            unread.is_empty() || !expr_mentions_locals(arena, *e, &unread)
        }
        SeqExpr::MatchItems { seq: inner, assigns, calls } => {
            if !calls.is_empty() {
                return false;
            }
            if !rewrite_seq_prophecy(arena, inner, ty_by_id, init_ids, written_so_far, writes, loc) {
                return false;
            }
            let mut eq_guard: Option<ExprId> = None;
            for (lid, rhs) in assigns.iter() {
                // Self-referential update or reading an initialized local before its single
                // overwrite cannot be represented as a single prophecy equality.
                let unread = unread_inits(written_so_far);
                if expr_mentions_locals(arena, *rhs, &HashSet::from([*lid]))
                    || (!unread.is_empty() && expr_mentions_locals(arena, *rhs, &unread))
                {
                    return false;
                }
                *writes.entry(*lid).or_insert(0) += 1;
                written_so_far.insert(*lid);
                let Some(ty) = ty_by_id.get(lid).cloned() else { return false };
                let lref = arena.alloc(ExprKind::Local(*lid), ty, None, loc);
                let eq = arena.alloc(
                    ExprKind::Binary { op: BinaryOp::Eq, lhs: lref, rhs: *rhs },
                    RtlType::Integral { width: 1, signed: false, four_state: false },
                    None,
                    loc,
                );
                eq_guard = Some(match eq_guard {
                    None => eq,
                    Some(prev) => and_bool_expr(arena, prev, eq, loc),
                });
            }
            let inner_taken = (**inner).clone();
            *seq = match eq_guard {
                Some(g) => SeqExpr::Fusion(Box::new(inner_taken), Box::new(SeqExpr::Bool(g))),
                None => inner_taken,
            };
            true
        }
        SeqExpr::Delay { lhs, rhs, .. } => {
            if let Some(l) = lhs {
                if !rewrite_seq_prophecy(arena, l, ty_by_id, init_ids, written_so_far, writes, loc) {
                    return false;
                }
            }
            rewrite_seq_prophecy(arena, rhs, ty_by_id, init_ids, written_so_far, writes, loc)
        }
        SeqExpr::Fusion(a, b) => {
            rewrite_seq_prophecy(arena, a, ty_by_id, init_ids, written_so_far, writes, loc)
                && rewrite_seq_prophecy(arena, b, ty_by_id, init_ids, written_so_far, writes, loc)
        }
        SeqExpr::Or(a, b) => {
            let mut wa = written_so_far.clone();
            let mut wb = written_so_far.clone();
            if !rewrite_seq_prophecy(arena, a, ty_by_id, init_ids, &mut wa, writes, loc)
                || !rewrite_seq_prophecy(arena, b, ty_by_id, init_ids, &mut wb, writes, loc)
            {
                return false;
            }
            // Every initialized local must be overwritten on BOTH branches of `or`; otherwise
            // the unwritten branch would observe the declaration initializer.
            let a_init: HashSet<LocalId> = wa.intersection(init_ids).copied().collect();
            let b_init: HashSet<LocalId> = wb.intersection(init_ids).copied().collect();
            if a_init != b_init {
                return false;
            }
            *written_so_far = wa.intersection(&wb).copied().collect();
            true
        }
        SeqExpr::And(a, b) | SeqExpr::Intersect(a, b) | SeqExpr::Within(a, b) => {
            let mut wa = written_so_far.clone();
            let mut wb = written_so_far.clone();
            if !rewrite_seq_prophecy(arena, a, ty_by_id, init_ids, &mut wa, writes, loc)
                || !rewrite_seq_prophecy(arena, b, ty_by_id, init_ids, &mut wb, writes, loc)
            {
                return false;
            }
            *written_so_far = wa.union(&wb).copied().collect();
            true
        }
        SeqExpr::Repeat { range, seq: inner, .. } => {
            // A loop writing a local variable on multiple ticks cannot bind a single constant.
            if seq_has_match_items(inner) && range.max != CycleBound::Const(1) {
                return false;
            }
            if range.min == 0 {
                let mut wi = written_so_far.clone();
                if !rewrite_seq_prophecy(arena, inner, ty_by_id, init_ids, &mut wi, writes, loc) {
                    return false;
                }
                // A 0-iteration repeat can skip `inner`; rejecting writes to initialized locals
                // prevents ignoring the declaration initializer on the 0-iteration path.
                if wi.difference(written_so_far).any(|id| init_ids.contains(id)) {
                    return false;
                }
                true
            } else {
                rewrite_seq_prophecy(arena, inner, ty_by_id, init_ids, written_so_far, writes, loc)
            }
        }
        SeqExpr::FirstMatch(inner) => {
            // `first_match` is non-monotonic: prophecy equality constraints inside it
            // can suppress an earlier match and shift selection to a later match.
            let sva_ids: HashSet<LocalId> = ty_by_id.keys().copied().collect();
            if seq_has_match_items(inner) || seq_mentions_locals(arena, inner, &sva_ids) {
                return false;
            }
            rewrite_seq_prophecy(arena, inner, ty_by_id, init_ids, written_so_far, writes, loc)
        }
        SeqExpr::Throughout { cond, seq: inner } => {
            let unread = unread_inits(written_so_far);
            if !unread.is_empty() && expr_mentions_locals(arena, *cond, &unread) {
                return false;
            }
            rewrite_seq_prophecy(arena, inner, ty_by_id, init_ids, written_so_far, writes, loc)
        }
        SeqExpr::Clocked { seq: inner, .. } => {
            rewrite_seq_prophecy(arena, inner, ty_by_id, init_ids, written_so_far, writes, loc)
        }
    }
}

// ---------------------------------------------------------------------------
// Pass C: Stateful single-thread SVA local counter lowering
// ---------------------------------------------------------------------------

fn max_local_id(arena: &ExprArena, prop: &BoundProperty) -> u32 {
    let mut m = 0u32;
    for (lid, _, _) in &prop.sva_locals {
        m = m.max(lid.0);
    }
    for e in &arena.exprs {
        if let ExprKind::Local(lid) = e.kind {
            m = m.max(lid.0);
        }
    }
    m
}

fn prop_has_first_match_with_locals(arena: &ExprArena, prop: &PropExpr, sva_ids: &HashSet<LocalId>) -> bool {
    match prop {
        PropExpr::Seq(s) | PropExpr::Strong(s) | PropExpr::Weak(s) => {
            seq_has_first_match_with_locals(arena, s, sva_ids)
        }
        PropExpr::Not(p)
        | PropExpr::Nexttime { prop: p, .. }
        | PropExpr::Always { prop: p, .. }
        | PropExpr::Eventually { prop: p, .. }
        | PropExpr::AcceptOn { prop: p, .. }
        | PropExpr::Clocked { prop: p, .. } => prop_has_first_match_with_locals(arena, p, sva_ids),
        PropExpr::And(a, b)
        | PropExpr::Or(a, b)
        | PropExpr::Implies(a, b)
        | PropExpr::Iff(a, b)
        | PropExpr::Until { lhs: a, rhs: b, .. } => {
            prop_has_first_match_with_locals(arena, a, sva_ids) || prop_has_first_match_with_locals(arena, b, sva_ids)
        }
        PropExpr::OverlappedImplication { lhs, rhs }
        | PropExpr::NonOverlappedImplication { lhs, rhs }
        | PropExpr::FollowedBy { lhs, rhs, .. } => {
            seq_has_first_match_with_locals(arena, lhs, sva_ids)
                || prop_has_first_match_with_locals(arena, rhs, sva_ids)
        }
        PropExpr::IfElse { then_prop, else_prop, .. } => {
            prop_has_first_match_with_locals(arena, then_prop, sva_ids)
                || else_prop.as_deref().is_some_and(|e| prop_has_first_match_with_locals(arena, e, sva_ids))
        }
    }
}

fn seq_has_first_match_with_locals(arena: &ExprArena, seq: &SeqExpr, sva_ids: &HashSet<LocalId>) -> bool {
    match seq {
        SeqExpr::Bool(_) => false,
        SeqExpr::FirstMatch(inner) => seq_has_match_items(inner) || seq_mentions_locals(arena, inner, sva_ids),
        SeqExpr::Delay { lhs, rhs, .. } => {
            lhs.as_deref().is_some_and(|l| seq_has_first_match_with_locals(arena, l, sva_ids))
                || seq_has_first_match_with_locals(arena, rhs, sva_ids)
        }
        SeqExpr::Fusion(a, b)
        | SeqExpr::And(a, b)
        | SeqExpr::Or(a, b)
        | SeqExpr::Intersect(a, b)
        | SeqExpr::Within(a, b) => {
            seq_has_first_match_with_locals(arena, a, sva_ids) || seq_has_first_match_with_locals(arena, b, sva_ids)
        }
        SeqExpr::Repeat { seq: inner, .. }
        | SeqExpr::Throughout { seq: inner, .. }
        | SeqExpr::Clocked { seq: inner, .. }
        | SeqExpr::MatchItems { seq: inner, .. } => seq_has_first_match_with_locals(arena, inner, sva_ids),
    }
}

fn peel_coercions(arena: &ExprArena, mut eid: ExprId) -> ExprId {
    loop {
        match arena.get(eid).kind {
            ExprKind::CastFourState { arg, .. } => eid = arg,
            ExprKind::Resize { arg, width, signed }
                if arena.get(arg).ty.bit_width() == Some(width) && arena.get(arg).ty.is_signed() == signed =>
            {
                eid = arg;
            }
            _ => return eid,
        }
    }
}

fn exprs_structurally_eq(arena: &ExprArena, a: ExprId, b: ExprId) -> bool {
    let a = peel_coercions(arena, a);
    let b = peel_coercions(arena, b);
    if a == b {
        return true;
    }
    match (&arena.get(a).kind, &arena.get(b).kind) {
        (ExprKind::Symbol(x), ExprKind::Symbol(y)) => x == y,
        (ExprKind::Local(x), ExprKind::Local(y)) => x == y,
        (ExprKind::Const(x), ExprKind::Const(y)) => x == y,
        (ExprKind::Unary { op: o1, arg: a1 }, ExprKind::Unary { op: o2, arg: a2 }) => {
            o1 == o2 && exprs_structurally_eq(arena, *a1, *a2)
        }
        (ExprKind::Binary { op: o1, lhs: l1, rhs: r1 }, ExprKind::Binary { op: o2, lhs: l2, rhs: r2 }) => {
            o1 == o2 && exprs_structurally_eq(arena, *l1, *l2) && exprs_structurally_eq(arena, *r1, *r2)
        }
        (ExprKind::BitSelect { base: b1, index: i1, .. }, ExprKind::BitSelect { base: b2, index: i2, .. }) => {
            exprs_structurally_eq(arena, *b1, *b2) && exprs_structurally_eq(arena, *i1, *i2)
        }
        (
            ExprKind::PartSelect { base: b1, msb: m1, lsb: l1, .. },
            ExprKind::PartSelect { base: b2, msb: m2, lsb: l2, .. },
        ) => m1 == m2 && l1 == l2 && exprs_structurally_eq(arena, *b1, *b2),
        (ExprKind::Member { base: b1, field: f1, .. }, ExprKind::Member { base: b2, field: f2, .. }) => {
            f1 == f2 && exprs_structurally_eq(arena, *b1, *b2)
        }
        _ => false,
    }
}

fn collect_conjuncts(arena: &ExprArena, eid: ExprId, out: &mut Vec<ExprId>) {
    let e = peel_coercions(arena, eid);
    match arena.get(e).kind {
        ExprKind::Binary { op: BinaryOp::LogAnd, lhs, rhs } => {
            collect_conjuncts(arena, lhs, out);
            collect_conjuncts(arena, rhs, out);
        }
        ExprKind::Binary { op: BinaryOp::BitAnd, lhs, rhs } if arena.get(e).ty.bit_width() == Some(1) => {
            collect_conjuncts(arena, lhs, out);
            collect_conjuncts(arena, rhs, out);
        }
        _ => out.push(e),
    }
}

fn is_negation_pair(arena: &ExprArena, a: ExprId, b: ExprId) -> bool {
    let a = peel_coercions(arena, a);
    let b = peel_coercions(arena, b);
    let unwrap_not = |x: ExprId| -> Option<ExprId> {
        match arena.get(x).kind {
            ExprKind::Unary { op: UnaryOp::LogNot, arg } => Some(arg),
            ExprKind::Unary { op: UnaryOp::BitNot, arg } if arena.get(arg).ty.bit_width() == Some(1) => Some(arg),
            _ => None,
        }
    };
    if let Some(na) = unwrap_not(a) {
        if exprs_structurally_eq(arena, na, b) {
            return true;
        }
    }
    if let Some(nb) = unwrap_not(b) {
        if exprs_structurally_eq(arena, nb, a) {
            return true;
        }
    }
    match (&arena.get(a).kind, &arena.get(b).kind) {
        (
            ExprKind::Binary { op: BinaryOp::Eq, lhs: l1, rhs: r1 },
            ExprKind::Binary { op: BinaryOp::Neq, lhs: l2, rhs: r2 },
        )
        | (
            ExprKind::Binary { op: BinaryOp::Neq, lhs: l1, rhs: r1 },
            ExprKind::Binary { op: BinaryOp::Eq, lhs: l2, rhs: r2 },
        ) => {
            (exprs_structurally_eq(arena, *l1, *l2) && exprs_structurally_eq(arena, *r1, *r2))
                || (exprs_structurally_eq(arena, *l1, *r2) && exprs_structurally_eq(arena, *r1, *l2))
        }
        (
            ExprKind::Binary { op: BinaryOp::Eq, lhs: l1, rhs: r1 },
            ExprKind::Binary { op: BinaryOp::Eq, lhs: l2, rhs: r2 },
        ) => {
            let cmp_diff = |var1, c1, var2, c2| {
                let (Some((w1, s1, _)), Some((w2, s2, _)), Some((cw1, cs1, _)), Some((cw2, cs2, _))) = (
                    arena.get(var1).ty.integral_shape(),
                    arena.get(var2).ty.integral_shape(),
                    arena.get(c1).ty.integral_shape(),
                    arena.get(c2).ty.integral_shape(),
                ) else {
                    return false;
                };
                w1 == w2
                    && w1 == cw1
                    && w2 == cw2
                    && s1 == s2
                    && s1 == cs1
                    && s2 == cs2
                    && exprs_structurally_eq(arena, var1, var2)
                    && match (&arena.get(c1).cval, &arena.get(c2).cval) {
                        (Some(v1), Some(v2)) if v1.known() && v2.known() => v1.bits_v() != v2.bits_v(),
                        _ => false,
                    }
            };
            cmp_diff(*l1, *r1, *l2, *r2)
                || cmp_diff(*r1, *l1, *l2, *r2)
                || cmp_diff(*l1, *r1, *r2, *l2)
                || cmp_diff(*r1, *l1, *r2, *l2)
        }
        _ => false,
    }
}

fn are_mutually_exclusive(arena: &ExprArena, a: ExprId, b: ExprId) -> bool {
    let mut ca = Vec::new();
    let mut cb = Vec::new();
    collect_conjuncts(arena, a, &mut ca);
    collect_conjuncts(arena, b, &mut cb);
    for &xa in &ca {
        for &xb in &cb {
            if is_negation_pair(arena, xa, xb) {
                return true;
            }
        }
    }
    false
}

/// Extracts a single-tick start guard `(cond, assigns)` from `seq` if `seq` is `Bool` or
/// `MatchItems { Bool, assigns, calls: [] }`.
fn extract_single_tick_match(seq: &SeqExpr) -> Option<(ExprId, Vec<(LocalId, ExprId)>)> {
    match seq {
        SeqExpr::Bool(e) => Some((*e, Vec::new())),
        SeqExpr::MatchItems { seq: inner, assigns, calls } if calls.is_empty() => {
            let (e, mut inner_assigns) = extract_single_tick_match(inner)?;
            inner_assigns.extend(assigns.iter().copied());
            Some((e, inner_assigns))
        }
        _ => None,
    }
}

/// Collects mutually exclusive 1-tick branches `(cond, assigns)` from an `Or`-tree of 1-tick
/// match items, returning the stripped pure boolean `SeqExpr` alongside the branches.
fn extract_det_step_branches(seq: &SeqExpr, out: &mut Vec<(ExprId, Vec<(LocalId, ExprId)>)>) -> Option<SeqExpr> {
    match seq {
        SeqExpr::Or(a, b) => {
            let sa = extract_det_step_branches(a, out)?;
            let sb = extract_det_step_branches(b, out)?;
            Some(SeqExpr::Or(Box::new(sa), Box::new(sb)))
        }
        _ => {
            let (cond, assigns) = extract_single_tick_match(seq)?;
            out.push((cond, assigns));
            Some(SeqExpr::Bool(cond))
        }
    }
}

/// Extracted deterministic loop update specification for a single repeating counting phase.
struct LoopExtract {
    /// Rewritten loop `SeqExpr` with all `MatchItems` stripped.
    stripped: SeqExpr,
    /// Per-local `(upd_cond, upd_rhs)` updates executed on ticks while the loop is active.
    updates: HashMap<LocalId, (Option<ExprId>, ExprId)>,
    /// If `Some(fc)`, the loop exits deterministically on the first tick where `fc` fires (`[->1]`).
    freeze_on: Option<ExprId>,
    /// Minimum iteration count of the repetition (`range.min`).
    min_reps: u32,
}

fn extract_counting_loop(
    arena: &mut ExprArena,
    seq: &SeqExpr,
    ty_by_id: &HashMap<LocalId, RtlType>,
    loc: Loc,
) -> Option<LoopExtract> {
    let SeqExpr::Repeat { kind, range, seq: body } = seq else {
        return None;
    };
    if !seq_has_match_items(body) {
        return None;
    }
    match kind {
        RepeatKind::Consecutive => {
            let mut branches = Vec::new();
            let stripped_body = extract_det_step_branches(body, &mut branches)?;
            // Pairwise mutual exclusion when > 1 branch so at most one update fires per tick.
            for i in 0..branches.len() {
                for j in (i + 1)..branches.len() {
                    if !are_mutually_exclusive(arena, branches[i].0, branches[j].0) {
                        return None;
                    }
                }
            }
            let updates = build_branch_updates(arena, &branches, ty_by_id, loc)?;
            if updates.is_empty() {
                return None;
            }
            Some(LoopExtract {
                stripped: SeqExpr::Repeat { kind: *kind, range: *range, seq: Box::new(stripped_body) },
                updates,
                freeze_on: None,
                min_reps: range.min,
            })
        }
        RepeatKind::Goto if *range == CycleRange::exact(1) => {
            let (cond, assigns) = extract_single_tick_match(body)?;
            if assigns.is_empty() {
                return None;
            }
            let updates = build_branch_updates(arena, &[(cond, assigns)], ty_by_id, loc)?;
            if updates.is_empty() {
                return None;
            }
            Some(LoopExtract {
                stripped: SeqExpr::Repeat { kind: *kind, range: *range, seq: Box::new(SeqExpr::Bool(cond)) },
                updates,
                freeze_on: Some(cond),
                min_reps: range.min,
            })
        }
        _ => None,
    }
}

fn build_branch_updates(
    arena: &mut ExprArena,
    branches: &[(ExprId, Vec<(LocalId, ExprId)>)],
    ty_by_id: &HashMap<LocalId, RtlType>,
    loc: Loc,
) -> Option<HashMap<LocalId, (Option<ExprId>, ExprId)>> {
    // Check that within each branch, each local is assigned at most once, and collect per-local arms.
    let mut per_local: HashMap<LocalId, Vec<(ExprId, ExprId)>> = HashMap::new();
    for (cond, assigns) in branches {
        let mut seen_in_branch = HashSet::new();
        for &(lid, rhs) in assigns {
            if !seen_in_branch.insert(lid) || !ty_by_id.contains_key(&lid) {
                return None;
            }
            per_local.entry(lid).or_default().push((*cond, rhs));
        }
    }
    let mut out = HashMap::new();
    for (lid, arms) in per_local {
        let ty = ty_by_id.get(&lid)?.clone();
        if arms.len() == 1 {
            let (c, rhs) = arms[0];
            let cond_opt =
                if arena.get(c).cval.as_ref().is_some_and(|cv| cv.known() && cv.is_true()) { None } else { Some(c) };
            out.insert(lid, (cond_opt, rhs));
        } else {
            // Multiple mutually exclusive branches updating the same local:
            // upd_cond = c0 || c1 || ..., upd_rhs = c0 ? r0 : (c1 ? r1 : ... : rk)
            let mut combined_cond = arms[0].0;
            for &(c, _) in &arms[1..] {
                combined_cond = arena.alloc(
                    ExprKind::Binary { op: BinaryOp::LogOr, lhs: combined_cond, rhs: c },
                    RtlType::Integral { width: 1, signed: false, four_state: false },
                    None,
                    loc,
                );
            }
            let mut rhs_acc = arms.last()?.1;
            for &(c, r) in arms[..arms.len() - 1].iter().rev() {
                rhs_acc =
                    arena.alloc(ExprKind::Cond { cond: c, then_val: r, else_val: rhs_acc }, ty.clone(), None, loc);
            }
            out.insert(lid, (Some(combined_cond), rhs_acc));
        }
    }
    Some(out)
}

/// Returns `true` when `seq` reads SVA locals ONLY on its first tick (0 cycles elapsed from start)
/// and contains no `MatchItems`.
fn seq_reads_locals_only_on_first_tick(arena: &ExprArena, seq: &SeqExpr, sva_ids: &HashSet<LocalId>) -> bool {
    if seq_has_match_items(seq) {
        return false;
    }
    if !seq_mentions_locals(arena, seq, sva_ids) {
        return true;
    }
    match seq {
        SeqExpr::Bool(_) => true,
        SeqExpr::Fusion(a, b) => {
            seq_reads_locals_only_on_first_tick(arena, a, sva_ids) && !seq_mentions_locals(arena, b, sva_ids)
        }
        SeqExpr::Delay { lhs: Some(l), rhs, .. } => {
            seq_reads_locals_only_on_first_tick(arena, l, sva_ids) && !seq_mentions_locals(arena, rhs, sva_ids)
        }
        SeqExpr::Or(a, b) | SeqExpr::And(a, b) => {
            seq_reads_locals_only_on_first_tick(arena, a, sva_ids)
                && seq_reads_locals_only_on_first_tick(arena, b, sva_ids)
        }
        _ => false,
    }
}

fn prop_reads_locals_only_on_first_tick(arena: &ExprArena, prop: &PropExpr, sva_ids: &HashSet<LocalId>) -> bool {
    if prop_has_match_items(prop) {
        return false;
    }
    match prop {
        PropExpr::Seq(s) | PropExpr::Strong(s) | PropExpr::Weak(s) => {
            seq_reads_locals_only_on_first_tick(arena, s, sva_ids)
        }
        PropExpr::Not(p) | PropExpr::Clocked { prop: p, .. } => prop_reads_locals_only_on_first_tick(arena, p, sva_ids),
        PropExpr::And(a, b) | PropExpr::Or(a, b) | PropExpr::Implies(a, b) | PropExpr::Iff(a, b) => {
            prop_reads_locals_only_on_first_tick(arena, a, sva_ids)
                && prop_reads_locals_only_on_first_tick(arena, b, sva_ids)
        }
        PropExpr::IfElse { then_prop, else_prop, .. } => {
            prop_reads_locals_only_on_first_tick(arena, then_prop, sva_ids)
                && else_prop.as_deref().is_none_or(|e| prop_reads_locals_only_on_first_tick(arena, e, sva_ids))
        }
        _ => false,
    }
}

/// Conservative IEEE 1800-2023 §16.9.2.1 empty-match predicate for [`SeqExpr`].
/// Returns `true` if `seq` can admit an empty match.
fn seq_can_match_empty(seq: &SeqExpr) -> bool {
    match seq {
        SeqExpr::Bool(_) | SeqExpr::Fusion(_, _) => false,
        SeqExpr::Delay { range, lhs: None, rhs } => range.min == 0 && seq_can_match_empty(rhs),
        SeqExpr::Delay { range, lhs: Some(l), rhs } => {
            range.min <= 1 && seq_can_match_empty(l) && seq_can_match_empty(rhs)
        }
        SeqExpr::Repeat { range, seq: inner, .. } => range.min == 0 || seq_can_match_empty(inner),
        SeqExpr::Or(a, b) => seq_can_match_empty(a) || seq_can_match_empty(b),
        SeqExpr::And(a, b) | SeqExpr::Intersect(a, b) | SeqExpr::Within(a, b) => {
            seq_can_match_empty(a) && seq_can_match_empty(b)
        }
        SeqExpr::FirstMatch(inner)
        | SeqExpr::Clocked { seq: inner, .. }
        | SeqExpr::MatchItems { seq: inner, .. }
        | SeqExpr::Throughout { seq: inner, .. } => seq_can_match_empty(inner),
    }
}

type LeadingStartSplit = (ExprId, Vec<(LocalId, ExprId)>, bool, SeqExpr);

/// Splits a sequence `seq` of the form `(start_item) ##0 rest` or `(start_item) ##1 rest` into
/// `(start_cond, start_assigns, is_next_tick, rest_seq)` handling both left- and right-associated
/// trees while rejecting invalid IEEE 1800-2023 §16.9.2.1 reassociation between `##0` and `##>=1`
/// across nullable (`seq_can_match_empty`) intermediate sequences.
fn split_leading_start_seq(seq: &SeqExpr) -> Option<LeadingStartSplit> {
    match seq {
        SeqExpr::Fusion(l, r) => {
            if let Some((sc, sa)) = extract_single_tick_match(l) {
                return Some((sc, sa, false, (**r).clone()));
            }
            if let Some((sc, sa, nxt, l_rest)) = split_leading_start_seq(l) {
                if nxt && seq_can_match_empty(&l_rest) {
                    return None;
                }
                return Some((sc, sa, nxt, SeqExpr::Fusion(Box::new(l_rest), r.clone())));
            }
            None
        }
        SeqExpr::Delay { range, lhs: Some(l), rhs: r } => {
            if *range == CycleRange::exact(1) {
                if let Some((sc, sa)) = extract_single_tick_match(l) {
                    return Some((sc, sa, true, (**r).clone()));
                }
            }
            if *range == CycleRange::exact(0) {
                if let Some((sc, sa)) = extract_single_tick_match(l) {
                    return Some((sc, sa, false, (**r).clone()));
                }
            }
            if let Some((sc, sa, nxt, l_rest)) = split_leading_start_seq(l) {
                let outer_is_zero = *range == CycleRange::exact(0);
                if (!nxt != outer_is_zero) && seq_can_match_empty(&l_rest) {
                    return None;
                }
                return Some((
                    sc,
                    sa,
                    nxt,
                    SeqExpr::Delay { range: *range, lhs: Some(Box::new(l_rest)), rhs: r.clone() },
                ));
            }
            None
        }
        _ => None,
    }
}

fn prop_mentions_locals(arena: &ExprArena, prop: &PropExpr, sva_ids: &HashSet<LocalId>) -> bool {
    match prop {
        PropExpr::Seq(s) | PropExpr::Strong(s) | PropExpr::Weak(s) => seq_mentions_locals(arena, s, sva_ids),
        PropExpr::Not(p)
        | PropExpr::Nexttime { prop: p, .. }
        | PropExpr::Always { prop: p, .. }
        | PropExpr::Eventually { prop: p, .. }
        | PropExpr::Clocked { prop: p, .. } => prop_mentions_locals(arena, p, sva_ids),
        PropExpr::AcceptOn { cond, prop: p, .. } => {
            expr_mentions_locals(arena, *cond, sva_ids) || prop_mentions_locals(arena, p, sva_ids)
        }
        PropExpr::And(a, b)
        | PropExpr::Or(a, b)
        | PropExpr::Implies(a, b)
        | PropExpr::Iff(a, b)
        | PropExpr::Until { lhs: a, rhs: b, .. } => {
            prop_mentions_locals(arena, a, sva_ids) || prop_mentions_locals(arena, b, sva_ids)
        }
        PropExpr::OverlappedImplication { lhs, rhs }
        | PropExpr::NonOverlappedImplication { lhs, rhs }
        | PropExpr::FollowedBy { lhs, rhs, .. } => {
            seq_mentions_locals(arena, lhs, sva_ids) || prop_mentions_locals(arena, rhs, sva_ids)
        }
        PropExpr::IfElse { cond, then_prop, else_prop } => {
            expr_mentions_locals(arena, *cond, sva_ids)
                || prop_mentions_locals(arena, then_prop, sva_ids)
                || else_prop.as_deref().is_some_and(|e| prop_mentions_locals(arena, e, sva_ids))
        }
    }
}

/// Analyzes a counting sequence `loop_seq` optionally followed by `##0 tail` or `##1 tail`.
struct AnalyzedCountSeq {
    rewritten: SeqExpr,
    updates: HashMap<LocalId, (Option<ExprId>, ExprId)>,
    freeze_on: Option<ExprId>,
    /// `true` when `freeze_on.is_some()` (safe for arbitrary post-sequence reads).
    safe_for_multitick_post: bool,
    /// `true` when post-sequence reads on the same tick (`|->` / `##0`) must use `after_local_id`.
    post_reads_after: bool,
    /// `true` for a direct unfrozen counting loop with `range.min == 0` (ambiguous under `##0`).
    direct_loop_min_zero: bool,
    /// `true` when there is no tail or the `##1` tail is strictly single-tick (`SeqExpr::Bool`).
    tail_is_single_tick: bool,
}

fn analyze_counting_seq(
    arena: &mut ExprArena,
    seq: &SeqExpr,
    ty_by_id: &HashMap<LocalId, RtlType>,
    after_env: &HashMap<LocalId, ExprId>,
    sva_ids: &HashSet<LocalId>,
    loc: Loc,
) -> Option<AnalyzedCountSeq> {
    // Direct loop: `loop_seq` (no tail)
    if let Some(le) = extract_counting_loop(arena, seq, ty_by_id, loc) {
        let is_frozen = le.freeze_on.is_some();
        return Some(AnalyzedCountSeq {
            rewritten: le.stripped,
            updates: le.updates,
            freeze_on: le.freeze_on,
            safe_for_multitick_post: is_frozen,
            // IEEE 1800-2023 §16.10: match item at tick `k` executes before overlapped `|->` RHS evaluates at tick `k`.
            post_reads_after: true,
            direct_loop_min_zero: !is_frozen && le.min_reps == 0,
            tail_is_single_tick: true,
        });
    }
    // `loop_seq ##1 tail`
    if let SeqExpr::Delay { range, lhs: Some(l), rhs: r } = seq {
        if *range == CycleRange::exact(1) {
            if let Some(le) = extract_counting_loop(arena, l, ty_by_id, loc) {
                if seq_has_match_items(r) {
                    return None;
                }
                let mut r_new = (**r).clone();
                let tail_is_single_tick = matches!(r.as_ref(), SeqExpr::Bool(_));
                if le.freeze_on.is_some() {
                    if !subst_seq_direct(arena, &mut r_new, after_env, sva_ids) {
                        return None;
                    }
                    return Some(AnalyzedCountSeq {
                        rewritten: SeqExpr::Delay {
                            range: *range,
                            lhs: Some(Box::new(le.stripped)),
                            rhs: Box::new(r_new),
                        },
                        updates: le.updates,
                        freeze_on: le.freeze_on,
                        safe_for_multitick_post: true,
                        post_reads_after: true,
                        direct_loop_min_zero: false,
                        tail_is_single_tick,
                    });
                }
                // Unfrozen loop followed by `##1 tail`: `tail` may only read locals on its immediate
                // first tick (`cnt_before`), and must be single-tick if post-reads follow.
                if !seq_reads_locals_only_on_first_tick(arena, r, sva_ids) {
                    return None;
                }
                return Some(AnalyzedCountSeq {
                    rewritten: SeqExpr::Delay { range: *range, lhs: Some(Box::new(le.stripped)), rhs: Box::new(r_new) },
                    updates: le.updates,
                    freeze_on: None,
                    safe_for_multitick_post: false,
                    post_reads_after: false,
                    direct_loop_min_zero: false,
                    tail_is_single_tick,
                });
            }
        }
    }
    // `loop_seq ##0 tail` (valid when `freeze_on.is_some()`, e.g. `(beat, cnt = cnt + 1)[->1] ##0 (cnt == 1)`)
    if let SeqExpr::Fusion(l, r) = seq {
        if let Some(le) = extract_counting_loop(arena, l, ty_by_id, loc) {
            if le.freeze_on.is_none() || seq_has_match_items(r) {
                return None;
            }
            let mut r_new = (**r).clone();
            if !subst_seq_direct(arena, &mut r_new, after_env, sva_ids) {
                return None;
            }
            return Some(AnalyzedCountSeq {
                rewritten: SeqExpr::Fusion(Box::new(le.stripped), Box::new(r_new)),
                updates: le.updates,
                freeze_on: le.freeze_on,
                safe_for_multitick_post: true,
                post_reads_after: true,
                direct_loop_min_zero: false,
                tail_is_single_tick: matches!(r.as_ref(), SeqExpr::Bool(_)),
            });
        }
    }
    None
}

/// Pass C: single-thread witness-picked stateful local counter lowering for `Assert` / `Cover`.
fn try_desugar_stateful_local_counters(
    arena: &mut ExprArena,
    prop: &mut BoundProperty,
    sva_ids: &HashSet<LocalId>,
) -> Option<StatefulLocalPlan> {
    if !matches!(prop.kind, PropKind::Assert | PropKind::Cover) {
        return None;
    }
    if crate::sva_multiclk::prop_has_clocked(&prop.expr) {
        return None;
    }
    if prop_has_first_match_with_locals(arena, &prop.expr, sva_ids) {
        return None;
    }
    let mut ty_by_id: HashMap<LocalId, RtlType> = HashMap::new();
    let mut decl_inits: HashMap<LocalId, ExprId> = HashMap::new();
    for (lid, ty, init_opt) in &prop.sva_locals {
        ty.integral_shape()?;
        ty_by_id.insert(*lid, ty.clone());
        if let Some(ie) = init_opt {
            if expr_mentions_locals(arena, *ie, sva_ids) {
                return None;
            }
            decl_inits.insert(*lid, *ie);
        }
    }

    let loc = prop.loc;
    let mut next_lid = max_local_id(arena, prop).checked_add(1)?;
    let take_local_id = LocalId(next_lid);
    next_lid = next_lid.checked_add(1)?;
    let take_expr = arena.alloc(
        ExprKind::Local(take_local_id),
        RtlType::Integral { width: 1, signed: false, four_state: false },
        None,
        loc,
    );

    let mut after_ids: HashMap<LocalId, LocalId> = HashMap::new();
    let mut after_env: HashMap<LocalId, ExprId> = HashMap::new();
    for (lid, ty, _) in &prop.sva_locals {
        let aid = LocalId(next_lid);
        next_lid = next_lid.checked_add(1)?;
        after_ids.insert(*lid, aid);
        let aexpr = arena.alloc(ExprKind::Local(aid), ty.clone(), None, loc);
        after_env.insert(*lid, aexpr);
    }

    let mut candidate = prop.expr.clone();
    // Unwrap outer `Clocked` / `AcceptOn` / unbounded `Always` to reach the core property.
    let plan = rewrite_stateful_core(
        arena,
        &mut candidate,
        prop.kind,
        &ty_by_id,
        &decl_inits,
        &after_ids,
        &after_env,
        sva_ids,
        take_local_id,
        take_expr,
        loc,
    )?;

    if prop_has_match_items(&candidate) {
        return None;
    }
    prop.expr = candidate;
    Some(plan)
}

#[allow(clippy::too_many_arguments)]
fn rewrite_stateful_core(
    arena: &mut ExprArena,
    prop: &mut PropExpr,
    kind: PropKind,
    ty_by_id: &HashMap<LocalId, RtlType>,
    decl_inits: &HashMap<LocalId, ExprId>,
    after_ids: &HashMap<LocalId, LocalId>,
    after_env: &HashMap<LocalId, ExprId>,
    sva_ids: &HashSet<LocalId>,
    take_local_id: LocalId,
    take_expr: ExprId,
    loc: Loc,
) -> Option<StatefulLocalPlan> {
    match prop {
        PropExpr::Clocked { prop: inner, .. } => rewrite_stateful_core(
            arena,
            inner,
            kind,
            ty_by_id,
            decl_inits,
            after_ids,
            after_env,
            sva_ids,
            take_local_id,
            take_expr,
            loc,
        ),
        PropExpr::AcceptOn { cond, prop: inner, .. } => {
            if expr_mentions_locals(arena, *cond, sva_ids) {
                return None;
            }
            rewrite_stateful_core(
                arena,
                inner,
                kind,
                ty_by_id,
                decl_inits,
                after_ids,
                after_env,
                sva_ids,
                take_local_id,
                take_expr,
                loc,
            )
        }
        PropExpr::Always { range, prop: inner, .. } if range.min == 0 && range.max == CycleBound::Unbounded => {
            rewrite_stateful_core(
                arena,
                inner,
                kind,
                ty_by_id,
                decl_inits,
                after_ids,
                after_env,
                sva_ids,
                take_local_id,
                take_expr,
                loc,
            )
        }
        PropExpr::OverlappedImplication { .. } | PropExpr::NonOverlappedImplication { .. } => {
            let overlapped = matches!(prop, PropExpr::OverlappedImplication { .. });
            let (lhs, rhs) = match prop {
                PropExpr::OverlappedImplication { lhs, rhs } | PropExpr::NonOverlappedImplication { lhs, rhs } => {
                    (lhs, rhs)
                }
                _ => unreachable!(),
            };

            // Case 1: `lhs` is single-tick `(start [, inits])` and `rhs` holds the counting sequence.
            if let Some((start_cond, start_assigns)) = extract_single_tick_match(lhs) {
                if expr_mentions_locals(arena, start_cond, sva_ids) {
                    return None;
                }
                let (is_strong, is_weak, rhs_seq_opt) = match rhs.as_ref() {
                    PropExpr::Seq(s) => (false, false, Some(s.clone())),
                    PropExpr::Strong(s) => (true, false, Some(s.clone())),
                    PropExpr::Weak(s) => (false, true, Some(s.clone())),
                    _ => (false, false, None),
                };
                if let Some(mut rhs_seq) = rhs_seq_opt {
                    let mut eff_assigns = start_assigns;
                    let loop_next = !overlapped;

                    // Allow optional overlapped `(1'b1, cnt = 0) ##0 rest` at start of RHS ONLY when
                    // `sc2` is statically constant `true` AND `fr` cannot match empty (IEEE §16.9.2.1:
                    // `1'b1 ##0 empty` has no match, so peeling `fl` over a nullable `fr` would be unsound).
                    if overlapped && !loop_next {
                        if let SeqExpr::Fusion(fl, fr) = &rhs_seq {
                            if let Some((sc2, sa2)) = extract_single_tick_match(fl) {
                                let sc2_const_true =
                                    arena.get(sc2).cval.as_ref().is_some_and(|cv| cv.known() && cv.is_true());
                                if !sa2.is_empty() && sc2_const_true && !seq_can_match_empty(fr) {
                                    eff_assigns.extend(sa2);
                                    rhs_seq = (**fr).clone();
                                }
                            }
                        }
                    }

                    if let Some(ac) = analyze_counting_seq(arena, &rhs_seq, ty_by_id, after_env, sva_ids, loc) {
                        let vars = finalize_stateful_vars(
                            arena,
                            ty_by_id,
                            decl_inits,
                            &eff_assigns,
                            after_ids,
                            &ac.updates,
                            ac.freeze_on,
                            sva_ids,
                            loc,
                        )?;
                        *lhs = SeqExpr::Bool(take_expr);
                        **rhs = if is_strong {
                            PropExpr::Strong(ac.rewritten)
                        } else if is_weak {
                            PropExpr::Weak(ac.rewritten)
                        } else {
                            PropExpr::Seq(ac.rewritten)
                        };
                        return Some(StatefulLocalPlan {
                            take_local_id,
                            start_cond,
                            loop_starts_next_tick: loop_next,
                            vars,
                        });
                    }
                }
            }

            // Case 2: `lhs` is `(start [, inits]) ##0/##1 counting_seq` and `rhs` reads the counter.
            if let Some((start_cond, start_assigns, loop_next, rest_lhs)) = split_leading_start_seq(lhs) {
                if expr_mentions_locals(arena, start_cond, sva_ids) || prop_has_match_items(rhs) {
                    return None;
                }
                let ac = analyze_counting_seq(arena, &rest_lhs, ty_by_id, after_env, sva_ids, loc)?;
                let mut rhs_new = (**rhs).clone();
                if ac.safe_for_multitick_post {
                    if ac.post_reads_after && !subst_prop_direct(arena, &mut rhs_new, after_env, sva_ids) {
                        return None;
                    }
                } else {
                    // Unfrozen loop:
                    // - Reject ambiguous simultaneous 0-iter and 1-iter match on t=0 (`!loop_next && direct_loop_min_zero`).
                    // - Reject multi-tick tail if `rhs` reads any local (counter mutates during multi-tick tail).
                    // - Only safe for overlapped `|->` with single-tick `rhs`.
                    if !overlapped
                        || (!loop_next && ac.direct_loop_min_zero)
                        || (!ac.tail_is_single_tick && prop_mentions_locals(arena, &rhs_new, sva_ids))
                        || !prop_reads_locals_only_on_first_tick(arena, &rhs_new, sva_ids)
                    {
                        return None;
                    }
                    if ac.post_reads_after && !subst_prop_direct(arena, &mut rhs_new, after_env, sva_ids) {
                        return None;
                    }
                }
                let vars = finalize_stateful_vars(
                    arena,
                    ty_by_id,
                    decl_inits,
                    &start_assigns,
                    after_ids,
                    &ac.updates,
                    ac.freeze_on,
                    sva_ids,
                    loc,
                )?;
                let new_lhs = if loop_next {
                    SeqExpr::Delay {
                        range: CycleRange::exact(1),
                        lhs: Some(Box::new(SeqExpr::Bool(take_expr))),
                        rhs: Box::new(ac.rewritten),
                    }
                } else {
                    SeqExpr::Fusion(Box::new(SeqExpr::Bool(take_expr)), Box::new(ac.rewritten))
                };
                *lhs = new_lhs;
                **rhs = rhs_new;
                return Some(StatefulLocalPlan { take_local_id, start_cond, loop_starts_next_tick: loop_next, vars });
            }

            None
        }
        PropExpr::Seq(s) | PropExpr::Strong(s) | PropExpr::Weak(s) => {
            // Case 3: Bare sequence `(start [, inits]) ##0/##1 counting_seq` — strictly `Cover`
            // (placing witness-picked `take` in positive position of an `Assert` would be unsound).
            if kind != PropKind::Cover {
                return None;
            }
            let (start_cond, start_assigns, loop_next, rest) = split_leading_start_seq(s)?;
            if expr_mentions_locals(arena, start_cond, sva_ids) {
                return None;
            }
            let ac = analyze_counting_seq(arena, &rest, ty_by_id, after_env, sva_ids, loc)?;
            let vars = finalize_stateful_vars(
                arena,
                ty_by_id,
                decl_inits,
                &start_assigns,
                after_ids,
                &ac.updates,
                ac.freeze_on,
                sva_ids,
                loc,
            )?;
            let new_s = if loop_next {
                SeqExpr::Delay {
                    range: CycleRange::exact(1),
                    lhs: Some(Box::new(SeqExpr::Bool(take_expr))),
                    rhs: Box::new(ac.rewritten),
                }
            } else {
                SeqExpr::Fusion(Box::new(SeqExpr::Bool(take_expr)), Box::new(ac.rewritten))
            };
            *s = new_s;
            Some(StatefulLocalPlan { take_local_id, start_cond, loop_starts_next_tick: loop_next, vars })
        }
        _ => None,
    }
}

#[allow(clippy::too_many_arguments)]
fn finalize_stateful_vars(
    arena: &mut ExprArena,
    ty_by_id: &HashMap<LocalId, RtlType>,
    decl_inits: &HashMap<LocalId, ExprId>,
    start_assigns: &[(LocalId, ExprId)],
    after_ids: &HashMap<LocalId, LocalId>,
    updates: &HashMap<LocalId, (Option<ExprId>, ExprId)>,
    freeze_on: Option<ExprId>,
    sva_ids: &HashSet<LocalId>,
    loc: Loc,
) -> Option<Vec<StatefulLocalVar>> {
    let mut start_map: HashMap<LocalId, ExprId> = decl_inits.clone();
    for &(lid, rhs) in start_assigns {
        if expr_mentions_locals(arena, rhs, sva_ids) {
            return None;
        }
        start_map.insert(lid, rhs);
    }
    if let Some(fc) = freeze_on {
        if expr_mentions_locals(arena, fc, sva_ids) {
            return None;
        }
    }
    let mutating_ids: HashSet<LocalId> = updates.keys().copied().collect();
    let mut vars = Vec::with_capacity(ty_by_id.len());
    let mut ids: Vec<LocalId> = ty_by_id.keys().copied().collect();
    ids.sort_by_key(|l| l.0);
    for lid in ids {
        let ty = ty_by_id.get(&lid)?.clone();
        let init_expr = *start_map.get(&lid)?;
        let after_local_id = *after_ids.get(&lid)?;
        let (upd_cond, upd_rhs) = match updates.get(&lid) {
            Some(&(uc, ur)) => {
                if let Some(c) = uc {
                    if expr_mentions_locals(arena, c, sva_ids) {
                        return None;
                    }
                }
                // Reject cross-local sequential dependencies between mutating locals
                // (e.g. `a = a + 1, b = a + 1` where `b` expects post-update `a`), while
                // allowing self-references (`lid == lid`) and immutable captured locals.
                let other_mutating: HashSet<LocalId> =
                    mutating_ids.iter().copied().filter(|&other| other != lid).collect();
                if !other_mutating.is_empty() && expr_mentions_locals(arena, ur, &other_mutating) {
                    return None;
                }
                (uc, ur)
            }
            None => {
                // Local captured at start and never modified in the loop: hold its captured value.
                let self_ref = arena.alloc(ExprKind::Local(lid), ty.clone(), None, loc);
                (None, self_ref)
            }
        };
        vars.push(StatefulLocalVar { local_id: lid, ty, after_local_id, init_expr, upd_cond, upd_rhs, freeze_on });
    }
    Some(vars)
}
