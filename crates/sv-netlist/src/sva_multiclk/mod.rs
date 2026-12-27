//! Unified multiclock SVA safety and liveness compiler (`MC-4`).
//!
//! # Architecture & Invariants
//!
//! - Every cross-clock transition (`PropExpr::Clocked`, `SeqExpr::Clocked`, or differing
//!   [`ClockSpec`] including differing edge polarity or `iff` gating), as well as
//!   single-clock `@(edge clk)` and `@(posedge/negedge clk iff en)` properties, is lowered
//!   using explicit [`ValueKind::ClockEdge`] indicators and fine-grained `model_step: true`
//!   1-bit state registers (`clock: None, latch_enable: None`).
//! - Aligned handoffs (`|->`, property clock switches) fire immediately on simultaneous
//!   clock ticks (`sim_now = trig_src & e_src & e_dst & !dis`) and latch `pending` only
//!   when `e_dst == 0`; strict handoffs (`|=>`, multiclock `##1`) always defer to the
//!   nearest strictly subsequent `c_dst` tick.
//! - Async `disable iff` (`MC-2`) wires `AsyncReset` onto all attempt-tracking registers
//!   (handoffs, NFA/DFA states, countdowns, watch bits, Miyano-Hayashi breakpoints) while
//!   keeping witness-picker `_picked` latches sticky (`async_reset: None`) and coercing
//!   4-state `disable iff` to 2-state (`SVL-C4`) so `1'bx`/`1'bz` never silences checks.
//! - Multiclock `s_eventually` emits nondeterministic witness pickers for `assert` and
//!   Miyano-Hayashi breakpoints for `assume` with `Liveness { raw_step: true, .. }`,
//!   handling stalled destination clocks, continuous triggers, ranged `[m:$]` / `[m:n]`,
//!   and inner clock switches (`@(c1) a |-> s_eventually [m:$] (@(c2) b)`).
//! - Any unsupported multiclock shape rolls back all allocated nodes/states and fails
//!   closed with `Err(reason)`.
//!
//! # Submodules
//!
//! - `seq`: Single-clock NFA and multiclock antecedent sequence lowering.
//! - `prop`: Consequent property, cover property, and `NormProp` dispatch.
//! - `liveness`: Unbounded/inner-clock-switch `s_eventually`, DFA, and `until` lowering.

mod liveness;
mod prop;
mod seq;

use sv_semantic::{BoundProperty, CVal, ExprId, Loc, PropExpr, PropKind, SeqExpr, SvaClock, SvaEdge};

use crate::ir::{
    AsyncReset, Check, CheckKind, ClockSpec, Edge, FreeKind, Liveness, NetOp, Netlist, State, StateId, UndrivenSlice,
    ValueId, ValueKind,
};
use crate::sva::{Compiled, Lookback, PropertyOptions};

/// Returns `true` when `prop` contains an inner clock switch (`PropExpr::Clocked` or
/// `SeqExpr::Clocked`), uses dual-edge `@(edge clk)` / `@(clk)` clocking, or uses a
/// gated `@(... iff en)` clocking event, and must be compiled by the multiclock SVA compiler.
pub(crate) fn prop_is_multiclock(prop: &BoundProperty) -> bool {
    prop.clock.as_ref().is_some_and(|c| c.edge == SvaEdge::AnyEdge || c.iff.is_some()) || prop_has_clocked(&prop.expr)
}

