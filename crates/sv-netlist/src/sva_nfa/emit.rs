//! Netlist lowering pass for planned SVA automata (`emit_automaton`, `emit_sticky_always_trigger`).
//!
//! # Architecture & Invariants
//!
//! - Lowers `GuardPool` boolean DAGs directly into `NetOp` gates on [`Netlist`],
//!   memoizing each guard node once per emission environment.
//! - Safety consequents emit immediate [`CheckKind`] monitors; liveness consequents emit
//!   free witness-picker monitors for `assert` and Miyano-Hayashi breakpoint monitors for
//!   `assume`.

use sv_semantic::{BoundProperty, CVal, ExprId, Loc, PropKind, SeqExpr, SvaEdge};

use crate::ir::{
    AsyncReset, CheckKind, ClockSpec, Edge, FreeKind, NetOp, Netlist, State, StateId, UndrivenSlice, ValueId, ValueKind,
};
use crate::sva::{Cond, Lookback, Monitor, Plan, PropertyOptions};

use super::dfa::{compute_warm_start, AntecedentPlan, AutomatonPlan, ConsequentDfa, ConsequentPlan};
use super::guard::{GNode, GVar, Guard, GuardPool, LeafTable};
use super::nfa::{NfaSeq, SeqNfaBuilder};
use super::norm::ValAbortSpec;
use super::MAX_NFA_STATES;

pub(crate) struct GuardLowerEnv<'a> {
    pub(crate) inject: ValueId,
    pub(crate) nfa_states: &'a [ValueId],
    pub(crate) pos_leaves: &'a [ValueId],
    pub(crate) neg_leaves: &'a [Option<ValueId>],
}

pub(crate) fn emit_guard(
    nl: &mut Netlist,
    pool: &GuardPool,
    root: Guard,
    env: &GuardLowerEnv<'_>,
    loc: Loc,
) -> ValueId {
    match root {
        Guard::False => nl.sva_const(1, 0, loc),
        Guard::True => nl.sva_const(1, 1, loc),
        Guard::Node(target) => {
            let mut live = vec![false; (target as usize) + 1];
            live[target as usize] = true;
            for i in (0..=(target as usize)).rev() {
                if !live[i] {
                    continue;
                }
                match pool.nodes[i] {
                    GNode::Var(_) => {}
                    GNode::Not(a) => live[a as usize] = true,
                    GNode::And(a, b) | GNode::Or(a, b) => {
                        if let Guard::Node(ja) = a {
                            live[ja as usize] = true;
                        }
                        if let Guard::Node(jb) = b {
                            live[jb as usize] = true;
                        }
                    }
                }
            }
            let mut made: Vec<Option<ValueId>> = vec![None; (target as usize) + 1];
            for i in 0..=(target as usize) {
                if !live[i] {
                    continue;
                }
                let val_of = |nl: &mut Netlist, made: &[Option<ValueId>], g: Guard| match g {
                    Guard::False => nl.sva_const(1, 0, loc),
                    Guard::True => nl.sva_const(1, 1, loc),
                    Guard::Node(j) => made[j as usize].expect("operand emitted before parent"),
                };
                made[i] = Some(match pool.nodes[i] {
                    GNode::Var(GVar::Inject) => env.inject,
                    GNode::Var(GVar::NfaState(s)) => env.nfa_states[s as usize],
                    GNode::Var(GVar::PosLeaf(k)) => env.pos_leaves[k as usize],
                    GNode::Var(GVar::NegLeaf(k)) => env.neg_leaves[k as usize].expect("4-state neg leaf prepared"),
                    GNode::Not(a) => {
                        let va = made[a as usize].expect("operand emitted");
                        nl.sva_op(NetOp::LogNot, vec![va], 1, loc)
                    }
                    GNode::And(a, b) => {
                        let va = val_of(nl, &made, a);
                        let vb = val_of(nl, &made, b);
                        nl.sva_op(NetOp::LogAnd, vec![va, vb], 1, loc)
                    }
                    GNode::Or(a, b) => {
                        let va = val_of(nl, &made, a);
                        let vb = val_of(nl, &made, b);
                        nl.sva_op(NetOp::LogOr, vec![va, vb], 1, loc)
                    }
                });
            }
            made[target as usize].expect("target emitted")
        }
    }
}

pub(crate) fn prepare_leaves(nl: &mut Netlist, tab: &LeafTable, loc: Loc) -> (Vec<ValueId>, Vec<Option<ValueId>>) {
    let mut pos = Vec::with_capacity(tab.exprs.len());
    let mut neg = Vec::with_capacity(tab.exprs.len());
    for &(v, needs_four_neg) in &tab.exprs {
        let b = nl.sva_bool(v, loc);
        pos.push(nl.sva_two_state(b, loc));
        if needs_four_neg {
            let nb = nl.sva_op(NetOp::LogNot, vec![b], 1, loc);
            neg.push(Some(nl.sva_two_state(nb, loc)));
        } else {
            neg.push(None);
        }
    }
    (pos, neg)
}

fn alloc_sva_bit_state(
    nl: &mut Netlist,
    name: String,
    clock: ClockSpec,
    async_reset: Option<AsyncReset>,
    loc: Loc,
) -> (StateId, ValueId) {
    let id = StateId(nl.states.len() as u32);
    let out = nl.sva_value(1, false, ValueKind::StateOut(id), loc);
    nl.states.push(State {
        id,
        name,
        width: 1,
        signed: false,
        four_state: false,
        clock: Some(clock),
        async_reset,
        latch_enable: None,
        model_step: false,
        init: Some(CVal::new(1, false, 0)),
        next: out,
        out,
        loc,
    });
    (id, out)
}

