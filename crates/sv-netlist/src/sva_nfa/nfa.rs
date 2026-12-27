//! Zero-loop Glushkov/Thompson sequence NFA compiler (`SeqNfaBuilder`) over [`GuardPool`].
//!
//! # Invariants
//!
//! - Every nullable sequence operand is factored into `(epsilon | S_+)` so `SeqNfaBuilder`
//!   never creates combinational self-loops even under nested `[*0:$]`, `##0`, or `first_match`.
//! - Register allocation enforces `max_states` fail-closed before subset construction.

use sv_semantic::{CycleBound, CycleRange, ExprId, RepeatKind, SeqExpr};

use crate::ir::{Netlist, ValueId};
use crate::sva::{bounds_checked, too_large, too_long};

use super::dfa::{compile_consequent_dfa, DfaMode};
use super::guard::{GNode, GVar, Guard, GuardPool, LeafTable};
use super::MAX_CONSEQUENT_NFA_STATES;

/// Internal sequence AST enriched with negated boolean leaves, negated `throughout` guards,
/// and embedded complement DFAs (`NotWeak`) produced by property negation normal form.
#[derive(Clone, Debug)]
pub(crate) enum NfaSeq {
    Bool(ExprId),
    NotBool(ExprId),
    Delay { range: CycleRange, lhs: Option<Box<NfaSeq>>, rhs: Box<NfaSeq> },
    Fusion(Box<NfaSeq>, Box<NfaSeq>),
    Repeat { kind: RepeatKind, range: CycleRange, seq: Box<NfaSeq> },
    Or(Box<NfaSeq>, Box<NfaSeq>),
    Throughout { cond: ExprId, negated: bool, seq: Box<NfaSeq> },
    FirstMatch(Box<NfaSeq>),
    NotWeak(Box<NfaSeq>),
    And(Box<NfaSeq>, Box<NfaSeq>),
    Intersect(Box<NfaSeq>, Box<NfaSeq>),
    Within(Box<NfaSeq>, Box<NfaSeq>),
    Clocked,
    UnsupportedLocal,
}

impl NfaSeq {
    pub(crate) fn from_seq(s: &SeqExpr) -> Self {
        match s {
            SeqExpr::Bool(e) => Self::Bool(*e),
            SeqExpr::Delay { range, lhs, rhs } => Self::Delay {
                range: *range,
                lhs: lhs.as_deref().map(|l| Box::new(Self::from_seq(l))),
                rhs: Box::new(Self::from_seq(rhs)),
            },
            SeqExpr::Fusion(a, b) => Self::Fusion(Box::new(Self::from_seq(a)), Box::new(Self::from_seq(b))),
            SeqExpr::Repeat { kind, range, seq } => {
                Self::Repeat { kind: *kind, range: *range, seq: Box::new(Self::from_seq(seq)) }
            }
            SeqExpr::Or(a, b) => Self::Or(Box::new(Self::from_seq(a)), Box::new(Self::from_seq(b))),
            SeqExpr::Throughout { cond, seq } => {
                Self::Throughout { cond: *cond, negated: false, seq: Box::new(Self::from_seq(seq)) }
            }
            SeqExpr::FirstMatch(inner) => Self::FirstMatch(Box::new(Self::from_seq(inner))),
            SeqExpr::And(a, b) => Self::And(Box::new(Self::from_seq(a)), Box::new(Self::from_seq(b))),
            SeqExpr::Intersect(a, b) => Self::Intersect(Box::new(Self::from_seq(a)), Box::new(Self::from_seq(b))),
            SeqExpr::Within(a, b) => Self::Within(Box::new(Self::from_seq(a)), Box::new(Self::from_seq(b))),
            SeqExpr::Clocked { .. } => Self::Clocked,
            SeqExpr::MatchItems { .. } => Self::UnsupportedLocal,
        }
    }

    pub(crate) fn has_unbounded_wait(&self) -> bool {
        match self {
            Self::Bool(_) | Self::NotBool(_) | Self::Clocked | Self::UnsupportedLocal => false,
            Self::Delay { range, lhs, rhs } => {
                range.max == CycleBound::Unbounded
                    || lhs.as_deref().is_some_and(Self::has_unbounded_wait)
                    || rhs.has_unbounded_wait()
            }
            Self::Fusion(a, b) | Self::Or(a, b) | Self::And(a, b) | Self::Intersect(a, b) | Self::Within(a, b) => {
                a.has_unbounded_wait() || b.has_unbounded_wait()
            }
            Self::Repeat { kind, range, seq } => {
                matches!(kind, RepeatKind::Goto | RepeatKind::NonConsecutive)
                    || range.max == CycleBound::Unbounded
                    || seq.has_unbounded_wait()
            }
            Self::Throughout { seq, .. } | Self::FirstMatch(seq) | Self::NotWeak(seq) => seq.has_unbounded_wait(),
        }
    }
}

/// 2-state boolean formula over property leaf expressions (used by `until` and its negations).
#[derive(Clone, Debug)]
pub(crate) enum BoolFormula {
    Const(bool),
    Leaf(ExprId),
    Not(Box<BoolFormula>),
    And(Box<BoolFormula>, Box<BoolFormula>),
}

