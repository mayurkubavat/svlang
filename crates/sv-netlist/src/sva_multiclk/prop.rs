//! Consequent property and cover lowering for multiclock SVA properties.

use sv_semantic::{CycleBound, CycleRange, PropExpr, PropKind, RepeatKind, SeqExpr};

use crate::ir::{ClockSpec, ValueId};
use crate::sva::{bounds_checked, too_long, MAX_PROPERTY_SPAN};
use crate::sva_nfa::dfa::{compile_consequent_dfa, DfaMode};
use crate::sva_nfa::nfa::{AbortSpec, NfaSeq};
use crate::sva_nfa::norm::{as_bool_formula, norm_prop, peel_aborts, reduce_norm_prop, NormProp, ValFormula};

use super::liveness::UntilSpec;
use super::{prop_has_clocked, seq_has_clocked, ConsequentOut, McCtx, Trigger};

impl McCtx<'_> {
    /// Lowers a consequent property expression `prop` starting under `trigger` in clock domain `cur_clk`.
    pub(super) fn lower_consequent_prop(
        &mut self,
        prop: &PropExpr,
        cur_clk: ClockSpec,
        trigger: Trigger,
    ) -> Result<ConsequentOut, String> {
        match prop {
            PropExpr::Clocked { clock, prop: inner } => {
                let dst_clk = self.resolve_clock(clock)?;
                self.lower_consequent_prop(inner, dst_clk, trigger)
            }
            PropExpr::Seq(SeqExpr::Clocked { clock, seq: inner }) => {
                let dst_clk = self.resolve_clock(clock)?;
                let wrapped = PropExpr::Seq((**inner).clone());
                self.lower_consequent_prop(&wrapped, dst_clk, trigger)
            }
            PropExpr::Weak(SeqExpr::Clocked { clock, seq: inner }) => {
                let dst_clk = self.resolve_clock(clock)?;
                let wrapped = PropExpr::Weak((**inner).clone());
                self.lower_consequent_prop(&wrapped, dst_clk, trigger)
            }
            PropExpr::Strong(SeqExpr::Clocked { clock, seq: inner }) => {
                let dst_clk = self.resolve_clock(clock)?;
                let wrapped = PropExpr::Strong((**inner).clone());
                self.lower_consequent_prop(&wrapped, dst_clk, trigger)
            }
            PropExpr::OverlappedImplication { lhs, rhs } | PropExpr::NonOverlappedImplication { lhs, rhs } => {
                let overlapped = matches!(prop, PropExpr::OverlappedImplication { .. });
                let lhs_lead_clk = self.resolve_nested_seq_lead_clk(lhs, cur_clk, trigger)?;
                let ant_in = self.emit_handoff(trigger, lhs_lead_clk);
                let (lhs_hit, lhs_clk, lhs_emp) = self.lower_antecedent_seq(lhs, ant_in, lhs_lead_clk, false)?;
                let next_trig = Trigger { pulse: lhs_hit, src_clk: lhs_clk, overlapped };
                let mut out = self.lower_consequent_prop(rhs, lhs_clk, next_trig)?;
                if !overlapped && lhs_emp {
                    let emp_pulse =
                        self.emit_handoff(Trigger { pulse: ant_in, src_clk: lhs_lead_clk, overlapped: true }, lhs_clk);
                    let emp_trig = Trigger { pulse: emp_pulse, src_clk: lhs_clk, overlapped: true };
                    let emp_out = self.lower_consequent_prop(rhs, lhs_clk, emp_trig)?;
                    out = self.combine_and_out(out, emp_out)?;
                }
                Ok(out)
            }
            PropExpr::Always { strong, range, prop: inner } => {
                bounds_checked(range, "always")?;
                match range.max {
                    CycleBound::Unbounded => {
                        if self.kind == PropKind::Cover {
                            return Err("a cover of `always` with no upper bound".into());
                        }
                        if range.min > MAX_PROPERTY_SPAN {
                            return Err(too_long());
                        }
                        let mut start = self.emit_handoff(trigger, cur_clk);
                        if range.min > 0 {
                            start = self.shift_pulse_on_clock(start, cur_clk, range.min);
                        }
                        let e_cur = self.clock_edge(cur_clk);
                        let (alw_id, alw_q) = self.alloc_ms_bit("always", true);
                        let alw_on = self.or(start, alw_q);
                        self.nl.states[alw_id.0 as usize].next = self.gate_dis(alw_on);
                        let pulse = self.and(alw_on, e_cur);
                        let pulse = self.gate_dis(pulse);
                        let next_trig = Trigger { pulse, src_clk: cur_clk, overlapped: true };
                        self.lower_consequent_prop(inner, cur_clk, next_trig)
                    }
                    CycleBound::Const(last) => {
                        if last > MAX_PROPERTY_SPAN {
                            return Err(too_long());
                        }
                        let inner_fast_path = matches!(
                            inner.as_ref(),
                            PropExpr::Seq(SeqExpr::Bool(_)) | PropExpr::Weak(SeqExpr::Bool(_))
                        ) || (*strong
                            && matches!(inner.as_ref(), PropExpr::Strong(SeqExpr::Bool(_))))
                            || (!*strong && matches!(inner.as_ref(), PropExpr::Seq(_) | PropExpr::Weak(_)));
                        if range.min == last && !prop_has_clocked(inner) && inner_fast_path {
                            return self.lower_single_clock_consequent_dfa(prop, cur_clk, trigger, *strong);
                        }
                        // Bounded `always [m:n] inner`: conjunction over `k in m..=n`, plus
                        // `reach_live` on `cur_clk` up to `last` when `s_always` is used.
                        let base = self.emit_handoff(trigger, cur_clk);
                        let mut acc = ConsequentOut { safety: None, liveness: None };
                        for k in range.min..=last {
                            let shifted = if k == 0 { base } else { self.shift_pulse_on_clock(base, cur_clk, k) };
                            let sub = self.lower_consequent_prop(
                                inner,
                                cur_clk,
                                Trigger { pulse: shifted, src_clk: cur_clk, overlapped: true },
                            )?;
                            acc = self.combine_and_out(acc, sub)?;
                        }
                        if *strong {
                            let one = self.c1();
                            let reach_live =
                                self.emit_s_eventually_unbounded_same_clock(trigger, cur_clk, last, one)?;
                            acc = self.combine_and_out(acc, reach_live)?;
                        }
                        Ok(acc)
                    }
                }
            }
            PropExpr::Eventually { strong, range, prop: inner } => {
                bounds_checked(range, "eventually")?;
                match range.max {
                    CycleBound::Unbounded => {
                        if !*strong {
                            return Err("weak `eventually` with no upper bound".into());
                        }
                        // Check if inner has an explicit clock switch (`s_eventually [m:$] (@(c2) b)`):
                        let inner_clocked = match inner.as_ref() {
                            PropExpr::Clocked { clock, prop: body } => Some((clock, body.as_ref().clone())),
                            PropExpr::Seq(SeqExpr::Clocked { clock, seq }) => {
                                Some((clock, PropExpr::Seq((**seq).clone())))
                            }
                            PropExpr::Weak(SeqExpr::Clocked { clock, seq }) => {
                                Some((clock, PropExpr::Weak((**seq).clone())))
                            }
                            PropExpr::Strong(SeqExpr::Clocked { clock, seq }) => {
                                Some((clock, PropExpr::Strong((**seq).clone())))
                            }
                            _ => None,
                        };
                        if let Some((clock, inner_body)) = inner_clocked {
                            let c2 = self.resolve_clock(clock)?;
                            if let Ok(bf) = as_bool_formula(&inner_body, false) {
                                let c2_leaves = self.leaves_for_clk(c2);
                                let vf = ValFormula::from_bool_formula(&bf, &c2_leaves)?;
                                let rel_val = vf.emit(self.nl, self.loc);
                                if c2 == cur_clk {
                                    return self
                                        .emit_s_eventually_unbounded_same_clock(trigger, c2, range.min, rel_val);
                                }
                                return self
                                    .emit_s_eventually_inner_clock_switch(trigger, cur_clk, c2, range.min, rel_val);
                            }
                            if let PropExpr::Until { strong: true, overlapping, lhs, rhs } = &inner_body {
                                if c2 == cur_clk && !prop_has_clocked(lhs) && !prop_has_clocked(rhs) {
                                    // Exact single-clock LTL equivalence: `F[m:$](a s_until b) == F[m:$](b)`,
                                    // `F[m:$](a s_until_with b) == F[m:$](a && b)`.
                                    let c2_leaves = self.leaves_for_clk(c2);
                                    let r_val =
                                        ValFormula::from_bool_formula(&as_bool_formula(rhs, false)?, &c2_leaves)?
                                            .emit(self.nl, self.loc);
                                    let rel_val = if *overlapping {
                                        let l_val =
                                            ValFormula::from_bool_formula(&as_bool_formula(lhs, false)?, &c2_leaves)?
                                                .emit(self.nl, self.loc);
                                        self.and(l_val, r_val)
                                    } else {
                                        r_val
                                    };
                                    return self
                                        .emit_s_eventually_unbounded_same_clock(trigger, c2, range.min, rel_val);
                                }
                            }
                            if prop_has_clocked(&inner_body) {
                                return Err("`s_eventually` wrapping a compound multiclock property".into());
                            }
                            if c2 == cur_clk {
                                let rewrapped =
                                    PropExpr::Eventually { strong: true, range: *range, prop: Box::new(inner_body) };
                                return self.lower_single_clock_consequent_dfa(&rewrapped, c2, trigger, true);
                            }
                            match &inner_body {
                                PropExpr::Seq(s) | PropExpr::Strong(s) | PropExpr::Weak(s) => {
                                    let nfa_seq = NfaSeq::from_seq(s);
                                    if !matches!(inner_body, PropExpr::Strong(_)) && nfa_seq.has_unbounded_wait() {
                                        return Err(
                                            "`s_eventually` wrapping a weak sequence with unbounded wait".into()
                                        );
                                    }
                                    return self
                                        .emit_s_eventually_inner_clock_switch_seq(trigger, cur_clk, c2, range.min, s);
                                }
                                _ => {
                                    return Err(
                                        "`s_eventually` of a property that is not a boolean formula or single-clock sequence"
                                            .into(),
                                    );
                                }
                            }
                        }
                        if prop_has_clocked(inner) {
                            return Err("`s_eventually` wrapping a compound multiclock property".into());
                        }
                        if let Ok(bf) = as_bool_formula(inner, false) {
                            let clk_leaves = self.leaves_for_clk(cur_clk);
                            let vf = ValFormula::from_bool_formula(&bf, &clk_leaves)?;
                            let rel_val = vf.emit(self.nl, self.loc);
                            return self.emit_s_eventually_unbounded_same_clock(trigger, cur_clk, range.min, rel_val);
                        }
                        if let PropExpr::Until { strong: true, overlapping, lhs, rhs } = inner.as_ref() {
                            let clk_leaves = self.leaves_for_clk(cur_clk);
                            let r_val = ValFormula::from_bool_formula(&as_bool_formula(rhs, false)?, &clk_leaves)?
                                .emit(self.nl, self.loc);
                            let rel_val = if *overlapping {
                                let l_val = ValFormula::from_bool_formula(&as_bool_formula(lhs, false)?, &clk_leaves)?
                                    .emit(self.nl, self.loc);
                                self.and(l_val, r_val)
                            } else {
                                r_val
                            };
                            return self.emit_s_eventually_unbounded_same_clock(trigger, cur_clk, range.min, rel_val);
                        }
                        // Non-boolean sequence inside `s_eventually [m:$] seq` on `cur_clk`:
                        self.lower_single_clock_consequent_dfa(prop, cur_clk, trigger, true)
                    }
                    CycleBound::Const(last) => {
                        if last > MAX_PROPERTY_SPAN {
                            return Err(too_long());
                        }
                        if !prop_has_clocked(inner) {
                            if *strong {
                                if as_bool_formula(inner, false).is_err()
                                    && !matches!(inner.as_ref(), PropExpr::Strong(_))
                                {
                                    return Err(
                                        "strong bounded s_eventually wrapping a non-boolean weak property is not supported in multiclock lowering"
                                            .into(),
                                    );
                                }
                            } else if !matches!(inner.as_ref(), PropExpr::Seq(_) | PropExpr::Weak(_)) {
                                return Err(
                                    "weak bounded eventually wrapping a strong or compound property is not supported in multiclock lowering"
                                        .into(),
                                );
                            }
                            return self.lower_single_clock_consequent_dfa(prop, cur_clk, trigger, *strong);
                        }
                        Err("bounded `eventually [m:n]` wrapping a multiclock property".into())
                    }
                }
            }
            PropExpr::Until { strong, overlapping, lhs, rhs } => {
                if prop_has_clocked(lhs) || prop_has_clocked(rhs) {
                    return Err("`until` with inner clock switches".into());
                }
                let l_bf = as_bool_formula(lhs, false)?;
                let r_bf = as_bool_formula(rhs, false)?;
                let clk_leaves = self.leaves_for_clk(cur_clk);
                let l_val = ValFormula::from_bool_formula(&l_bf, &clk_leaves)?.emit(self.nl, self.loc);
                let r_val = ValFormula::from_bool_formula(&r_bf, &clk_leaves)?.emit(self.nl, self.loc);
                self.emit_until_on_clock(
                    trigger,
                    cur_clk,
                    UntilSpec { hold_val: Some(l_val), rel_val: r_val, overlapping: *overlapping, strong: *strong },
                )
            }
            PropExpr::Nexttime { strong, cycles, prop: inner } => {
                if *cycles > MAX_PROPERTY_SPAN {
                    return Err(too_long());
                }
                if !*strong
                    && !prop_has_clocked(inner)
                    && matches!(inner.as_ref(), PropExpr::Seq(_) | PropExpr::Weak(_))
                {
                    return self.lower_single_clock_consequent_dfa(prop, cur_clk, trigger, false);
                }
                let base = self.emit_handoff(trigger, cur_clk);
                let shifted = if *cycles == 0 { base } else { self.shift_pulse_on_clock(base, cur_clk, *cycles) };
                let sub = self.lower_consequent_prop(
                    inner,
                    cur_clk,
                    Trigger { pulse: shifted, src_clk: cur_clk, overlapped: true },
                )?;
                if *strong {
                    // Also require reaching `cycles` ticks of `cur_clk` when `s_nexttime` is used.
                    let one = self.c1();
                    let reach_live = self.emit_s_eventually_unbounded_same_clock(trigger, cur_clk, *cycles, one)?;
                    self.combine_and_out(sub, reach_live)
                } else {
                    Ok(sub)
                }
            }
            PropExpr::And(a, b) if prop_has_clocked(a) || prop_has_clocked(b) => {
                let oa = self.lower_consequent_prop(a, cur_clk, trigger)?;
                let ob = self.lower_consequent_prop(b, cur_clk, trigger)?;
                self.combine_and_out(oa, ob)
            }
            PropExpr::IfElse { cond, then_prop, else_prop }
                if prop_has_clocked(then_prop) || else_prop.as_deref().is_some_and(prop_has_clocked) =>
            {
                let at_cur = self.emit_handoff(trigger, cur_clk);
                let cv = self.bool_leaf_for_clk(*cond, cur_clk)?;
                let then_p = self.and(at_cur, cv);
                let out_then = self.lower_consequent_prop(
                    then_prop,
                    cur_clk,
                    Trigger { pulse: then_p, src_clk: cur_clk, overlapped: true },
                )?;
                if let Some(ep) = else_prop {
                    let ncv = self.not(cv);
                    let else_p = self.and(at_cur, ncv);
                    let out_else = self.lower_consequent_prop(
                        ep,
                        cur_clk,
                        Trigger { pulse: else_p, src_clk: cur_clk, overlapped: true },
                    )?;
                    self.combine_and_out(out_then, out_else)
                } else {
                    Ok(out_then)
                }
            }
            PropExpr::Seq(seq) | PropExpr::Weak(seq) if seq_has_clocked(seq) => {
                self.lower_multiclock_consequent_seq(seq, cur_clk, trigger, false)
            }
            PropExpr::Strong(seq) if seq_has_clocked(seq) => {
                self.lower_multiclock_consequent_seq(seq, cur_clk, trigger, true)
            }
            other => {
                if prop_has_clocked(other) {
                    return Err("unsupported multiclock property operator".into());
                }
                let wants_strong = matches!(other, PropExpr::Strong(_));
                self.lower_single_clock_consequent_dfa(other, cur_clk, trigger, wants_strong)
            }
        }
    }

    /// Lowers a multiclock sequence in consequent / bare-assertion position (`weak` or `strong`).
    ///
    /// Supports explicit clock switches (`@(c) s`), deterministic fixed-length LHS concatenations
    /// across clocks (`l ##1 @(c2) r`), deterministic same-clock delays/fusions before a later
    /// clock switch, and arbitrary single-clock trailing sequences `r`. Non-deterministic LHS
    /// sequences or non-`##1` cross-clock delays fail closed.
    fn lower_multiclock_consequent_seq(
        &mut self,
        seq: &SeqExpr,
        cur_clk: ClockSpec,
        trigger: Trigger,
        strong: bool,
    ) -> Result<ConsequentOut, String> {
        if !seq_has_clocked(seq) {
            let wrapped = if strong { PropExpr::Strong(seq.clone()) } else { PropExpr::Weak(seq.clone()) };
            return self.lower_single_clock_consequent_dfa(&wrapped, cur_clk, trigger, strong);
        }
        match seq {
            SeqExpr::Clocked { clock, seq: inner } => {
                let dst_clk = self.resolve_clock(clock)?;
                self.lower_multiclock_consequent_seq(inner, dst_clk, trigger, strong)
            }
            SeqExpr::Delay { range, lhs, rhs } => {
                bounds_checked(range, "the delay")?;
                match lhs {
                    Some(l) => {
                        if !seq_is_deterministic_fixed(l) {
                            return Err(
                                "multiclock bare sequence assertion with non-deterministic or variable-length LHS"
                                    .into(),
                            );
                        }
                        let l_out = self.lower_multiclock_consequent_seq(l, cur_clk, trigger, strong)?;
                        let l_lead_clk = self.seq_leading_clock(l, cur_clk)?;
                        let l_start = self.emit_handoff(trigger, l_lead_clk);
                        let (l_hit, l_clk, l_emp) = self.lower_antecedent_seq(l, l_start, l_lead_clk, false)?;
                        if l_emp {
                            return Err("multiclock bare sequence assertion with empty-matching LHS".into());
                        }
                        let (rhs_clk, rhs_body) = self.peel_seq_clock(rhs, l_clk)?;
                        if rhs_clk != l_clk {
                            if *range != CycleRange::exact(1) {
                                return Err(
                                    "multiclock sequence concatenation only supports ##1 across differing clocks"
                                        .into(),
                                );
                            }
                            let r_trig = Trigger { pulse: l_hit, src_clk: l_clk, overlapped: false };
                            let r_out = self.lower_multiclock_consequent_seq(rhs_body, rhs_clk, r_trig, strong)?;
                            self.combine_and_out(l_out, r_out)
                        } else {
                            if !self.seq_leading_clocks_match(rhs_body, l_clk)? {
                                return Err(
                                    "multiclock sequence concatenation across differing clocks inside RHS".into()
                                );
                            }
                            let d = match range.max {
                                CycleBound::Const(d) => d,
                                CycleBound::Unbounded => {
                                    if range.min > MAX_PROPERTY_SPAN {
                                        return Err(too_long());
                                    }
                                    if !strong {
                                        // Weak `l ##[m:$] rhs` cannot fail finitely after `l` holds.
                                        return Ok(l_out);
                                    }
                                    let (rc, rb) = self.peel_seq_clock(rhs_body, l_clk)?;
                                    if !seq_has_clocked(rb) {
                                        let r_trig = Trigger { pulse: l_hit, src_clk: l_clk, overlapped: true };
                                        let r_out = if let SeqExpr::Bool(e) = rb {
                                            let bv = self.bool_leaf_for_clk(*e, rc)?;
                                            if rc == l_clk {
                                                self.emit_s_eventually_unbounded_same_clock(r_trig, rc, range.min, bv)?
                                            } else {
                                                self.emit_s_eventually_inner_clock_switch(
                                                    r_trig, l_clk, rc, range.min, bv,
                                                )?
                                            }
                                        } else if rc != l_clk {
                                            self.emit_s_eventually_inner_clock_switch_seq(
                                                r_trig, l_clk, rc, range.min, rb,
                                            )?
                                        } else {
                                            return Err("unbounded delay before a multiclock sequence".into());
                                        };
                                        return self.combine_and_out(l_out, r_out);
                                    }
                                    return Err("unbounded delay before a multiclock sequence".into());
                                }
                            };
                            if d != range.min {
                                return Err("variable delay before a multiclock sequence in assertion".into());
                            }
                            if d > MAX_PROPERTY_SPAN {
                                return Err(too_long());
                            }
                            let shifted = if d == 0 { l_hit } else { self.shift_pulse_on_clock(l_hit, l_clk, d) };
                            let r_trig = Trigger { pulse: shifted, src_clk: l_clk, overlapped: true };
                            let r_out = self.lower_multiclock_consequent_seq(rhs_body, l_clk, r_trig, strong)?;
                            let mut out = self.combine_and_out(l_out, r_out)?;
                            if strong && d > 0 {
                                let one = self.c1();
                                let reach_live = self.emit_s_eventually_unbounded_same_clock(
                                    Trigger { pulse: l_hit, src_clk: l_clk, overlapped: true },
                                    l_clk,
                                    d,
                                    one,
                                )?;
                                out = self.combine_and_out(out, reach_live)?;
                            }
                            Ok(out)
                        }
                    }
                    None => {
                        let (rhs_clk, rhs_body) = self.peel_seq_clock(rhs, cur_clk)?;
                        let d = match range.max {
                            CycleBound::Const(d) => d,
                            CycleBound::Unbounded => {
                                if range.min > MAX_PROPERTY_SPAN {
                                    return Err(too_long());
                                }
                                if !strong {
                                    // Weak leading `##[m:$] rhs` has no finite counterexample.
                                    let c0 = self.c0();
                                    let c1 = self.c1();
                                    return Ok(ConsequentOut { safety: Some((c0, c1)), liveness: None });
                                }
                                if !seq_has_clocked(rhs_body) {
                                    if let SeqExpr::Bool(e) = rhs_body {
                                        let bv = self.bool_leaf_for_clk(*e, rhs_clk)?;
                                        if rhs_clk == cur_clk {
                                            return self.emit_s_eventually_unbounded_same_clock(
                                                trigger, rhs_clk, range.min, bv,
                                            );
                                        }
                                        return self.emit_s_eventually_inner_clock_switch(
                                            trigger, cur_clk, rhs_clk, range.min, bv,
                                        );
                                    }
                                    if rhs_clk == cur_clk {
                                        let wrapped = PropExpr::Strong(seq.clone());
                                        return self
                                            .lower_single_clock_consequent_dfa(&wrapped, cur_clk, trigger, true);
                                    }
                                    return self.emit_s_eventually_inner_clock_switch_seq(
                                        trigger, cur_clk, rhs_clk, range.min, rhs_body,
                                    );
                                }
                                return Err("unbounded leading delay before a multiclock sequence".into());
                            }
                        };
                        if d != range.min {
                            return Err("variable leading delay before a multiclock sequence in assertion".into());
                        }
                        if d > MAX_PROPERTY_SPAN {
                            return Err(too_long());
                        }
                        if d == 0 {
                            return self.lower_multiclock_consequent_seq(rhs_body, rhs_clk, trigger, strong);
                        }
                        if rhs_clk != cur_clk || !self.seq_leading_clocks_match(rhs_body, cur_clk)? {
                            return Err(
                                "multiclock leading delay across differing clocks is unsupported in assertion".into()
                            );
                        }
                        let base = self.emit_handoff(trigger, cur_clk);
                        let shifted = self.shift_pulse_on_clock(base, cur_clk, d);
                        let mut out = self.lower_multiclock_consequent_seq(
                            rhs_body,
                            cur_clk,
                            Trigger { pulse: shifted, src_clk: cur_clk, overlapped: true },
                            strong,
                        )?;
                        if strong {
                            let one = self.c1();
                            let reach_live = self.emit_s_eventually_unbounded_same_clock(trigger, cur_clk, d, one)?;
                            out = self.combine_and_out(out, reach_live)?;
                        }
                        Ok(out)
                    }
                }
            }
            SeqExpr::Fusion(l, r) => {
                if !seq_is_deterministic_fixed(l) {
                    return Err("multiclock bare sequence fusion with non-deterministic or variable-length LHS".into());
                }
                let l_out = self.lower_multiclock_consequent_seq(l, cur_clk, trigger, strong)?;
                let l_lead_clk = self.seq_leading_clock(l, cur_clk)?;
                let l_start = self.emit_handoff(trigger, l_lead_clk);
                let (l_hit, l_clk, l_emp) = self.lower_antecedent_seq(l, l_start, l_lead_clk, false)?;
                if l_emp {
                    return Err("multiclock bare sequence fusion with empty-matching LHS".into());
                }
                if !self.seq_leading_clocks_match(r, l_clk)? {
                    return Err(
                        "multiclock sequence fusion (##0) across differing clocks is illegal per IEEE 1800-2023 §16.13.1"
                            .into(),
                    );
                }
                let (_, rhs_body) = self.peel_seq_clock(r, l_clk)?;
                let r_trig = Trigger { pulse: l_hit, src_clk: l_clk, overlapped: true };
                let r_out = self.lower_multiclock_consequent_seq(rhs_body, l_clk, r_trig, strong)?;
                self.combine_and_out(l_out, r_out)
            }
            _ => Err("unsupported multiclock sequence operator in assertion".into()),
        }
    }

    /// Returns `Ok(Some(clk))` when `seq` has a single uniform leading clock, or `Ok(None)` when
    /// `seq` has mixed leading clocks (e.g. `(@(c2) a) or (@(c3) b)`).
    fn seq_uniform_leading_clock(&self, seq: &SeqExpr, cur_clk: ClockSpec) -> Result<Option<ClockSpec>, String> {
        match seq {
            SeqExpr::Clocked { .. } => {
                let (dst_clk, inner) = self.peel_seq_clock(seq, cur_clk)?;
                self.seq_uniform_leading_clock(inner, dst_clk)
            }
            SeqExpr::Bool(_) => Ok(Some(cur_clk)),
            SeqExpr::Delay { lhs: Some(l), .. } | SeqExpr::Fusion(l, _) => self.seq_uniform_leading_clock(l, cur_clk),
            SeqExpr::Delay { lhs: None, range, rhs } => {
                if range.min == 0 && range.max == CycleBound::Const(0) {
                    self.seq_uniform_leading_clock(rhs, cur_clk)
                } else if range.min == 0 {
                    match self.seq_uniform_leading_clock(rhs, cur_clk)? {
                        Some(c) if c == cur_clk => Ok(Some(cur_clk)),
                        _ => Ok(None),
                    }
                } else {
                    Ok(Some(cur_clk))
                }
            }
            SeqExpr::Repeat { seq: inner, .. }
            | SeqExpr::FirstMatch(inner)
            | SeqExpr::MatchItems { seq: inner, .. } => self.seq_uniform_leading_clock(inner, cur_clk),
            SeqExpr::Throughout { seq: inner, .. } => match self.seq_uniform_leading_clock(inner, cur_clk)? {
                Some(c) if c == cur_clk => Ok(Some(cur_clk)),
                _ => Ok(None),
            },
            SeqExpr::Or(a, b) | SeqExpr::And(a, b) | SeqExpr::Intersect(a, b) | SeqExpr::Within(a, b) => {
                match (self.seq_uniform_leading_clock(a, cur_clk)?, self.seq_uniform_leading_clock(b, cur_clk)?) {
                    (Some(ca), Some(cb)) if ca == cb => Ok(Some(ca)),
                    _ => Ok(None),
                }
            }
        }
    }

    /// Resolves the leading clock of a nested sequence under `trigger`, failing closed when
    /// mixed leading clocks follow a cross-clock or non-overlapped handoff.
    fn resolve_nested_seq_lead_clk(
        &self,
        seq: &SeqExpr,
        cur_clk: ClockSpec,
        trigger: Trigger,
    ) -> Result<ClockSpec, String> {
        match self.seq_uniform_leading_clock(seq, cur_clk)? {
            Some(c) => Ok(c),
            None => {
                if !trigger.overlapped || trigger.src_clk != cur_clk {
                    return Err(
                        "nested implication with mixed leading clocks after cross-clock or non-overlapped handoff is not supported"
                            .into(),
                    );
                }
                Ok(cur_clk)
            }
        }
    }

    /// Recursively determines the leading clock of a deterministic sequence.
    fn seq_leading_clock(&self, seq: &SeqExpr, cur_clk: ClockSpec) -> Result<ClockSpec, String> {
        Ok(self.seq_uniform_leading_clock(seq, cur_clk)?.unwrap_or(cur_clk))
    }

    /// Lowers a single-clock consequent property on `cur_clk` via `sva_nfa`'s `norm_prop` +
    /// `ConsequentDfa`, emitting `model_step: true` DFA registers advancing on `e(cur_clk)`.
    fn lower_single_clock_consequent_dfa(
        &mut self,
        prop: &PropExpr,
        cur_clk: ClockSpec,
        trigger: Trigger,
        wants_strong_hint: bool,
    ) -> Result<ConsequentOut, String> {
        let clk_leaves = self.leaves_for_clk(cur_clk);
        let norm = norm_prop(prop, false, false, true)?;
        let (aborts, body) = peel_aborts(norm);
        let reduced = reduce_norm_prop(self.nl, &clk_leaves, body, false)?;
        self.emit_norm_prop(reduced, &aborts, &clk_leaves, cur_clk, trigger, wants_strong_hint)
    }

    fn emit_norm_prop(
        &mut self,
        np: NormProp,
        aborts: &[AbortSpec],
        clk_leaves: &[Option<ValueId>],
        cur_clk: ClockSpec,
        trigger: Trigger,
        wants_strong_hint: bool,
    ) -> Result<ConsequentOut, String> {
        match np {
            NormProp::Seq { seq, strong } => {
                if wants_strong_hint && !strong && seq.has_unbounded_wait() {
                    return Err(
                        "strong temporal operator wrapping a weak sequence with unbounded wait in multiclock property"
                            .into(),
                    );
                }
                let eff_strong = strong || wants_strong_hint;
                let (dfa, _) =
                    compile_consequent_dfa(self.nl, clk_leaves, &seq, DfaMode::Pos { strong: eff_strong }, aborts, 0)?;
                Ok(self.emit_dfa_on_clock(&dfa, trigger, cur_clk, eff_strong))
            }
            NormProp::NotSeq { seq, negated_weak } => {
                if wants_strong_hint && !negated_weak {
                    return Err(
                        "strong temporal operator wrapping negated strong sequence in multiclock property".into()
                    );
                }
                let mode = if negated_weak { DfaMode::NegWeak } else { DfaMode::NegStrong };
                let (dfa, _) = compile_consequent_dfa(self.nl, clk_leaves, &seq, mode, aborts, 0)?;
                Ok(self.emit_dfa_on_clock(&dfa, trigger, cur_clk, negated_weak))
            }
            NormProp::Until { strong, overlapping, hold, release } => {
                if wants_strong_hint && !strong {
                    return Err("strong temporal operator wrapping weak `until` in multiclock property".into());
                }
                if !aborts.is_empty() {
                    return Err("abort operator (`accept_on`/`reject_on`) around multiclock `until`".into());
                }
                let h_val = match hold {
                    Some(h) => Some(ValFormula::from_bool_formula(&h, clk_leaves)?.emit(self.nl, self.loc)),
                    None => None,
                };
                let r_val = ValFormula::from_bool_formula(&release, clk_leaves)?.emit(self.nl, self.loc);
                self.emit_until_on_clock(
                    trigger,
                    cur_clk,
                    UntilSpec { hold_val: h_val, rel_val: r_val, overlapping, strong },
                )
            }
            NormProp::And(a, b) => {
                let oa = self.emit_norm_prop(*a, aborts, clk_leaves, cur_clk, trigger, wants_strong_hint)?;
                let ob = self.emit_norm_prop(*b, aborts, clk_leaves, cur_clk, trigger, wants_strong_hint)?;
                self.combine_and_out(oa, ob)
            }
            _ => Err("unsupported consequent property inside multiclock assertion".into()),
        }
    }

    /// Lowers a multiclock `cover property (...)` (sequence cover, `|->`/`|=>`, or `#-#`/`#=#`).
    pub(super) fn lower_cover_prop(
        &mut self,
        prop: &PropExpr,
        cur_clk: ClockSpec,
        root_pulse: ValueId,
    ) -> Result<ValueId, String> {
        match prop {
            PropExpr::Clocked { clock, prop: inner } => {
                let dst_clk = self.resolve_clock(clock)?;
                self.lower_cover_prop(inner, dst_clk, root_pulse)
            }
            PropExpr::Seq(s) | PropExpr::Weak(s) | PropExpr::Strong(s) => {
                let (hit, _, _) = self.lower_antecedent_seq(s, root_pulse, cur_clk, true)?;
                Ok(hit)
            }
            PropExpr::OverlappedImplication { lhs, rhs }
            | PropExpr::NonOverlappedImplication { lhs, rhs }
            | PropExpr::FollowedBy { lhs, rhs, .. } => {
                let overlapped = match prop {
                    PropExpr::OverlappedImplication { .. } => true,
                    PropExpr::NonOverlappedImplication { .. } => false,
                    PropExpr::FollowedBy { overlapped, .. } => *overlapped,
                    _ => unreachable!(),
                };
                let (ant_hit, ant_clk, ant_emp) = self.lower_antecedent_seq(lhs, root_pulse, cur_clk, true)?;
                let trig = Trigger { pulse: ant_hit, src_clk: ant_clk, overlapped };
                let mut hit = self.lower_cover_consequent(rhs, ant_clk, trig)?;
                if !overlapped && ant_emp {
                    let emp_pulse = self.gate_root_pulse(root_pulse, ant_clk);
                    let emp_trig = Trigger { pulse: emp_pulse, src_clk: ant_clk, overlapped: true };
                    let emp_hit = self.lower_cover_consequent(rhs, ant_clk, emp_trig)?;
                    hit = self.or(hit, emp_hit);
                }
                Ok(hit)
            }
            _ => Err("unsupported multiclock `cover property` operator".into()),
        }
    }

    fn lower_cover_consequent(
        &mut self,
        prop: &PropExpr,
        cur_clk: ClockSpec,
        trigger: Trigger,
    ) -> Result<ValueId, String> {
        match prop {
            PropExpr::Clocked { clock, prop: inner } => {
                let dst_clk = self.resolve_clock(clock)?;
                self.lower_cover_consequent(inner, dst_clk, trigger)
            }
            PropExpr::Seq(s) | PropExpr::Weak(s) | PropExpr::Strong(s) => {
                let lead_clk = self.resolve_nested_seq_lead_clk(s, cur_clk, trigger)?;
                let start = self.emit_handoff(trigger, lead_clk);
                let (hit, _, _) = self.lower_antecedent_seq(s, start, lead_clk, false)?;
                Ok(hit)
            }
            PropExpr::OverlappedImplication { lhs, rhs }
            | PropExpr::NonOverlappedImplication { lhs, rhs }
            | PropExpr::FollowedBy { lhs, rhs, .. } => {
                let overlapped = match prop {
                    PropExpr::OverlappedImplication { .. } => true,
                    PropExpr::NonOverlappedImplication { .. } => false,
                    PropExpr::FollowedBy { overlapped, .. } => *overlapped,
                    _ => unreachable!(),
                };
                let lhs_lead_clk = self.resolve_nested_seq_lead_clk(lhs, cur_clk, trigger)?;
                let start = self.emit_handoff(trigger, lhs_lead_clk);
                let (lhs_hit, lhs_clk, lhs_emp) = self.lower_antecedent_seq(lhs, start, lhs_lead_clk, false)?;
                let mut hit = self.lower_cover_consequent(
                    rhs,
                    lhs_clk,
                    Trigger { pulse: lhs_hit, src_clk: lhs_clk, overlapped },
                )?;
                if !overlapped && lhs_emp {
                    let emp_pulse =
                        self.emit_handoff(Trigger { pulse: start, src_clk: lhs_lead_clk, overlapped: true }, lhs_clk);
                    let emp_trig = Trigger { pulse: emp_pulse, src_clk: lhs_clk, overlapped: true };
                    let emp_hit = self.lower_cover_consequent(rhs, lhs_clk, emp_trig)?;
                    hit = self.or(hit, emp_hit);
                }
                Ok(hit)
            }
            _ => Err("unsupported multiclock `cover property` consequent".into()),
        }
    }
}

/// Returns `true` iff `seq` is a deterministic, fixed-length, non-empty sequence whose every
/// attempt has at most one match end tick (so `seq ##1 @(c2) r` decomposes equivalently into
/// `seq && (seq |=> @(c2) r)`).
fn seq_is_deterministic_fixed(seq: &SeqExpr) -> bool {
    match seq {
        SeqExpr::Bool(_) => true,
        SeqExpr::Clocked { seq: inner, .. } => seq_is_deterministic_fixed(inner),
        SeqExpr::Delay { range, lhs, rhs } => {
            range.max == CycleBound::Const(range.min)
                && lhs.as_deref().is_none_or(seq_is_deterministic_fixed)
                && seq_is_deterministic_fixed(rhs)
        }
        SeqExpr::Fusion(l, r) => seq_is_deterministic_fixed(l) && seq_is_deterministic_fixed(r),
        SeqExpr::Repeat { kind: RepeatKind::Consecutive, range, seq: inner } => {
            !seq_has_clocked(inner)
                && range.min >= 1
                && range.max == CycleBound::Const(range.min)
                && seq_is_deterministic_fixed(inner)
        }
        _ => false,
    }
}