fn disable_async_reset(nl: &mut Netlist, off_now: Option<(ValueId, ValueId)>, loc: Loc) -> Option<AsyncReset> {
    off_now.map(|(d2, _)| {
        let zero = nl.sva_const(1, 0, loc);
        AsyncReset { signal: d2, active_high: true, value: zero }
    })
}

fn warm_gate(nl: &mut Netlist, warm: u32, ticks: Option<(ValueId, u32)>, loc: Loc) -> Option<ValueId> {
    if warm == 0 {
        return None;
    }
    let (counter, width) = ticks.expect("tick counter planned for warm > 0");
    let from = nl.sva_const(width, warm, loc);
    Some(nl.sva_op(NetOp::ULe, vec![from, counter], 1, loc))
}

fn emit_antecedent_start(
    nl: &mut Netlist,
    p: &Plan,
    ant: &AntecedentPlan,
    off_now: Option<(ValueId, ValueId)>,
    ticks: Option<(ValueId, u32)>,
    prefix: &str,
) -> ValueId {
    let loc = p.loc;
    match ant {
        AntecedentPlan::Always { reached } => {
            let mut g = warm_gate(nl, p.warm, ticks, loc);
            if let Some(rv) = *reached {
                let rv_b = nl.sva_bool(rv, loc);
                let rb = nl.sva_two_state(rv_b, loc);
                g = nl.sva_and(g, rb, loc);
            }
            if let Some((_, off)) = off_now {
                g = nl.sva_and(g, off, loc);
            }
            g.unwrap_or_else(|| nl.sva_const(1, 1, loc))
        }
        AntecedentPlan::Bounded { terms, two_state, starts, non_overlapped } => {
            let tmp_plan = Plan {
                kind: p.kind,
                loc,
                clock: p.clock,
                terms: terms.clone(),
                live: Vec::new(),
                two_state: *two_state,
                enable: Cond::True,
                expr: Cond::True,
                disable: p.disable,
                span: 0,
                warm: p.warm,
                until: None,
                automaton: None,
            };
            let mut start = None;
            for &(at, when, first) in starts {
                let mut here = nl.sva_cond_at(&tmp_plan, when, at, loc);
                if let Some(wg) = warm_gate(nl, first, ticks, loc) {
                    here = nl.sva_and(here, wg, loc);
                }
                if let Some((d, off)) = off_now {
                    here = nl.sva_and(here, off, loc);
                    for back in 1..=at {
                        let was = nl.sva_past(d, back, p.clock, loc);
                        let was_off = nl.sva_op(NetOp::LogNot, vec![was], 1, loc);
                        here = nl.sva_and(here, was_off, loc);
                    }
                }
                let here = here.unwrap_or_else(|| nl.sva_const(1, 1, loc));
                start = Some(match start {
                    None => here,
                    Some(s) => nl.sva_op(NetOp::LogOr, vec![s, here], 1, loc),
                });
            }
            let raw = start.unwrap_or_else(|| nl.sva_const(1, 0, loc));
            if *non_overlapped {
                let dis_rst = disable_async_reset(nl, off_now, loc);
                let (sid, sq) = alloc_sva_bit_state(nl, format!("{prefix}_ant_pipe"), p.clock, dis_rst, loc);
                nl.states[sid.0 as usize].next = raw;
                match off_now {
                    Some((_, off)) => nl.sva_op(NetOp::LogAnd, vec![sq, off], 1, loc),
                    None => sq,
                }
            } else {
                raw
            }
        }
        AntecedentPlan::Nfa {
            pool,
            leaf_tab,
            state_next,
            accepts_empty,
            end_now,
            reached,
            non_overlapped,
            pipe_abort_free,
            warm_start,
        } => {
            let mut inj_opt = warm_gate(nl, *warm_start, ticks, loc);
            if let Some(rv) = *reached {
                let rv_b = nl.sva_bool(rv, loc);
                let rb = nl.sva_two_state(rv_b, loc);
                inj_opt = nl.sva_and(inj_opt, rb, loc);
            }
            if let Some((_, off)) = off_now {
                inj_opt = nl.sva_and(inj_opt, off, loc);
            }
            let inject = inj_opt.unwrap_or_else(|| nl.sva_const(1, 1, loc));
            let (pos_leaves, neg_leaves) = prepare_leaves(nl, leaf_tab, loc);
            let dis_rst = disable_async_reset(nl, off_now, loc);
            let mut state_ids = Vec::with_capacity(state_next.len());
            let mut state_outs = Vec::with_capacity(state_next.len());
            for si in 0..state_next.len() {
                let (sid, sq) = alloc_sva_bit_state(nl, format!("{prefix}_ant_{si}"), p.clock, dis_rst, loc);
                state_ids.push(sid);
                state_outs.push(sq);
            }
            let env =
                GuardLowerEnv { inject, nfa_states: &state_outs, pos_leaves: &pos_leaves, neg_leaves: &neg_leaves };
            for (si, &sn) in state_next.iter().enumerate() {
                let mut nxt = emit_guard(nl, pool, sn, &env, loc);
                if let Some((_, off)) = off_now {
                    nxt = nl.sva_op(NetOp::LogAnd, vec![nxt, off], 1, loc);
                }
                nl.states[state_ids[si].0 as usize].next = nxt;
            }
            let mut hit = emit_guard(nl, pool, *end_now, &env, loc);
            if let Some((_, off)) = off_now {
                hit = nl.sva_op(NetOp::LogAnd, vec![hit, off], 1, loc);
            }
            if *non_overlapped {
                let (sid, sq) = alloc_sva_bit_state(nl, format!("{prefix}_ant_pipe"), p.clock, dis_rst, loc);
                nl.states[sid.0 as usize].next = hit;
                let mut delayed = match off_now {
                    Some((_, off)) => nl.sva_op(NetOp::LogAnd, vec![sq, off], 1, loc),
                    None => sq,
                };
                for &ab_v in pipe_abort_free {
                    let ab_raw = nl.sva_bool(ab_v, loc);
                    let ab_b = nl.sva_two_state(ab_raw, loc);
                    let not_ab = nl.sva_op(NetOp::LogNot, vec![ab_b], 1, loc);
                    delayed = nl.sva_op(NetOp::LogAnd, vec![delayed, not_ab], 1, loc);
                }
                if *accepts_empty {
                    let mut emp = inject;
                    for &ab_v in pipe_abort_free {
                        let ab_raw = nl.sva_bool(ab_v, loc);
                        let ab_b = nl.sva_two_state(ab_raw, loc);
                        let not_ab = nl.sva_op(NetOp::LogNot, vec![ab_b], 1, loc);
                        emp = nl.sva_op(NetOp::LogAnd, vec![emp, not_ab], 1, loc);
                    }
                    delayed = nl.sva_op(NetOp::LogOr, vec![delayed, emp], 1, loc);
                }
                delayed
            } else {
                hit
            }
        }
    }
}

