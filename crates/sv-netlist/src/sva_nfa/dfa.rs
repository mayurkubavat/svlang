//! On-the-fly subset construction (`ConsequentDfa`), Shannon ROBDD guard synthesis,
//! and top-level automaton planning (`plan_automaton`, `related_automaton_cover`).
//!
//! # Invariants
//!
//! - Subset construction explores reachable `u64` NFA state masks bounded by
//!   `MAX_DFA_STATES` and `MAX_DFA_VARS`, synthesizing exact transition guards via
//!   memoized Shannon ROBDD decomposition.
//! - Distinguishes finite-horizon safety consequents from infinite-horizon liveness
//!   obligations (`strong`, `s_eventually`, cyclic accepting DFAs).

use std::collections::{BTreeMap, HashMap, VecDeque};

use sv_semantic::{BoundProperty, PropExpr, PropKind};

use crate::ir::{ClockSpec, Netlist, ValueId};
use crate::sva::{live_terms, too_large, too_long, Cond, Lookback, Matcher, Plan, PropertyOptions, Term};

use super::guard::{GVar, Guard, GuardPool, LeafTable};
use super::nfa::{AbortSpec, BoolFormula, NfaSeq, SeqNfaBuilder};
use super::norm::{norm_prop, peel_aborts, reduce_followed_by, reduce_norm_prop, NormProp, ValAbortSpec, ValFormula};
use super::{seq_needs_automaton, MAX_CONSEQUENT_NFA_STATES, MAX_DFA_STATES, MAX_DFA_VARS, MAX_NFA_STATES};