pub(super) fn prop_has_clocked(p: &PropExpr) -> bool {
    match p {
        PropExpr::Clocked { .. } => true,
        PropExpr::Seq(s) | PropExpr::Strong(s) | PropExpr::Weak(s) => seq_has_clocked(s),
        PropExpr::Not(inner)
        | PropExpr::Nexttime { prop: inner, .. }
        | PropExpr::Always { prop: inner, .. }
        | PropExpr::Eventually { prop: inner, .. }
        | PropExpr::AcceptOn { prop: inner, .. } => prop_has_clocked(inner),
        PropExpr::And(a, b)
        | PropExpr::Or(a, b)
        | PropExpr::Implies(a, b)
        | PropExpr::Iff(a, b)
        | PropExpr::Until { lhs: a, rhs: b, .. } => prop_has_clocked(a) || prop_has_clocked(b),
        PropExpr::OverlappedImplication { lhs, rhs }
        | PropExpr::NonOverlappedImplication { lhs, rhs }
        | PropExpr::FollowedBy { lhs, rhs, .. } => seq_has_clocked(lhs) || prop_has_clocked(rhs),
        PropExpr::IfElse { then_prop, else_prop, .. } => {
            prop_has_clocked(then_prop) || else_prop.as_deref().is_some_and(prop_has_clocked)
        }
    }
}

pub(super) fn seq_has_clocked(s: &SeqExpr) -> bool {
    match s {
        SeqExpr::Clocked { .. } => true,
        SeqExpr::Bool(_) => false,
        SeqExpr::Delay { lhs, rhs, .. } => lhs.as_deref().is_some_and(seq_has_clocked) || seq_has_clocked(rhs),
        SeqExpr::Fusion(a, b)
        | SeqExpr::Or(a, b)
        | SeqExpr::And(a, b)
        | SeqExpr::Intersect(a, b)
        | SeqExpr::Within(a, b) => seq_has_clocked(a) || seq_has_clocked(b),
        SeqExpr::Repeat { seq, .. }
        | SeqExpr::Throughout { seq, .. }
        | SeqExpr::FirstMatch(seq)
        | SeqExpr::MatchItems { seq, .. } => seq_has_clocked(seq),
    }
}

/// Incoming attempt trigger passed into a consequent property.
#[derive(Clone, Copy)]
pub(super) struct Trigger {
    /// 1-bit pulse that is `1` on model steps where `src_clk` fires and this trigger is active
    /// (already gated by `e(src_clk)` and `!disable_iff`).
    pub(super) pulse: ValueId,
    /// Clock domain on which `pulse` fires.
    pub(super) src_clk: ClockSpec,
    /// `true` for aligned handoff (`|->`, clock switch); `false` for strict next (`|=>`).
    pub(super) overlapped: bool,
}

/// Combined safety and/or liveness signals produced by lowering a consequent property.
pub(super) struct ConsequentOut {
    /// Optional safety check `(enable, ok_expr)` evaluated on every model step (`clock: None`).
    pub(super) safety: Option<(ValueId, ValueId)>,
    /// Optional liveness `(signal, clock)` with `raw_step: true`.
    pub(super) liveness: Option<(ValueId, ClockSpec)>,
}

/// Parameters for compiling one multiclock [`BoundProperty`].
pub(crate) struct MulticlkCompileReq<'a> {
    pub(crate) prop: &'a BoundProperty,
    pub(crate) name: Option<String>,
    pub(crate) reached: Option<ValueId>,
    pub(crate) leaves: &'a [Option<ValueId>],
    pub(crate) clocked_leaves: &'a [(ExprId, Option<ClockSpec>, ValueId)],
    pub(crate) opts: &'a PropertyOptions,
}

pub(super) struct McCtx<'a> {
    pub(super) nl: &'a mut Netlist,
    pub(super) kind: PropKind,
    pub(super) loc: Loc,
    pub(super) leaves: &'a [Option<ValueId>],
    pub(super) clocked_leaves: &'a [(ExprId, Option<ClockSpec>, ValueId)],
    pub(super) opts: &'a PropertyOptions,
    pub(super) memo: &'a mut Lookback,
    pub(super) prefix: String,
    pub(super) next_id: usize,
    /// 1-bit 2-state `!disable_iff` (`None` when no `disable iff`).
    pub(super) not_dis: Option<ValueId>,
    /// Async reset specification for attempt-tracking registers (`None` when no `disable iff`).
    pub(super) dis_rst: Option<AsyncReset>,
    /// Cached `ValueKind::ClockEdge(clk)` nodes.
    pub(super) edge_cache: Vec<(ClockSpec, ValueId)>,
    /// Cached warmup gates `(clk, warm_ticks) -> gate_value`.
    pub(super) warm_cache: Vec<(ClockSpec, u32, ValueId)>,
}