#[allow(clippy::type_complexity)]
fn emit_dfa_safety(
    nl: &mut Netlist,
    p: &Plan,
    dfa: &ConsequentDfa,
    start: ValueId,
    off_now: Option<(ValueId, ValueId)>,
    state_prefix: &str,
) -> (ValueId, ValueId, ValueId, Vec<ValueId>, Vec<Vec<ValueId>>, Vec<StateId>) {
    let loc = p.loc;
    let (pos_leaves, neg_leaves) = prepare_leaves(nl, &dfa.leaf_tab, loc);
    let dummy = nl.sva_const(1, 0, loc);
    let env = GuardLowerEnv { inject: dummy, nfa_states: &[], pos_leaves: &pos_leaves, neg_leaves: &neg_leaves };

    let dis_rst = disable_async_reset(nl, off_now, loc);
    let mut dfa_ids = Vec::with_capacity(dfa.num_states);
    let mut dfa_outs = Vec::with_capacity(dfa.num_states);
    for d in 0..dfa.num_states {
        let (sid, sq) = alloc_sva_bit_state(nl, format!("{state_prefix}_{d}"), p.clock, dis_rst, loc);
        dfa_ids.push(sid);
        dfa_outs.push(sq);
    }

    let init_dead_v = emit_guard(nl, &dfa.pool, dfa.init_dead, &env, loc);
    let mut init_to_v = Vec::with_capacity(dfa.num_states);
    for d in 0..dfa.num_states {
        init_to_v.push(emit_guard(nl, &dfa.pool, dfa.init_to[d], &env, loc));
    }
    let mut state_dead_v = Vec::with_capacity(dfa.num_states);
    let mut state_to_v = Vec::with_capacity(dfa.num_states);
    for d in 0..dfa.num_states {
        state_dead_v.push(emit_guard(nl, &dfa.pool, dfa.state_dead[d], &env, loc));
        let mut row = Vec::with_capacity(dfa.num_states);
        for d2 in 0..dfa.num_states {
            row.push(emit_guard(nl, &dfa.pool, dfa.state_to[d][d2], &env, loc));
        }
        state_to_v.push(row);
    }

    for d2 in 0..dfa.num_states {
        let mut acc = nl.sva_op(NetOp::LogAnd, vec![start, init_to_v[d2]], 1, loc);
        for d in 0..dfa.num_states {
            if dfa.state_to[d][d2] != Guard::False {
                let term = nl.sva_op(NetOp::LogAnd, vec![dfa_outs[d], state_to_v[d][d2]], 1, loc);
                acc = nl.sva_op(NetOp::LogOr, vec![acc, term], 1, loc);
            }
        }
        if let Some((_, off)) = off_now {
            acc = nl.sva_op(NetOp::LogAnd, vec![acc, off], 1, loc);
        }
        nl.states[dfa_ids[d2].0 as usize].next = acc;
    }

    let mut any_active = start;
    for &sq in &dfa_outs {
        any_active = nl.sva_op(NetOp::LogOr, vec![any_active, sq], 1, loc);
    }
    if let Some((_, off)) = off_now {
        any_active = nl.sva_op(NetOp::LogAnd, vec![any_active, off], 1, loc);
    }

    let mut fail = nl.sva_op(NetOp::LogAnd, vec![start, init_dead_v], 1, loc);
    for d in 0..dfa.num_states {
        if dfa.state_dead[d] != Guard::False {
            let f_d = nl.sva_op(NetOp::LogAnd, vec![dfa_outs[d], state_dead_v[d]], 1, loc);
            fail = nl.sva_op(NetOp::LogOr, vec![fail, f_d], 1, loc);
        }
    }
    if let Some((_, off)) = off_now {
        fail = nl.sva_op(NetOp::LogAnd, vec![fail, off], 1, loc);
    }
    let ok_expr = nl.sva_op(NetOp::LogNot, vec![fail], 1, loc);
    (any_active, fail, ok_expr, init_to_v, state_to_v, dfa_ids)
}