/// Compiled antecedent trigger specification in an [`AutomatonPlan`].
#[derive(Clone)]
pub(super) enum AntecedentPlan {
    /// Property has no antecedent: starts at every warmed-up tick (`reached`).
    Always { reached: Option<ValueId> },
    /// Bounded antecedent compiled by `Matcher` (`starts: Vec<(at, Cond, first_tick)>`, `terms`).
    Bounded { terms: Vec<Term>, two_state: bool, starts: Vec<(u32, Cond, u32)>, non_overlapped: bool },
    /// Existential `SeqNfa` antecedent (`[->]`, `[=]`, `##[m:$]`, `[*m:$]`, or abort-guarded antecedent).
    Nfa {
        pool: GuardPool,
        leaf_tab: LeafTable,
        state_next: Vec<Guard>,
        accepts_empty: bool,
        end_now: Guard,
        reached: Option<ValueId>,
        non_overlapped: bool,
        pipe_abort_free: Vec<ValueId>,
        warm_start: u32,
    },
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub(crate) enum DfaMode {
    Pos { strong: bool },
    NegWeak,
    NegStrong,
    AntReject,
}

/// Deterministic subset automaton compiled for a consequent (or abort-guarded antecedent).
#[derive(Clone)]
pub(crate) struct ConsequentDfa {
    pub(crate) pool: GuardPool,
    pub(crate) leaf_tab: LeafTable,
    pub(crate) num_states: usize,
    pub(crate) init_matched: Guard,
    pub(crate) init_dead: Guard,
    pub(crate) init_to: Vec<Guard>,
    pub(crate) state_matched: Vec<Guard>,
    pub(crate) state_dead: Vec<Guard>,
    pub(crate) state_to: Vec<Vec<Guard>>,
    pub(crate) has_dead: bool,
    pub(crate) strong: bool,
}

#[derive(Clone)]
pub(super) enum ConsequentPlan {
    /// Existential NFA monitor for `PropKind::Cover` (including `:precondition` and `:witness` covers).
    CoverNfa {
        pool: GuardPool,
        leaf_tab: LeafTable,
        state_next: Vec<Guard>,
        hit_now: Guard,
        reached: Option<ValueId>,
        warm_start: u32,
    },
    /// Deterministic DFA monitor for `PropKind::Cover` when `accept_on` or `not` is present.
    CoverDfa(ConsequentDfa),
    /// Precondition cover of `AntecedentPlan` (`start_now & !disable_now`).
    PreconditionCover,
    /// `b until c` / `s_eventually c` (with optional enclosing aborts).
    Until { hold: Option<ValFormula>, release: ValFormula, aborts: Vec<ValAbortSpec>, with: bool, strong: bool },
    /// Subset-constructed universal safety (+ optional strong liveness) DFA.
    Dfa(ConsequentDfa),
}

#[derive(Clone)]
pub(crate) struct AutomatonPlan {
    pub(super) antecedent: AntecedentPlan,
    pub(super) consequent: ConsequentPlan,
    /// Optional antecedent rejection DFA when an outer `reject_on` / `sync_reject_on` wraps `lhs |-> rhs`.
    pub(super) ant_reject: Option<(ConsequentDfa, Option<ValueId>)>,
    /// Full property expression + leaves saved so `related_cover(..., witness = true)` can build a cover NFA.
    pub(super) witness_cover: Option<Box<ConsequentPlan>>,
}

/// Builds a compact ROBDD `Guard` from a truth table over `vars` (`tt.len() == 1 << vars.len()`),
/// treating `None` entries in `tt` as don't-cares!
pub(super) fn robdd_from_table(
    pool: &mut GuardPool,
    vars: &[Guard],
    tt: &[Option<bool>],
    memo: &mut HashMap<(usize, Vec<u8>), Guard>,
) -> Result<Guard, String> {
    let mut has_true = false;
    let mut has_false = false;
    for &v in tt {
        match v {
            Some(true) => has_true = true,
            Some(false) => has_false = true,
            None => {}
        }
    }
    if !has_true {
        return Ok(Guard::False);
    }
    if !has_false {
        return Ok(Guard::True);
    }
    let key_bytes: Vec<u8> = tt
        .iter()
        .map(|x| match x {
            None => 2,
            Some(false) => 0,
            Some(true) => 1,
        })
        .collect();
    if let Some(&cached) = memo.get(&(vars.len(), key_bytes.clone())) {
        return Ok(cached);
    }
    let half = tt.len() / 2;
    let lo_slice = &tt[..half];
    let hi_slice = &tt[half..];
    let lo_g = robdd_from_table(pool, &vars[1..], lo_slice, memo)?;
    let hi_g = robdd_from_table(pool, &vars[1..], hi_slice, memo)?;
    let res = if lo_g == hi_g {
        lo_g
    } else {
        let v = vars[0];
        let nv = pool.not(v)?;
        let hi_term = pool.and(v, hi_g)?;
        let lo_term = pool.and(nv, lo_g)?;
        pool.or(hi_term, lo_term)?
    };
    memo.insert((vars.len(), key_bytes), res);
    Ok(res)
}

fn dfa_has_cycle(init_to: &[Guard], state_to: &[Vec<Guard>]) -> bool {
    let n = state_to.len();
    if n == 0 {
        return false;
    }
    let mut reachable = vec![false; n];
    let mut q = VecDeque::new();
    for (d, &g) in init_to.iter().enumerate() {
        if g != Guard::False {
            reachable[d] = true;
            q.push_back(d);
        }
    }
    while let Some(u) = q.pop_front() {
        for (v, &g) in state_to[u].iter().enumerate() {
            if g != Guard::False && !reachable[v] {
                reachable[v] = true;
                q.push_back(v);
            }
        }
    }
    // DFS cycle check on reachable subgraph (`0 = unvisited`, `1 = on stack`, `2 = done`):
    let mut color = vec![0u8; n];
    for start in 0..n {
        if !reachable[start] || color[start] != 0 {
            continue;
        }
        let mut stack = vec![(start, 0usize)];
        color[start] = 1;
        while let Some((u, next_v)) = stack.last_mut() {
            let u_val = *u;
            if *next_v < n {
                let v = *next_v;
                *next_v += 1;
                if state_to[u_val][v] == Guard::False || !reachable[v] {
                    continue;
                }
                if color[v] == 1 {
                    return true;
                }
                if color[v] == 0 {
                    color[v] = 1;
                    stack.push((v, 0));
                }
            } else {
                color[u_val] = 2;
                stack.pop();
            }
        }
    }
    false
}

pub(crate) fn compile_consequent_dfa(
    nl: &Netlist,
    leaves: &[Option<ValueId>],
    rhs_seq: &NfaSeq,
    mode: DfaMode,
    aborts: &[AbortSpec],
    ant_min_len: u32,
) -> Result<(ConsequentDfa, u32), String> {
    let mut b = SeqNfaBuilder::new(nl, leaves, MAX_CONSEQUENT_NFA_STATES);
    let inj = b.pool.var(GVar::Inject)?;
    let frag = b.build(rhs_seq, inj, ant_min_len, mode != DfaMode::AntReject)?;
    if mode != DfaMode::AntReject {
        if frag.accepts_empty {
            return Err("a sequence that admits an empty match, used as a property".into());
        }
        if frag.min_nonempty_len.is_none() || frag.end_now == Guard::False {
            return Err("a sequence that has no match, used as a property".into());
        }
    }

    let mut abort_leaves = Vec::with_capacity(aborts.len());
    for ab in aborts {
        let v = leaves.get(ab.cond.0 as usize).copied().flatten().ok_or("an expression that was not lowered")?;
        let idx = b.leaf_tab.intern(v, false, ant_min_len)?;
        abort_leaves.push((idx, ab.reject));
    }

    let mut dfa_pool = GuardPool::default();
    let mut var_guards: Vec<Guard> = Vec::new();
    let mut var_roles: Vec<(u16, bool)> = Vec::new();
    for (k, &(_, is_four_neg)) in b.leaf_tab.exprs.iter().enumerate() {
        let k16 = k as u16;
        var_guards.push(dfa_pool.var(GVar::PosLeaf(k16))?);
        var_roles.push((k16, false));
        if is_four_neg {
            var_guards.push(dfa_pool.var(GVar::NegLeaf(k16))?);
            var_roles.push((k16, true));
        }
    }
    let nvars = var_guards.len();
    if nvars > MAX_DFA_VARS {
        return Err(too_large());
    }
    let nassign = 1usize << nvars;

    #[derive(Clone, Copy, PartialEq, Eq)]
    enum OutTrans {
        DontCare,
        Matched,
        Dead,
        Next(usize),
    }

    let decode = |a: usize| -> Option<(u16, u16)> {
        let mut pos_bits = 0u16;
        let mut neg_bits = 0u16;
        for (vi, &(leaf_k, is_neg)) in var_roles.iter().enumerate() {
            let bit = ((a >> (nvars - 1 - vi)) & 1) as u16;
            if is_neg {
                neg_bits |= bit << leaf_k;
            } else {
                pos_bits |= bit << leaf_k;
            }
        }
        for (k, &(_, is_four_neg)) in b.leaf_tab.exprs.iter().enumerate() {
            if is_four_neg && ((pos_bits >> k) & 1) != 0 && ((neg_bits >> k) & 1) != 0 {
                return None;
            }
        }
        Some((pos_bits, neg_bits))
    };

    let valid_assigns: Vec<Option<(u16, u16)>> = (0..nassign).map(decode).collect();

    let eval_raw = |inject: bool, mask: u64, pos_bits: u16, neg_bits: u16| -> (bool, u64) {
        let matched = b.pool.eval(frag.end_now, inject, mask, pos_bits, neg_bits);
        if matched && mode != DfaMode::AntReject {
            return (true, 0);
        }
        let mut next_mask = 0u64;
        for (si, &sn) in b.state_next.iter().enumerate() {
            if b.pool.eval(sn, inject, mask, pos_bits, neg_bits) {
                next_mask |= 1u64 << si;
            }
        }
        (matched, next_mask)
    };

    // Prune dead-end NFA masks that can never reach `frag.end_now` on any future suffix:
    let mut raw_seen: std::collections::HashSet<u64> = std::collections::HashSet::new();
    let mut raw_q: VecDeque<u64> = VecDeque::new();
    let mut raw_edges: HashMap<u64, Vec<(bool, u64)>> = HashMap::new();
    for &(pos_b, neg_b) in valid_assigns.iter().flatten() {
        let (_, nm) = eval_raw(true, 0, pos_b, neg_b);
        if nm != 0 && raw_seen.len() < MAX_DFA_STATES * 4 && raw_seen.insert(nm) {
            raw_q.push_back(nm);
        }
    }
    while let Some(m) = raw_q.pop_front() {
        let mut outs = Vec::new();
        for &(pos_b, neg_b) in valid_assigns.iter().flatten() {
            let (hit, nm) = eval_raw(false, m, pos_b, neg_b);
            outs.push((hit, nm));
            if nm != 0 && raw_seen.len() < MAX_DFA_STATES * 4 && raw_seen.insert(nm) {
                raw_q.push_back(nm);
            }
        }
        raw_edges.insert(m, outs);
    }
    let mut completable: std::collections::HashSet<u64> = std::collections::HashSet::new();
    let mut changed = true;
    while changed {
        changed = false;
        for (&m, outs) in &raw_edges {
            if completable.contains(&m) {
                continue;
            }
            if outs.iter().any(|&(hit, nm)| hit || (nm != 0 && completable.contains(&nm))) {
                completable.insert(m);
                changed = true;
            }
        }
    }
    let filter_mask = |nm: u64| -> u64 {
        if nm == 0 || !raw_edges.contains_key(&nm) || completable.contains(&nm) {
            nm
        } else {
            0
        }
    };

    let mut mask_to_dfa: HashMap<u64, usize> = HashMap::new();
    let mut dfa_masks: Vec<u64> = Vec::new();
    let mut queue: VecDeque<usize> = VecDeque::new();

    let intern_mask =
        |m: u64, map: &mut HashMap<u64, usize>, vec: &mut Vec<u64>, q: &mut VecDeque<usize>| -> Result<usize, String> {
            if let Some(&id) = map.get(&m) {
                return Ok(id);
            }
            if vec.len() >= MAX_DFA_STATES {
                return Err(too_large());
            }
            let id = vec.len();
            vec.push(m);
            map.insert(m, id);
            q.push_back(id);
            Ok(id)
        };

    let classify = |inject: bool,
                    mask: u64,
                    pos_b: u16,
                    neg_b: u16,
                    map: &mut HashMap<u64, usize>,
                    vec: &mut Vec<u64>,
                    q: &mut VecDeque<usize>|
     -> Result<OutTrans, String> {
        for &(leaf_k, is_reject) in &abort_leaves {
            if ((pos_b >> leaf_k) & 1) != 0 {
                return Ok(if is_reject { OutTrans::Dead } else { OutTrans::Matched });
            }
        }
        let (matched, raw_nm) = eval_raw(inject, mask, pos_b, neg_b);
        let next_m = filter_mask(raw_nm);
        Ok(match mode {
            DfaMode::Pos { .. } => {
                if matched {
                    OutTrans::Matched
                } else if next_m == 0 {
                    OutTrans::Dead
                } else {
                    OutTrans::Next(intern_mask(next_m, map, vec, q)?)
                }
            }
            DfaMode::NegWeak | DfaMode::NegStrong => {
                if matched {
                    OutTrans::Dead
                } else if next_m == 0 {
                    OutTrans::Matched
                } else {
                    OutTrans::Next(intern_mask(next_m, map, vec, q)?)
                }
            }
            DfaMode::AntReject => {
                if next_m == 0 {
                    OutTrans::Matched
                } else {
                    OutTrans::Next(intern_mask(next_m, map, vec, q)?)
                }
            }
        })
    };

    let mut init_trans = vec![OutTrans::DontCare; nassign];
    for (a, slot) in init_trans.iter_mut().enumerate() {
        let Some((pos_b, neg_b)) = valid_assigns[a] else { continue };
        *slot = classify(true, 0, pos_b, neg_b, &mut mask_to_dfa, &mut dfa_masks, &mut queue)?;
    }

    let mut state_trans: Vec<Vec<OutTrans>> = Vec::new();
    while let Some(d_id) = queue.pop_front() {
        let mask = dfa_masks[d_id];
        let mut row = vec![OutTrans::DontCare; nassign];
        for (a, slot) in row.iter_mut().enumerate() {
            let Some((pos_b, neg_b)) = valid_assigns[a] else { continue };
            *slot = classify(false, mask, pos_b, neg_b, &mut mask_to_dfa, &mut dfa_masks, &mut queue)?;
        }
        if d_id >= state_trans.len() {
            state_trans.resize(d_id + 1, Vec::new());
        }
        state_trans[d_id] = row;
    }

    let num_states = dfa_masks.len();
    let mut memo = HashMap::new();
    let mk_pred = |pool: &mut GuardPool,
                   memo: &mut HashMap<(usize, Vec<u8>), Guard>,
                   row: &[OutTrans],
                   target: OutTrans|
     -> Result<Guard, String> {
        let tt: Vec<Option<bool>> =
            row.iter().map(|&t| if t == OutTrans::DontCare { None } else { Some(t == target) }).collect();
        robdd_from_table(pool, &var_guards, &tt, memo)
    };

    let init_matched = mk_pred(&mut dfa_pool, &mut memo, &init_trans, OutTrans::Matched)?;
    let init_dead = mk_pred(&mut dfa_pool, &mut memo, &init_trans, OutTrans::Dead)?;
    let mut init_to = Vec::with_capacity(num_states);
    for d in 0..num_states {
        init_to.push(mk_pred(&mut dfa_pool, &mut memo, &init_trans, OutTrans::Next(d))?);
    }
    let mut state_matched = Vec::with_capacity(num_states);
    let mut state_dead = Vec::with_capacity(num_states);
    let mut state_to = Vec::with_capacity(num_states);
    for row in &state_trans {
        state_matched.push(mk_pred(&mut dfa_pool, &mut memo, row, OutTrans::Matched)?);
        state_dead.push(mk_pred(&mut dfa_pool, &mut memo, row, OutTrans::Dead)?);
        let mut dsts = Vec::with_capacity(num_states);
        for d2 in 0..num_states {
            dsts.push(mk_pred(&mut dfa_pool, &mut memo, row, OutTrans::Next(d2))?);
        }
        state_to.push(dsts);
    }
    let has_dead = init_dead != Guard::False || state_dead.iter().any(|&g| g != Guard::False);
    let wants_strong = matches!(mode, DfaMode::Pos { strong: true } | DfaMode::NegWeak);
    let eff_strong = wants_strong && dfa_has_cycle(&init_to, &state_to);

    Ok((
        ConsequentDfa {
            pool: dfa_pool,
            leaf_tab: b.leaf_tab,
            num_states,
            init_matched,
            init_dead,
            init_to,
            state_matched,
            state_dead,
            state_to,
            has_dead,
            strong: eff_strong,
        },
        frag.min_nonempty_len.unwrap_or(1),
    ))
}

pub(crate) fn compute_warm_start(nl: &Netlist, tab: &LeafTable, skip: u32, memo: &mut Lookback) -> u32 {
    let mut warm = skip;
    for (&(val, _), &min_off) in tab.exprs.iter().zip(&tab.min_offset) {
        let lb = nl.lookback(val, memo);
        warm = warm.max(lb.saturating_sub(min_off));
    }
    warm
}

fn wrap_abort_free(mut seq: NfaSeq, aborts: &[AbortSpec]) -> NfaSeq {
    for ab in aborts {
        seq = NfaSeq::Throughout { cond: ab.cond, negated: true, seq: Box::new(seq) };
    }
    seq
}

fn build_cover_consequent(
    nl: &Netlist,
    leaves: &[Option<ValueId>],
    prop_expr: &PropExpr,
    reached: Option<ValueId>,
    skip: u32,
    memo: &mut Lookback,
) -> Result<(AntecedentPlan, ConsequentPlan, u32), String> {
    let norm = norm_prop(prop_expr, false, true, true)?;
    let (outer_aborts, body) = peel_aborts(norm);

    if let NormProp::Until { hold, .. } = &body {
        return Err(if hold.is_some() { "a cover of `until`" } else { "a cover of `s_eventually`" }.into());
    }

    // Implication in `cover property` (`lhs |-> rhs` / `lhs |=> rhs`):
    // If there are NO outer `accept_on` aborts (only optional `reject_on`), `lhs |-> rhs` in `cover`
    // is covered iff `lhs #-# rhs` holds! If an outer `accept_on` wraps `(lhs |-> rhs)`, evaluate
    // `lhs` as an antecedent or `FollowedBy` depending on operator:
    if let NormProp::Implication { overlapped, nfa_lhs, rhs, .. } = body {
        let (inner_aborts, rhs_body) = peel_aborts(*rhs);
        if let NormProp::Until { hold, .. } = &rhs_body {
            return Err(if hold.is_some() { "a cover of `until`" } else { "a cover of `s_eventually`" }.into());
        }
        let all_aborts: Vec<AbortSpec> = outer_aborts.iter().chain(&inner_aborts).copied().collect();
        let has_accept = all_aborts.iter().any(|a| !a.reject);
        if !has_accept && matches!(rhs_body, NormProp::Seq { .. }) {
            let NormProp::Seq { seq: r_seq, .. } = rhs_body else { unreachable!() };
            let r_guarded = wrap_abort_free(r_seq, &inner_aborts);
            let combined_np = reduce_followed_by(
                nl,
                leaves,
                overlapped,
                nfa_lhs,
                NormProp::Seq { seq: r_guarded, strong: true },
                true,
            )?;
            let NormProp::Seq { seq: full_seq, .. } = combined_np else { unreachable!() };
            let full_guarded = wrap_abort_free(full_seq, &outer_aborts);
            let mut b = SeqNfaBuilder::new(nl, leaves, MAX_NFA_STATES);
            let inj = b.pool.var(GVar::Inject)?;
            let frag = b.build(&full_guarded, inj, 0, false)?;
            let mut warm_start = compute_warm_start(nl, &b.leaf_tab, skip, memo);
            if let Some(rv) = reached {
                warm_start = warm_start.max(nl.lookback(rv, memo));
            }
            return Ok((
                AntecedentPlan::Always { reached },
                ConsequentPlan::CoverNfa {
                    pool: b.pool,
                    leaf_tab: b.leaf_tab,
                    state_next: b.state_next,
                    hit_now: frag.end_now,
                    reached,
                    warm_start,
                },
                warm_start,
            ));
        }
        // General implication cover with `accept_on` or `NotSeq` consequent:
        let mut lb = SeqNfaBuilder::new(nl, leaves, MAX_NFA_STATES);
        let linj = lb.pool.var(GVar::Inject)?;
        let lf_raw = lb.build(&nfa_lhs, linj, 0, false)?;
        let ant_has_match = if overlapped {
            lf_raw.min_nonempty_len.is_some() && lf_raw.end_now != Guard::False
        } else {
            lf_raw.accepts_empty || (lf_raw.min_nonempty_len.is_some() && lf_raw.end_now != Guard::False)
        };
        if !ant_has_match {
            return Err("an antecedent that has no match".into());
        }
        let guarded_lhs = wrap_abort_free(nfa_lhs, &outer_aborts);
        let mut ab = SeqNfaBuilder::new(nl, leaves, MAX_NFA_STATES);
        let ainj = ab.pool.var(GVar::Inject)?;
        let af = ab.build(&guarded_lhs, ainj, 0, false)?;
        let mut ant_warm = compute_warm_start(nl, &ab.leaf_tab, skip, memo);
        if let Some(rv) = reached {
            ant_warm = ant_warm.max(nl.lookback(rv, memo));
        }
        let min_ticks = if overlapped {
            af.min_nonempty_len.unwrap_or(1).saturating_sub(1)
        } else if af.accepts_empty {
            0
        } else {
            af.min_nonempty_len.unwrap_or(1)
        };
        let pipe_abort_free: Vec<ValueId> = outer_aborts
            .iter()
            .map(|a| leaves.get(a.cond.0 as usize).copied().flatten().ok_or("an expression that was not lowered"))
            .collect::<Result<_, _>>()?;
        let (rhs_dfa, _) = compile_cover_rhs_dfa(nl, leaves, rhs_body, &all_aborts, min_ticks)?;
        let rhs_warm = compute_warm_start(nl, &rhs_dfa.leaf_tab, skip, memo);
        let warm = ant_warm.max(rhs_warm);
        let ant = AntecedentPlan::Nfa {
            pool: ab.pool,
            leaf_tab: ab.leaf_tab,
            state_next: ab.state_next,
            accepts_empty: !overlapped && af.accepts_empty,
            end_now: af.end_now,
            reached,
            non_overlapped: !overlapped,
            pipe_abort_free,
            warm_start: warm,
        };
        return Ok((ant, ConsequentPlan::CoverDfa(rhs_dfa), warm));
    }

    let resolved = reduce_norm_prop(nl, leaves, body, true)?;

    let has_accept = outer_aborts.iter().any(|a| !a.reject);
    if !has_accept {
        if let NormProp::Seq { seq, .. } = resolved {
            let mut rb = SeqNfaBuilder::new(nl, leaves, MAX_NFA_STATES);
            let rinj = rb.pool.var(GVar::Inject)?;
            let rf = rb.build(&seq, rinj, 0, false)?;
            if rf.accepts_empty {
                return Err("a sequence that admits an empty match, used as a property".into());
            }
            if rf.min_nonempty_len.is_none() || rf.end_now == Guard::False {
                return Err("a sequence that has no match, used as a property".into());
            }
            let guarded = wrap_abort_free(seq, &outer_aborts);
            let mut b = SeqNfaBuilder::new(nl, leaves, MAX_NFA_STATES);
            let inj = b.pool.var(GVar::Inject)?;
            let frag = b.build(&guarded, inj, 0, false)?;
            let mut warm_start = compute_warm_start(nl, &b.leaf_tab, skip, memo);
            if let Some(rv) = reached {
                warm_start = warm_start.max(nl.lookback(rv, memo));
            }
            return Ok((
                AntecedentPlan::Always { reached },
                ConsequentPlan::CoverNfa {
                    pool: b.pool,
                    leaf_tab: b.leaf_tab,
                    state_next: b.state_next,
                    hit_now: frag.end_now,
                    reached,
                    warm_start,
                },
                warm_start,
            ));
        }
    }

    let (dfa, _) = compile_cover_rhs_dfa(nl, leaves, resolved, &outer_aborts, 0)?;
    let mut warm_start = compute_warm_start(nl, &dfa.leaf_tab, skip, memo);
    if let Some(rv) = reached {
        warm_start = warm_start.max(nl.lookback(rv, memo));
    }
    Ok((AntecedentPlan::Always { reached }, ConsequentPlan::CoverDfa(dfa), warm_start))
}

fn compile_cover_rhs_dfa(
    nl: &Netlist,
    leaves: &[Option<ValueId>],
    body: NormProp,
    aborts: &[AbortSpec],
    min_ticks: u32,
) -> Result<(ConsequentDfa, u32), String> {
    let body = reduce_norm_prop(nl, leaves, body, true)?;
    let (seq, mode) = match body {
        NormProp::Seq { seq, strong } => (seq, DfaMode::Pos { strong }),
        NormProp::NotSeq { seq, negated_weak } => {
            (seq, if negated_weak { DfaMode::NegWeak } else { DfaMode::NegStrong })
        }
        NormProp::Until { hold, .. } => {
            return Err(if hold.is_some() { "a cover of `until`" } else { "a cover of `s_eventually`" }.into());
        }
        _ => return Err("unsupported operator in `cover property`".into()),
    };
    let (dfa, min_len) = compile_consequent_dfa(nl, leaves, &seq, mode, aborts, min_ticks)?;
    if dfa.init_matched == Guard::False
        && dfa.state_matched.iter().all(|&g| g == Guard::False)
        && dfa_has_cycle(&dfa.init_to, &dfa.state_to)
    {
        return Err("a cover of an unbounded safety invariant with no finite witness".into());
    }
    Ok((dfa, min_len))
}

#[allow(clippy::too_many_arguments)]
pub(crate) fn plan_automaton(
    nl: &Netlist,
    prop: &BoundProperty,
    leaves: &[Option<ValueId>],
    reached: Option<ValueId>,
    clock: ClockSpec,
    disable: Option<ValueId>,
    opts: &PropertyOptions,
    memo: &mut Lookback,
) -> Result<Plan, String> {
    let skip = nl.skip_for(clock, opts);
    let disable_lb = disable.map_or(0, |d| nl.lookback(d, memo));
    let eff_skip = skip.max(disable_lb);

    if prop.kind == PropKind::Cover {
        let (ant, cover_plan, warm) = build_cover_consequent(nl, leaves, &prop.expr, reached, eff_skip, memo)?;
        return Ok(Plan {
            kind: PropKind::Cover,
            loc: prop.loc,
            clock,
            terms: Vec::new(),
            live: Vec::new(),
            two_state: false,
            enable: Cond::True,
            expr: Cond::True,
            disable,
            span: 0,
            warm,
            until: None,
            automaton: Some(AutomatonPlan {
                antecedent: ant,
                consequent: cover_plan,
                ant_reject: None,
                witness_cover: None,
            }),
        });
    }

    // `Assert`, `Assume`, or `Restrict`:
    let norm = norm_prop(&prop.expr, false, false, true)?;
    let (outer_aborts, top_body) = peel_aborts(norm);

    let mut ant_reject: Option<(ConsequentDfa, Option<ValueId>)> = None;
    let mut has_ant = false;
    let (antecedent, ant_min_ticks, mut warm_max, eff_aborts, rhs_norm) = match top_body {
        NormProp::Implication { overlapped, orig_lhs, nfa_lhs, rhs, .. } => {
            has_ant = true;
            let (inner_aborts, rhs_inner) = peel_aborts(*rhs);
            let combined_aborts: Vec<AbortSpec> = outer_aborts.iter().chain(&inner_aborts).copied().collect();

            if outer_aborts.is_empty() && orig_lhs.as_ref().is_some_and(|s| !seq_needs_automaton(s)) {
                let lhs = orig_lhs.as_ref().unwrap();
                let mut m = Matcher::new(leaves);
                let r_cond = match reached {
                    Some(v) => m.terms.leaf(0, v)?,
                    None => Cond::True,
                };
                let mut starts_map: BTreeMap<u32, Cond> = BTreeMap::new();
                for (end, cond) in m.matches(lhs, 0)? {
                    let at = match (overlapped, end) {
                        (true, 0) => continue,
                        (true, _) => end - 1,
                        (false, _) => end,
                    };
                    let c = m.terms.and(r_cond, cond)?;
                    m.add(&mut starts_map, at, c)?;
                }
                if starts_map.is_empty() {
                    return Err("an antecedent that has no match".into());
                }
                let terms = m.terms;
                let mut planned = Vec::new();
                let mut w_max = eff_skip;
                let min_at = *starts_map.keys().next().unwrap_or(&0);
                for (at, when) in starts_map {
                    if at > crate::sva::MAX_PROPERTY_SPAN {
                        return Err(too_long());
                    }
                    let mut hist = if disable.is_some() { at.saturating_add(disable_lb) } else { 0 };
                    for (i, used) in live_terms(&terms.nodes, when).into_iter().enumerate() {
                        if let (true, &Term::Leaf { at: tick, value }) = (used, &terms.nodes[i]) {
                            hist = hist.max((at - tick).saturating_add(nl.lookback(value, memo)));
                        }
                    }
                    let first = eff_skip.saturating_add(at).max(hist);
                    w_max = w_max.max(first);
                    planned.push((at, when, first));
                }
                (
                    AntecedentPlan::Bounded {
                        terms: terms.nodes,
                        two_state: terms.negated,
                        starts: planned,
                        non_overlapped: false,
                    },
                    min_at,
                    w_max,
                    combined_aborts,
                    rhs_inner,
                )
            } else {
                // Verify raw `nfa_lhs` has at least one match:
                let mut check_b = SeqNfaBuilder::new(nl, leaves, MAX_NFA_STATES);
                let cinj = check_b.pool.var(GVar::Inject)?;
                let cfrag = check_b.build(&nfa_lhs, cinj, 0, false)?;
                let ant_has_match = if overlapped {
                    cfrag.min_nonempty_len.is_some() && cfrag.end_now != Guard::False
                } else {
                    cfrag.accepts_empty || (cfrag.min_nonempty_len.is_some() && cfrag.end_now != Guard::False)
                };
                if !ant_has_match {
                    return Err("an antecedent that has no match".into());
                }

                // If any outer abort is a `reject_on` / `sync_reject_on`, build the in-flight antecedent
                // rejection DFA so `c` rejects immediately at `attempt_start` or while `lhs` is completable!
                if outer_aborts.iter().any(|a| a.reject) {
                    let (rej_dfa, _) =
                        compile_consequent_dfa(nl, leaves, &nfa_lhs, DfaMode::AntReject, &outer_aborts, 0)?;
                    ant_reject = Some((rej_dfa, reached));
                }

                let guarded_lhs = wrap_abort_free(nfa_lhs, &outer_aborts);
                let mut b = SeqNfaBuilder::new(nl, leaves, MAX_NFA_STATES);
                let inj = b.pool.var(GVar::Inject)?;
                let frag = b.build(&guarded_lhs, inj, 0, false)?;
                let mut w = compute_warm_start(nl, &b.leaf_tab, eff_skip, memo);
                if let Some(rv) = reached {
                    w = w.max(nl.lookback(rv, memo));
                }
                if let Some((ref r_dfa, _)) = ant_reject {
                    w = w.max(compute_warm_start(nl, &r_dfa.leaf_tab, eff_skip, memo));
                }
                let min_ticks = if overlapped {
                    cfrag.min_nonempty_len.unwrap_or(1).saturating_sub(1)
                } else if cfrag.accepts_empty {
                    0
                } else {
                    cfrag.min_nonempty_len.unwrap_or(1)
                };
                // For `|=>`, only outer `accept_on` suppresses `ant_pipe`; outer `reject_on` lets `rhs` start
                // so `rhs`'s own `outer_aborts` immediately rejects on that tick!
                let pipe_abort_free: Vec<ValueId> = outer_aborts
                    .iter()
                    .filter(|a| !a.reject)
                    .map(|a| {
                        leaves.get(a.cond.0 as usize).copied().flatten().ok_or("an expression that was not lowered")
                    })
                    .collect::<Result<_, _>>()?;
                (
                    AntecedentPlan::Nfa {
                        pool: b.pool,
                        leaf_tab: b.leaf_tab,
                        state_next: b.state_next,
                        accepts_empty: !overlapped && frag.accepts_empty,
                        end_now: frag.end_now,
                        reached,
                        non_overlapped: !overlapped,
                        pipe_abort_free,
                        warm_start: w,
                    },
                    min_ticks,
                    w,
                    combined_aborts,
                    rhs_inner,
                )
            }
        }
        other => {
            let w = eff_skip.max(reached.map_or(0, |r| nl.lookback(r, memo)));
            (AntecedentPlan::Always { reached }, 0u32, w, outer_aborts, other)
        }
    };

    // Unwrap any inner aborts on `rhs_norm` (in case `rhs_norm` wasn't an `Implication` above):
    let (extra_aborts, rhs_core) = peel_aborts(rhs_norm);
    let mut all_aborts = eff_aborts;
    all_aborts.extend(extra_aborts);

    // Handle 1-tick boolean `FollowedBy` before `Until` (e.g., `not (a |-> b until c)` = `a #-# ((!c) s_until_with ...)`):
    if let NormProp::FollowedBy { overlapped: true, ref nfa_lhs, ref rhs } = rhs_core {
        if matches!(nfa_lhs, NfaSeq::Bool(_) | NfaSeq::NotBool(_)) && matches!(**rhs, NormProp::Until { .. }) {
            let NormProp::Until { strong, overlapping, ref hold, ref release } = **rhs else { unreachable!() };
            let prefix_bf = match *nfa_lhs {
                NfaSeq::Bool(e) => BoolFormula::Leaf(e),
                NfaSeq::NotBool(e) => BoolFormula::Not(Box::new(BoolFormula::Leaf(e))),
                _ => unreachable!(),
            };
            // `prefix #-# (h until r)`: at start tick `prefix` must hold; we enforce `prefix` at `start`
            // via an `AntReject`-style 0-state check (`reject_on(!prefix)` on `start` only), or by
            // building a 1-tick `ant_reject` when `ant_reject.is_none()`!
            if ant_reject.is_none() && matches!(antecedent, AntecedentPlan::Always { .. }) {
                let mut rej_aborts = all_aborts.clone();
                let _ = prefix_bf;
                // Build `NotWeak(nfa_lhs)`? Even simpler: `nfa_lhs` as `Pos` 1-tick `ConsequentDfa`!
                // On `nfa_lhs` (`Bool` or `NotBool`), `num_states == 0`, `init_dead` fires iff `nfa_lhs` fails
                // at `start` (respecting `all_aborts`!), so `ant_reject = Some((prefix_dfa, reached))`!
                let (prefix_dfa, _) = compile_consequent_dfa(
                    nl,
                    leaves,
                    nfa_lhs,
                    DfaMode::Pos { strong: false },
                    &rej_aborts,
                    ant_min_ticks,
                )?;
                rej_aborts.clear();
                warm_max = warm_max.max(compute_warm_start(nl, &prefix_dfa.leaf_tab, eff_skip, memo));
                let hold_vf = hold.as_ref().map(|h| ValFormula::from_bool_formula(h, leaves)).transpose()?;
                let rel_vf = ValFormula::from_bool_formula(release, leaves)?;
                let val_aborts: Vec<ValAbortSpec> = all_aborts
                    .iter()
                    .map(|a| {
                        let v = leaves
                            .get(a.cond.0 as usize)
                            .copied()
                            .flatten()
                            .ok_or_else(|| "an expression that was not lowered".to_string())?;
                        Ok(ValAbortSpec { reject: a.reject, val: v })
                    })
                    .collect::<Result<_, String>>()?;
                let mut rhs_lb =
                    hold_vf.as_ref().map_or(0, |h| h.max_lookback(nl, memo)).max(rel_vf.max_lookback(nl, memo));
                for va in &val_aborts {
                    rhs_lb = rhs_lb.max(nl.lookback(va.val, memo));
                }
                warm_max = warm_max.max(rhs_lb.saturating_sub(ant_min_ticks));
                return Ok(Plan {
                    kind: prop.kind,
                    loc: prop.loc,
                    clock,
                    terms: Vec::new(),
                    live: Vec::new(),
                    two_state: false,
                    enable: Cond::True,
                    expr: Cond::True,
                    disable,
                    span: 0,
                    warm: warm_max,
                    until: None,
                    automaton: Some(AutomatonPlan {
                        antecedent,
                        consequent: ConsequentPlan::Until {
                            hold: hold_vf,
                            release: rel_vf,
                            aborts: val_aborts,
                            with: overlapping,
                            strong,
                        },
                        ant_reject: Some((prefix_dfa, reached)),
                        witness_cover: None,
                    }),
                });
            }
        }
    }

    let resolved_rhs = reduce_norm_prop(nl, leaves, rhs_core, false)?;

    // Check if consequent is `Until` (`b until c`, `s_eventually bool`, or their negations/aborts):
    if let NormProp::Until { strong, overlapping, hold, release } = resolved_rhs {
        let hold_vf = hold.as_ref().map(|h| ValFormula::from_bool_formula(h, leaves)).transpose()?;
        let rel_vf = ValFormula::from_bool_formula(&release, leaves)?;
        let val_aborts: Vec<ValAbortSpec> = all_aborts
            .iter()
            .map(|a| {
                let v = leaves
                    .get(a.cond.0 as usize)
                    .copied()
                    .flatten()
                    .ok_or_else(|| "an expression that was not lowered".to_string())?;
                Ok(ValAbortSpec { reject: a.reject, val: v })
            })
            .collect::<Result<_, String>>()?;
        let mut rhs_lb = hold_vf.as_ref().map_or(0, |h| h.max_lookback(nl, memo)).max(rel_vf.max_lookback(nl, memo));
        for va in &val_aborts {
            rhs_lb = rhs_lb.max(nl.lookback(va.val, memo));
        }
        let adj_lb = rhs_lb.saturating_sub(ant_min_ticks);
        warm_max = warm_max.max(adj_lb);
        let mut ant = antecedent;
        match &mut ant {
            AntecedentPlan::Bounded { starts, .. } => {
                for (_, _, first) in starts {
                    *first = (*first).max(adj_lb);
                }
            }
            AntecedentPlan::Nfa { warm_start, .. } => {
                *warm_start = (*warm_start).max(adj_lb);
            }
            AntecedentPlan::Always { .. } => {}
        }
        return Ok(Plan {
            kind: prop.kind,
            loc: prop.loc,
            clock,
            terms: Vec::new(),
            live: Vec::new(),
            two_state: false,
            enable: Cond::True,
            expr: Cond::True,
            disable,
            span: 0,
            warm: warm_max,
            until: None,
            automaton: Some(AutomatonPlan {
                antecedent: ant,
                consequent: ConsequentPlan::Until {
                    hold: hold_vf,
                    release: rel_vf,
                    aborts: val_aborts,
                    with: overlapping,
                    strong,
                },
                ant_reject,
                witness_cover: None,
            }),
        });
    }

    let (rhs_seq, dfa_mode) = match resolved_rhs {
        NormProp::Seq { seq, strong } => (seq, DfaMode::Pos { strong }),
        NormProp::NotSeq { seq, negated_weak } => {
            (seq, if negated_weak { DfaMode::NegWeak } else { DfaMode::NegStrong })
        }
        _ => return Err("unsupported property operator".into()),
    };

    let (dfa, _) = compile_consequent_dfa(nl, leaves, &rhs_seq, dfa_mode, &all_aborts, ant_min_ticks)?;
    let rhs_warm = compute_warm_start(nl, &dfa.leaf_tab, eff_skip, memo);
    warm_max = warm_max.max(rhs_warm);
    let mut ant = antecedent;
    match &mut ant {
        AntecedentPlan::Bounded { starts, .. } => {
            for (_, _, first) in starts {
                *first = (*first).max(rhs_warm);
            }
        }
        AntecedentPlan::Nfa { warm_start, .. } => {
            *warm_start = (*warm_start).max(rhs_warm);
        }
        AntecedentPlan::Always { .. } => {}
    }

    let witness_cover =
        if prop.kind == PropKind::Assert && !dfa.strong && ant_reject.is_none() && (has_ant || reached.is_some()) {
            build_cover_consequent(nl, leaves, &prop.expr, reached, eff_skip, memo).ok().and_then(|(c_ant, cp, w)| {
                if matches!(c_ant, AntecedentPlan::Always { .. }) {
                    warm_max = warm_max.max(w);
                    Some(Box::new(cp))
                } else {
                    None
                }
            })
        } else {
            None
        };

    Ok(Plan {
        kind: prop.kind,
        loc: prop.loc,
        clock,
        terms: Vec::new(),
        live: Vec::new(),
        two_state: false,
        enable: Cond::True,
        expr: Cond::True,
        disable,
        span: 0,
        warm: warm_max,
        until: None,
        automaton: Some(AutomatonPlan {
            antecedent: ant,
            consequent: ConsequentPlan::Dfa(dfa),
            ant_reject,
            witness_cover,
        }),
    })
}

pub(crate) fn related_automaton_cover(p: &Plan, witness: bool) -> Option<Plan> {
    if p.kind != PropKind::Assert {
        return None;
    }
    let auto = p.automaton.as_ref()?;
    let has_precond = match &auto.antecedent {
        AntecedentPlan::Always { reached } => reached.is_some(),
        AntecedentPlan::Bounded { .. } | AntecedentPlan::Nfa { .. } => true,
    };
    if !has_precond {
        return None;
    }
    match &auto.consequent {
        ConsequentPlan::Dfa(dfa) if !dfa.strong => {}
        _ => return None,
    }
    if witness {
        let cov = auto.witness_cover.as_ref()?.as_ref().clone();
        Some(Plan {
            kind: PropKind::Cover,
            loc: p.loc,
            clock: p.clock,
            terms: Vec::new(),
            live: Vec::new(),
            two_state: false,
            enable: Cond::True,
            expr: Cond::True,
            disable: p.disable,
            span: 0,
            warm: p.warm,
            until: None,
            automaton: Some(AutomatonPlan {
                antecedent: AntecedentPlan::Always { reached: None },
                consequent: cov,
                ant_reject: None,
                witness_cover: None,
            }),
        })
    } else {
        Some(Plan {
            kind: PropKind::Cover,
            loc: p.loc,
            clock: p.clock,
            terms: Vec::new(),
            live: Vec::new(),
            two_state: false,
            enable: Cond::True,
            expr: Cond::True,
            disable: p.disable,
            span: 0,
            warm: p.warm,
            until: None,
            automaton: Some(AutomatonPlan {
                antecedent: auto.antecedent.clone(),
                consequent: ConsequentPlan::PreconditionCover,
                ant_reject: None,
                witness_cover: None,
            }),
        })
    }
}
