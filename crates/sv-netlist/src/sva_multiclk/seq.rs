//! Antecedent sequence lowering for multiclock SVA properties.

use sv_semantic::{CycleBound, CycleRange, SeqExpr};

use crate::ir::{ClockSpec, ValueId};
use crate::sva::{bounds_checked, too_long, MAX_PROPERTY_SPAN};
use crate::sva_nfa::dfa::compute_warm_start;
use crate::sva_nfa::emit::{emit_guard, prepare_leaves, GuardLowerEnv};
use crate::sva_nfa::guard::GVar;
use crate::sva_nfa::nfa::{NfaSeq, SeqNfaBuilder};
use crate::sva_nfa::MAX_NFA_STATES;

use super::{seq_has_clocked, McCtx, Trigger};

impl McCtx<'_> {
    /// Lowers a single-clock sequence on `clk` using `SeqNfaBuilder` and `model_step: true`
    /// registers advancing on `e(clk)`. Returns `(match_pulse, accepts_empty)`.
    pub(super) fn lower_single_clock_seq(
        &mut self,
        seq: &SeqExpr,
        in_pulse: ValueId,
        clk: ClockSpec,
        is_root: bool,
    ) -> Result<(ValueId, bool), String> {
        let clk_leaves = self.leaves_for_clk(clk);
        let nfa_seq = NfaSeq::from_seq(seq);
        let (pool, leaf_tab, state_next, frag) = {
            let mut b = SeqNfaBuilder::new(self.nl, &clk_leaves, MAX_NFA_STATES);
            let inj = b.pool.var(GVar::Inject)?;
            let frag = b.build(&nfa_seq, inj, 0, false)?;
            (b.pool, b.leaf_tab, b.state_next, frag)
        };

        let e_clk = self.clock_edge(clk);
        let mut inject = self.and(in_pulse, e_clk);
        if is_root {
            let skip = self.nl.skip_for(clk, self.opts);
            let dis_lb = self.not_dis.map_or(0, |d| self.lookback(d));
            let in_lb = self.lookback(in_pulse);
            self.memo.memo.resize(self.nl.values.len(), None);
            self.memo.open.resize(self.nl.values.len(), false);
            let warm = compute_warm_start(self.nl, &leaf_tab, skip.max(dis_lb).max(in_lb), self.memo);
            if let Some(wg) = self.warm_gate(clk, warm) {
                inject = self.and(inject, wg);
            }
        }
        inject = self.gate_dis(inject);

        let (pos_leaves, neg_leaves) = prepare_leaves(self.nl, &leaf_tab, self.loc);
        let mut state_ids = Vec::with_capacity(state_next.len());
        let mut state_outs = Vec::with_capacity(state_next.len());
        for _ in 0..state_next.len() {
            let (sid, sq) = self.alloc_ms_bit("ant", true);
            state_ids.push(sid);
            state_outs.push(sq);
        }
        let env = GuardLowerEnv { inject, nfa_states: &state_outs, pos_leaves: &pos_leaves, neg_leaves: &neg_leaves };
        for (si, &sn) in state_next.iter().enumerate() {
            let on_edge = emit_guard(self.nl, &pool, sn, &env, self.loc);
            let nxt = self.ite(e_clk, on_edge, state_outs[si]);
            self.nl.states[state_ids[si].0 as usize].next = self.gate_dis(nxt);
        }
        let raw_hit = emit_guard(self.nl, &pool, frag.end_now, &env, self.loc);
        let hit = self.and(raw_hit, e_clk);
        let hit = self.gate_dis(hit);
        Ok((hit, frag.accepts_empty))
    }

    /// Lowers a potentially multiclock antecedent sequence, returning
    /// `(match_pulse, trailing_clock, accepts_empty)`.
    pub(super) fn lower_antecedent_seq(
        &mut self,
        seq: &SeqExpr,
        in_pulse: ValueId,
        in_clk: ClockSpec,
        is_root: bool,
    ) -> Result<(ValueId, ClockSpec, bool), String> {
        if !seq_has_clocked(seq) {
            let (hit, emp) = self.lower_single_clock_seq(seq, in_pulse, in_clk, is_root)?;
            return Ok((hit, in_clk, emp));
        }
        match seq {
            SeqExpr::Clocked { .. } => {
                let (dst_clk, inner) = self.peel_seq_clock(seq, in_clk)?;
                if is_root || dst_clk == in_clk {
                    self.lower_antecedent_seq(inner, in_pulse, dst_clk, is_root)
                } else {
                    // Explicit clock switch inside a sequence position: aligned handoff to `dst_clk`.
                    let trig = Trigger { pulse: in_pulse, src_clk: in_clk, overlapped: true };
                    let start = self.emit_handoff(trig, dst_clk);
                    self.lower_antecedent_seq(inner, start, dst_clk, false)
                }
            }
            SeqExpr::Delay { range, lhs, rhs } => {
                bounds_checked(range, "the delay")?;
                match lhs {
                    Some(l) => {
                        let (l_hit, l_clk, l_emp) = self.lower_antecedent_seq(l, in_pulse, in_clk, is_root)?;
                        let (rhs_clk, rhs_body) = self.peel_seq_clock(rhs, l_clk)?;
                        if rhs_clk != l_clk {
                            // IEEE 1800-2023 §16.13.1: only `##1` is legal across differing clocks.
                            if *range != CycleRange::exact(1) {
                                return Err(
                                    "multiclock sequence concatenation only supports ##1 across differing clocks"
                                        .into(),
                                );
                            }
                            if l_emp {
                                return Err("multiclock sequence concatenation with empty-matching LHS".into());
                            }
                            let trig = Trigger { pulse: l_hit, src_clk: l_clk, overlapped: false };
                            let r_start = self.emit_handoff(trig, rhs_clk);
                            let (r_hit, r_end_clk, r_emp) =
                                self.lower_antecedent_seq(rhs_body, r_start, rhs_clk, false)?;
                            if r_emp {
                                return Err("multiclock sequence concatenation with empty-matching RHS".into());
                            }
                            Ok((r_hit, r_end_clk, false))
                        } else {
                            // Same clock at boundary (`rhs_body` contains a later clock switch):
                            // verify every leading clock in `rhs_body` matches `l_clk` before
                            // shifting `l_hit` by `range` ticks on `l_clk`.
                            if !self.seq_leading_clocks_match(rhs_body, l_clk)? {
                                return Err(
                                    "multiclock sequence concatenation across differing clocks inside RHS".into()
                                );
                            }
                            if l_emp {
                                return Err("multiclock sequence delay with empty-matching LHS".into());
                            }
                            let combined = match range.max {
                                CycleBound::Const(max_c) => {
                                    if max_c > MAX_PROPERTY_SPAN {
                                        return Err(too_long());
                                    }
                                    let mut acc = self.c0();
                                    for d in range.min..=max_c {
                                        let shifted =
                                            if d == 0 { l_hit } else { self.shift_pulse_on_clock(l_hit, l_clk, d) };
                                        acc = self.or(acc, shifted);
                                    }
                                    acc
                                }
                                CycleBound::Unbounded => {
                                    if range.min > MAX_PROPERTY_SPAN {
                                        return Err(too_long());
                                    }
                                    self.sticky_pulse_on_clock(l_hit, l_clk, range.min)
                                }
                            };
                            let (r_hit, r_end_clk, r_emp) =
                                self.lower_antecedent_seq(rhs_body, combined, l_clk, false)?;
                            if r_emp {
                                return Err("multiclock sequence delay with empty-matching RHS".into());
                            }
                            Ok((r_hit, r_end_clk, false))
                        }
                    }
                    None => {
                        let (rhs_clk, rhs_body) = self.peel_seq_clock(rhs, in_clk)?;
                        if range.min == 0 && range.max == CycleBound::Const(0) {
                            let start = if is_root || rhs_clk == in_clk {
                                in_pulse
                            } else {
                                self.emit_handoff(
                                    Trigger { pulse: in_pulse, src_clk: in_clk, overlapped: true },
                                    rhs_clk,
                                )
                            };
                            return self.lower_antecedent_seq(rhs_body, start, rhs_clk, is_root);
                        }
                        let base_pulse = if is_root {
                            self.gate_root_pulse(in_pulse, in_clk)
                        } else {
                            let e_in = self.clock_edge(in_clk);
                            let p = self.and(in_pulse, e_in);
                            self.gate_dis(p)
                        };
                        let combined = match range.max {
                            CycleBound::Const(max_c) => {
                                if max_c > MAX_PROPERTY_SPAN {
                                    return Err(too_long());
                                }
                                let mut acc = self.c0();
                                for d in range.min..=max_c {
                                    let shifted = if d == 0 {
                                        base_pulse
                                    } else {
                                        self.shift_pulse_on_clock(base_pulse, in_clk, d)
                                    };
                                    acc = self.or(acc, shifted);
                                }
                                acc
                            }
                            CycleBound::Unbounded => {
                                if range.min > MAX_PROPERTY_SPAN {
                                    return Err(too_long());
                                }
                                self.sticky_pulse_on_clock(base_pulse, in_clk, range.min)
                            }
                        };
                        let start = if rhs_clk == in_clk {
                            combined
                        } else {
                            self.emit_handoff(Trigger { pulse: combined, src_clk: in_clk, overlapped: true }, rhs_clk)
                        };
                        let (r_hit, r_end_clk, r_emp) = self.lower_antecedent_seq(rhs_body, start, rhs_clk, false)?;
                        if r_emp {
                            return Err("multiclock leading delay with empty-matching RHS".into());
                        }
                        Ok((r_hit, r_end_clk, false))
                    }
                }
            }
            SeqExpr::Fusion(l, r) => {
                // Allow same-clock fusion (`##0`) inside multiclock sequences when `r`'s leading
                // clock(s) match `l`'s trailing clock; reject differing clocks per IEEE §16.13.1.
                let (l_hit, l_clk, _l_emp) = self.lower_antecedent_seq(l, in_pulse, in_clk, is_root)?;
                if !self.seq_leading_clocks_match(r, l_clk)? {
                    return Err(
                        "multiclock sequence fusion (##0) across differing clocks is illegal per IEEE 1800-2023 §16.13.1"
                            .into(),
                    );
                }
                let (_, rhs_body) = self.peel_seq_clock(r, l_clk)?;
                // Per IEEE 1800-2023 §16.9.2.1, `empty ##0 r` and `l ##0 empty` have no match.
                let (r_hit, r_end_clk, _r_emp) = self.lower_antecedent_seq(rhs_body, l_hit, l_clk, false)?;
                Ok((r_hit, r_end_clk, false))
            }
            SeqExpr::Or(a, b) => {
                let (ha, ca, ea) = self.lower_antecedent_seq(a, in_pulse, in_clk, is_root)?;
                let (hb, cb, eb) = self.lower_antecedent_seq(b, in_pulse, in_clk, is_root)?;
                if ca != cb {
                    return Err("multiclock sequence `or` with differing trailing clocks".into());
                }
                Ok((self.or(ha, hb), ca, ea || eb))
            }
            SeqExpr::FirstMatch(inner) => {
                // Single-clock `first_match` already handled above; multiclock `first_match` fails closed.
                if !seq_has_clocked(inner) {
                    let (hit, emp) = self.lower_single_clock_seq(seq, in_pulse, in_clk, is_root)?;
                    Ok((hit, in_clk, emp))
                } else {
                    Err("`first_match` over a multiclock sequence".into())
                }
            }
            _ => Err("unsupported multiclock sequence operator".into()),
        }
    }

    pub(super) fn peel_seq_clock<'s>(
        &self,
        mut seq: &'s SeqExpr,
        cur: ClockSpec,
    ) -> Result<(ClockSpec, &'s SeqExpr), String> {
        let mut clk = cur;
        while let SeqExpr::Clocked { clock, seq: inner } = seq {
            clk = self.resolve_clock(clock)?;
            seq = inner;
        }
        Ok((clk, seq))
    }

    /// Returns `true` iff every explicit leading clock on `seq` matches `expected_clk`
    /// (or `seq` inherits `expected_clk` with no leading clock override).
    pub(super) fn seq_leading_clocks_match(&self, seq: &SeqExpr, expected_clk: ClockSpec) -> Result<bool, String> {
        match seq {
            SeqExpr::Clocked { .. } => {
                let (clk, inner) = self.peel_seq_clock(seq, expected_clk)?;
                Ok(clk == expected_clk && self.seq_leading_clocks_match(inner, expected_clk)?)
            }
            SeqExpr::Bool(_) => Ok(true),
            SeqExpr::Delay { lhs: None, range, rhs } => {
                if range.min == 0 {
                    self.seq_leading_clocks_match(rhs, expected_clk)
                } else {
                    Ok(true)
                }
            }
            SeqExpr::Delay { lhs: Some(l), .. } | SeqExpr::Fusion(l, _) => {
                self.seq_leading_clocks_match(l, expected_clk)
            }
            SeqExpr::Repeat { seq: inner, .. }
            | SeqExpr::Throughout { seq: inner, .. }
            | SeqExpr::FirstMatch(inner)
            | SeqExpr::MatchItems { seq: inner, .. } => self.seq_leading_clocks_match(inner, expected_clk),
            SeqExpr::Or(a, b) | SeqExpr::And(a, b) | SeqExpr::Intersect(a, b) | SeqExpr::Within(a, b) => {
                Ok(self.seq_leading_clocks_match(a, expected_clk)? && self.seq_leading_clocks_match(b, expected_clk)?)
            }
        }
    }
}