/// Enclosing abort specification (`accept_on` / `sync_accept_on` vs `reject_on` / `sync_reject_on`).
#[derive(Clone, Copy, Debug)]
pub(crate) struct AbortSpec {
    pub(crate) reject: bool,
    pub(crate) cond: ExprId,
}

/// Compiled sequence NFA fragment.
#[derive(Clone, Copy, Debug)]
pub(crate) struct Frag {
    /// Whether the sequence admits the empty match (`start == end`).
    pub(crate) accepts_empty: bool,
    /// Combinational signal true on the last tick of any non-empty match.
    pub(crate) end_now: Guard,
    /// Shortest non-empty match length in clock ticks (`None` if no non-empty match exists).
    pub(crate) min_nonempty_len: Option<u32>,
}

pub(crate) struct SeqNfaBuilder<'a> {
    nl: &'a Netlist,
    leaves: &'a [Option<ValueId>],
    pub(crate) pool: GuardPool,
    pub(crate) leaf_tab: LeafTable,
    /// Next-state formula for each allocated NFA flip-flop.
    pub(crate) state_next: Vec<Guard>,
    /// Stack of active `throughout` boolean guards.
    throughout_stack: Vec<Guard>,
    /// Maximum allowed NFA states.
    max_states: usize,
    /// Whether we are inside a repetition loop (disallows `first_match` inside loop body).
    in_loop: bool,
}

impl<'a> SeqNfaBuilder<'a> {
    pub(crate) fn new(nl: &'a Netlist, leaves: &'a [Option<ValueId>], max_states: usize) -> Self {
        Self {
            nl,
            leaves,
            pool: GuardPool::default(),
            leaf_tab: LeafTable::default(),
            state_next: Vec::new(),
            throughout_stack: Vec::new(),
            max_states,
            in_loop: false,
        }
    }

    pub(super) fn alloc_reg(&mut self, next: Guard) -> Result<(usize, Guard), String> {
        if self.state_next.len() >= self.max_states {
            return Err(if self.max_states <= MAX_CONSEQUENT_NFA_STATES { too_large() } else { too_long() });
        }
        let idx = self.state_next.len();
        let gated_next = self.apply_throughout(next)?;
        self.state_next.push(gated_next);
        let out = self.pool.var(GVar::NfaState(idx as u16))?;
        Ok((idx, out))
    }

    /// Runs `f` with `self.in_loop` set to `true`, unconditionally restoring the prior flag
    /// regardless of whether `f` returns `Ok` or exits early via `?` / `Err`.
    fn with_in_loop<T>(&mut self, f: impl FnOnce(&mut Self) -> T) -> T {
        let saved = self.in_loop;
        self.in_loop = true;
        let res = f(self);
        self.in_loop = saved;
        res
    }

    fn apply_throughout(&mut self, mut g: Guard) -> Result<Guard, String> {
        for &th in &self.throughout_stack.clone() {
            g = self.pool.and(g, th)?;
        }
        Ok(g)
    }

    pub(super) fn pos_leaf(&mut self, e: ExprId, min_off: u32) -> Result<Guard, String> {
        let v = self.leaves.get(e.0 as usize).copied().flatten().ok_or("an expression that was not lowered")?;
        let idx = self.leaf_tab.intern(v, false, min_off)?;
        self.pool.var(GVar::PosLeaf(idx))
    }

    pub(super) fn pos_and_neg_leaf(&mut self, e: ExprId, min_off: u32) -> Result<(Guard, Guard), String> {
        let v = self.leaves.get(e.0 as usize).copied().flatten().ok_or("an expression that was not lowered")?;
        let four = self.nl.value(v).four_state;
        let idx = self.leaf_tab.intern(v, four, min_off)?;
        let pos = self.pool.var(GVar::PosLeaf(idx))?;
        let neg = if four { self.pool.var(GVar::NegLeaf(idx))? } else { self.pool.not(pos)? };
        Ok((pos, neg))
    }

    fn import_dfa_guard(
        &mut self,
        src_pool: &GuardPool,
        root: Guard,
        pos_map: &[Guard],
        neg_map: &[Option<Guard>],
    ) -> Result<Guard, String> {
        match root {
            Guard::False => Ok(Guard::False),
            Guard::True => Ok(Guard::True),
            Guard::Node(idx) => {
                let mut mapped = vec![Guard::False; (idx as usize) + 1];
                for i in 0..=(idx as usize) {
                    mapped[i] = match src_pool.nodes[i] {
                        GNode::Var(GVar::PosLeaf(k)) => pos_map[k as usize],
                        GNode::Var(GVar::NegLeaf(k)) => neg_map[k as usize].expect("4-state neg mapped"),
                        GNode::Var(GVar::Inject | GVar::NfaState(_)) => unreachable!("DFA guard has only leaf vars"),
                        GNode::Not(a) => self.pool.not(mapped[a as usize])?,
                        GNode::And(a, b) => {
                            let ga = match a {
                                Guard::False => Guard::False,
                                Guard::True => Guard::True,
                                Guard::Node(j) => mapped[j as usize],
                            };
                            let gb = match b {
                                Guard::False => Guard::False,
                                Guard::True => Guard::True,
                                Guard::Node(j) => mapped[j as usize],
                            };
                            self.pool.and(ga, gb)?
                        }
                        GNode::Or(a, b) => {
                            let ga = match a {
                                Guard::False => Guard::False,
                                Guard::True => Guard::True,
                                Guard::Node(j) => mapped[j as usize],
                            };
                            let gb = match b {
                                Guard::False => Guard::False,
                                Guard::True => Guard::True,
                                Guard::Node(j) => mapped[j as usize],
                            };
                            self.pool.or(ga, gb)?
                        }
                    };
                }
                Ok(mapped[idx as usize])
            }
        }
    }