fn emit_abort_signals(nl: &mut Netlist, aborts: &[ValAbortSpec], loc: Loc) -> (Option<ValueId>, Option<ValueId>) {
    if aborts.is_empty() {
        return (None, None);
    }
    let mut accept_acc: Option<ValueId> = None;
    let mut reject_acc: Option<ValueId> = None;
    let mut none_yet: Option<ValueId> = None;
    for ab in aborts {
        let c_raw = nl.sva_bool(ab.val, loc);
        let c = nl.sva_two_state(c_raw, loc);
        let trig = match none_yet {
            None => c,
            Some(ny) => nl.sva_op(NetOp::LogAnd, vec![ny, c], 1, loc),
        };
        if ab.reject {
            reject_acc = Some(match reject_acc {
                None => trig,
                Some(prev) => nl.sva_op(NetOp::LogOr, vec![prev, trig], 1, loc),
            });
        } else {
            accept_acc = Some(match accept_acc {
                None => trig,
                Some(prev) => nl.sva_op(NetOp::LogOr, vec![prev, trig], 1, loc),
            });
        }
        let not_c = nl.sva_op(NetOp::LogNot, vec![c], 1, loc);
        none_yet = Some(match none_yet {
            None => not_c,
            Some(ny) => nl.sva_op(NetOp::LogAnd, vec![ny, not_c], 1, loc),
        });
    }
    (accept_acc, reject_acc)
}

