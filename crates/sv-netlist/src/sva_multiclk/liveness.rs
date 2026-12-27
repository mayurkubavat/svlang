//! Liveness, DFA, and `until` lowering for multiclock SVA properties.

use sv_semantic::{PropKind, SeqExpr};

use crate::ir::{ClockSpec, ValueId};
use crate::sva::{too_long, MAX_PROPERTY_SPAN};
use crate::sva_nfa::dfa::ConsequentDfa;
use crate::sva_nfa::emit::{emit_guard, prepare_leaves, GuardLowerEnv};
use crate::sva_nfa::guard::Guard;

use super::{ConsequentOut, McCtx, Trigger};

/// Parameters for `b until c` / `b s_until c` / `b until_with c` / `b s_until_with c`.
pub(super) struct UntilSpec {
    pub(super) hold_val: Option<ValueId>,
    pub(super) rel_val: ValueId,
    pub(super) overlapping: bool,
    pub(super) strong: bool,
}

impl McCtx<'_> {
    /// Lowers `s_eventually [m:$] b` where `m` is counted on `c_dst` and `b` is evaluated on `c_dst`.
    pub(super) fn emit_s_eventually_unbounded_same_clock(
        &mut self,
        trigger: Trigger,
        c_dst: ClockSpec,
        min_ticks: u32,
        release_val: ValueId,
    ) -> Result<ConsequentOut, String> {
        if self.kind == PropKind::Cover {
            return Err("a cover of `s_eventually`".into());
        }
        if min_ticks > MAX_PROPERTY_SPAN {
            return Err(too_long());
        }
        let e_src = self.clock_edge(trigger.src_clk);
        let e_dst = self.clock_edge(c_dst);
        let not_e_dst = self.not(e_dst);
        let trig_at_src = self.and(trigger.pulse, e_src);
        let trig_at_src = self.gate_dis(trig_at_src);
        let sat_dst = self.and(e_dst, release_val);
        let not_sat_dst = self.not(sat_dst);

        if min_ticks == 0 {
            if self.kind == PropKind::Assert {
                let pick = self.alloc_pick("pick");
                let (used_id, used) = self.alloc_ms_bit("picked", false);
                let (watch_id, watch) = self.alloc_ms_bit("watch", true);
                let fresh = self.not(used);
                let mut can_take = self.and(trig_at_src, fresh);
                if trigger.overlapped {
                    can_take = self.and(can_take, not_sat_dst);
                }
                let take = self.and(pick, can_take);
                self.nl.states[used_id.0 as usize].next = self.or(used, take);
                let keep = self.and(watch, not_sat_dst);
                let raw_next = self.or(keep, take);
                self.nl.states[watch_id.0 as usize].next = self.gate_dis(raw_next);
                return Ok(ConsequentOut { safety: None, liveness: Some((watch, c_dst)) });
            } else {
                // 2-bit Miyano-Hayashi breakpoint `(all_waiting, obligated)` on `model_step: true`:
                let (all_id, all_w) = self.alloc_ms_bit("mh_all", true);
                let (obl_id, obl) = self.alloc_ms_bit("mh_obl", true);
                let enter = if trigger.overlapped { self.and(trig_at_src, not_sat_dst) } else { trig_at_src };
                let all_keep = self.and(all_w, not_sat_dst);
                let all_raw = self.or(all_keep, enter);
                let all_next = self.gate_dis(all_raw);
                let obl_keep = self.and(obl, not_sat_dst);
                let obl_raw = self.ite(obl, obl_keep, all_next);
                let obl_next = self.gate_dis(obl_raw);
                self.nl.states[all_id.0 as usize].next = all_next;
                self.nl.states[obl_id.0 as usize].next = obl_next;
                let fair_sig = self.not(obl);
                return Ok(ConsequentOut { safety: None, liveness: Some((fair_sig, c_dst)) });
            }
        }

        // `min_ticks > 0`: states `[w_pre, w_0, ..., w_{m-1}, w_live]` (`m + 2` bits).
        let m = min_ticks as usize;
        let not_b = self.not(release_val);
        let dst_miss = self.and(e_dst, not_b);

        if self.kind == PropKind::Assert {
            let pick = self.alloc_pick("pick");
            let (used_id, used) = self.alloc_ms_bit("picked", false);
            let fresh = self.not(used);
            let can_take = self.and(trig_at_src, fresh);
            let take = self.and(pick, can_take);
            self.nl.states[used_id.0 as usize].next = self.or(used, take);

            let (pre_id, pre) = self.alloc_ms_bit("w_pre", true);
            let mut stage_ids = Vec::with_capacity(m);
            let mut stage_outs = Vec::with_capacity(m);
            for _ in 0..m {
                let (sid, sq) = self.alloc_ms_bit("w_cnt", true);
                stage_ids.push(sid);
                stage_outs.push(sq);
            }
            let (live_id, live) = self.alloc_ms_bit("w_live", true);

            let enter_pre = if trigger.overlapped { self.and(take, not_e_dst) } else { take };
            let pre_hold = self.and(pre, not_e_dst);
            let pre_next = self.or(pre_hold, enter_pre);
            self.nl.states[pre_id.0 as usize].next = self.gate_dis(pre_next);

            let from_pre = self.and(pre, e_dst);
            let enter_0 = if trigger.overlapped { self.and(take, e_dst) } else { self.c0() };
            let in_0 = self.or(from_pre, enter_0);
            let s0_hold = self.and(stage_outs[0], not_e_dst);
            let s0_next = self.or(s0_hold, in_0);
            self.nl.states[stage_ids[0].0 as usize].next = self.gate_dis(s0_next);

            for k in 1..m {
                let adv = self.and(stage_outs[k - 1], e_dst);
                let hold = self.and(stage_outs[k], not_e_dst);
                let nxt = self.or(hold, adv);
                self.nl.states[stage_ids[k].0 as usize].next = self.gate_dis(nxt);
            }
            // Tick `m` happens when `stage_outs[m - 1] & e_dst`: satisfied immediately if `b`, else enters `live`.
            let enter_live = self.and(stage_outs[m - 1], dst_miss);
            let live_keep = self.and(live, not_sat_dst);
            let live_next = self.or(live_keep, enter_live);
            self.nl.states[live_id.0 as usize].next = self.gate_dis(live_next);

            let mut any_watch = self.or(pre, live);
            for &sq in &stage_outs {
                any_watch = self.or(any_watch, sq);
            }
            Ok(ConsequentOut { safety: None, liveness: Some((any_watch, c_dst)) })
        } else {
            // Miyano-Hayashi `(all[0..m+2], brk[0..m+2])`:
            let n = m + 2;
            let mut all_ids = Vec::with_capacity(n);
            let mut all_outs = Vec::with_capacity(n);
            let mut brk_ids = Vec::with_capacity(n);
            let mut brk_outs = Vec::with_capacity(n);
            for _ in 0..n {
                let (aid, aq) = self.alloc_ms_bit("mh_all", true);
                let (bid, bq) = self.alloc_ms_bit("mh_brk", true);
                all_ids.push(aid);
                all_outs.push(aq);
                brk_ids.push(bid);
                brk_outs.push(bq);
            }

            let enter_pre = if trigger.overlapped { self.and(trig_at_src, not_e_dst) } else { trig_at_src };
            let enter_0 = if trigger.overlapped { self.and(trig_at_src, e_dst) } else { self.c0() };

            let mut all_next = Vec::with_capacity(n);
            let mut brk_step = Vec::with_capacity(n);
            // Index 0 = pre
            let a0_hold = self.and(all_outs[0], not_e_dst);
            let a0_raw = self.or(a0_hold, enter_pre);
            all_next.push(self.gate_dis(a0_raw));
            let b0_raw = self.and(brk_outs[0], not_e_dst);
            brk_step.push(self.gate_dis(b0_raw));
            // Index 1 = stage 0
            let a1_adv = self.and(all_outs[0], e_dst);
            let a1_in = self.or(a1_adv, enter_0);
            let a1_hold = self.and(all_outs[1], not_e_dst);
            let a1_raw = self.or(a1_hold, a1_in);
            all_next.push(self.gate_dis(a1_raw));
            let b1_adv = self.and(brk_outs[0], e_dst);
            let b1_hold = self.and(brk_outs[1], not_e_dst);
            let b1_raw = self.or(b1_hold, b1_adv);
            brk_step.push(self.gate_dis(b1_raw));
            // Indices 2..=m = stages 1..m
            for idx in 2..=m {
                let a_adv = self.and(all_outs[idx - 1], e_dst);
                let a_hold = self.and(all_outs[idx], not_e_dst);
                let a_raw = self.or(a_hold, a_adv);
                all_next.push(self.gate_dis(a_raw));
                let b_adv = self.and(brk_outs[idx - 1], e_dst);
                let b_hold = self.and(brk_outs[idx], not_e_dst);
                let b_raw = self.or(b_hold, b_adv);
                brk_step.push(self.gate_dis(b_raw));
            }
            // Index m+1 = live
            let al_in = self.and(all_outs[m], dst_miss);
            let al_keep = self.and(all_outs[m + 1], not_sat_dst);
            let al_raw = self.or(al_keep, al_in);
            all_next.push(self.gate_dis(al_raw));
            let bl_in = self.and(brk_outs[m], dst_miss);
            let bl_keep = self.and(brk_outs[m + 1], not_sat_dst);
            let bl_raw = self.or(bl_keep, bl_in);
            brk_step.push(self.gate_dis(bl_raw));

            let mut any_brk = brk_outs[0];
            for &bq in &brk_outs[1..] {
                any_brk = self.or(any_brk, bq);
            }
            let brk_empty = self.not(any_brk);
            for j in 0..n {
                self.nl.states[all_ids[j].0 as usize].next = all_next[j];
                let b_nxt = self.ite(any_brk, brk_step[j], all_next[j]);
                self.nl.states[brk_ids[j].0 as usize].next = self.gate_dis(b_nxt);
            }
            Ok(ConsequentOut { safety: None, liveness: Some((brk_empty, c_dst)) })
        }
    }

    /// Lowers inner-clock-switch `@(src) ant |-> / |=> @(c1) s_eventually [m:$] (@(c2) b)`,
    /// counting `m` ticks on `c1` and checking aligned `c2` ticks for `b` on `c1` ticks `>= m`.
    pub(super) fn emit_s_eventually_inner_clock_switch(
        &mut self,
        trigger: Trigger,
        c1: ClockSpec,
        c2: ClockSpec,
        min_ticks: u32,
        release_val: ValueId,
    ) -> Result<ConsequentOut, String> {
        if self.kind == PropKind::Cover {
            return Err("a cover of `s_eventually`".into());
        }
        if min_ticks > MAX_PROPERTY_SPAN {
            return Err(too_long());
        }
        let e_src = self.clock_edge(trigger.src_clk);
        let e_c1 = self.clock_edge(c1);
        let e_c2 = self.clock_edge(c2);
        let not_e_c1 = self.not(e_c1);
        let not_e_c2 = self.not(e_c2);
        let trig_at_src = self.and(trigger.pulse, e_src);
        let trig_at_src = self.gate_dis(trig_at_src);
        let sat_c2 = self.and(e_c2, release_val);
        let m = min_ticks as usize;

        if self.kind == PropKind::Assert {
            let pick = self.alloc_pick("pick");
            let (used_id, used) = self.alloc_ms_bit("picked", false);
            let fresh = self.not(used);
            let can_take = self.and(trig_at_src, fresh);
            let take = self.and(pick, can_take);
            self.nl.states[used_id.0 as usize].next = self.or(used, take);

            let (pre_id, pre) = self.alloc_ms_bit("ic_pre", true);
            let mut stage_ids = Vec::with_capacity(m);
            let mut stage_outs = Vec::with_capacity(m);
            for _ in 0..m {
                let (sid, sq) = self.alloc_ms_bit("ic_cnt", true);
                stage_ids.push(sid);
                stage_outs.push(sq);
            }
            let (phase_id, phase) = self.alloc_ms_bit("ic_phase", true);
            let (await_id, await_c2) = self.alloc_ms_bit("ic_await", true);

            let enter_pre = if trigger.overlapped { self.and(take, not_e_c1) } else { take };
            let enter_at_0 = if trigger.overlapped { self.and(take, e_c1) } else { self.c0() };
            let pre_hold = self.and(pre, not_e_c1);
            let pre_next = self.or(pre_hold, enter_pre);
            self.nl.states[pre_id.0 as usize].next = self.gate_dis(pre_next);

            let from_pre = self.and(pre, e_c1);
            let c1_tick0 = self.or(from_pre, enter_at_0);

            let hit_c1_m = if m == 0 {
                c1_tick0
            } else {
                let s0_hold = self.and(stage_outs[0], not_e_c1);
                let s0_next = self.or(s0_hold, c1_tick0);
                self.nl.states[stage_ids[0].0 as usize].next = self.gate_dis(s0_next);
                for k in 1..m {
                    let adv = self.and(stage_outs[k - 1], e_c1);
                    let hold = self.and(stage_outs[k], not_e_c1);
                    let nxt = self.or(hold, adv);
                    self.nl.states[stage_ids[k].0 as usize].next = self.gate_dis(nxt);
                }
                self.and(stage_outs[m - 1], e_c1)
            };

            let phase_c1_tick = self.and(phase, e_c1);
            let c1_tick_now = self.or(hit_c1_m, phase_c1_tick);
            let sat_await = self.and(await_c2, sat_c2);
            let sat_sim = self.and(c1_tick_now, sat_c2);
            let sat_now = self.or(sat_await, sat_sim);
            let not_sat = self.not(sat_now);

            let phase_on = self.or(phase, hit_c1_m);
            let phase_next = self.and(phase_on, not_sat);
            self.nl.states[phase_id.0 as usize].next = self.gate_dis(phase_next);

            let await_hold = self.and(await_c2, not_e_c2);
            let await_arm = self.and(c1_tick_now, not_e_c2);
            let await_raw = self.or(await_hold, await_arm);
            let await_next = self.and(await_raw, not_sat);
            self.nl.states[await_id.0 as usize].next = self.gate_dis(await_next);

            let mut any_watch = self.or(pre, phase);
            any_watch = self.or(any_watch, await_c2);
            for &sq in &stage_outs {
                any_watch = self.or(any_watch, sq);
            }
            Ok(ConsequentOut { safety: None, liveness: Some((any_watch, c2)) })
        } else {
            // Miyano-Hayashi `(all, brk)` over `[pre, cnt_0..cnt_{m-1}, phase, await_c2]`:
            let n = m + 3;
            let mut all_ids = Vec::with_capacity(n);
            let mut all_outs = Vec::with_capacity(n);
            let mut brk_ids = Vec::with_capacity(n);
            let mut brk_outs = Vec::with_capacity(n);
            for _ in 0..n {
                let (aid, aq) = self.alloc_ms_bit("ic_all", true);
                let (bid, bq) = self.alloc_ms_bit("ic_brk", true);
                all_ids.push(aid);
                all_outs.push(aq);
                brk_ids.push(bid);
                brk_outs.push(bq);
            }
            let enter_pre = if trigger.overlapped { self.and(trig_at_src, not_e_c1) } else { trig_at_src };
            let enter_0 = if trigger.overlapped { self.and(trig_at_src, e_c1) } else { self.c0() };

            let step_chain = |ctx: &mut Self, outs: &[ValueId], ep: ValueId, e0: ValueId| -> Vec<ValueId> {
                let mut nxt = Vec::with_capacity(n);
                let pre = outs[0];
                let pre_h = ctx.and(pre, not_e_c1);
                let pre_n = ctx.or(pre_h, ep);
                nxt.push(ctx.gate_dis(pre_n));
                let from_pre = ctx.and(pre, e_c1);
                let tick0 = ctx.or(from_pre, e0);
                let hit_m = if m == 0 {
                    tick0
                } else {
                    let s0_h = ctx.and(outs[1], not_e_c1);
                    let s0_n = ctx.or(s0_h, tick0);
                    nxt.push(ctx.gate_dis(s0_n));
                    for k in 1..m {
                        let adv = ctx.and(outs[k], e_c1);
                        let h = ctx.and(outs[k + 1], not_e_c1);
                        let sn = ctx.or(h, adv);
                        nxt.push(ctx.gate_dis(sn));
                    }
                    ctx.and(outs[m], e_c1)
                };
                let phase = outs[m + 1];
                let await_c2 = outs[m + 2];
                let phase_c1 = ctx.and(phase, e_c1);
                let c1_now = ctx.or(hit_m, phase_c1);
                let sat_a = ctx.and(await_c2, sat_c2);
                let sat_s = ctx.and(c1_now, sat_c2);
                let sat = ctx.or(sat_a, sat_s);
                let not_sat = ctx.not(sat);
                let ph_on = ctx.or(phase, hit_m);
                let ph_n = ctx.and(ph_on, not_sat);
                nxt.push(ctx.gate_dis(ph_n));
                let aw_h = ctx.and(await_c2, not_e_c2);
                let aw_arm = ctx.and(c1_now, not_e_c2);
                let aw_raw = ctx.or(aw_h, aw_arm);
                let aw_n = ctx.and(aw_raw, not_sat);
                nxt.push(ctx.gate_dis(aw_n));
                nxt
            };

            let all_next = step_chain(self, &all_outs, enter_pre, enter_0);
            let zero = self.c0();
            let brk_step = step_chain(self, &brk_outs, zero, zero);

            let mut any_brk = brk_outs[0];
            for &bq in &brk_outs[1..] {
                any_brk = self.or(any_brk, bq);
            }
            let brk_empty = self.not(any_brk);
            for j in 0..n {
                self.nl.states[all_ids[j].0 as usize].next = all_next[j];
                let b_nxt = self.ite(any_brk, brk_step[j], all_next[j]);
                self.nl.states[brk_ids[j].0 as usize].next = self.gate_dis(b_nxt);
            }
            Ok(ConsequentOut { safety: None, liveness: Some((brk_empty, c2)) })
        }
    }

    /// Lowers inner-clock-switch `@(src) ant |-> / |=> @(c1) s_eventually [m:$] (@(c2) seq)`
    /// (or `strong(##[m:$] @(c2) seq)`) where `seq` is a single-clock sequence on `c2`,
    /// combining a witness-picked countdown/phase tracker on `c1` with a single-clock NFA on `c2`.
    pub(super) fn emit_s_eventually_inner_clock_switch_seq(
        &mut self,
        trigger: Trigger,
        c1: ClockSpec,
        c2: ClockSpec,
        min_ticks: u32,
        seq: &SeqExpr,
    ) -> Result<ConsequentOut, String> {
        if self.kind != PropKind::Assert {
            return Err(
                "`s_eventually` wrapping an inner-clock-switched sequence is only supported for assertions".into()
            );
        }
        if min_ticks > MAX_PROPERTY_SPAN {
            return Err(too_long());
        }
        let e_src = self.clock_edge(trigger.src_clk);
        let e_c1 = self.clock_edge(c1);
        let e_c2 = self.clock_edge(c2);
        let not_e_c1 = self.not(e_c1);
        let not_e_c2 = self.not(e_c2);
        let trig_at_src = self.and(trigger.pulse, e_src);
        let trig_at_src = self.gate_dis(trig_at_src);
        let m = min_ticks as usize;

        let pick = self.alloc_pick("pick");
        let (used_id, used) = self.alloc_ms_bit("picked", false);
        let fresh = self.not(used);
        let can_take = self.and(trig_at_src, fresh);
        let take = self.and(pick, can_take);
        self.nl.states[used_id.0 as usize].next = self.or(used, take);

        let (pre_id, pre) = self.alloc_ms_bit("ics_pre", true);
        let mut stage_ids = Vec::with_capacity(m);
        let mut stage_outs = Vec::with_capacity(m);
        for _ in 0..m {
            let (sid, sq) = self.alloc_ms_bit("ics_cnt", true);
            stage_ids.push(sid);
            stage_outs.push(sq);
        }
        let (phase_id, phase) = self.alloc_ms_bit("ics_phase", true);
        let (await_id, await_c2) = self.alloc_ms_bit("ics_await", true);

        let enter_pre = if trigger.overlapped { self.and(take, not_e_c1) } else { take };
        let enter_at_0 = if trigger.overlapped { self.and(take, e_c1) } else { self.c0() };
        let pre_hold = self.and(pre, not_e_c1);
        let pre_next = self.or(pre_hold, enter_pre);
        self.nl.states[pre_id.0 as usize].next = self.gate_dis(pre_next);

        let from_pre = self.and(pre, e_c1);
        let c1_tick0 = self.or(from_pre, enter_at_0);

        let hit_c1_m = if m == 0 {
            c1_tick0
        } else {
            let s0_hold = self.and(stage_outs[0], not_e_c1);
            let s0_next = self.or(s0_hold, c1_tick0);
            self.nl.states[stage_ids[0].0 as usize].next = self.gate_dis(s0_next);
            for k in 1..m {
                let adv = self.and(stage_outs[k - 1], e_c1);
                let hold = self.and(stage_outs[k], not_e_c1);
                let nxt = self.or(hold, adv);
                self.nl.states[stage_ids[k].0 as usize].next = self.gate_dis(nxt);
            }
            self.and(stage_outs[m - 1], e_c1)
        };

        let phase_c1_tick = self.and(phase, e_c1);
        let c1_tick_now = self.or(hit_c1_m, phase_c1_tick);
        let launch_raw = self.or(await_c2, c1_tick_now);
        let launch_c2 = self.and(launch_raw, e_c2);
        let launch_c2 = self.gate_dis(launch_c2);

        let (hit_c2, accepts_empty) = self.lower_single_clock_seq(seq, launch_c2, c2, false)?;
        let sat_now = if accepts_empty { self.or(hit_c2, launch_c2) } else { hit_c2 };
        let not_sat = self.not(sat_now);

        let phase_on = self.or(phase, hit_c1_m);
        let phase_next = self.and(phase_on, not_sat);
        self.nl.states[phase_id.0 as usize].next = self.gate_dis(phase_next);

        let await_hold = self.and(await_c2, not_e_c2);
        let await_arm = self.and(c1_tick_now, not_e_c2);
        let await_raw = self.or(await_hold, await_arm);
        let await_next = self.and(await_raw, not_sat);
        self.nl.states[await_id.0 as usize].next = self.gate_dis(await_next);

        let mut any_watch = self.or(pre, phase);
        any_watch = self.or(any_watch, await_c2);
        for &sq in &stage_outs {
            any_watch = self.or(any_watch, sq);
        }
        Ok(ConsequentOut { safety: None, liveness: Some((any_watch, c2)) })
    }

    /// Emits a `ConsequentDfa` on `c_dst` using `model_step: true` registers advancing on
    /// `e(c_dst)`, plus optional strong liveness tracking (including pre-`c_dst` wait!).
    pub(super) fn emit_dfa_on_clock(
        &mut self,
        dfa: &ConsequentDfa,
        trigger: Trigger,
        c_dst: ClockSpec,
        wants_strong: bool,
    ) -> ConsequentOut {
        let e_src = self.clock_edge(trigger.src_clk);
        let e_dst = self.clock_edge(c_dst);
        let not_e_dst = self.not(e_dst);
        let fire_dst = self.emit_handoff(trigger, c_dst);

        let (pos_leaves, neg_leaves) = prepare_leaves(self.nl, &dfa.leaf_tab, self.loc);
        let dummy = self.c0();
        let env = GuardLowerEnv { inject: dummy, nfa_states: &[], pos_leaves: &pos_leaves, neg_leaves: &neg_leaves };

        let mut dfa_ids = Vec::with_capacity(dfa.num_states);
        let mut dfa_outs = Vec::with_capacity(dfa.num_states);
        for _ in 0..dfa.num_states {
            let (sid, sq) = self.alloc_ms_bit("dfa", true);
            dfa_ids.push(sid);
            dfa_outs.push(sq);
        }

        let init_dead_v = emit_guard(self.nl, &dfa.pool, dfa.init_dead, &env, self.loc);
        let mut init_to_v = Vec::with_capacity(dfa.num_states);
        for d in 0..dfa.num_states {
            init_to_v.push(emit_guard(self.nl, &dfa.pool, dfa.init_to[d], &env, self.loc));
        }
        let mut state_dead_v = Vec::with_capacity(dfa.num_states);
        let mut state_to_v = Vec::with_capacity(dfa.num_states);
        for d in 0..dfa.num_states {
            state_dead_v.push(emit_guard(self.nl, &dfa.pool, dfa.state_dead[d], &env, self.loc));
            let mut row = Vec::with_capacity(dfa.num_states);
            for d2 in 0..dfa.num_states {
                row.push(emit_guard(self.nl, &dfa.pool, dfa.state_to[d][d2], &env, self.loc));
            }
            state_to_v.push(row);
        }

        let mut dfa_next_vals = Vec::with_capacity(dfa.num_states);
        for d2 in 0..dfa.num_states {
            let mut on_edge = self.and(fire_dst, init_to_v[d2]);
            for d in 0..dfa.num_states {
                if dfa.state_to[d][d2] != Guard::False {
                    let term = self.and(dfa_outs[d], state_to_v[d][d2]);
                    on_edge = self.or(on_edge, term);
                }
            }
            let nxt = self.ite(e_dst, on_edge, dfa_outs[d2]);
            let nxt = self.gate_dis(nxt);
            self.nl.states[dfa_ids[d2].0 as usize].next = nxt;
            dfa_next_vals.push(nxt);
        }

        let mut any_active = fire_dst;
        for &sq in &dfa_outs {
            let sq_e = self.and(sq, e_dst);
            any_active = self.or(any_active, sq_e);
        }
        any_active = self.gate_dis(any_active);

        let mut fail = self.and(fire_dst, init_dead_v);
        for d in 0..dfa.num_states {
            if dfa.state_dead[d] != Guard::False {
                let fd = self.and(dfa_outs[d], state_dead_v[d]);
                let fd_e = self.and(fd, e_dst);
                fail = self.or(fail, fd_e);
            }
        }
        fail = self.gate_dis(fail);
        let ok_expr = self.not(fail);
        let safety = if dfa.has_dead { Some((any_active, ok_expr)) } else { None };

        let can_stall_before_done = trigger.src_clk != c_dst || !trigger.overlapped || dfa.num_states > 0;
        let emit_strong = (dfa.strong || wants_strong) && can_stall_before_done;
        if !emit_strong {
            return ConsequentOut { safety: Some((any_active, ok_expr)), liveness: None };
        }

        let trig_at_src = self.and(trigger.pulse, e_src);
        let trig_at_src = self.gate_dis(trig_at_src);
        let mut init_stays = self.c0();
        for &iv in &init_to_v {
            init_stays = self.or(init_stays, iv);
        }

        let live_sig = if self.kind == PropKind::Assert {
            let pick = self.alloc_pick("pick");
            let (used_id, used) = self.alloc_ms_bit("picked", false);
            let fresh = self.not(used);
            let eligible = if trigger.overlapped {
                let need_wait = self.or(not_e_dst, init_stays);
                self.and(trig_at_src, need_wait)
            } else {
                trig_at_src
            };
            let can_take = self.and(eligible, fresh);
            let take = self.and(pick, can_take);
            self.nl.states[used_id.0 as usize].next = self.or(used, take);

            let (wpre_id, wpre) = self.alloc_ms_bit("w_pre", true);
            let enter_pre = if trigger.overlapped { self.and(take, not_e_dst) } else { take };
            let pre_hold = self.and(wpre, not_e_dst);
            let pre_next = self.or(pre_hold, enter_pre);
            self.nl.states[wpre_id.0 as usize].next = self.gate_dis(pre_next);

            let from_pre = self.and(wpre, e_dst);
            let sim_enter = if trigger.overlapped { self.and(take, e_dst) } else { self.c0() };
            let w_start = self.or(from_pre, sim_enter);

            let mut w_ids = Vec::with_capacity(dfa.num_states);
            let mut w_outs = Vec::with_capacity(dfa.num_states);
            for _ in 0..dfa.num_states {
                let (wid, wq) = self.alloc_ms_bit("w_dfa", true);
                w_ids.push(wid);
                w_outs.push(wq);
            }
            for d2 in 0..dfa.num_states {
                let mut on_edge = self.and(w_start, init_to_v[d2]);
                for d in 0..dfa.num_states {
                    if dfa.state_to[d][d2] != Guard::False {
                        let step = self.and(w_outs[d], state_to_v[d][d2]);
                        on_edge = self.or(on_edge, step);
                    }
                }
                let nxt = self.ite(e_dst, on_edge, w_outs[d2]);
                self.nl.states[w_ids[d2].0 as usize].next = self.gate_dis(nxt);
            }
            let mut any_w = wpre;
            for &wq in &w_outs {
                any_w = self.or(any_w, wq);
            }
            any_w
        } else {
            // Miyano-Hayashi breakpoint over `(pre, dfa[0..num_states])`:
            let (all_pre_id, all_pre) = self.alloc_ms_bit("mh_pre_all", true);
            let (brk_pre_id, brk_pre) = self.alloc_ms_bit("mh_pre_brk", true);
            let enter_pre = if trigger.overlapped { self.and(trig_at_src, not_e_dst) } else { trig_at_src };
            let all_pre_hold = self.and(all_pre, not_e_dst);
            let all_pre_raw = self.or(all_pre_hold, enter_pre);
            let all_pre_next = self.gate_dis(all_pre_raw);
            self.nl.states[all_pre_id.0 as usize].next = all_pre_next;

            let brk_pre_step = self.and(brk_pre, not_e_dst);
            let brk_pre_step = self.gate_dis(brk_pre_step);

            let mut brk_ids = Vec::with_capacity(dfa.num_states);
            let mut brk_outs = Vec::with_capacity(dfa.num_states);
            for _ in 0..dfa.num_states {
                let (bid, bq) = self.alloc_ms_bit("mh_dfa_brk", true);
                brk_ids.push(bid);
                brk_outs.push(bq);
            }
            let mut any_brk = brk_pre;
            for &bq in &brk_outs {
                any_brk = self.or(any_brk, bq);
            }
            let brk_empty = self.not(any_brk);

            let brk_pre_next = self.ite(any_brk, brk_pre_step, all_pre_next);
            self.nl.states[brk_pre_id.0 as usize].next = self.gate_dis(brk_pre_next);

            let brk_from_pre = self.and(brk_pre, e_dst);
            for d2 in 0..dfa.num_states {
                let mut stepped = self.and(brk_from_pre, init_to_v[d2]);
                for d in 0..dfa.num_states {
                    if dfa.state_to[d][d2] != Guard::False {
                        let s = self.and(brk_outs[d], state_to_v[d][d2]);
                        stepped = self.or(stepped, s);
                    }
                }
                let brk_step_d2 = self.ite(e_dst, stepped, brk_outs[d2]);
                let brk_step_d2 = self.gate_dis(brk_step_d2);
                let b_nxt = self.ite(any_brk, brk_step_d2, dfa_next_vals[d2]);
                self.nl.states[brk_ids[d2].0 as usize].next = self.gate_dis(b_nxt);
            }
            brk_empty
        };

        ConsequentOut { safety, liveness: Some((live_sig, c_dst)) }
    }

    /// Emits `b until c` / `b s_until c` / `b until_with c` / `b s_until_with c` on `c_dst`.
    pub(super) fn emit_until_on_clock(
        &mut self,
        trigger: Trigger,
        c_dst: ClockSpec,
        spec: UntilSpec,
    ) -> Result<ConsequentOut, String> {
        if self.kind == PropKind::Cover {
            return Err(if spec.hold_val.is_some() { "a cover of `until`" } else { "a cover of `s_eventually`" }.into());
        }
        let Some(hold) = spec.hold_val else {
            return self.emit_s_eventually_unbounded_same_clock(trigger, c_dst, 0, spec.rel_val);
        };
        let e_dst = self.clock_edge(c_dst);
        let fire_dst = self.emit_handoff(trigger, c_dst);
        let (pend_id, pend) = self.alloc_ms_bit("until", true);
        let pend_e = self.and(pend, e_dst);
        let active = self.or(fire_dst, pend_e);
        let active = self.gate_dis(active);
        let not_rel = self.not(spec.rel_val);
        let on_edge = self.and(active, not_rel);
        let nxt = self.ite(e_dst, on_edge, pend);
        self.nl.states[pend_id.0 as usize].next = self.gate_dis(nxt);
        let expr = if spec.overlapping { hold } else { self.or(hold, spec.rel_val) };
        let safety = Some((active, expr));
        let liveness = if spec.strong {
            self.emit_s_eventually_unbounded_same_clock(trigger, c_dst, 0, spec.rel_val)?.liveness
        } else {
            None
        };
        Ok(ConsequentOut { safety, liveness })
    }
}