    /// Delays `sig` by `[min_ticks ..= max_ticks]` (or `[min_ticks .. $]`) clock ticks:
    /// at offset `0`, returns `sig` combinationally; at offset `k >= 1`, shifts through `k` registers.
    fn delay_signal(&mut self, sig: Guard, min_ticks: u32, max_bound: CycleBound) -> Result<Guard, String> {
        if sig == Guard::False {
            return Ok(Guard::False);
        }
        match max_bound {
            CycleBound::Const(max_ticks) => {
                if max_ticks < min_ticks {
                    return Ok(Guard::False);
                }
                if max_ticks > crate::sva::MAX_PROPERTY_SPAN {
                    return Err(too_long());
                }
                let mut out = if min_ticks == 0 { sig } else { Guard::False };
                let mut cur = sig;
                for step in 1..=max_ticks {
                    let (_, q) = self.alloc_reg(cur)?;
                    cur = q;
                    if step >= min_ticks {
                        out = self.pool.or(out, cur)?;
                    }
                }
                Ok(out)
            }
            CycleBound::Unbounded => {
                if min_ticks > crate::sva::MAX_PROPERTY_SPAN {
                    return Err(too_long());
                }
                let mut cur = sig;
                for _ in 0..min_ticks {
                    let (_, q) = self.alloc_reg(cur)?;
                    cur = q;
                }
                // Sticky wait register: holds `1` on every subsequent tick after `cur` arrives.
                let (hold_idx, hold_q) = self.alloc_reg(Guard::False)?;
                let active = self.pool.or(cur, hold_q)?;
                let hold_next = self.apply_throughout(active)?;
                self.state_next[hold_idx] = hold_next;
                Ok(active)
            }
        }
    }