pub(crate) fn emit_automaton(
    nl: &mut Netlist,
    p: &Plan,
    auto: &AutomatonPlan,
    ticks: Option<(ValueId, u32)>,
    nth: usize,
) -> (Monitor, CheckKind) {
    let loc = p.loc;
    let prefix = if nth == 0 { format!("{}._sva_nfa", nl.top) } else { format!("{}._sva_nfa_{nth}", nl.top) };
    let off_now = p.disable.map(|d| {
        let db = nl.sva_bool(d, loc);
        let d2 = nl.sva_two_state(db, loc);
        (d2, nl.sva_op(NetOp::LogNot, vec![d2], 1, loc))
    });

    let base_res = match &auto.consequent {
        ConsequentPlan::CoverNfa { pool, leaf_tab, state_next, hit_now, reached, warm_start } => {
            let mut inj_opt = warm_gate(nl, *warm_start, ticks, loc);
            if let Some(rv) = *reached {
                let rv_b = nl.sva_bool(rv, loc);
                let rb = nl.sva_two_state(rv_b, loc);
                inj_opt = nl.sva_and(inj_opt, rb, loc);
            }
            if let Some((_, off)) = off_now {
                inj_opt = nl.sva_and(inj_opt, off, loc);
            }
            let inject = inj_opt.unwrap_or_else(|| nl.sva_const(1, 1, loc));
            let (pos_leaves, neg_leaves) = prepare_leaves(nl, leaf_tab, loc);
            let dis_rst = disable_async_reset(nl, off_now, loc);
            let mut state_ids = Vec::with_capacity(state_next.len());
            let mut state_outs = Vec::with_capacity(state_next.len());
            for si in 0..state_next.len() {
                let (sid, sq) = alloc_sva_bit_state(nl, format!("{prefix}_cov_{si}"), p.clock, dis_rst, loc);
                state_ids.push(sid);
                state_outs.push(sq);
            }
            let env =
                GuardLowerEnv { inject, nfa_states: &state_outs, pos_leaves: &pos_leaves, neg_leaves: &neg_leaves };
            for (si, &sn) in state_next.iter().enumerate() {
                let mut nxt = emit_guard(nl, pool, sn, &env, loc);
                if let Some((_, off)) = off_now {
                    nxt = nl.sva_op(NetOp::LogAnd, vec![nxt, off], 1, loc);
                }
                nl.states[state_ids[si].0 as usize].next = nxt;
            }
            let mut hit = emit_guard(nl, pool, *hit_now, &env, loc);
            if let Some((_, off)) = off_now {
                hit = nl.sva_op(NetOp::LogAnd, vec![hit, off], 1, loc);
            }
            let one = nl.sva_const(1, 1, loc);
            return (Monitor::Check(one, hit), CheckKind::Cover);
        }
        ConsequentPlan::CoverDfa(dfa) => {
            let start = emit_antecedent_start(nl, p, &auto.antecedent, off_now, ticks, &prefix);
            let (pos_leaves, neg_leaves) = prepare_leaves(nl, &dfa.leaf_tab, loc);
            let dummy = nl.sva_const(1, 0, loc);
            let env =
                GuardLowerEnv { inject: dummy, nfa_states: &[], pos_leaves: &pos_leaves, neg_leaves: &neg_leaves };
            let dis_rst = disable_async_reset(nl, off_now, loc);
            let mut dfa_ids = Vec::with_capacity(dfa.num_states);
            let mut dfa_outs = Vec::with_capacity(dfa.num_states);
            for d in 0..dfa.num_states {
                let (sid, sq) = alloc_sva_bit_state(nl, format!("{prefix}_cov_dfa_{d}"), p.clock, dis_rst, loc);
                dfa_ids.push(sid);
                dfa_outs.push(sq);
            }
            let init_matched_v = emit_guard(nl, &dfa.pool, dfa.init_matched, &env, loc);
            let mut init_to_v = Vec::with_capacity(dfa.num_states);
            for d in 0..dfa.num_states {
                init_to_v.push(emit_guard(nl, &dfa.pool, dfa.init_to[d], &env, loc));
            }
            let mut state_matched_v = Vec::with_capacity(dfa.num_states);
            let mut state_to_v = Vec::with_capacity(dfa.num_states);
            for d in 0..dfa.num_states {
                state_matched_v.push(emit_guard(nl, &dfa.pool, dfa.state_matched[d], &env, loc));
                let mut row = Vec::with_capacity(dfa.num_states);
                for d2 in 0..dfa.num_states {
                    row.push(emit_guard(nl, &dfa.pool, dfa.state_to[d][d2], &env, loc));
                }
                state_to_v.push(row);
            }
            for d2 in 0..dfa.num_states {
                let mut acc = nl.sva_op(NetOp::LogAnd, vec![start, init_to_v[d2]], 1, loc);
                for d in 0..dfa.num_states {
                    if dfa.state_to[d][d2] != Guard::False {
                        let term = nl.sva_op(NetOp::LogAnd, vec![dfa_outs[d], state_to_v[d][d2]], 1, loc);
                        acc = nl.sva_op(NetOp::LogOr, vec![acc, term], 1, loc);
                    }
                }
                if let Some((_, off)) = off_now {
                    acc = nl.sva_op(NetOp::LogAnd, vec![acc, off], 1, loc);
                }
                nl.states[dfa_ids[d2].0 as usize].next = acc;
            }
            let mut hit = nl.sva_op(NetOp::LogAnd, vec![start, init_matched_v], 1, loc);
            for d in 0..dfa.num_states {
                if dfa.state_matched[d] != Guard::False {
                    let h_d = nl.sva_op(NetOp::LogAnd, vec![dfa_outs[d], state_matched_v[d]], 1, loc);
                    hit = nl.sva_op(NetOp::LogOr, vec![hit, h_d], 1, loc);
                }
            }
            if let Some((_, off)) = off_now {
                hit = nl.sva_op(NetOp::LogAnd, vec![hit, off], 1, loc);
            }
            let one = nl.sva_const(1, 1, loc);
            return (Monitor::Check(one, hit), CheckKind::Cover);
        }
        ConsequentPlan::PreconditionCover => {
            let start = emit_antecedent_start(nl, p, &auto.antecedent, off_now, ticks, &prefix);
            let one = nl.sva_const(1, 1, loc);
            return (Monitor::Check(one, start), CheckKind::Cover);
        }
        ConsequentPlan::Until { hold, release, aborts, with, strong } => {
            let start = emit_antecedent_start(nl, p, &auto.antecedent, off_now, ticks, &prefix);
            let dis_rst = disable_async_reset(nl, off_now, loc);
            let (pending_id, pending) = alloc_sva_bit_state(nl, format!("{prefix}_until"), p.clock, dis_rst, loc);
            let mut active = nl.sva_op(NetOp::LogOr, vec![start, pending], 1, loc);
            if let Some((_, off)) = off_now {
                active = nl.sva_op(NetOp::LogAnd, vec![active, off], 1, loc);
            }
            let raw_rel = release.emit(nl, loc);
            let (acc_early, rej_early) = emit_abort_signals(nl, aborts, loc);
            let mut rel_b = match rej_early {
                None => raw_rel,
                Some(rej) => {
                    let not_rej = nl.sva_op(NetOp::LogNot, vec![rej], 1, loc);
                    nl.sva_op(NetOp::LogAnd, vec![not_rej, raw_rel], 1, loc)
                }
            };
            if let Some(acc) = acc_early {
                rel_b = nl.sva_op(NetOp::LogOr, vec![acc, rel_b], 1, loc);
            }
            let ended = nl.sva_op(NetOp::LogNot, vec![rel_b], 1, loc);
            let next = nl.sva_op(NetOp::LogAnd, vec![active, ended], 1, loc);
            nl.states[pending_id.0 as usize].next = next;
            let ck = if p.kind == PropKind::Assert { CheckKind::Assert } else { CheckKind::Assume };
            let hold_opt: Option<ValueId> = match (hold, rej_early) {
                (None, None) => None,
                (None, Some(rej)) => {
                    let not_rej = nl.sva_op(NetOp::LogNot, vec![rej], 1, loc);
                    Some(match acc_early {
                        None => not_rej,
                        Some(acc) => nl.sva_op(NetOp::LogOr, vec![acc, not_rej], 1, loc),
                    })
                }
                (Some(hf), rej_opt) => {
                    let raw_h = hf.emit(nl, loc);
                    let mut hb = match rej_opt {
                        None => raw_h,
                        Some(rej) => {
                            let not_rej = nl.sva_op(NetOp::LogNot, vec![rej], 1, loc);
                            nl.sva_op(NetOp::LogAnd, vec![not_rej, raw_h], 1, loc)
                        }
                    };
                    if let Some(acc) = acc_early {
                        hb = nl.sva_op(NetOp::LogOr, vec![acc, hb], 1, loc);
                    }
                    Some(hb)
                }
            };
            match hold_opt {
                None => {
                    let off = off_now.map(|(_, o)| o);
                    (Monitor::Liveness(nl.sva_liveness(p, pending, active, ended, off, nth)), ck)
                }
                Some(hold_b) => {
                    let expr = if *with || hold.is_none() {
                        hold_b
                    } else {
                        nl.sva_op(NetOp::LogOr, vec![hold_b, rel_b], 1, loc)
                    };
                    if *strong || hold.is_none() {
                        let off = off_now.map(|(_, o)| o);
                        let sig = nl.sva_liveness(p, pending, active, ended, off, nth);
                        (Monitor::Both(active, expr, sig), ck)
                    } else {
                        (Monitor::Check(active, expr), ck)
                    }
                }
            }
        }
        ConsequentPlan::Dfa(dfa) => {
            let start = emit_antecedent_start(nl, p, &auto.antecedent, off_now, ticks, &prefix);
            let (any_active, _, ok_expr, init_to_v, state_to_v, dfa_ids) =
                emit_dfa_safety(nl, p, dfa, start, off_now, &format!("{prefix}_dfa"));
            let ck = if p.kind == PropKind::Assert { CheckKind::Assert } else { CheckKind::Assume };
            if !dfa.strong {
                (Monitor::Check(any_active, ok_expr), ck)
            } else {
                let live_sig =
                    emit_dfa_liveness(nl, p, dfa, start, &init_to_v, &state_to_v, &dfa_ids, off_now, &prefix);
                if dfa.has_dead {
                    (Monitor::Both(any_active, ok_expr, live_sig), ck)
                } else {
                    (Monitor::Liveness(live_sig), ck)
                }
            }
        }
    };

    let Some((rej_dfa, rej_reached)) = &auto.ant_reject else {
        return base_res;
    };
    let rej_start = emit_antecedent_start(
        nl,
        p,
        &AntecedentPlan::Always { reached: *rej_reached },
        off_now,
        ticks,
        &format!("{prefix}_arej"),
    );
    let (rej_active, rej_fail, _, _, _, _) =
        emit_dfa_safety(nl, p, rej_dfa, rej_start, off_now, &format!("{prefix}_arej_dfa"));
    let not_rej_fail = nl.sva_op(NetOp::LogNot, vec![rej_fail], 1, loc);
    let (mon, ck) = base_res;
    let combined_mon = match mon {
        Monitor::Check(en, ok) => {
            let new_en = nl.sva_op(NetOp::LogOr, vec![en, rej_active], 1, loc);
            let not_en = nl.sva_op(NetOp::LogNot, vec![en], 1, loc);
            let base_ok = nl.sva_op(NetOp::LogOr, vec![not_en, ok], 1, loc);
            let new_ok = nl.sva_op(NetOp::LogAnd, vec![base_ok, not_rej_fail], 1, loc);
            Monitor::Check(new_en, new_ok)
        }
        Monitor::Liveness(sig) => Monitor::Both(rej_active, not_rej_fail, sig),
        Monitor::Both(en, ok, sig) => {
            let new_en = nl.sva_op(NetOp::LogOr, vec![en, rej_active], 1, loc);
            let not_en = nl.sva_op(NetOp::LogNot, vec![en], 1, loc);
            let base_ok = nl.sva_op(NetOp::LogOr, vec![not_en, ok], 1, loc);
            let new_ok = nl.sva_op(NetOp::LogAnd, vec![base_ok, not_rej_fail], 1, loc);
            Monitor::Both(new_en, new_ok, sig)
        }
    };
    (combined_mon, ck)
}