impl McCtx<'_> {
    pub(super) fn fresh(&mut self, tag: &str) -> String {
        let n = self.next_id;
        self.next_id += 1;
        format!("{}_{tag}_{n}", self.prefix)
    }

    pub(super) fn c0(&mut self) -> ValueId {
        self.nl.sva_const(1, 0, self.loc)
    }

    pub(super) fn c1(&mut self) -> ValueId {
        self.nl.sva_const(1, 1, self.loc)
    }

    pub(super) fn not(&mut self, a: ValueId) -> ValueId {
        self.nl.sva_op(NetOp::LogNot, vec![a], 1, self.loc)
    }

    pub(super) fn and(&mut self, a: ValueId, b: ValueId) -> ValueId {
        self.nl.sva_op(NetOp::LogAnd, vec![a, b], 1, self.loc)
    }

    pub(super) fn or(&mut self, a: ValueId, b: ValueId) -> ValueId {
        self.nl.sva_op(NetOp::LogOr, vec![a, b], 1, self.loc)
    }

    pub(super) fn ite(&mut self, cond: ValueId, t: ValueId, e: ValueId) -> ValueId {
        self.nl.sva_op(NetOp::Mux, vec![cond, t, e], 1, self.loc)
    }

    pub(super) fn gate_dis(&mut self, v: ValueId) -> ValueId {
        match self.not_dis {
            Some(nd) => self.and(v, nd),
            None => v,
        }
    }

    pub(super) fn leaf_plain(&self, e: ExprId) -> Result<ValueId, String> {
        self.leaves.get(e.0 as usize).copied().flatten().ok_or_else(|| "an expression that was not lowered".into())
    }

    pub(super) fn leaf_for_clk(&self, e: ExprId, clk: ClockSpec) -> Result<ValueId, String> {
        if let Some(&(_, _, v)) = self.clocked_leaves.iter().find(|(id, c, _)| *id == e && *c == Some(clk)) {
            return Ok(v);
        }
        self.leaf_plain(e)
    }

    pub(super) fn leaves_for_clk(&self, clk: ClockSpec) -> Vec<Option<ValueId>> {
        let mut out = self.leaves.to_vec();
        for &(eid, c_opt, vid) in self.clocked_leaves {
            if c_opt == Some(clk) {
                let idx = eid.0 as usize;
                if idx < out.len() {
                    out[idx] = Some(vid);
                }
            }
        }
        out
    }

    pub(super) fn bool_leaf_for_clk(&mut self, e: ExprId, clk: ClockSpec) -> Result<ValueId, String> {
        let v = self.leaf_for_clk(e, clk)?;
        let b = self.nl.sva_bool(v, self.loc);
        Ok(self.nl.sva_two_state(b, self.loc))
    }

    pub(super) fn resolve_clock(&self, c: &SvaClock) -> Result<ClockSpec, String> {
        let signal = self.leaf_plain(c.signal)?;
        let edge = match c.edge {
            SvaEdge::Posedge => Edge::Posedge,
            SvaEdge::Negedge => Edge::Negedge,
            SvaEdge::AnyEdge => Edge::AnyEdge,
        };
        let iff = match c.iff {
            Some(e) => Some(self.leaf_plain(e)?),
            None => None,
        };
        Ok(ClockSpec { signal, edge, iff })
    }

    pub(super) fn clock_edge(&mut self, clk: ClockSpec) -> ValueId {
        if let Some(&(_, v)) = self.edge_cache.iter().find(|(c, _)| *c == clk) {
            return v;
        }
        let v = self.nl.sva_value(1, false, ValueKind::ClockEdge(clk), self.loc);
        self.edge_cache.push((clk, v));
        v
    }

    pub(super) fn alloc_ms_bit(&mut self, tag: &str, resettable: bool) -> (StateId, ValueId) {
        let name = self.fresh(tag);
        let id = StateId(self.nl.states.len() as u32);
        let out = self.nl.sva_value(1, false, ValueKind::StateOut(id), self.loc);
        let async_reset = if resettable { self.dis_rst } else { None };
        self.nl.states.push(State {
            id,
            name,
            width: 1,
            signed: false,
            four_state: false,
            clock: None,
            async_reset,
            latch_enable: None,
            model_step: true,
            init: Some(CVal::new(1, false, 0)),
            next: out,
            out,
            loc: self.loc,
        });
        (id, out)
    }

    pub(super) fn alloc_pick(&mut self, tag: &str) -> ValueId {
        let name = self.fresh(tag);
        let pick = self.nl.sva_value(1, false, ValueKind::Undriven(self.nl.undriven.len()), self.loc);
        self.nl.undriven.push(UndrivenSlice {
            signal: name,
            hi: 0,
            lo: 0,
            value: pick,
            loc: self.loc,
            free: FreeKind::AnySeq,
        });
        pick
    }

    /// Returns a 1-bit signal that is `1` once `warm` active edges of `clk` have elapsed.
    pub(super) fn warm_gate(&mut self, clk: ClockSpec, warm: u32) -> Option<ValueId> {
        if warm == 0 {
            return None;
        }
        if let Some(&(_, _, g)) = self.warm_cache.iter().find(|(c, w, _)| *c == clk && *w == warm) {
            return Some(g);
        }
        let width = (32 - warm.leading_zeros()).max(1);
        let name = self.fresh("tick");
        let id = StateId(self.nl.states.len() as u32);
        let out = self.nl.sva_value(width, false, ValueKind::StateOut(id), self.loc);
        let top = self.nl.sva_const(width, warm, self.loc);
        let below = self.nl.sva_op(NetOp::ULt, vec![out, top], 1, self.loc);
        let e_clk = self.clock_edge(clk);
        let inc = self.and(e_clk, below);
        let step = if width == 1 { inc } else { self.nl.sva_op(NetOp::ZeroExt { width }, vec![inc], width, self.loc) };
        let next = self.nl.sva_op(NetOp::Add, vec![out, step], width, self.loc);
        self.nl.states.push(State {
            id,
            name,
            width,
            signed: false,
            four_state: false,
            clock: None,
            async_reset: None,
            latch_enable: None,
            model_step: true,
            init: Some(CVal::new(width, false, 0)),
            next,
            out,
            loc: self.loc,
        });
        let from = self.nl.sva_const(width, warm, self.loc);
        let ok = self.nl.sva_op(NetOp::ULe, vec![from, out], 1, self.loc);
        self.warm_cache.push((clk, warm, ok));
        Some(ok)
    }

    pub(super) fn lookback(&mut self, v: ValueId) -> u32 {
        self.memo.memo.resize(self.nl.values.len(), None);
        self.memo.open.resize(self.nl.values.len(), false);
        self.nl.lookback(v, self.memo)
    }

    /// Gates a root-level enable `pulse` by `e(clk)`, `warm_gate(clk, skip.max(dis_lb).max(pulse_lb))`,
    /// and `!disable_iff`.
    pub(super) fn gate_root_pulse(&mut self, pulse: ValueId, clk: ClockSpec) -> ValueId {
        let skip = self.nl.skip_for(clk, self.opts);
        let dis_lb = self.not_dis.map_or(0, |d| self.lookback(d));
        let in_lb = self.lookback(pulse);
        let warm = skip.max(dis_lb).max(in_lb);
        let e_clk = self.clock_edge(clk);
        let mut gated = self.and(pulse, e_clk);
        if let Some(wg) = self.warm_gate(clk, warm) {
            gated = self.and(gated, wg);
        }
        self.gate_dis(gated)
    }

    /// Exact 1-bit cross-clock handoff from `trigger` to `dst_clk`.
    /// Returns `fire_dst`, which is `1` on model steps where `e(dst_clk) == 1` and `!dis`
    /// and the handed-off attempt starts on `dst_clk`.
    pub(super) fn emit_handoff(&mut self, trigger: Trigger, dst_clk: ClockSpec) -> ValueId {
        let e_src = self.clock_edge(trigger.src_clk);
        let e_dst = self.clock_edge(dst_clk);
        let trig_at_src = self.and(trigger.pulse, e_src);
        let trig_at_src = self.gate_dis(trig_at_src);

        if trigger.src_clk == dst_clk && trigger.overlapped {
            return trig_at_src;
        }

        let (pend_id, pend) = self.alloc_ms_bit("handoff", true);
        let not_e_dst = self.not(e_dst);
        let hold = self.and(pend, not_e_dst);

        if trigger.overlapped {
            // Aligned handoff (`|->`, property clock switch):
            //   sim_now = trig_src & e_src & e_dst & !dis
            //   fire_dst = (pending & e_dst & !dis) | sim_now
            //   pending_next = ((pending & !e_dst) | (trig_src & e_src & !e_dst)) & !dis
            let sim_now = self.and(trig_at_src, e_dst);
            let pend_fire = self.and(pend, e_dst);
            let pend_fire = self.gate_dis(pend_fire);
            let fire_dst = self.or(pend_fire, sim_now);
            let arm = self.and(trig_at_src, not_e_dst);
            let raw_next = self.or(hold, arm);
            let pend_next = self.gate_dis(raw_next);
            self.nl.states[pend_id.0 as usize].next = pend_next;
            fire_dst
        } else {
            // Strict handoff (`|=>`, multiclock `##1`):
            //   fire_dst = pending & e_dst & !dis
            //   pending_next = ((pending & !e_dst) | (trig_src & e_src)) & !dis
            let pend_fire = self.and(pend, e_dst);
            let fire_dst = self.gate_dis(pend_fire);
            let raw_next = self.or(hold, trig_at_src);
            let pend_next = self.gate_dis(raw_next);
            self.nl.states[pend_id.0 as usize].next = pend_next;
            fire_dst
        }
    }

    /// Shifts a pulse on `clk` forward by `cycles` ticks of `clk` (`model_step` shift chain).
    pub(super) fn shift_pulse_on_clock(&mut self, mut pulse: ValueId, clk: ClockSpec, cycles: u32) -> ValueId {
        let e_clk = self.clock_edge(clk);
        let not_e = self.not(e_clk);
        for _ in 0..cycles {
            let (sid, sq) = self.alloc_ms_bit("shift", true);
            let fired = self.and(pulse, e_clk);
            let hold = self.and(sq, not_e);
            let nxt = self.or(hold, fired);
            self.nl.states[sid.0 as usize].next = self.gate_dis(nxt);
            let out = self.and(sq, e_clk);
            pulse = self.gate_dis(out);
        }
        pulse
    }

    /// Latches a pulse on `clk` after `min_cycles` ticks of `clk`, staying active on every
    /// subsequent tick of `clk` (resettable on `disable iff`). Models unbounded `##[m:$]`
    /// delays in multiclock antecedents and covers.
    pub(super) fn sticky_pulse_on_clock(&mut self, pulse: ValueId, clk: ClockSpec, min_cycles: u32) -> ValueId {
        let base = if min_cycles == 0 { pulse } else { self.shift_pulse_on_clock(pulse, clk, min_cycles) };
        let e_clk = self.clock_edge(clk);
        let base_at_clk = self.and(base, e_clk);
        let base_at_clk = self.gate_dis(base_at_clk);
        let (sid, sq) = self.alloc_ms_bit("wait", true);
        let active = self.or(base_at_clk, sq);
        self.nl.states[sid.0 as usize].next = self.gate_dis(active);
        let out = self.and(active, e_clk);
        self.gate_dis(out)
    }

    /// Combines two `ConsequentOut` results under conjunction (`and` / `if-else` / empty-match branches).
    pub(super) fn combine_and_out(&mut self, a: ConsequentOut, b: ConsequentOut) -> Result<ConsequentOut, String> {
        let safety = match (a.safety, b.safety) {
            (None, x) | (x, None) => x,
            (Some((en1, ok1)), Some((en2, ok2))) => {
                let en = self.or(en1, en2);
                let n1 = self.not(en1);
                let n2 = self.not(en2);
                let m1 = self.or(n1, ok1);
                let m2 = self.or(n2, ok2);
                let ok = self.and(m1, m2);
                Some((en, ok))
            }
        };
        let liveness = match (a.liveness, b.liveness) {
            (None, x) | (x, None) => x,
            (Some((s1, c1)), Some((s2, _c2))) => {
                if self.kind == PropKind::Assert {
                    // For Büchi assertions, `GF(s1 | s2) <-> (GF s1) | (GF s2)`.
                    Some((self.or(s1, s2), c1))
                } else {
                    return Err("conjunction of multiple liveness obligations in a multiclock assumption".into());
                }
            }
        };
        Ok(ConsequentOut { safety, liveness })
    }
}