    pub(crate) fn build(
        &mut self,
        s: &NfaSeq,
        inject: Guard,
        min_off: u32,
        allow_first_match: bool,
    ) -> Result<Frag, String> {
        match s {
            NfaSeq::Bool(e) => {
                let b = self.pos_leaf(*e, min_off)?;
                let raw = self.pool.and(inject, b)?;
                let end_now = self.apply_throughout(raw)?;
                Ok(Frag { accepts_empty: false, end_now, min_nonempty_len: Some(1) })
            }
            NfaSeq::NotBool(e) => {
                let pos = self.pos_leaf(*e, min_off)?;
                let b = self.pool.not(pos)?;
                let raw = self.pool.and(inject, b)?;
                let end_now = self.apply_throughout(raw)?;
                Ok(Frag { accepts_empty: false, end_now, min_nonempty_len: Some(1) })
            }
            NfaSeq::NotWeak(inner) => {
                let (dfa, _) =
                    compile_consequent_dfa(self.nl, self.leaves, inner, DfaMode::Pos { strong: false }, &[], min_off)?;
                let mut pos_map = Vec::with_capacity(dfa.leaf_tab.exprs.len());
                let mut neg_map = Vec::with_capacity(dfa.leaf_tab.exprs.len());
                for (&(val, is_four), &off) in dfa.leaf_tab.exprs.iter().zip(&dfa.leaf_tab.min_offset) {
                    let k = self.leaf_tab.intern(val, is_four, off)?;
                    let pg = self.pool.var(GVar::PosLeaf(k))?;
                    pos_map.push(pg);
                    if is_four {
                        neg_map.push(Some(self.pool.var(GVar::NegLeaf(k))?));
                    } else {
                        neg_map.push(None);
                    }
                }
                let mut regs = Vec::with_capacity(dfa.num_states);
                for _ in 0..dfa.num_states {
                    regs.push(self.alloc_reg(Guard::False)?);
                }
                let init_dead_g = self.import_dfa_guard(&dfa.pool, dfa.init_dead, &pos_map, &neg_map)?;
                let mut init_to_g = Vec::with_capacity(dfa.num_states);
                for d in 0..dfa.num_states {
                    init_to_g.push(self.import_dfa_guard(&dfa.pool, dfa.init_to[d], &pos_map, &neg_map)?);
                }
                let mut state_dead_g = Vec::with_capacity(dfa.num_states);
                let mut state_to_g = Vec::with_capacity(dfa.num_states);
                for d in 0..dfa.num_states {
                    state_dead_g.push(self.import_dfa_guard(&dfa.pool, dfa.state_dead[d], &pos_map, &neg_map)?);
                    let mut row = Vec::with_capacity(dfa.num_states);
                    for d2 in 0..dfa.num_states {
                        row.push(self.import_dfa_guard(&dfa.pool, dfa.state_to[d][d2], &pos_map, &neg_map)?);
                    }
                    state_to_g.push(row);
                }
                for d2 in 0..dfa.num_states {
                    let mut nxt = self.pool.and(inject, init_to_g[d2])?;
                    for d in 0..dfa.num_states {
                        if state_to_g[d][d2] != Guard::False {
                            let step = self.pool.and(regs[d].1, state_to_g[d][d2])?;
                            nxt = self.pool.or(nxt, step)?;
                        }
                    }
                    self.state_next[regs[d2].0] = self.apply_throughout(nxt)?;
                }
                let mut dead_hit = self.pool.and(inject, init_dead_g)?;
                for d in 0..dfa.num_states {
                    if state_dead_g[d] != Guard::False {
                        let d_hit = self.pool.and(regs[d].1, state_dead_g[d])?;
                        dead_hit = self.pool.or(dead_hit, d_hit)?;
                    }
                }
                let end_now = self.apply_throughout(dead_hit)?;
                let min_len = if end_now == Guard::False { None } else { Some(1) };
                Ok(Frag { accepts_empty: false, end_now, min_nonempty_len: min_len })
            }
            NfaSeq::Fusion(a, b) => {
                let fa = self.build(a, inject, min_off, allow_first_match)?;
                let Some(la) = fa.min_nonempty_len else {
                    return Ok(Frag { accepts_empty: false, end_now: Guard::False, min_nonempty_len: None });
                };
                // `empty ##0 s` and `s ##0 empty` never match: `b` starts on the shared last tick `la - 1` of `a`,
                // and only `b`'s non-empty matches (`end_now`) count!
                let rhs_allow_fm = allow_first_match && seq_has_single_fixed_latency(a);
                let fb = self.build(b, fa.end_now, min_off.saturating_add(la.saturating_sub(1)), rhs_allow_fm)?;
                let min_len = fb.min_nonempty_len.map(|lb| la.saturating_add(lb).saturating_sub(1));
                Ok(Frag { accepts_empty: false, end_now: fb.end_now, min_nonempty_len: min_len })
            }
            NfaSeq::Delay { range, lhs: None, rhs } => {
                bounds_checked(range, "the delay")?;
                let delayed_inj = self.delay_signal(inject, range.min, range.max)?;
                let rhs_allow_fm = allow_first_match && range.max == CycleBound::Const(range.min);
                let fr = self.build(rhs, delayed_inj, min_off.saturating_add(range.min), rhs_allow_fm)?;
                let accepts_empty = range.min == 0 && fr.accepts_empty;
                // If `rhs` accepts empty and `range` includes `n >= 1`, `##n empty` ends on tick `from + n - 1`!
                let mut end_now = fr.end_now;
                let mut min_len = fr.min_nonempty_len.map(|lr| range.min.saturating_add(lr));
                if fr.accepts_empty {
                    let empty_tail = match range.max {
                        CycleBound::Const(0) => Guard::False,
                        CycleBound::Const(mx) => {
                            let lo = range.min.max(1) - 1;
                            self.delay_signal(inject, lo, CycleBound::Const(mx - 1))?
                        }
                        CycleBound::Unbounded => {
                            let lo = range.min.max(1) - 1;
                            self.delay_signal(inject, lo, CycleBound::Unbounded)?
                        }
                    };
                    if empty_tail != Guard::False {
                        end_now = self.pool.or(end_now, empty_tail)?;
                        let empty_len = range.min.max(1);
                        min_len = Some(min_len.map_or(empty_len, |m| m.min(empty_len)));
                    }
                }
                Ok(Frag { accepts_empty, end_now, min_nonempty_len: min_len })
            }
            NfaSeq::Delay { range, lhs: Some(lhs), rhs } => {
                bounds_checked(range, "the delay")?;
                let fl = self.build(lhs, inject, min_off, allow_first_match)?;
                let mut end_now = Guard::False;
                let mut min_len: Option<u32> = None;

                // 1. `n == 0` fusion arm (`lhs ##0 rhs`), when `range.min == 0`.
                let lhs_fixed_latency = seq_has_single_fixed_latency(lhs);
                if range.min == 0 && fl.min_nonempty_len.is_some() {
                    let la = fl.min_nonempty_len.unwrap_or(1);
                    let rhs0_allow_fm = allow_first_match && lhs_fixed_latency;
                    let fb0 =
                        self.build(rhs, fl.end_now, min_off.saturating_add(la.saturating_sub(1)), rhs0_allow_fm)?;
                    end_now = self.pool.or(end_now, fb0.end_now)?;
                    if let Some(lb) = fb0.min_nonempty_len {
                        let l0 = la.saturating_add(lb).saturating_sub(1);
                        min_len = Some(min_len.map_or(l0, |m| m.min(l0)));
                    }
                }

                // 2. `n >= 1` concatenation arms (`end + n - 1`).
                let has_pos_delay = match range.max {
                    CycleBound::Const(mx) => mx >= 1,
                    CycleBound::Unbounded => true,
                };
                let mut accepts_empty = false;
                if has_pos_delay {
                    let lo_n = range.min.max(1);
                    let shift_max = match range.max {
                        CycleBound::Const(mx) => CycleBound::Const(mx - 1),
                        CycleBound::Unbounded => CycleBound::Unbounded,
                    };
                    // `e_pulse` fires at tick `end` (`t` for empty `lhs`, `t_l + 1` via 1 reg for non-empty `lhs`).
                    let reg_l = if fl.end_now != Guard::False {
                        let (_, q) = self.alloc_reg(fl.end_now)?;
                        q
                    } else {
                        Guard::False
                    };
                    let e_pulse = if fl.accepts_empty { self.pool.or(inject, reg_l)? } else { reg_l };
                    let start_r = self.delay_signal(e_pulse, lo_n - 1, shift_max)?;
                    let base_l = if fl.accepts_empty { 0 } else { fl.min_nonempty_len.unwrap_or(1) };
                    let rhs_off = min_off.saturating_add(base_l).saturating_add(lo_n - 1);
                    let rhs_allow_fm =
                        allow_first_match && lhs_fixed_latency && shift_max == CycleBound::Const(lo_n - 1);
                    let fr = self.build(rhs, start_r, rhs_off, rhs_allow_fm)?;
                    end_now = self.pool.or(end_now, fr.end_now)?;
                    if let Some(lr) = fr.min_nonempty_len {
                        if fl.accepts_empty || fl.min_nonempty_len.is_some() {
                            let cand = base_l.saturating_add(lo_n - 1).saturating_add(lr);
                            min_len = Some(min_len.map_or(cand, |m| m.min(cand)));
                        }
                    }

                    // Handle `rhs.accepts_empty` (`e = end + n - 1`):
                    if fr.accepts_empty {
                        if fl.accepts_empty && lo_n == 1 {
                            accepts_empty = true;
                        }
                        // Non-empty `lhs` + empty `rhs`: last tick is `t_l + (n - 1)`.
                        if fl.end_now != Guard::False {
                            let tail_ne = self.delay_signal(fl.end_now, lo_n - 1, shift_max)?;
                            end_now = self.pool.or(end_now, tail_ne)?;
                            if let Some(ll) = fl.min_nonempty_len {
                                let cand = ll.saturating_add(lo_n - 1);
                                min_len = Some(min_len.map_or(cand, |m| m.min(cand)));
                            }
                        }
                        // Empty `lhs` + empty `rhs` with `n >= 2`: last tick is `from + (n - 2)`.
                        if fl.accepts_empty {
                            let ge2 = match range.max {
                                CycleBound::Const(mx) => mx >= 2,
                                CycleBound::Unbounded => true,
                            };
                            if ge2 {
                                let lo2 = lo_n.max(2) - 2;
                                let max2 = match range.max {
                                    CycleBound::Const(mx) => CycleBound::Const(mx - 2),
                                    CycleBound::Unbounded => CycleBound::Unbounded,
                                };
                                let tail_e = self.delay_signal(inject, lo2, max2)?;
                                end_now = self.pool.or(end_now, tail_e)?;
                                let cand = lo_n.max(2) - 1;
                                min_len = Some(min_len.map_or(cand, |m| m.min(cand)));
                            }
                        }
                    }
                }
                Ok(Frag { accepts_empty, end_now, min_nonempty_len: min_len })
            }
            NfaSeq::Repeat { kind: RepeatKind::Consecutive, range, seq } => {
                bounds_checked(range, "the repetition")?;
                if range.max == CycleBound::Const(0) {
                    return Ok(Frag { accepts_empty: true, end_now: Guard::False, min_nonempty_len: None });
                }
                self.with_in_loop(|this| {
                    let probe = this.build_probe_nullable(seq)?;
                    let eff_min = if probe { 1 } else { range.min.max(1) };
                    let accepts_empty = range.min == 0 || probe;

                    match range.max {
                        CycleBound::Const(max_reps) => {
                            if max_reps > crate::sva::MAX_PROPERTY_SPAN {
                                return Err(too_long());
                            }
                            let mut end_now = Guard::False;
                            let mut min_len: Option<u32> = None;
                            let mut cur_inj = inject;
                            let mut cur_off = min_off;
                            for rep in 1..=max_reps {
                                let f = this.build(seq, cur_inj, cur_off, false)?;
                                let Some(step_l) = f.min_nonempty_len else {
                                    break;
                                };
                                if rep >= eff_min {
                                    end_now = this.pool.or(end_now, f.end_now)?;
                                    let cand = step_l.saturating_mul(rep);
                                    min_len = Some(min_len.map_or(cand, |m| m.min(cand)));
                                }
                                if rep < max_reps {
                                    let (_, q) = this.alloc_reg(f.end_now)?;
                                    cur_inj = q;
                                    cur_off = cur_off.saturating_add(step_l);
                                }
                            }
                            Ok(Frag { accepts_empty, end_now, min_nonempty_len: min_len })
                        }
                        CycleBound::Unbounded => {
                            if eff_min > crate::sva::MAX_PROPERTY_SPAN {
                                return Err(too_long());
                            }
                            let mut cur_inj = inject;
                            let mut cur_off = min_off;
                            let mut total_min: u32 = 0;
                            // Build `eff_min - 1` mandatory non-empty prefix copies:
                            for _ in 1..eff_min {
                                let f = this.build(seq, cur_inj, cur_off, false)?;
                                let Some(step_l) = f.min_nonempty_len else {
                                    return Ok(Frag { accepts_empty, end_now: Guard::False, min_nonempty_len: None });
                                };
                                total_min = total_min.saturating_add(step_l);
                                let (_, q) = this.alloc_reg(f.end_now)?;
                                cur_inj = q;
                                cur_off = cur_off.saturating_add(step_l);
                            }
                            // Build the repeating tail copy `seq_+` fed by `cur_inj | reg(tail.end_now)`.
                            let (fb_idx, fb_q) = this.alloc_reg(Guard::False)?;
                            let loop_inj = this.pool.or(cur_inj, fb_q)?;
                            let f_tail = this.build(seq, loop_inj, cur_off, false)?;
                            let fb_next = this.apply_throughout(f_tail.end_now)?;
                            this.state_next[fb_idx] = fb_next;
                            let min_len = f_tail.min_nonempty_len.map(|l| total_min.saturating_add(l));
                            Ok(Frag { accepts_empty, end_now: f_tail.end_now, min_nonempty_len: min_len })
                        }
                    }
                })
            }
            NfaSeq::Repeat { kind: RepeatKind::Goto, range, seq } => {
                bounds_checked(range, "the goto repetition")?;
                if range.min == 0 {
                    return Err("goto repetition [->0] is illegal".into());
                }
                let NfaSeq::Bool(e) = seq.as_ref() else {
                    return Err("goto repetition [->] on a multi-cycle sequence".into());
                };
                let (b_pos, b_neg) = self.pos_and_neg_leaf(*e, min_off)?;
                match range.max {
                    CycleBound::Const(max_reps) => {
                        if max_reps > crate::sva::MAX_PROPERTY_SPAN {
                            return Err(too_long());
                        }
                        let mut end_now = Guard::False;
                        let mut cur_inj = inject;
                        for rep in 1..=max_reps {
                            let (wait_idx, wait_q) = self.alloc_reg(Guard::False)?;
                            let active = self.pool.or(cur_inj, wait_q)?;
                            let stay = self.pool.and(active, b_neg)?;
                            self.state_next[wait_idx] = self.apply_throughout(stay)?;
                            let hit_raw = self.pool.and(active, b_pos)?;
                            let hit = self.apply_throughout(hit_raw)?;
                            if rep >= range.min {
                                end_now = self.pool.or(end_now, hit)?;
                            }
                            if rep < max_reps {
                                let (_, next_q) = self.alloc_reg(hit)?;
                                cur_inj = next_q;
                            }
                        }
                        Ok(Frag { accepts_empty: false, end_now, min_nonempty_len: Some(range.min) })
                    }
                    CycleBound::Unbounded => {
                        if range.min > crate::sva::MAX_PROPERTY_SPAN {
                            return Err(too_long());
                        }
                        let mut cur_inj = inject;
                        for _ in 1..range.min {
                            let (wait_idx, wait_q) = self.alloc_reg(Guard::False)?;
                            let active = self.pool.or(cur_inj, wait_q)?;
                            let stay = self.pool.and(active, b_neg)?;
                            self.state_next[wait_idx] = self.apply_throughout(stay)?;
                            let hit_raw = self.pool.and(active, b_pos)?;
                            let hit = self.apply_throughout(hit_raw)?;
                            let (_, next_q) = self.alloc_reg(hit)?;
                            cur_inj = next_q;
                        }
                        let (tail_idx, tail_q) = self.alloc_reg(Guard::False)?;
                        let active = self.pool.or(cur_inj, tail_q)?;
                        let valid_bit = self.pool.or(b_pos, b_neg)?;
                        let keep = self.pool.and(active, valid_bit)?;
                        self.state_next[tail_idx] = self.apply_throughout(keep)?;
                        let hit_raw = self.pool.and(active, b_pos)?;
                        let end_now = self.apply_throughout(hit_raw)?;
                        Ok(Frag { accepts_empty: false, end_now, min_nonempty_len: Some(range.min) })
                    }
                }
            }
            NfaSeq::Repeat { kind: RepeatKind::NonConsecutive, range, seq } => {
                bounds_checked(range, "the non-consecutive repetition")?;
                let NfaSeq::Bool(e) = seq.as_ref() else {
                    return Err("non-consecutive repetition [=] on a multi-cycle sequence".into());
                };
                let (b_pos, b_neg) = self.pos_and_neg_leaf(*e, min_off)?;
                let accepts_empty = range.min == 0;
                match range.max {
                    CycleBound::Const(max_reps) => {
                        if max_reps > crate::sva::MAX_PROPERTY_SPAN {
                            return Err(too_long());
                        }
                        let cnt = (max_reps as usize) + 1;
                        let mut regs = Vec::with_capacity(cnt);
                        for _ in 0..cnt {
                            regs.push(self.alloc_reg(Guard::False)?);
                        }
                        let mut pre = Vec::with_capacity(cnt);
                        pre.push(self.pool.or(inject, regs[0].1)?);
                        for &(_, q) in &regs[1..] {
                            pre.push(q);
                        }
                        let mut end_now = Guard::False;
                        for c in 0..cnt {
                            let stay = self.pool.and(pre[c], b_neg)?;
                            let post_raw = if c == 0 {
                                stay
                            } else {
                                let step = self.pool.and(pre[c - 1], b_pos)?;
                                self.pool.or(stay, step)?
                            };
                            let post = self.apply_throughout(post_raw)?;
                            self.state_next[regs[c].0] = post;
                            if (c as u32) >= range.min {
                                end_now = self.pool.or(end_now, post)?;
                            }
                        }
                        let min_len = Some(range.min.max(1));
                        Ok(Frag { accepts_empty, end_now, min_nonempty_len: min_len })
                    }
                    CycleBound::Unbounded => {
                        if range.min > crate::sva::MAX_PROPERTY_SPAN {
                            return Err(too_long());
                        }
                        if range.min == 0 {
                            let (idx, q) = self.alloc_reg(Guard::False)?;
                            let active = self.pool.or(inject, q)?;
                            let valid_bit = self.pool.or(b_pos, b_neg)?;
                            let step = self.pool.and(active, valid_bit)?;
                            let post = self.apply_throughout(step)?;
                            self.state_next[idx] = post;
                            return Ok(Frag { accepts_empty: true, end_now: post, min_nonempty_len: Some(1) });
                        }
                        let cnt = (range.min as usize) + 1;
                        let mut regs = Vec::with_capacity(cnt);
                        for _ in 0..cnt {
                            regs.push(self.alloc_reg(Guard::False)?);
                        }
                        let mut pre = Vec::with_capacity(cnt);
                        pre.push(self.pool.or(inject, regs[0].1)?);
                        for &(_, q) in &regs[1..] {
                            pre.push(q);
                        }
                        let valid_bit = self.pool.or(b_pos, b_neg)?;
                        for c in 0..(cnt - 1) {
                            let stay = self.pool.and(pre[c], b_neg)?;
                            let post_raw = if c == 0 {
                                stay
                            } else {
                                let step = self.pool.and(pre[c - 1], b_pos)?;
                                self.pool.or(stay, step)?
                            };
                            self.state_next[regs[c].0] = self.apply_throughout(post_raw)?;
                        }
                        let top = cnt - 1;
                        let stay_top = self.pool.and(pre[top], valid_bit)?;
                        let enter_top = self.pool.and(pre[top - 1], b_pos)?;
                        let merged_top = self.pool.or(stay_top, enter_top)?;
                        let post_top = self.apply_throughout(merged_top)?;
                        self.state_next[regs[top].0] = post_top;
                        Ok(Frag { accepts_empty: false, end_now: post_top, min_nonempty_len: Some(range.min) })
                    }
                }
            }
            NfaSeq::Or(a, b) => {
                let fa = self.build(a, inject, min_off, allow_first_match)?;
                let fb = self.build(b, inject, min_off, allow_first_match)?;
                let end_now = self.pool.or(fa.end_now, fb.end_now)?;
                let min_len = match (fa.min_nonempty_len, fb.min_nonempty_len) {
                    (Some(x), Some(y)) => Some(x.min(y)),
                    (x, y) => x.or(y),
                };
                Ok(Frag { accepts_empty: fa.accepts_empty || fb.accepts_empty, end_now, min_nonempty_len: min_len })
            }
            NfaSeq::Throughout { cond, negated, seq } => {
                let pos = self.pos_leaf(*cond, min_off)?;
                let c_guard = if *negated { self.pool.not(pos)? } else { pos };
                self.throughout_stack.push(c_guard);
                let f = self.build(seq, inject, min_off, allow_first_match);
                self.throughout_stack.pop();
                f
            }
            NfaSeq::FirstMatch(inner) => {
                if !allow_first_match || self.in_loop {
                    return Err("`first_match` over a variable-latency prefix, unbounded antecedent, or loop".into());
                }
                let start_idx = self.state_next.len();
                let f = self.build(inner, inject, min_off, true)?;
                if f.accepts_empty {
                    for st in &mut self.state_next[start_idx..] {
                        *st = Guard::False;
                    }
                    return Ok(Frag { accepts_empty: true, end_now: Guard::False, min_nonempty_len: None });
                }
                let not_matched = self.pool.not(f.end_now)?;
                for st in &mut self.state_next[start_idx..] {
                    let cur = *st;
                    *st = self.pool.and(cur, not_matched)?;
                }
                Ok(f)
            }
            NfaSeq::And(..) => Err("sequence `and` with an unbounded operand".into()),
            NfaSeq::Intersect(..) => Err("sequence `intersect` with an unbounded operand".into()),
            NfaSeq::Within(..) => Err("sequence `within` with an unbounded operand".into()),
            NfaSeq::Clocked => Err("a sequence with its own clock".into()),
            NfaSeq::UnsupportedLocal => Err("unbounded local-variable reassignment or assumption".into()),
        }
    }