#[allow(clippy::too_many_arguments)]
fn emit_dfa_liveness(
    nl: &mut Netlist,
    p: &Plan,
    dfa: &ConsequentDfa,
    start: ValueId,
    init_to_v: &[ValueId],
    state_to_v: &[Vec<ValueId>],
    dfa_ids: &[StateId],
    off_now: Option<(ValueId, ValueId)>,
    prefix: &str,
) -> ValueId {
    let loc = p.loc;
    let off = off_now.map(|(_, o)| o);
    let dis_rst = disable_async_reset(nl, off_now, loc);
    if dfa.num_states == 0 {
        return nl.sva_const(1, 0, loc);
    }
    if p.kind == PropKind::Assert {
        // Nondeterministic witness picker: picks one non-immediately-matched attempt and watches
        // its single deterministic DFA run until it hits `Matched` (or `Dead` / `disable iff`).
        let pick = nl.sva_value(1, false, ValueKind::Undriven(nl.undriven.len()), loc);
        nl.undriven.push(UndrivenSlice {
            signal: format!("{prefix}_pick"),
            hi: 0,
            lo: 0,
            value: pick,
            loc,
            free: FreeKind::AnySeq,
        });
        // `_picked` stays sticky across `disable iff` (`async_reset: None`).
        let (used_id, used) = alloc_sva_bit_state(nl, format!("{prefix}_picked"), p.clock, None, loc);
        let mut watch_ids = Vec::with_capacity(dfa.num_states);
        let mut watch_outs = Vec::with_capacity(dfa.num_states);
        for d in 0..dfa.num_states {
            let (wid, wq) = alloc_sva_bit_state(nl, format!("{prefix}_watch_{d}"), p.clock, dis_rst, loc);
            watch_ids.push(wid);
            watch_outs.push(wq);
        }
        let mut init_stays = nl.sva_const(1, 0, loc);
        for &iv in init_to_v {
            init_stays = nl.sva_op(NetOp::LogOr, vec![init_stays, iv], 1, loc);
        }
        let fresh = nl.sva_op(NetOp::LogNot, vec![used], 1, loc);
        let can_take = nl.sva_op(NetOp::LogAnd, vec![start, init_stays], 1, loc);
        let take1 = nl.sva_op(NetOp::LogAnd, vec![pick, can_take], 1, loc);
        let mut take = nl.sva_op(NetOp::LogAnd, vec![take1, fresh], 1, loc);
        if let Some(off_v) = off {
            take = nl.sva_op(NetOp::LogAnd, vec![take, off_v], 1, loc);
        }
        nl.states[used_id.0 as usize].next = nl.sva_op(NetOp::LogOr, vec![used, take], 1, loc);

        for d2 in 0..dfa.num_states {
            let mut nxt = nl.sva_op(NetOp::LogAnd, vec![take, init_to_v[d2]], 1, loc);
            for d in 0..dfa.num_states {
                if dfa.state_to[d][d2] != Guard::False {
                    let step = nl.sva_op(NetOp::LogAnd, vec![watch_outs[d], state_to_v[d][d2]], 1, loc);
                    nxt = nl.sva_op(NetOp::LogOr, vec![nxt, step], 1, loc);
                }
            }
            if let Some(off_v) = off {
                nxt = nl.sva_op(NetOp::LogAnd, vec![nxt, off_v], 1, loc);
            }
            nl.states[watch_ids[d2].0 as usize].next = nxt;
        }

        let mut any_watch = watch_outs[0];
        for &wq in &watch_outs[1..] {
            any_watch = nl.sva_op(NetOp::LogOr, vec![any_watch, wq], 1, loc);
        }
        any_watch
    } else {
        // Miyano-Hayashi breakpoint construction for strong assumptions (`!any(brk)` infinitely often):
        let mut brk_ids = Vec::with_capacity(dfa.num_states);
        let mut brk_outs = Vec::with_capacity(dfa.num_states);
        for d in 0..dfa.num_states {
            let (bid, bq) = alloc_sva_bit_state(nl, format!("{prefix}_brk_{d}"), p.clock, dis_rst, loc);
            brk_ids.push(bid);
            brk_outs.push(bq);
        }
        let mut any_brk = brk_outs[0];
        for &bq in &brk_outs[1..] {
            any_brk = nl.sva_op(NetOp::LogOr, vec![any_brk, bq], 1, loc);
        }
        let brk_empty = nl.sva_op(NetOp::LogNot, vec![any_brk], 1, loc);
        for d2 in 0..dfa.num_states {
            let q_next = nl.states[dfa_ids[d2].0 as usize].next;
            let mut stepped = nl.sva_const(1, 0, loc);
            for d in 0..dfa.num_states {
                if dfa.state_to[d][d2] != Guard::False {
                    let s = nl.sva_op(NetOp::LogAnd, vec![brk_outs[d], state_to_v[d][d2]], 1, loc);
                    stepped = nl.sva_op(NetOp::LogOr, vec![stepped, s], 1, loc);
                }
            }
            if let Some(off_v) = off {
                stepped = nl.sva_op(NetOp::LogAnd, vec![stepped, off_v], 1, loc);
            }
            let reload = nl.sva_op(NetOp::LogAnd, vec![brk_empty, q_next], 1, loc);
            let keep = nl.sva_op(NetOp::LogAnd, vec![any_brk, stepped], 1, loc);
            nl.states[brk_ids[d2].0 as usize].next = nl.sva_op(NetOp::LogOr, vec![reload, keep], 1, loc);
        }
        brk_empty
    }
}