/// Compiles one multiclock [`BoundProperty`] directly onto `nl`, rolling back cleanly on `Err`.
pub(crate) fn compile_multiclock_property(
    nl: &mut Netlist,
    req: &MulticlkCompileReq<'_>,
    memo: &mut Lookback,
) -> Result<Compiled, String> {
    let orig_values = nl.values.len();
    let orig_states = nl.states.len();
    let orig_undriven = nl.undriven.len();
    let orig_checks = nl.checks.len();
    let orig_liveness = nl.liveness.len();
    let orig_sampled = nl.sampled.len();

    let res = compile_multiclock_inner(nl, req, memo);
    if res.is_err() {
        nl.values.truncate(orig_values);
        nl.states.truncate(orig_states);
        nl.undriven.truncate(orig_undriven);
        nl.checks.truncate(orig_checks);
        nl.liveness.truncate(orig_liveness);
        nl.sampled.truncate(orig_sampled);
    }
    res
}

fn compile_multiclock_inner(
    nl: &mut Netlist,
    req: &MulticlkCompileReq<'_>,
    memo: &mut Lookback,
) -> Result<Compiled, String> {
    let prop = req.prop;
    let loc = prop.loc;
    let tag_num = nl.states.iter().filter(|s| s.name.contains("._sva_mc")).count();
    let prefix = format!("{}._sva_mc{tag_num}", nl.top);

    let dis_two = match prop.disable_iff {
        Some(d) => {
            let v = req.leaves.get(d.0 as usize).copied().flatten().ok_or("an expression that was not lowered")?;
            let b = nl.sva_bool(v, loc);
            Some(nl.sva_two_state(b, loc))
        }
        None => None,
    };
    let not_dis = dis_two.map(|d2| nl.sva_op(NetOp::LogNot, vec![d2], 1, loc));
    let dis_rst = dis_two.map(|d2| {
        let zero = nl.sva_const(1, 0, loc);
        AsyncReset { signal: d2, active_high: true, value: zero }
    });

    let mut ctx = McCtx {
        nl,
        kind: prop.kind,
        loc,
        leaves: req.leaves,
        clocked_leaves: req.clocked_leaves,
        opts: req.opts,
        memo,
        prefix,
        next_id: 0,
        not_dis,
        dis_rst,
        edge_cache: Vec::new(),
        warm_cache: Vec::new(),
    };

    // Determine initial clock: explicit outer `prop.clock` overridden by any leading `PropExpr::Clocked`.
    let mut root_clk = prop.clock.as_ref().map(|c| ctx.resolve_clock(c)).transpose()?;
    let mut top_expr = &prop.expr;
    while let PropExpr::Clocked { clock, prop: inner } = top_expr {
        root_clk = Some(ctx.resolve_clock(clock)?);
        top_expr = inner.as_ref();
    }
    let root_clk = root_clk.ok_or("a property with no clock (no clocking event and no default clocking)")?;

    // Build root reachability pulse (`proc_en`, if any).
    let root_en = match req.reached {
        Some(rv) => {
            let rb = ctx.nl.sva_bool(rv, loc);
            ctx.nl.sva_two_state(rb, loc)
        }
        None => ctx.c1(),
    };

    if prop.kind == PropKind::Cover {
        let hit = ctx.lower_cover_prop(top_expr, root_clk, root_en)?;
        let one = ctx.c1();
        let idx = ctx.nl.checks.len();
        ctx.nl.checks.push(Check {
            kind: CheckKind::Cover,
            label: req.name.clone(),
            immediate: false,
            enable: one,
            expr: hit,
            clock: None,
            loc,
        });
        return Ok(Compiled::Check(idx));
    }

    // Peel top-level implication (if present) so we can optionally emit `:precondition` cover
    // and feed `(ant_hit, ant_clk, overlapped)` cleanly into `lower_consequent_prop`.
    let (precond_pulse, out) = match top_expr {
        PropExpr::OverlappedImplication { lhs, rhs } | PropExpr::NonOverlappedImplication { lhs, rhs } => {
            let overlapped = matches!(top_expr, PropExpr::OverlappedImplication { .. });
            let (ant_hit, ant_clk, ant_emp) = ctx.lower_antecedent_seq(lhs, root_en, root_clk, true)?;
            let trig = Trigger { pulse: ant_hit, src_clk: ant_clk, overlapped };
            let mut out = ctx.lower_consequent_prop(rhs, ant_clk, trig)?;
            let mut pre = ant_hit;
            if !overlapped && ant_emp {
                // IEEE 1800-2023 §16.12.7 / §16.9.2.1: empty match on `|=>` starts `rhs` aligned
                // (`overlapped: true`) on `ant_clk` at the attempt start tick.
                let emp_pulse = ctx.gate_root_pulse(root_en, ant_clk);
                let emp_trig = Trigger { pulse: emp_pulse, src_clk: ant_clk, overlapped: true };
                let emp_out = ctx.lower_consequent_prop(rhs, ant_clk, emp_trig)?;
                out = ctx.combine_and_out(out, emp_out)?;
                pre = ctx.or(pre, emp_pulse);
            }
            (Some(pre), out)
        }
        other => {
            let root_pulse = ctx.gate_root_pulse(root_en, root_clk);
            let trig = Trigger { pulse: root_pulse, src_clk: root_clk, overlapped: true };
            let out = ctx.lower_consequent_prop(other, root_clk, trig)?;
            (req.reached.map(|_| root_pulse), out)
        }
    };

    let check_kind = if prop.kind == PropKind::Assert { CheckKind::Assert } else { CheckKind::Assume };
    let assume = prop.kind != PropKind::Assert;

    let check_idx = out.safety.map(|(en, ok)| {
        let idx = ctx.nl.checks.len();
        ctx.nl.checks.push(Check {
            kind: check_kind,
            label: req.name.clone(),
            immediate: false,
            enable: en,
            expr: ok,
            clock: None,
            loc,
        });
        idx
    });

    let live_idx = out.liveness.map(|(sig, clk)| {
        let idx = ctx.nl.liveness.len();
        ctx.nl.liveness.push(Liveness {
            label: req.name.clone(),
            assume,
            signal: sig,
            clock: clk,
            raw_step: true,
            loc,
        });
        idx
    });

    // Optional `:precondition` cover for named multiclock assertions with an antecedent/enable.
    if prop.kind == PropKind::Assert && req.opts.precondition_covers {
        if let (Some(ref prop_name), Some(pre)) = (&req.name, precond_pulse) {
            let one = ctx.c1();
            ctx.nl.checks.push(Check {
                kind: CheckKind::Cover,
                label: Some(format!("{prop_name}:precondition")),
                immediate: false,
                enable: one,
                expr: pre,
                clock: None,
                loc,
            });
        }
    }

    match (check_idx, live_idx) {
        (Some(c), Some(l)) => Ok(Compiled::CheckAndLiveness(c, l)),
        (Some(c), None) => Ok(Compiled::Check(c)),
        (None, Some(l)) => Ok(Compiled::Liveness(l)),
        (None, None) => Err("multiclock property produced neither safety check nor liveness obligation".into()),
    }
}