    fn build_probe_nullable(&self, s: &NfaSeq) -> Result<bool, String> {
        Ok(match s {
            NfaSeq::Bool(_) | NfaSeq::NotBool(_) | NfaSeq::NotWeak(_) | NfaSeq::Fusion(..) => false,
            NfaSeq::Delay { range, lhs: None, rhs } => range.min == 0 && self.build_probe_nullable(rhs)?,
            NfaSeq::Delay { range, lhs: Some(l), rhs: r } => {
                let has_1 = match range.max {
                    CycleBound::Const(mx) => range.min <= 1 && mx >= 1,
                    CycleBound::Unbounded => range.min <= 1,
                };
                has_1 && self.build_probe_nullable(l)? && self.build_probe_nullable(r)?
            }
            NfaSeq::Repeat { kind: RepeatKind::Consecutive, range, seq } => {
                range.min == 0 || self.build_probe_nullable(seq)?
            }
            NfaSeq::Repeat { kind: RepeatKind::Goto, .. } => false,
            NfaSeq::Repeat { kind: RepeatKind::NonConsecutive, range, .. } => range.min == 0,
            NfaSeq::Or(a, b) => self.build_probe_nullable(a)? || self.build_probe_nullable(b)?,
            NfaSeq::Throughout { seq, .. } | NfaSeq::FirstMatch(seq) => self.build_probe_nullable(seq)?,
            NfaSeq::And(a, b) | NfaSeq::Intersect(a, b) => {
                self.build_probe_nullable(a)? && self.build_probe_nullable(b)?
            }
            NfaSeq::Within(a, b) => self.build_probe_nullable(a)? && self.build_probe_nullable(b)?,
            NfaSeq::Clocked => return Err("a sequence with its own clock".into()),
            NfaSeq::UnsupportedLocal => {
                return Err("unbounded local-variable reassignment or assumption".into());
            }
        })
    }
}