#[allow(clippy::too_many_arguments)]
pub(crate) fn emit_sticky_always_trigger(
    nl: &mut Netlist,
    prop: &BoundProperty,
    antecedent: Option<(&SeqExpr, bool)>,
    shift: u32,
    leaves: &[Option<ValueId>],
    reached: Option<ValueId>,
    opts: &PropertyOptions,
    memo: &mut Lookback,
) -> Result<ValueId, String> {
    let clock_node =
        prop.clock.as_ref().ok_or("a property with no clock (no clocking event and no default clocking)")?;
    if clock_node.iff.is_some() {
        return Err("a clocking event with `iff`".into());
    }
    let edge = match clock_node.edge {
        SvaEdge::Posedge => Edge::Posedge,
        SvaEdge::Negedge => Edge::Negedge,
        SvaEdge::AnyEdge => return Err("a clocking event on both edges".into()),
    };
    let not_lowered = || "an expression that was not lowered".to_string();
    let leaf = |e: ExprId| leaves.get(e.0 as usize).copied().flatten();
    let signal = leaf(clock_node.signal).ok_or_else(not_lowered)?;
    let clock = ClockSpec::simple(signal, edge);
    let disable = match prop.disable_iff {
        Some(d) => Some(leaf(d).ok_or_else(not_lowered)?),
        None => None,
    };
    let loc = prop.loc;
    let skip = nl.skip_for(clock, opts);
    let disable_lb = disable.map_or(0, |d| nl.lookback(d, memo));
    let eff_skip = skip.max(disable_lb);
    let off_now = disable.map(|d| {
        let b = nl.sva_bool(d, loc);
        let d2 = nl.sva_two_state(b, loc);
        (d2, nl.sva_op(NetOp::LogNot, vec![d2], 1, loc))
    });
    let off_val = off_now.map(|(_, o)| o);
    let dis_rst = disable_async_reset(nl, off_now, loc);

    let tag = nl.states.iter().filter(|s| s.name.contains("._sva_sticky")).count();
    let prefix = format!("{}._sva_sticky_{tag}", nl.top);

    let alloc_warm_ok = |nl: &mut Netlist, warm: u32| -> Option<ValueId> {
        if warm == 0 {
            return None;
        }
        let width = (32 - warm.leading_zeros()).max(1);
        let id = StateId(nl.states.len() as u32);
        let out = nl.sva_value(width, false, ValueKind::StateOut(id), loc);
        let top = nl.sva_const(width, warm, loc);
        let below = nl.sva_op(NetOp::ULt, vec![out, top], 1, loc);
        let step = if width == 1 { below } else { nl.sva_op(NetOp::ZeroExt { width }, vec![below], width, loc) };
        let next = nl.sva_op(NetOp::Add, vec![out, step], width, loc);
        nl.states.push(State {
            id,
            name: format!("{prefix}_tick"),
            width,
            signed: false,
            four_state: false,
            clock: Some(clock),
            async_reset: None,
            latch_enable: None,
            model_step: false,
            init: Some(CVal::new(width, false, 0)),
            next,
            out,
            loc,
        });
        let from = nl.sva_const(width, warm, loc);
        Some(nl.sva_op(NetOp::ULe, vec![from, out], 1, loc))
    };

    let (mut step_trig, total_shift) = match antecedent {
        Some((ant_seq, overlapped)) => {
            let nfa_lhs = NfaSeq::from_seq(ant_seq);
            let (pool, leaf_tab, state_next, frag) = {
                let mut b = SeqNfaBuilder::new(nl, leaves, MAX_NFA_STATES);
                let inj = b.pool.var(GVar::Inject)?;
                let frag = b.build(&nfa_lhs, inj, 0, false)?;
                (b.pool, b.leaf_tab, b.state_next, frag)
            };
            let ant_has_match = if overlapped {
                frag.min_nonempty_len.is_some() && frag.end_now != Guard::False
            } else {
                frag.accepts_empty || (frag.min_nonempty_len.is_some() && frag.end_now != Guard::False)
            };
            if !ant_has_match {
                return Err("an antecedent that has no match".into());
            }
            let mut warm = compute_warm_start(nl, &leaf_tab, eff_skip, memo);
            if let Some(rv) = reached {
                warm = warm.max(nl.lookback(rv, memo));
            }
            let mut inject = match reached {
                Some(rv) => {
                    let rb = nl.sva_bool(rv, loc);
                    nl.sva_two_state(rb, loc)
                }
                None => nl.sva_const(1, 1, loc),
            };
            if let Some(wok) = alloc_warm_ok(nl, warm) {
                inject = nl.sva_op(NetOp::LogAnd, vec![inject, wok], 1, loc);
            }
            if let Some(off) = off_val {
                inject = nl.sva_op(NetOp::LogAnd, vec![inject, off], 1, loc);
            }
            let (pos_leaves, neg_leaves) = prepare_leaves(nl, &leaf_tab, loc);
            let mut nfa_ids = Vec::with_capacity(state_next.len());
            let mut nfa_outs = Vec::with_capacity(state_next.len());
            for k in 0..state_next.len() {
                let (sid, out) = alloc_sva_bit_state(nl, format!("{prefix}_ant_{k}"), clock, dis_rst, loc);
                nfa_ids.push(sid);
                nfa_outs.push(out);
            }
            let env = GuardLowerEnv { inject, nfa_states: &nfa_outs, pos_leaves: &pos_leaves, neg_leaves: &neg_leaves };
            for (k, &nxt_g) in state_next.iter().enumerate() {
                let mut nxt_v = emit_guard(nl, &pool, nxt_g, &env, loc);
                if let Some(off) = off_val {
                    nxt_v = nl.sva_op(NetOp::LogAnd, vec![nxt_v, off], 1, loc);
                }
                nl.states[nfa_ids[k].0 as usize].next = nxt_v;
            }
            let mut end_v = emit_guard(nl, &pool, frag.end_now, &env, loc);
            if !overlapped && frag.accepts_empty {
                end_v = nl.sva_op(NetOp::LogOr, vec![end_v, inject], 1, loc);
            }
            if let Some(off) = off_val {
                end_v = nl.sva_op(NetOp::LogAnd, vec![end_v, off], 1, loc);
            }
            (end_v, shift.saturating_add(u32::from(!overlapped)))
        }
        None => {
            let warm = eff_skip.max(reached.map_or(0, |r| nl.lookback(r, memo)));
            let mut trig = match reached {
                Some(rv) => {
                    let rb = nl.sva_bool(rv, loc);
                    nl.sva_two_state(rb, loc)
                }
                None => nl.sva_const(1, 1, loc),
            };
            if let Some(wok) = alloc_warm_ok(nl, warm) {
                trig = nl.sva_op(NetOp::LogAnd, vec![trig, wok], 1, loc);
            }
            if let Some(off) = off_val {
                trig = nl.sva_op(NetOp::LogAnd, vec![trig, off], 1, loc);
            }
            (trig, shift)
        }
    };

    for step in 0..total_shift {
        let (sid, sq) = alloc_sva_bit_state(nl, format!("{prefix}_d_{step}"), clock, dis_rst, loc);
        let mut nxt = step_trig;
        if let Some(off) = off_val {
            nxt = nl.sva_op(NetOp::LogAnd, vec![nxt, off], 1, loc);
        }
        nl.states[sid.0 as usize].next = nxt;
        step_trig = if let Some(off) = off_val { nl.sva_op(NetOp::LogAnd, vec![sq, off], 1, loc) } else { sq };
    }

    let (sticky_id, sticky_q) = alloc_sva_bit_state(nl, format!("{prefix}_on"), clock, dis_rst, loc);
    let raw_active = nl.sva_op(NetOp::LogOr, vec![step_trig, sticky_q], 1, loc);
    let active =
        if let Some(off) = off_val { nl.sva_op(NetOp::LogAnd, vec![raw_active, off], 1, loc) } else { raw_active };
    nl.states[sticky_id.0 as usize].next = active;
    Ok(active)
}