/// Returns `true` only for deterministic constant-length sequences (single fixed
/// non-empty match latency, with no `Or`, variable `Repeat`, or variable `Delay` range).
fn seq_has_single_fixed_latency(s: &NfaSeq) -> bool {
    match s {
        NfaSeq::Bool(_) | NfaSeq::NotBool(_) => true,
        NfaSeq::Delay { range, lhs, rhs } => {
            range.max == CycleBound::Const(range.min)
                && lhs.as_deref().is_none_or(seq_has_single_fixed_latency)
                && seq_has_single_fixed_latency(rhs)
        }
        NfaSeq::Fusion(a, b) => seq_has_single_fixed_latency(a) && seq_has_single_fixed_latency(b),
        NfaSeq::Repeat { kind: RepeatKind::Consecutive, range, seq } => {
            range.min >= 1 && range.max == CycleBound::Const(range.min) && seq_has_single_fixed_latency(seq)
        }
        NfaSeq::Throughout { seq, .. } | NfaSeq::FirstMatch(seq) => seq_has_single_fixed_latency(seq),
        NfaSeq::Repeat { kind: RepeatKind::Goto | RepeatKind::NonConsecutive, .. }
        | NfaSeq::Or(..)
        | NfaSeq::NotWeak(_)
        | NfaSeq::And(..)
        | NfaSeq::Intersect(..)
        | NfaSeq::Within(..)
        | NfaSeq::Clocked
        | NfaSeq::UnsupportedLocal => false,
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use sv_semantic::ExprArena;

    fn empty_netlist() -> Netlist {
        Netlist {
            top: "top".into(),
            files: vec![String::new()],
            values: Vec::new(),
            inputs: Vec::new(),
            outputs: Vec::new(),
            states: Vec::new(),
            memories: Vec::new(),
            sampled: Vec::new(),
            checks: Vec::new(),
            undriven: Vec::new(),
            traces: Vec::new(),
            tristate_buses: Vec::new(),
            sva_arena: ExprArena::new(),
            properties: Vec::new(),
            prop_expr_values: Vec::new(),
            prop_expr_values_clocked: Vec::new(),
            property_enables: Vec::new(),
            table_words: Vec::new(),
            property_names: Vec::new(),
            property_checks: Vec::new(),
            liveness: Vec::new(),
            property_liveness: Vec::new(),
            symbol_values: Vec::new(),
            branch_muxes: Vec::new(),
            x_sources: Default::default(),
            abstractions: Default::default(),
        }
    }

    #[test]
    fn in_loop_flag_is_restored_on_early_error_return() {
        let nl = empty_netlist();
        let leaves: Vec<Option<ValueId>> = Vec::new();
        let mut builder = SeqNfaBuilder::new(&nl, &leaves, 8);
        assert!(!builder.in_loop);

        // 1. Direct error inside `with_in_loop` restores `in_loop` to `false`.
        let err: Result<(), String> = builder.with_in_loop(|this| {
            assert!(this.in_loop);
            Err("boom".into())
        });
        assert!(err.is_err());
        assert!(!builder.in_loop, "with_in_loop must restore in_loop on Err");

        // 2. Early `?` return inside `NfaSeq::Repeat { Consecutive }` (via `build_probe_nullable` on `Clocked`)
        //    and via `build` failing on an unlowered leaf must both leave `in_loop == false`.
        let repeat_clocked = NfaSeq::Repeat {
            kind: RepeatKind::Consecutive,
            range: CycleRange { min: 1, max: CycleBound::Const(2) },
            seq: Box::new(NfaSeq::Clocked),
        };
        assert!(builder.build(&repeat_clocked, Guard::True, 0, true).is_err());
        assert!(!builder.in_loop, "Repeat error in probe must restore in_loop");

        let repeat_unlowered = NfaSeq::Repeat {
            kind: RepeatKind::Consecutive,
            range: CycleRange { min: 1, max: CycleBound::Unbounded },
            seq: Box::new(NfaSeq::Bool(ExprId(0))),
        };
        assert!(builder.build(&repeat_unlowered, Guard::True, 0, true).is_err());
        assert!(!builder.in_loop, "Repeat error in body must restore in_loop");
    }
}
