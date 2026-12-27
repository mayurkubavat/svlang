//! Comprehensive adversarial regression tests for Wave 1 Phase B (`sv-netlist`):
//! - `SVL-C4`: 4-state `disable iff (1'bx / 1'bz)` under `lower_dual_rail` never silences assertions.
//! - `MC-2`: async `disable iff` wires `AsyncReset` on SVA attempt states while keeping `_picked` sticky.
//! - `MC-4`: unified multiclock safety + `s_eventually` / liveness lowering (`|->` vs `|=>`,
//!   ranged `[m:$]` / `[m:n]`, weak `eventually [m:n]`, inner clock switch, 3-clock chain,
//!   multi-cycle `or` & `Delay`, `AnyEdge`, `iff`, `strong`, `proc_en`, multiclock `cover`).
//! - `MC-7`: clock flow across multiclock sequences into RHS `$rose`/`$past`, and same `ExprId`
//!   sampled under two distinct clocks.
//! - `MC-8`: `PropertyOutcome::Compiled { check, liveness: Some(_) }` for `s_until`,
//!   `s_eventually [m:n]`, and `strong(...)`.

use std::collections::HashMap;

use sv_netlist::{
    lower_dual_rail, lower_trees, CheckKind, ClockSpec, DualRailConfig, Edge, LowerConfig, NetOp, Netlist,
    PropertyOptions, PropertyOutcome, ValueKind,
};
use sv_syntax::parse_source;

fn lower_src(src: &str) -> Netlist {
    let tree = parse_source(src, "mc.sv", Default::default());
    lower_trees(&[tree], &[], &[], &LowerConfig::default()).unwrap_netlist()
}

/// Minimal fine-grained model-step 2-state simulator for `Netlist` supporting
/// `ValueKind::ClockEdge`, `State { model_step: true }`, `async_reset`, `Check`, and `Liveness`.
struct StepSim<'a> {
    nl: &'a Netlist,
    inputs: HashMap<String, u64>,
    undriven: HashMap<String, u64>,
    states: Vec<u64>,
    prev_vals: Vec<u64>,
    cur_vals: Vec<u64>,
    step_idx: usize,
    failed_asserts: Vec<(usize, String)>,
    hit_covers: Vec<(usize, String)>,
}

fn mask_w(w: u32) -> u64 {
    if w >= 64 {
        u64::MAX
    } else {
        (1u64 << w) - 1
    }
}

impl<'a> StepSim<'a> {
    fn new(nl: &'a Netlist) -> Self {
        let mut inputs = HashMap::new();
        for p in &nl.inputs {
            inputs.insert(p.name.clone(), 0);
        }
        let states: Vec<u64> = nl
            .states
            .iter()
            .map(|s| s.init.as_ref().map_or(0, |c| (c.bits_v().to_i128().unwrap_or(0) as u64) & mask_w(s.width)))
            .collect();
        let n = nl.values.len();
        Self {
            nl,
            inputs,
            undriven: HashMap::new(),
            states,
            prev_vals: vec![0; n],
            cur_vals: vec![0; n],
            step_idx: 0,
            failed_asserts: Vec::new(),
            hit_covers: Vec::new(),
        }
    }

    fn set(&mut self, name: &str, val: u64) {
        self.inputs.insert(name.to_string(), val);
    }

    fn set_undriven_matching(&mut self, needle: &str, val: u64) {
        for u in &self.nl.undriven {
            if u.signal.contains(needle) {
                self.undriven.insert(u.signal.clone(), val);
            }
        }
    }

    fn eval_comb(&self, edge_map: &HashMap<ClockSpec, bool>) -> Vec<u64> {
        let mut vals = vec![0u64; self.nl.values.len()];
        for (i, vn) in self.nl.values.iter().enumerate() {
            let m = mask_w(vn.width);
            vals[i] = match &vn.kind {
                ValueKind::Input(pi) => self.inputs.get(&self.nl.inputs[*pi].name).copied().unwrap_or(0) & m,
                ValueKind::Const(c) => (c.bits_v().to_i128().unwrap_or(0) as u64) & m,
                ValueKind::StateOut(sid) => self.states[sid.0 as usize] & m,
                ValueKind::Undriven(ui) => {
                    let u = &self.nl.undriven[*ui];
                    self.undriven.get(&u.signal).copied().unwrap_or(0) & m
                }
                ValueKind::ClockEdge(clk) => {
                    let base = edge_map.get(&ClockSpec::simple(clk.signal, clk.edge)).copied().unwrap_or(false);
                    let iff_ok = clk.iff.is_none_or(|id| (vals[id.0 as usize] & 1) != 0);
                    u64::from(base && iff_ok)
                }
                ValueKind::Sampled(_) | ValueKind::MemRead { .. } => 0,
                ValueKind::Op { op, args } => {
                    let a = |k: usize| vals[args[k].0 as usize];
                    match op {
                        NetOp::Add => a(0).wrapping_add(a(1)) & m,
                        NetOp::Sub => a(0).wrapping_sub(a(1)) & m,
                        NetOp::And => (a(0) & a(1)) & m,
                        NetOp::Or => (a(0) | a(1)) & m,
                        NetOp::Xor => (a(0) ^ a(1)) & m,
                        NetOp::Not => (!a(0)) & m,
                        NetOp::RedOr => u64::from(a(0) != 0),
                        NetOp::RedAnd => {
                            let aw = self.nl.value(args[0]).width;
                            u64::from((a(0) & mask_w(aw)) == mask_w(aw))
                        }
                        NetOp::LogNot => u64::from(a(0) == 0),
                        NetOp::LogAnd => u64::from(a(0) != 0 && a(1) != 0),
                        NetOp::LogOr => u64::from(a(0) != 0 || a(1) != 0),
                        NetOp::Eq => u64::from(a(0) == a(1)),
                        NetOp::Neq => u64::from(a(0) != a(1)),
                        NetOp::ULt => u64::from(a(0) < a(1)),
                        NetOp::ULe => u64::from(a(0) <= a(1)),
                        NetOp::Mux => {
                            if a(0) != 0 {
                                a(1) & m
                            } else {
                                a(2) & m
                            }
                        }
                        NetOp::Slice { hi, lo } => (a(0) >> lo) & mask_w(hi - lo + 1),
                        NetOp::ZeroExt { .. } | NetOp::CastFourState { .. } => a(0) & m,
                        other => panic!("unsupported NetOp in StepSim: {other:?}"),
                    }
                }
            };
        }
        vals
    }

    /// Executes one fine-grained model step with explicit rising/falling edges on named clocks.
    /// `edges` entries are `(clk_name, Edge)` (e.g. `("c1", Edge::Posedge)`).
    fn step(&mut self, edges: &[(&str, Edge)]) -> Vec<u64> {
        let mut edge_map: HashMap<ClockSpec, bool> = HashMap::new();
        for &(cname, edge) in edges {
            let vid = self.nl.inputs.iter().find(|p| p.name == cname).expect("clock input").value;
            edge_map.insert(ClockSpec::simple(vid, edge), true);
            edge_map.insert(ClockSpec::simple(vid, Edge::AnyEdge), true);
        }
        let vals = self.eval_comb(&edge_map);
        self.prev_vals = self.cur_vals.clone();
        self.cur_vals = vals.clone();

        for c in &self.nl.checks {
            let active = match c.clock {
                None => true,
                Some(clk) => {
                    let base = edge_map.get(&ClockSpec::simple(clk.signal, clk.edge)).copied().unwrap_or(false);
                    let iff_ok = clk.iff.is_none_or(|id| vals[id.0 as usize] != 0);
                    base && iff_ok
                }
            };
            if !active {
                continue;
            }
            let en = vals[c.enable.0 as usize] != 0;
            let ex = vals[c.expr.0 as usize] != 0;
            let lbl = c.label.clone().unwrap_or_default();
            match c.kind {
                CheckKind::Assert if en && !ex => self.failed_asserts.push((self.step_idx, lbl)),
                CheckKind::Cover if en && ex => self.hit_covers.push((self.step_idx, lbl)),
                _ => {}
            }
        }

        let live_vals: Vec<u64> = self.nl.liveness.iter().map(|l| vals[l.signal.0 as usize] & 1).collect();

        let mut next_states = self.states.clone();
        for st in &self.nl.states {
            let m = mask_w(st.width);
            let mut nxt = if st.model_step {
                vals[st.next.0 as usize] & m
            } else if let Some(clk) = st.clock {
                let base = edge_map.get(&ClockSpec::simple(clk.signal, clk.edge)).copied().unwrap_or(false);
                let iff_ok = clk.iff.is_none_or(|id| vals[id.0 as usize] != 0);
                if base && iff_ok {
                    vals[st.next.0 as usize] & m
                } else {
                    self.states[st.id.0 as usize] & m
                }
            } else {
                self.states[st.id.0 as usize] & m
            };
            if let Some(ar) = st.async_reset {
                let sig = vals[ar.signal.0 as usize] != 0;
                let on = if ar.active_high { sig } else { !sig };
                if on {
                    nxt = vals[ar.value.0 as usize] & m;
                }
            }
            next_states[st.id.0 as usize] = nxt;
        }
        self.states = next_states;
        self.step_idx += 1;
        live_vals
    }
}

#[test]
fn svl_c4_disable_iff_x_does_not_silence_assertions_under_dual_rail() {
    let src = "\
module m(input logic clk, rst, a, b, c);
  a_bnd: assert property (@(posedge clk) disable iff (rst) a |-> b);
  a_unt: assert property (@(posedge clk) disable iff (rst) a |-> b until c);
  a_alw: assert property (@(posedge clk) disable iff (rst) a |-> always (b |-> ##1 c));
endmodule
";
    let mut nl = lower_src(src);
    let out = nl.compile_properties(&PropertyOptions::default());
    assert!(out.iter().all(|o| matches!(o, PropertyOutcome::Compiled { .. })), "{out:?}");

    let dr = lower_dual_rail(&nl, &DualRailConfig::default());
    let mut sim = StepSim::new(&dr);
    // Drive `rst = 1'bx` (`rst$v = 0, rst$u = 1`), `a = 1`, `b = 0`, `c = 0`:
    // `SVL-C4`: `1'bx` MUST NOT disable `a_bnd` or `a_unt`!
    sim.set("rst$v", 0);
    sim.set("rst$u", 1);
    sim.set("a$v", 1);
    sim.set("a$u", 0);
    sim.set("b$v", 0);
    sim.set("b$u", 0);
    sim.set("c$v", 0);
    sim.set("c$u", 0);
    sim.step(&[("clk$v", Edge::Posedge)]);
    let failed_labels: Vec<&str> = sim.failed_asserts.iter().map(|(_, l)| l.as_str()).collect();
    assert!(failed_labels.contains(&"m.a_bnd"), "1'bx must not disable bounded assert: {failed_labels:?}");
    assert!(failed_labels.contains(&"m.a_unt"), "1'bx must not disable until assert: {failed_labels:?}");

    // Drive `rst = 1'bz` (`rst$v = 1, rst$u = 1`): STILL must NOT disable!
    sim.failed_asserts.clear();
    sim.set("rst$v", 1);
    sim.set("rst$u", 1);
    sim.step(&[("clk$v", Edge::Posedge)]);
    let failed_z: Vec<&str> = sim.failed_asserts.iter().map(|(_, l)| l.as_str()).collect();
    assert!(failed_z.contains(&"m.a_bnd"), "1'bz must not disable bounded assert: {failed_z:?}");

    // Drive known `rst = 1'b1` (`rst$v = 1, rst$u = 0`): MUST disable!
    sim.failed_asserts.clear();
    sim.set("rst$v", 1);
    sim.set("rst$u", 0);
    sim.step(&[("clk$v", Edge::Posedge)]);
    assert!(sim.failed_asserts.is_empty(), "known 1'b1 must disable: {:?}", sim.failed_asserts);
}

#[test]
fn mc2_async_disable_iff_aborts_between_clk2_edges_and_keeps_picked_sticky() {
    let src = "\
module m(input logic c1, c2, rst, req, gnt);
  p_safe: assert property (@(posedge c1) disable iff (rst) req |-> @(posedge c2) gnt);
  p_live: assert property (@(posedge c1) disable iff (rst) req |-> @(posedge c2) s_eventually gnt);
endmodule
";
    let mut nl = lower_src(src);
    let out = nl.compile_properties(&PropertyOptions::default());
    assert!(matches!(out[0], PropertyOutcome::Compiled { check: _, liveness: None }), "{out:?}");
    assert!(matches!(out[1], PropertyOutcome::Liveness { .. }), "{out:?}");

    // Verify `async_reset` is wired on handoff & watch states, while `_picked` has `async_reset: None`!
    let picked = nl.states.iter().find(|s| s.name.contains("_picked")).expect("picked state");
    assert!(picked.async_reset.is_none(), "_picked must remain sticky across disable iff");
    let watch = nl.states.iter().find(|s| s.name.contains("_watch")).expect("watch state");
    assert!(watch.async_reset.is_some(), "_watch must have async_reset");
    let handoff = nl.states.iter().find(|s| s.name.contains("_handoff")).expect("handoff state");
    assert!(handoff.async_reset.is_some(), "_handoff must have async_reset");

    let mut sim = StepSim::new(&nl);
    sim.set_undriven_matching("_pick", 1);
    // Step 0: `c1` fires with `req = 1`, `c2` silent -> arms handoff and watch.
    sim.set("rst", 0);
    sim.set("req", 1);
    sim.set("gnt", 0);
    sim.step(&[("c1", Edge::Posedge)]);
    // Step 1: idle step (NEITHER `c1` NOR `c2` fires), `rst` pulses high asynchronously!
    sim.set("rst", 1);
    sim.set("req", 0);
    let live_on_rst = sim.step(&[]);
    assert_eq!(live_on_rst[0], 1); // watch was 1 before rst cleared it on this step
                                   // Step 2: `rst` back to 0, `c2` fires with `gnt = 0`: pending attempt was aborted, so NO failure and watch == 0!
    sim.set("rst", 0);
    sim.set("gnt", 0);
    let live_after = sim.step(&[("c2", Edge::Posedge)]);
    assert!(sim.failed_asserts.is_empty(), "async rst between edges must abort handoff: {:?}", sim.failed_asserts);
    assert_eq!(live_after[0], 0, "async rst between edges must clear watch");
}

#[test]
fn mc4_overlapped_vs_nonoverlapped_handoff_and_multiclock_safety_consequents() {
    let src = "\
module m(input logic c1, c2, c3, a, b, x, y, z);
  p_ov:    assert property (@(posedge c1) a |-> @(posedge c2) b);
  p_nov:   assert property (@(posedge c1) a |=> @(posedge c2) b);
  p_or:    assert property (@(posedge c1) a |-> @(posedge c2) (x or (##1 y)));
  p_del:   assert property (@(posedge c1) a |-> @(posedge c2) ((x ##1 y) ##1 z));
  p_chain: assert property (@(posedge c1) a |-> @(posedge c2) (b |-> @(posedge c3) z));
endmodule
";
    let mut nl = lower_src(src);
    let out = nl.compile_properties(&PropertyOptions::default());
    assert!(out.iter().all(|o| matches!(o, PropertyOutcome::Compiled { .. })), "{out:?}");

    // 1. Simultaneous `c1` & `c2` edge: `|->` checks `b` NOW; `|=>` defers to NEXT `c2` edge!
    {
        let mut sim = StepSim::new(&nl);
        sim.set("a", 1);
        sim.set("b", 0);
        sim.set("x", 1);
        sim.set("y", 1);
        sim.set("z", 1);
        sim.step(&[("c1", Edge::Posedge), ("c2", Edge::Posedge)]);
        assert!(sim.failed_asserts.iter().any(|(t, l)| *t == 0 && l == "m.p_ov"), "{:?}", sim.failed_asserts);
        assert!(
            !sim.failed_asserts.iter().any(|(_, l)| l == "m.p_nov"),
            "|=> must NOT fire on simultaneous c1&c2 edge: {:?}",
            sim.failed_asserts
        );
        // Next `c2` edge with `b = 1` satisfies `p_nov`!
        sim.set("a", 0);
        sim.set("b", 1);
        sim.step(&[("c2", Edge::Posedge)]);
        assert!(!sim.failed_asserts.iter().any(|(_, l)| l == "m.p_nov"), "{:?}", sim.failed_asserts);
    }

    // 2. Multi-cycle `Or` (`x or (##1 y)`): `x=0` at c2#0, `y=1` at c2#1 passes; `y=0` at c2#1 fails!
    {
        let mut sim = StepSim::new(&nl);
        sim.set("a", 1);
        sim.set("b", 1);
        sim.set("x", 0);
        sim.set("y", 0);
        sim.set("z", 1);
        sim.step(&[("c1", Edge::Posedge)]);
        sim.set("a", 0);
        sim.step(&[("c2", Edge::Posedge)]); // c2#0: x=0 -> waits for y at c2#1
        assert!(!sim.failed_asserts.iter().any(|(_, l)| l == "m.p_or"), "{:?}", sim.failed_asserts);
        sim.set("y", 0);
        sim.step(&[("c2", Edge::Posedge)]); // c2#1: y=0 -> p_or fails!
        assert!(sim.failed_asserts.iter().any(|(_, l)| l == "m.p_or"), "p_or must fail: {:?}", sim.failed_asserts);
    }

    // 3. Multi-cycle `Delay` (`(x ##1 y) ##1 z`): fails on c2#2 when `z == 0`!
    {
        let mut sim = StepSim::new(&nl);
        sim.set("a", 1);
        sim.set("b", 1);
        sim.set("x", 1);
        sim.set("y", 0);
        sim.set("z", 1);
        sim.step(&[("c1", Edge::Posedge)]);
        sim.set("a", 0);
        sim.step(&[("c2", Edge::Posedge)]); // c2#0: x=1
        sim.set("x", 0);
        sim.set("y", 1);
        sim.step(&[("c2", Edge::Posedge)]); // c2#1: y=1
        sim.set("y", 0);
        sim.set("z", 0);
        sim.step(&[("c2", Edge::Posedge)]); // c2#2: z=0 -> p_del fails!
        assert!(sim.failed_asserts.iter().any(|(_, l)| l == "m.p_del"), "p_del must fail: {:?}", sim.failed_asserts);
    }

    // 4. Nested 3-clock chain `c1 -> c2 -> c3`: fails on `c3` when `a` at c1, `b` at c2, `z=0` at c3!
    {
        let mut sim = StepSim::new(&nl);
        sim.set("a", 1);
        sim.set("b", 1);
        sim.set("x", 1);
        sim.set("y", 1);
        sim.set("z", 1);
        sim.step(&[("c1", Edge::Posedge)]);
        sim.set("a", 0);
        sim.step(&[("c2", Edge::Posedge)]); // b=1 arms c2->c3
        assert!(!sim.failed_asserts.iter().any(|(_, l)| l == "m.p_chain"));
        sim.set("z", 0);
        sim.step(&[("c3", Edge::Posedge)]); // z=0 -> p_chain fails!
        assert!(sim.failed_asserts.iter().any(|(_, l)| l == "m.p_chain"), "{:?}", sim.failed_asserts);
    }
}

#[test]
fn mc4_s_eventually_ranged_inner_switch_miyano_hayashi_and_mc8_outcomes() {
    let src = "\
module m(input logic c1, c2, req, gnt, hold);
  p_ev2:   assert property (@(posedge c1) req |-> @(posedge c2) s_eventually [2:$] gnt);
  p_ev13:  assert property (@(posedge c1) req |-> @(posedge c2) s_eventually [1:3] gnt);
  p_wev13: assert property (@(posedge c1) req |-> @(posedge c2) eventually [1:3] gnt);
  p_inner: assert property (@(posedge c1) req |-> s_eventually [2:$] (@(posedge c2) gnt));
  p_sunt:  assert property (@(posedge c1) req |-> @(posedge c2) hold s_until gnt);
  a_mh:    assume property (@(posedge c1) req |-> @(posedge c2) s_eventually gnt);
endmodule
";
    let mut nl = lower_src(src);
    let out = nl.compile_properties(&PropertyOptions::default());

    // `MC-8`: check exact `PropertyOutcome::Compiled { check, liveness }` reporting!
    assert!(matches!(out[0], PropertyOutcome::Liveness { .. }), "p_ev2: {out:?}");
    assert!(
        matches!(out[1], PropertyOutcome::Compiled { check: _, liveness: Some(_) }),
        "s_eventually [1:3] must report BOTH check and liveness: {out:?}"
    );
    assert!(
        matches!(out[2], PropertyOutcome::Compiled { check: _, liveness: None }),
        "weak eventually [1:3] must report safety check only: {out:?}"
    );
    assert!(matches!(out[3], PropertyOutcome::Liveness { .. }), "p_inner: {out:?}");
    assert!(
        matches!(out[4], PropertyOutcome::Compiled { check: _, liveness: Some(_) }),
        "s_until must report BOTH check and liveness: {out:?}"
    );
    assert!(matches!(out[5], PropertyOutcome::Liveness { .. }), "a_mh: {out:?}");

    // Test `p_inner` (`@(c1) req |-> s_eventually [2:$] (@(c2) gnt)`):
    // `c2` ticks twice between `c1` ticks with `gnt = 1`, while at `c1` ticks 0, 1, 2 `c2` ticks with `gnt = 0`:
    // `m = 2` MUST be counted on `c1` (NOT `c2`), and unaligned `c2` ticks MUST NOT satisfy `p_inner`!
    let inner_live_idx = nl.property_liveness[3].expect("p_inner liveness");
    let mh_live_idx = nl.property_liveness[5].expect("a_mh liveness");
    let ev2_live_idx = nl.property_liveness[0].expect("p_ev2 liveness");

    let mut sim = StepSim::new(&nl);
    sim.set_undriven_matching("_pick", 1);
    sim.set("hold", 1);
    // Step 0: c1#0 & c2 simultaneous (`req=1, gnt=0`) -> starts all monitors.
    sim.set("req", 1);
    sim.set("gnt", 0);
    sim.step(&[("c1", Edge::Posedge), ("c2", Edge::Posedge)]);
    // Step 1: c2 ONLY (`gnt=1`) — unaligned to c1!
    sim.set("req", 0);
    sim.set("gnt", 1);
    let lv1 = sim.step(&[("c2", Edge::Posedge)]);
    assert_eq!(lv1[inner_live_idx], 1, "unaligned c2 tick before c1#2 must NOT clear p_inner");
    // Step 2: c1#1 & c2 simultaneous (`gnt=1`) -> c1#1 < 2, must NOT clear p_inner!
    // Meanwhile `p_ev2` is at c2#2 (`gnt=1`) -> clears `p_ev2`!
    let lv2 = sim.step(&[("c1", Edge::Posedge), ("c2", Edge::Posedge)]);
    assert_eq!(lv2[inner_live_idx], 1, "c1#1 is < 2, must NOT clear p_inner");
    // Step 3: c1#2 & c2 simultaneous (`gnt=0`) -> reaches c1#2, still not satisfied.
    sim.set("gnt", 0);
    let lv3 = sim.step(&[("c1", Edge::Posedge), ("c2", Edge::Posedge)]);
    assert_eq!(lv3[ev2_live_idx], 0, "p_ev2 should have cleared at c2#2");
    assert_eq!(lv3[inner_live_idx], 1, "p_inner still waiting for gnt=1 at aligned c2");
    // Step 4: c1#3 & c2 simultaneous (`gnt=1`) -> clears p_inner!
    sim.set("gnt", 1);
    sim.step(&[("c1", Edge::Posedge), ("c2", Edge::Posedge)]);
    let lv5 = sim.step(&[]);
    assert_eq!(lv5[inner_live_idx], 0, "p_inner must clear after c1#3 with aligned c2 gnt=1");

    // Verify Miyano-Hayashi `a_mh` under continuous `req == 1` on every `c1` tick:
    // even when `req` stays `1` permanently, periodic `gnt == 1` on `c2` MUST witness `fair == 1`!
    let mut sim_mh = StepSim::new(&nl);
    sim_mh.set("req", 1);
    sim_mh.set("hold", 1);
    let mut fair_witnesses = 0;
    for cycle in 0..8 {
        sim_mh.set("gnt", 0);
        let lva = sim_mh.step(&[("c1", Edge::Posedge)]);
        fair_witnesses += usize::from(lva[mh_live_idx] == 1);
        sim_mh.set("gnt", u64::from(cycle % 2 == 1));
        let lvb = sim_mh.step(&[("c2", Edge::Posedge)]);
        fair_witnesses += usize::from(lvb[mh_live_idx] == 1);
    }
    assert!(fair_witnesses >= 3, "Miyano-Hayashi assume must witness fair==1 repeatedly under continuous req=1");
}

#[test]
fn mc4_anyedge_iff_strong_proc_en_and_multiclock_cover() {
    let src = "\
module m(input logic c1, c2, en1, en2, proc_en, a, b, c);
  p_any: assert property (@(edge c1) a |-> @(posedge c2) b);
  p_iff: assert property (@(posedge c1 iff en1) a |-> @(posedge c2 iff en2) b);
  p_str: assert property (@(posedge c1) a |-> @(posedge c2) strong(b ##1 c));
  c_seq: cover property (@(posedge c1) a ##1 @(posedge c2) b);
  c_imp: cover property (@(posedge c1) a |-> @(posedge c2) b);
  always @(posedge c1) begin
    if (proc_en) p_proc: assert property (@(posedge c1) a |-> @(posedge c2) b);
  end
endmodule
";
    let mut nl = lower_src(src);
    let mut opts = PropertyOptions::default();
    opts.precondition_covers = true;
    let out = nl.compile_properties(&opts);
    assert!(matches!(out[0], PropertyOutcome::Compiled { .. }), "p_any: {out:?}");
    assert!(matches!(out[1], PropertyOutcome::Compiled { .. }), "p_iff: {out:?}");
    assert!(
        matches!(out[2], PropertyOutcome::Compiled { check: _, liveness: Some(_) }),
        "p_str must have check + liveness: {out:?}"
    );
    assert!(matches!(out[3], PropertyOutcome::Compiled { .. }), "c_seq: {out:?}");
    assert!(matches!(out[4], PropertyOutcome::Compiled { .. }), "c_imp: {out:?}");
    assert!(matches!(out[5], PropertyOutcome::Compiled { .. }), "p_proc: {out:?}");

    let labels: Vec<&str> = nl.checks.iter().filter_map(|c| c.label.as_deref()).collect();
    assert!(labels.contains(&"m.p_any:precondition"), "missing precondition cover: {labels:?}");

    let mut sim = StepSim::new(&nl);
    // 1. Trigger `p_any` on `negedge c1` with `a = 1`, `en1 = 0`, `proc_en = 0`:
    //    ONLY `p_any` should arm; `p_iff` (`en1=0`) and `p_proc` (`proc_en=0`) must NOT arm!
    sim.set("en1", 0);
    sim.set("en2", 1);
    sim.set("proc_en", 0);
    sim.set("a", 1);
    sim.set("b", 0);
    sim.set("c", 1);
    sim.step(&[("c1", Edge::Negedge)]);
    sim.set("a", 0);
    sim.step(&[("c2", Edge::Posedge)]);
    assert!(sim.failed_asserts.iter().any(|(_, l)| l == "m.p_any"), "p_any must trigger on negedge c1");
    assert!(!sim.failed_asserts.iter().any(|(_, l)| l == "m.p_iff"), "p_iff must not trigger when en1=0");
    assert!(!sim.failed_asserts.iter().any(|(_, l)| l == "m.p_proc"), "p_proc must not trigger when proc_en=0");

    // 2. `p_iff`: `en1=1, a=1` on `posedge c1`, then `en2=0, b=0` on `posedge c2` (gated off -> wait!),
    //    then `en2=1, b=1` on next `posedge c2` -> passes!
    sim.failed_asserts.clear();
    sim.set("en1", 1);
    sim.set("en2", 0);
    sim.set("proc_en", 0);
    sim.set("a", 1);
    sim.set("b", 1);
    sim.step(&[("c1", Edge::Posedge)]);
    sim.set("a", 0);
    sim.set("b", 0);
    sim.step(&[("c2", Edge::Posedge)]); // en2=0: p_iff waits, p_any fails because b=0
    assert!(!sim.failed_asserts.iter().any(|(_, l)| l == "m.p_iff"), "p_iff must wait when en2=0");
    sim.set("en2", 1);
    sim.set("b", 1);
    sim.step(&[("c2", Edge::Posedge)]); // en2=1, b=1: p_iff satisfied!
    assert!(!sim.failed_asserts.iter().any(|(_, l)| l == "m.p_iff"), "p_iff must pass when en2=1 & b=1");

    // Trigger `c_seq` and `c_imp` cleanly (`a=1` on `posedge c1`, then `b=1` on the very next `posedge c2`).
    sim.hit_covers.clear();
    sim.set("a", 1);
    sim.set("b", 0);
    sim.step(&[("c1", Edge::Posedge)]);
    sim.set("a", 0);
    sim.set("b", 1);
    sim.step(&[("c2", Edge::Posedge)]);
    assert!(sim.hit_covers.iter().any(|(_, l)| l == "m.c_seq"), "c_seq should hit: {:?}", sim.hit_covers);
    assert!(sim.hit_covers.iter().any(|(_, l)| l == "m.c_imp"), "c_imp should hit: {:?}", sim.hit_covers);

    // 3. `p_proc`: with `proc_en = 1` on `posedge c1` and `b = 0` on `posedge c2`, `p_proc` MUST fail!
    sim.failed_asserts.clear();
    sim.set("proc_en", 1);
    sim.set("a", 1);
    sim.set("b", 0);
    sim.step(&[("c1", Edge::Posedge)]);
    sim.set("a", 0);
    sim.step(&[("c2", Edge::Posedge)]);
    assert!(sim.failed_asserts.iter().any(|(_, l)| l == "m.p_proc"), "p_proc must fail when proc_en=1");
}

#[test]
fn mc7_clock_flow_samples_rhs_rose_past_on_trailing_clock_and_separates_shared_expr_clocks() {
    // 1. RHS `$rose(sig)` after `a ##1 @(posedge c2) b |-> $rose(sig)` must sample on `c2`, NOT `c1`!
    let src = "\
module m(input logic c1, c2, a, b, sig);
  p_flow: assert property (@(posedge c1) (a ##1 @(posedge c2) b) |-> $rose(sig));
endmodule
";
    let nl = lower_src(src);
    let c2_val = nl.inputs.iter().find(|p| p.name == "c2").expect("c2 input").value;
    let rose_nodes: Vec<_> = nl.sampled.iter().filter(|s| s.kind == sv_semantic::SampledKind::Rose).collect();
    assert_eq!(rose_nodes.len(), 1, "expected 1 $rose node: {:?}", nl.sampled);
    assert_eq!(
        rose_nodes[0].clock,
        Some(ClockSpec::simple(c2_val, Edge::Posedge)),
        "MC-7: RHS $rose(sig) must inherit trailing clock c2, got {:?}",
        rose_nodes[0].clock
    );

    // 2. Two occurrences of the same sequence/expression (`$past(sig)`) under `c1` vs `c2`
    //    must produce DISTINCT `SampledNode`s clocked on `c1` and `c2` respectively!
    let src2 = "\
module m2(input logic c1, c2, a, sig);
  sequence s_prev; $past(sig); endsequence
  p_two: assert property (@(posedge c1) (a ##0 s_prev) |-> @(posedge c2) s_prev);
endmodule
";
    let mut nl2 = lower_src(src2);
    let out2 = nl2.compile_properties(&PropertyOptions::default());
    assert!(matches!(out2[0], PropertyOutcome::Compiled { .. }), "{out2:?}");
    let c1_v = nl2.inputs.iter().find(|p| p.name == "c1").expect("c1").value;
    let c2_v = nl2.inputs.iter().find(|p| p.name == "c2").expect("c2").value;
    let past_clocks: Vec<Option<ClockSpec>> =
        nl2.sampled.iter().filter(|s| s.kind == sv_semantic::SampledKind::Past).map(|s| s.clock).collect();
    assert!(
        past_clocks.contains(&Some(ClockSpec::simple(c1_v, Edge::Posedge)))
            && past_clocks.contains(&Some(ClockSpec::simple(c2_v, Edge::Posedge))),
        "MC-7: $past(sig) under c1 and c2 must get distinct clocks and survive compile+toposort, got {past_clocks:?}"
    );
}

#[test]
fn review_r2_must_fix_2_strong_temporal_wrapping_weak_unbounded_seq_fails_closed() {
    // Bounded `s_eventually [1:2] weak(a ##[1:$] b)` and unbounded `s_eventually [1:$] weak(a ##[1:$] b)`
    // MUST both fail closed instead of silently coercing `weak(...)` to strong.
    let src = "\
module m(input logic c1, c2, req, a, b);
  p_bad_bnd: assert property (@(posedge c1) req |-> @(posedge c2) s_eventually [1:2] weak(a ##[1:$] b));
  p_bad_unb: assert property (@(posedge c1) req |-> @(posedge c2) s_eventually [1:$] weak(a ##[1:$] b));
endmodule
";
    let mut nl = lower_src(src);
    let out = nl.compile_properties(&PropertyOptions::default());
    assert_eq!(out.len(), 2);
    match &out[0] {
        PropertyOutcome::Unsupported(msg) => {
            assert!(
                msg.contains("strong bounded s_eventually wrapping a non-boolean weak property"),
                "expected fail-closed diagnostic for bounded s_eventually wrapping weak seq, got: {msg}"
            );
        }
        other => panic!("expected PropertyOutcome::Unsupported, got {other:?}"),
    }
    match &out[1] {
        PropertyOutcome::Unsupported(msg) => {
            assert!(
                msg.contains("weak sequence with unbounded wait"),
                "expected fail-closed diagnostic for unbounded s_eventually wrapping weak unbounded seq, got: {msg}"
            );
        }
        other => panic!("expected PropertyOutcome::Unsupported, got {other:?}"),
    }

    // `s_nexttime [2] weak(a ##[1:$] b)` now routes through shift + reach-liveness and compiles
    // soundly: stalled `c2` before tick 2 fails liveness, reaching tick 2 with `a=1, b=0` forever
    // clears liveness and passes safety, and `a=0` at tick 2 fails safety.
    let src_snext = "\
module m_sn(input logic c1, c2, req, a, b);
  p_sn: assert property (@(posedge c1) req |-> @(posedge c2) s_nexttime [2] weak(a ##[1:$] b));
endmodule
";
    let mut nl_sn = lower_src(src_snext);
    let out_sn = nl_sn.compile_properties(&PropertyOptions::default());
    assert!(
        matches!(out_sn[0], PropertyOutcome::Compiled { liveness: Some(_), .. }),
        "s_nexttime [2] weak(a ##[1:$] b) must compile with safety + reach-liveness: {out_sn:?}"
    );
    let mut sim = StepSim::new(&nl_sn);
    sim.set_undriven_matching("pick", 1);
    sim.set("req", 1);
    sim.set("a", 1);
    sim.set("b", 0);
    sim.step(&[("c1", Edge::Posedge)]);
    sim.set_undriven_matching("pick", 0);
    sim.set("req", 0);
    // Stall `c2` -> liveness stays 1.
    assert_eq!(sim.step(&[])[0], 1, "stalled c2 must keep s_nexttime [2] liveness=1");
    // Tick 0, 1, 2 of `c2` with `a=1, b=0`: safety passes and liveness clears after tick 2!
    assert_eq!(sim.step(&[("c2", Edge::Posedge)])[0], 1, "c2 tick 0");
    assert_eq!(sim.step(&[("c2", Edge::Posedge)])[0], 1, "c2 tick 1");
    assert_eq!(sim.step(&[("c2", Edge::Posedge)])[0], 1, "c2 tick 2 clearing");
    assert_eq!(sim.step(&[])[0], 0, "after tick 2, s_nexttime [2] reach-liveness must clear even with b=0");
    assert!(sim.failed_asserts.is_empty(), "weak(a ##[1:$] b) must not fail when a=1, b=0");
    // New attempt where `a=0` at tick 2 -> safety MUST fail!
    sim.set("req", 1);
    sim.set("a", 0);
    sim.step(&[("c1", Edge::Posedge), ("c2", Edge::Posedge)]);
    sim.set("req", 0);
    sim.step(&[("c2", Edge::Posedge)]);
    assert!(sim.failed_asserts.is_empty(), "not tick 2 yet");
    sim.step(&[("c2", Edge::Posedge)]);
    assert_eq!(sim.failed_asserts.len(), 1, "a=0 at tick 2 must fail safety");
}

#[test]
fn review_r2_must_fix_3_bounded_multiclock_s_always_emits_liveness_when_outer_clock_stalls() {
    let src = "\
module m(input logic c1, c2, req, b);
  p_salw: assert property (@(posedge c1) req |-> s_always [1:3] (@(posedge c2) b));
endmodule
";
    let mut nl = lower_src(src);
    let out = nl.compile_properties(&PropertyOptions::default());
    assert!(
        matches!(out[0], PropertyOutcome::Compiled { liveness: Some(_), .. }),
        "s_always [1:3] (@(posedge c2) b) must emit BOTH safety check and liveness obligation: {out:?}"
    );
    let mut sim = StepSim::new(&nl);
    sim.set_undriven_matching("pick", 1);
    sim.set("req", 1);
    sim.set("b", 1);
    // Step 0: `c1` fires with `req = 1`, picking this attempt.
    sim.step(&[("c1", Edge::Posedge)]);
    sim.set_undriven_matching("pick", 0);
    sim.set("req", 0);
    // Stall `c1` completely while ticking `c2` with `b = 1`: safety holds, but `s_always [1:3]`
    // liveness MUST stay `1` because `c1` has not reached tick 3!
    for step in 0..5 {
        let live = sim.step(&[("c2", Edge::Posedge)]);
        assert!(sim.failed_asserts.is_empty(), "step {step}: safety should pass with b=1");
        assert_eq!(live[0], 1, "step {step}: stalled c1 must keep s_always [1:3] liveness=1");
    }
    // Now tick `c1` 3 times (ticks 1, 2, 3): after tick 3 of `c1`, liveness MUST clear to `0`!
    assert_eq!(sim.step(&[("c1", Edge::Posedge)])[0], 1, "tick 1 of c1: s_always [1:3] still waiting");
    assert_eq!(sim.step(&[("c1", Edge::Posedge)])[0], 1, "tick 2 of c1: s_always [1:3] still waiting");
    assert_eq!(sim.step(&[("c1", Edge::Posedge)])[0], 1, "tick 3 of c1: clearing on this tick");
    assert_eq!(sim.step(&[])[0], 0, "after tick 3 of c1, s_always [1:3] liveness must clear to 0");
}

#[test]
fn review_r2_must_fix_4_empty_matching_antecedent_on_nonoverlapped_implication() {
    let src = "\
module m(input logic c1, c2, rst, a, b);
  p_emp: assert property (@(posedge c1) disable iff (rst) a[*0:1] |=> @(posedge c2) b);
endmodule
";
    let mut nl = lower_src(src);
    let mut opts = PropertyOptions::default();
    opts.skip_cycles = 1;
    let out = nl.compile_properties(&opts);
    assert!(matches!(out[0], PropertyOutcome::Compiled { .. }), "{out:?}");

    let mut sim = StepSim::new(&nl);
    // Tick 0 of `c1` (`skip_cycles = 1` warmup): simultaneous `c1`+`c2` with `a=0, b=0` must NOT fail!
    sim.set("rst", 0);
    sim.set("a", 0);
    sim.set("b", 0);
    sim.step(&[("c1", Edge::Posedge), ("c2", Edge::Posedge)]);
    assert!(sim.failed_asserts.is_empty(), "empty-match arm must respect skip_cycles warmup: {:?}", sim.failed_asserts);

    // Tick 1 of `c1` with `rst = 1`: `disable iff` must gate off the empty-match arm too!
    sim.set("rst", 1);
    sim.step(&[("c1", Edge::Posedge), ("c2", Edge::Posedge)]);
    assert!(sim.failed_asserts.is_empty(), "empty-match arm must respect disable iff: {:?}", sim.failed_asserts);

    // Tick 2 of `c1` simultaneous with `c2`, `rst=0, a=0, b=0`:
    // `a[*0]` (empty match) on `|=>` starts `b` ALIGNED (`overlapped: true`) on THAT exact tick -> FAILS!
    sim.set("rst", 0);
    sim.set("a", 0);
    sim.set("b", 0);
    sim.step(&[("c1", Edge::Posedge), ("c2", Edge::Posedge)]);
    assert_eq!(sim.failed_asserts.len(), 1, "a[*0] |=> @(c2) b must fail immediately on simultaneous c1+c2");

    // Tick 3 of `c1` simultaneous with `c2`, `a=1, b=1`:
    // - empty-match arm (`overlapped: true`) checks `b=1` now -> passes!
    // - non-empty `a=1` arm (`overlapped: false`) defers strictly to the NEXT `c2` tick!
    sim.failed_asserts.clear();
    sim.set("a", 1);
    sim.set("b", 1);
    sim.step(&[("c1", Edge::Posedge), ("c2", Edge::Posedge)]);
    assert!(sim.failed_asserts.is_empty(), "tick 3 should pass empty-match arm with b=1");
    // Next `c2` tick alone with `b=0`: non-empty `a=1` arm MUST fail here!
    sim.set("a", 0);
    sim.set("b", 0);
    sim.step(&[("c2", Edge::Posedge)]);
    assert_eq!(sim.failed_asserts.len(), 1, "non-empty a[*1] |=> @(c2) b must fail on next c2 tick");
}

#[test]
fn review_r2_must_fix_5_antecedent_delay_empty_lhs_and_leading_delay_gating() {
    // Bug A: `lhs: Some(l)` with `l_emp == true` and `range.min > 0` must fail closed (never drop empty match).
    let src_a = "\
module ma(input logic c1, c2, a, b, c, d);
  p_a: assert property (@(posedge c1) (a[*0:1] ##1 (b ##1 @(posedge c2) c)) |-> d);
endmodule
";
    let mut nl_a = lower_src(src_a);
    let out_a = nl_a.compile_properties(&PropertyOptions::default());
    assert!(
        matches!(&out_a[0], PropertyOutcome::Unsupported(msg) if msg.contains("empty-matching LHS")),
        "Bug A: empty-matching LHS in multiclock Delay must fail closed, got {out_a:?}"
    );

    // Bug B: `lhs: None` (`##[0:1] (@(posedge c2) a)`) at root must gate `in_pulse` by
    // `e(in_clk)`, `warm_gate`, and `!disable_iff` before shifting (and on `d == 0`).
    let src_b = "\
module mb(input logic c1, c2, rst, a, b);
  p_b: assert property (@(posedge c1) disable iff (rst) (##[0:1] (@(posedge c2) a)) |-> b);
endmodule
";
    let mut nl_b = lower_src(src_b);
    let mut opts_b = PropertyOptions::default();
    opts_b.skip_cycles = 2;
    let out_b = nl_b.compile_properties(&opts_b);
    assert!(matches!(out_b[0], PropertyOutcome::Compiled { .. }), "{out_b:?}");

    let mut sim = StepSim::new(&nl_b);
    sim.set("rst", 0);
    sim.set("a", 1);
    sim.set("b", 0);
    // 1. `c2` ticks WITHOUT any `c1` tick: must NOT spuriously trigger `d == 0`!
    sim.step(&[("c2", Edge::Posedge)]);
    assert!(sim.failed_asserts.is_empty(), "Bug B: c2 alone must not fire ##[0:1] rooted on c1");

    // 2. First 2 `c1` ticks (`skip_cycles = 2`) simultaneous with `c2`: must NOT trigger!
    sim.step(&[("c1", Edge::Posedge), ("c2", Edge::Posedge)]);
    sim.step(&[("c1", Edge::Posedge), ("c2", Edge::Posedge)]);
    assert!(sim.failed_asserts.is_empty(), "Bug B: skip_cycles=2 must suppress leading delay");

    // 3. Tick 3 of `c1` with `rst = 1`: `disable iff` must suppress `d == 0`!
    sim.set("rst", 1);
    sim.step(&[("c1", Edge::Posedge), ("c2", Edge::Posedge)]);
    assert!(sim.failed_asserts.is_empty(), "Bug B: rst=1 must suppress leading delay");

    // 4. Tick 4 of `c1` (`rst = 0`) simultaneous with `c2`, `a = 1, b = 0`: `d == 0` arm MUST fail!
    sim.set("rst", 0);
    sim.step(&[("c1", Edge::Posedge), ("c2", Edge::Posedge)]);
    assert_eq!(sim.failed_asserts.len(), 1, "Bug B: d==0 arm must fail on post-warmup c1+c2 tick");

    // 5. Tick 5 of `c1` (`a = 0, b = 1` -> arms `d == 1`), then tick 6 of `c1` + `c2` (`a = 1, b = 0`):
    //    `d == 1` arm MUST fire and fail!
    sim.failed_asserts.clear();
    sim.set("a", 0);
    sim.set("b", 1);
    sim.step(&[("c1", Edge::Posedge)]);
    sim.set("a", 1);
    sim.set("b", 0);
    sim.step(&[("c1", Edge::Posedge), ("c2", Edge::Posedge)]);
    assert_eq!(sim.failed_asserts.len(), 1, "Bug B: d==1 arm must fail on next c1+c2 tick");
}

#[test]
fn review_r2_nice_to_have_2_3_4_same_clock_fusion_delay_clock_lift_and_single_clock_routing() {
    // NICE-TO-HAVE #2 (same-clock fusion inside multiclock sequence) +
    // NICE-TO-HAVE #3 (leading-clock lifting for Delay antecedent with NO outer `@(...)`):
    let src = "\
module m(input logic c1, c2, en, a, b, c, d);
  p_lift: assert property (((@(posedge c1) a) ##1 (@(posedge c2) b)) |-> c);
  p_fuse: assert property (@(posedge c1) (((a ##1 @(posedge c2) b) ##0 c) |-> d));
  p_any:  assert property (@(edge c1) a |-> b);
  p_iff:  assert property (@(posedge c1 iff en) a |-> b);
endmodule
";
    let mut nl = lower_src(src);
    // Verify NICE-TO-HAVE #3: `p_lift` has `BoundProperty::clock` populated with `c1`!
    assert!(nl.properties[0].clock.is_some(), "NICE-TO-HAVE #3: p_lift must lift leading clock c1");
    let out = nl.compile_properties(&PropertyOptions::default());
    for (i, o) in out.iter().enumerate() {
        assert!(matches!(o, PropertyOutcome::Compiled { .. }), "prop {i} failed to compile: {o:?}");
    }

    let mut sim = StepSim::new(&nl);
    // Test `p_lift` and `p_fuse`: `a=1` on `c1`, then `b=1, c=1, d=0` on `c2`:
    // `p_lift` passes (`c=1`), `p_fuse` FAILS (`b && c` fused on `c2`, `d=0`)!
    sim.set("en", 0);
    sim.set("a", 1);
    sim.set("b", 1);
    sim.set("c", 1);
    sim.set("d", 0);
    sim.step(&[("c1", Edge::Posedge)]);
    sim.set("a", 0);
    sim.step(&[("c2", Edge::Posedge)]);
    assert!(sim.failed_asserts.iter().any(|(_, l)| l == "m.p_fuse"), "same-clock fusion must fail when d=0");
    assert!(!sim.failed_asserts.iter().any(|(_, l)| l == "m.p_lift"), "p_lift must pass when c=1");

    // Test `p_any` on negedge `c1` (`a=1, b=0`) and `p_iff` gated off (`en=0`) vs enabled (`en=1`):
    sim.failed_asserts.clear();
    sim.set("en", 0);
    sim.set("a", 1);
    sim.set("b", 0);
    sim.step(&[("c1", Edge::Negedge)]);
    assert!(sim.failed_asserts.iter().any(|(_, l)| l == "m.p_any"), "single-clock @(edge c1) must fire on negedge");
    assert!(!sim.failed_asserts.iter().any(|(_, l)| l == "m.p_iff"), "p_iff must not fire on negedge/en=0");

    sim.failed_asserts.clear();
    sim.set("en", 1);
    sim.step(&[("c1", Edge::Posedge)]);
    assert!(sim.failed_asserts.iter().any(|(_, l)| l == "m.p_iff"), "single-clock @(posedge c1 iff en) must fire");
}

#[test]
fn review_r3_must_fix_1_notseq_fail_closed_and_s_nexttime_implication_sound() {
    // 1a. `s_eventually [2:2] (not strong(a ##1 b))` fails closed rather than dropping liveness.
    let src_bad = "\
module m_bad(input logic c1, c2, req, a, b);
  p_not_strong_ev: assert property (@(posedge c1) req |-> @(posedge c2) s_eventually [2:2] (not strong(a ##1 b)));
endmodule
";
    let mut nl_bad = lower_src(src_bad);
    let out_bad = nl_bad.compile_properties(&PropertyOptions::default());
    assert!(
        matches!(&out_bad[0], PropertyOutcome::Unsupported(msg) if msg.contains("non-boolean weak property")),
        "strong bounded s_eventually wrapping NotSeq(negated_weak=false) must fail closed, got {out_bad:?}"
    );

    // 1b. `s_always [2:2] (not strong(a ##1 b))` unrolls cleanly with reach-liveness to tick 2
    //     while keeping `not strong(a ##1 b)` as exact NegStrong safety (passes if c2 stalls after tick 2).
    let src_alw = "\
module m_alw(input logic c1, c2, req, a, b);
  p_not_strong: assert property (@(posedge c1) req |-> @(posedge c2) s_always [2:2] (not strong(a ##1 b)));
endmodule
";
    let mut nl_alw = lower_src(src_alw);
    let out_alw = nl_alw.compile_properties(&PropertyOptions::default());
    assert!(
        matches!(out_alw[0], PropertyOutcome::Compiled { liveness: Some(_), .. }),
        "s_always [2:2] (not strong(a ##1 b)) must compile soundly with safety + reach-liveness: {out_alw:?}"
    );
    let mut sim_alw = StepSim::new(&nl_alw);
    sim_alw.set_undriven_matching("pick", 1);
    sim_alw.set("req", 1);
    sim_alw.set("a", 1);
    sim_alw.set("b", 1);
    sim_alw.step(&[("c1", Edge::Posedge)]);
    sim_alw.set_undriven_matching("pick", 0);
    sim_alw.set("req", 0);
    assert_eq!(sim_alw.step(&[("c2", Edge::Posedge)])[0], 1, "c2 tick 0");
    assert_eq!(sim_alw.step(&[("c2", Edge::Posedge)])[0], 1, "c2 tick 1");
    assert_eq!(sim_alw.step(&[("c2", Edge::Posedge)])[0], 1, "c2 tick 2 clearing");
    assert_eq!(sim_alw.step(&[])[0], 0, "c2 reaching tick 2 clears reach-liveness even if c2 stalls afterward");
    assert!(sim_alw.failed_asserts.is_empty(), "not strong(a ##1 b) passes when c2 stalls after tick 2");
    // Next c2 tick (tick 3) with b=1 completes strong(a ##1 b) -> NegStrong safety MUST fail!
    sim_alw.step(&[("c2", Edge::Posedge)]);
    assert_eq!(sim_alw.failed_asserts.len(), 1, "a=1 at tick 2 and b=1 at tick 3 must fail not strong(a ##1 b)");

    // 2. `s_nexttime [2] (a |-> b)` compiles soundly via shift + reach-liveness even when
    //    inner implication has no nested clock switch.
    let src_ok = "\
module m_ok(input logic c1, c2, req, a, b);
  p_snext_imp: assert property (@(posedge c1) req |-> @(posedge c2) s_nexttime [2] (a |-> b));
endmodule
";
    let mut nl_ok = lower_src(src_ok);
    let out_ok = nl_ok.compile_properties(&PropertyOptions::default());
    assert!(
        matches!(out_ok[0], PropertyOutcome::Compiled { liveness: Some(_), .. }),
        "s_nexttime [2] (a |-> b) must emit both safety check and reach-liveness: {out_ok:?}"
    );
    let mut sim = StepSim::new(&nl_ok);
    sim.set_undriven_matching("pick", 1);
    sim.set("req", 1);
    sim.set("a", 1);
    sim.set("b", 0);
    sim.step(&[("c1", Edge::Posedge)]);
    sim.set_undriven_matching("pick", 0);
    sim.set("req", 0);
    // Stalling `c2` keeps liveness = 1.
    assert_eq!(sim.step(&[])[0], 1, "stalled c2 must keep s_nexttime [2] liveness=1");
    // Ticks 0 and 1 of `c2` with `a=1, b=0`: must NOT fail yet, liveness stays 1.
    assert_eq!(sim.step(&[("c2", Edge::Posedge)])[0], 1);
    assert_eq!(sim.step(&[("c2", Edge::Posedge)])[0], 1);
    assert!(sim.failed_asserts.is_empty(), "a |-> b must not fire before tick 2 of c2");
    // Tick 2 of `c2` with `a=1, b=1`: passes safety AND clears liveness!
    sim.set("b", 1);
    assert_eq!(sim.step(&[("c2", Edge::Posedge)])[0], 1);
    assert_eq!(sim.step(&[])[0], 0, "liveness must clear after tick 2 of c2");
    assert!(sim.failed_asserts.is_empty(), "a=1, b=1 at tick 2 must pass");

    // Second attempt: simultaneous c1+c2 (tick 0), tick 1, then tick 2 with `a=1, b=0` -> FAILS!
    sim.set("req", 1);
    sim.set("a", 1);
    sim.set("b", 0);
    sim.step(&[("c1", Edge::Posedge), ("c2", Edge::Posedge)]);
    sim.set("req", 0);
    sim.step(&[("c2", Edge::Posedge)]);
    assert!(sim.failed_asserts.is_empty(), "tick 1 must not fail");
    sim.step(&[("c2", Edge::Posedge)]);
    assert_eq!(sim.failed_asserts.len(), 1, "a=1, b=0 at tick 2 must fail s_nexttime [2] (a |-> b)");
}

#[test]
fn review_r3_must_fix_2_empty_match_uses_ant_clock_for_top_nested_and_cover() {
    let src = "\
module m(input logic c1, c2, req, a, b);
  p_top:    assert property (@(posedge c1) (@(posedge c2) a[*0:1]) |=> b);
  p_nested: assert property (@(posedge c1) req |-> ((@(posedge c2) a[*0:1]) |=> b));
  c_top:    cover  property (@(posedge c1) (@(posedge c2) a[*0:1]) |=> b);
  c_nested: cover  property (@(posedge c1) req |-> ((@(posedge c2) a[*0:1]) |=> b));
endmodule
";
    let mut nl = lower_src(src);
    let out = nl.compile_properties(&PropertyOptions::default());
    for (i, o) in out.iter().enumerate() {
        assert!(matches!(o, PropertyOutcome::Compiled { .. }), "prop {i} failed to compile: {o:?}");
    }

    let mut sim = StepSim::new(&nl);
    // 1. Tick ONLY `c1` with `req=1, a=0, b=0`:
    //    - `p_top` antecedent is clocked on `c2` -> MUST NOT fire or fail on `c1`!
    //    - `p_nested` hands off `req=1` to `lhs_clk = c2` -> MUST NOT fail on `c1`!
    sim.set("req", 1);
    sim.set("a", 0);
    sim.set("b", 0);
    sim.step(&[("c1", Edge::Posedge)]);
    assert!(
        sim.failed_asserts.is_empty(),
        "c1 alone must not fire c2-clocked empty-match arms: {:?}",
        sim.failed_asserts
    );
    assert!(sim.hit_covers.is_empty(), "c1 alone must not cover c2-clocked empty-match arms: {:?}", sim.hit_covers);

    // 2. Tick ONLY `c2` with `req=0, a=0, b=0`:
    //    - BOTH `p_top` (empty match rooted on `c2`) AND `p_nested` (pending from step 0, now on `c2`)
    //      MUST fail on `c2`!
    sim.set("req", 0);
    sim.step(&[("c2", Edge::Posedge)]);
    assert!(sim.failed_asserts.iter().any(|(_, l)| l == "m.p_top"), "p_top must fail on c2 empty match");
    assert!(sim.failed_asserts.iter().any(|(_, l)| l == "m.p_nested"), "p_nested must fail on c2 empty match");

    // 3. Test cover empty-match arms: tick ONLY `c1` with `req=1, a=0, b=1` -> MUST NOT cover on `c1`!
    sim.failed_asserts.clear();
    sim.hit_covers.clear();
    sim.set("req", 1);
    sim.set("a", 0);
    sim.set("b", 1);
    sim.step(&[("c1", Edge::Posedge)]);
    assert!(
        sim.hit_covers.is_empty(),
        "c_top and c_nested must not hit on c1 alone when antecedent is clocked on c2: {:?}",
        sim.hit_covers
    );
    // Now tick `c2` with `b=1` -> BOTH `c_top` and `c_nested` MUST hit on `c2`!
    sim.set("req", 0);
    sim.step(&[("c2", Edge::Posedge)]);
    assert!(sim.hit_covers.iter().any(|(_, l)| l == "m.c_top"), "c_top must hit on c2 empty match");
    assert!(sim.hit_covers.iter().any(|(_, l)| l == "m.c_nested"), "c_nested must hit on c2 empty match");
}

#[test]
fn review_r3_nice_to_have_1_delay_mixed_clock_or_rhs_fails_closed() {
    // Mixed-clock `Or` on RHS of same-clock `Delay` must fail closed cleanly.
    let src_mixed = "\
module m1(input logic c1, c2, a, b, c, d);
  p_mix: assert property (@(posedge c1) (a ##2 ((@(posedge c1) b) or (@(posedge c2) c))) |-> d);
endmodule
";
    let mut nl1 = lower_src(src_mixed);
    let out1 = nl1.compile_properties(&PropertyOptions::default());
    assert!(
        matches!(&out1[0], PropertyOutcome::Unsupported(msg) if msg.contains("differing clocks inside RHS")),
        "mixed-clock Or RHS after ##2 must fail closed, got {out1:?}"
    );

    // `a ##1 ((@(posedge c2) b) or (@(posedge c2) c))`: `Or` hides `@(c2)` from `peel_seq_clock` ->
    // MUST fail closed instead of silently shifting by 1 tick on `c1`.
    let src_hidden = "\
module m2(input logic c1, c2, a, b, c, d);
  p_hid: assert property (@(posedge c1) (a ##1 ((@(posedge c2) b) or (@(posedge c2) c))) |-> d);
endmodule
";
    let mut nl2 = lower_src(src_hidden);
    let out2 = nl2.compile_properties(&PropertyOptions::default());
    assert!(
        matches!(&out2[0], PropertyOutcome::Unsupported(msg) if msg.contains("differing clocks inside RHS")),
        "hidden cross-clock Or RHS after ##1 must fail closed, got {out2:?}"
    );

    // Legal same-clock-leading `Or` with a later clock switch STILL compiles cleanly!
    let src_ok = "\
module m3(input logic c1, c2, a, b, c, d, e);
  p_ok: assert property (@(posedge c1) (a ##1 ((b ##1 @(posedge c2) c) or (e ##1 @(posedge c2) c))) |-> d);
endmodule
";
    let mut nl3 = lower_src(src_ok);
    let out3 = nl3.compile_properties(&PropertyOptions::default());
    assert!(matches!(out3[0], PropertyOutcome::Compiled { .. }), "legal same-clock-leading Or must compile: {out3:?}");
}

#[test]
fn review_r3_bare_multiclock_sequence_assertions_weak_strong_chain_and_fail_closed() {
    // 1. Weak bare multiclock sequence assertion (`a ##1 @(posedge c2) b`) with `disable iff (rst)`:
    let src_weak = "\
module m_weak(input logic c1, c2, rst, a, b);
  p_concat: assert property (@(posedge c1) disable iff (rst) a ##1 @(posedge c2) b);
endmodule
";
    let mut nl_w = lower_src(src_weak);
    let out_w = nl_w.compile_properties(&PropertyOptions::default());
    assert!(
        matches!(out_w[0], PropertyOutcome::Compiled { liveness: None, .. }),
        "weak bare multiclock sequence must compile to a single safety check: {out_w:?}"
    );
    assert_eq!(nl_w.checks.len(), 1, "expected 1 combined Check for bare multiclock sequence");

    let mut sim = StepSim::new(&nl_w);
    // `c1` with `a=0, b=1` -> fails immediately on `c1`!
    sim.set("rst", 0);
    sim.set("a", 0);
    sim.set("b", 1);
    sim.step(&[("c1", Edge::Posedge)]);
    assert_eq!(sim.failed_asserts.len(), 1, "a=0 on c1 must fail immediately");

    // Simultaneous `c1` + `c2` with `a=1, b=0` -> must PASS on simultaneous tick (`##1` is strict next `c2`!)
    sim.failed_asserts.clear();
    sim.set("a", 1);
    sim.set("b", 0);
    sim.step(&[("c1", Edge::Posedge), ("c2", Edge::Posedge)]);
    assert!(sim.failed_asserts.is_empty(), "simultaneous c1+c2 with a=1, b=0 must not fail yet");

    // Strictly next `c2` with `b=0` -> MUST fail!
    sim.step(&[("c2", Edge::Posedge)]);
    assert_eq!(sim.failed_asserts.len(), 1, "strictly next c2 with b=0 must fail");

    // `c1` with `a=1`, then async `rst=1` before `c2`, then `c2` with `rst=0, b=0` -> MUST pass (aborted)!
    sim.failed_asserts.clear();
    sim.set("a", 1);
    sim.set("b", 0);
    sim.step(&[("c1", Edge::Posedge)]);
    sim.set("rst", 1);
    sim.step(&[]);
    sim.set("rst", 0);
    sim.step(&[("c2", Edge::Posedge)]);
    assert!(sim.failed_asserts.is_empty(), "disable iff between c1 and c2 must abort pending attempt");

    // 2. Strong bare multiclock sequence assertion (`strong(a ##1 @(posedge c2) b)`):
    let src_strong = "\
module m_strong(input logic c1, c2, a, b);
  p_sconcat: assert property (@(posedge c1) strong(a ##1 @(posedge c2) b));
endmodule
";
    let mut nl_s = lower_src(src_strong);
    let out_s = nl_s.compile_properties(&PropertyOptions::default());
    assert!(
        matches!(out_s[0], PropertyOutcome::Compiled { liveness: Some(_), .. }),
        "strong(a ##1 @(posedge c2) b) must emit both safety and liveness: {out_s:?}"
    );
    let mut sim_s = StepSim::new(&nl_s);
    sim_s.set_undriven_matching("pick", 1);
    sim_s.set("a", 1);
    sim_s.set("b", 1);
    sim_s.step(&[("c1", Edge::Posedge)]);
    sim_s.set_undriven_matching("pick", 0);
    // Stall `c2` -> liveness stays 1!
    assert_eq!(sim_s.step(&[])[0], 1, "stalled c2 must keep strong(a ##1 @(c2) b) liveness=1");
    // Tick `c2` with `b=1` -> safety passes and liveness clears to 0!
    assert_eq!(sim_s.step(&[("c2", Edge::Posedge)])[0], 1);
    assert_eq!(sim_s.step(&[])[0], 0, "c2 tick with b=1 must clear strong liveness");
    assert!(sim_s.failed_asserts.is_empty());

    // 3. 3-clock bare sequence chain (`a ##1 @(posedge c2) b ##1 @(posedge c3) c`):
    let src_chain = "\
module m_chain(input logic c1, c2, c3, a, b, c);
  p_chain: assert property (@(posedge c1) a ##1 @(posedge c2) b ##1 @(posedge c3) c);
endmodule
";
    let mut nl_c = lower_src(src_chain);
    let out_c = nl_c.compile_properties(&PropertyOptions::default());
    assert!(matches!(out_c[0], PropertyOutcome::Compiled { .. }), "3-clock bare chain must compile: {out_c:?}");
    let mut sim_c = StepSim::new(&nl_c);
    sim_c.set("a", 1);
    sim_c.set("b", 1);
    sim_c.set("c", 0);
    sim_c.step(&[("c1", Edge::Posedge)]);
    assert!(sim_c.failed_asserts.is_empty());
    sim_c.step(&[("c2", Edge::Posedge)]);
    assert!(sim_c.failed_asserts.is_empty());
    sim_c.step(&[("c3", Edge::Posedge)]);
    assert_eq!(sim_c.failed_asserts.len(), 1, "c=0 on c3 must fail 3-clock bare sequence chain");

    // 4. Fail closed on variable same-clock delay before multiclock RHS and non-deterministic LHS:
    let src_bad = "\
module m_bad(input logic c1, c2, a, b, c);
  p_var_delay:  assert property (@(posedge c1) a ##[1:2] (b ##1 @(posedge c2) c));
  p_nondet_lhs: assert property (@(posedge c1) (a ##[1:2] b) ##1 @(posedge c2) c);
endmodule
";
    let mut nl_b = lower_src(src_bad);
    let out_b = nl_b.compile_properties(&PropertyOptions::default());
    assert!(
        matches!(out_b[0], PropertyOutcome::Unsupported(_)),
        "a ##[1:2] (b ##1 @(c2) c) must fail closed, got {:?}",
        out_b[0]
    );
    assert!(
        matches!(out_b[1], PropertyOutcome::Unsupported(_)),
        "(a ##[1:2] b) ##1 @(c2) c must fail closed, got {:?}",
        out_b[1]
    );
}

#[test]
fn review_r4_must_fix_1_consequent_seq_clocked_lhs_handoff_before_second_outer_tick() {
    let src = "\
module m(input logic c1, c2, c3, req, a, b, d);
  p_delay: assert property (@(posedge c1) req |=> ((@(posedge c2) a) ##1 @(posedge c3) b));
  p_fuse:  assert property (@(posedge c1) req |=> ((@(posedge c2) a) ##0 (d ##1 @(posedge c3) b)));
  p_str:   assert property (@(posedge c1) req |=> strong((@(posedge c2) a) ##1 @(posedge c3) b));
endmodule
";
    let mut nl = lower_src(src);
    let out = nl.compile_properties(&PropertyOptions::default());
    assert!(matches!(out[0], PropertyOutcome::Compiled { liveness: None, .. }), "p_delay: {out:?}");
    assert!(matches!(out[1], PropertyOutcome::Compiled { liveness: None, .. }), "p_fuse: {out:?}");
    assert!(matches!(out[2], PropertyOutcome::Compiled { liveness: Some(_), .. }), "p_str: {out:?}");

    // Trace 1: `c1@0 req=1`, `c2@1 a=1,d=1`, `c3@2 b=0` — MUST fail at Step 2 BEFORE any second `c1` tick!
    let mut sim = StepSim::new(&nl);
    sim.set("req", 1);
    sim.set("a", 1);
    sim.set("d", 1);
    sim.set("b", 0);
    sim.step(&[("c1", Edge::Posedge)]); // Step 0
    assert!(sim.failed_asserts.is_empty(), "step 0 must not fail: {:?}", sim.failed_asserts);

    sim.set("req", 0);
    sim.step(&[("c2", Edge::Posedge)]); // Step 1
    assert!(sim.failed_asserts.is_empty(), "step 1 must not fail: {:?}", sim.failed_asserts);

    sim.set("a", 0);
    sim.set("d", 0);
    sim.step(&[("c3", Edge::Posedge)]); // Step 2 (no second c1 tick!)
    assert!(
        sim.failed_asserts.iter().any(|(t, l)| *t == 2 && l == "m.p_delay"),
        "p_delay must fail at Step 2 before any second c1 tick: {:?}",
        sim.failed_asserts
    );
    assert!(
        sim.failed_asserts.iter().any(|(t, l)| *t == 2 && l == "m.p_fuse"),
        "p_fuse must fail at Step 2 before any second c1 tick: {:?}",
        sim.failed_asserts
    );
    assert!(
        sim.failed_asserts.iter().any(|(t, l)| *t == 2 && l == "m.p_str"),
        "p_str must fail at Step 2 before any second c1 tick: {:?}",
        sim.failed_asserts
    );

    // Trace 2: `p_str` liveness tracks both pre-`c2` stall and pre-`c3` stall, clearing on `c3` with `b=1`.
    let mut sim_l = StepSim::new(&nl);
    sim_l.set_undriven_matching("pick", 1);
    sim_l.set("req", 1);
    sim_l.set("a", 1);
    sim_l.set("d", 1);
    sim_l.set("b", 1);
    sim_l.step(&[("c1", Edge::Posedge)]);
    sim_l.set("req", 0);
    assert_eq!(sim_l.step(&[])[0], 1, "pre-c2 stall must keep p_str liveness=1");
    assert_eq!(sim_l.step(&[("c2", Edge::Posedge)])[0], 1, "c2 tick passes a=1 and arms c3");
    sim_l.set_undriven_matching("pick", 0);
    assert_eq!(sim_l.step(&[])[0], 1, "pre-c3 stall must keep p_str liveness=1");
    assert_eq!(sim_l.step(&[("c3", Edge::Posedge)])[0], 1, "c3 tick with b=1 clears p_str");
    assert_eq!(sim_l.step(&[])[0], 0, "after c3 tick with b=1, p_str liveness must be 0");
    assert!(sim_l.failed_asserts.is_empty(), "p_str must pass safety with a=1, b=1: {:?}", sim_l.failed_asserts);
}

#[test]
fn review_r4_must_fix_2_nested_empty_match_3clock_syncs_through_lhs_clk() {
    let src = "\
module m(input logic c1, c2, c3, req, a, b);
  p_nest3: assert property (@(posedge c1) req |-> ((@(posedge c2) a[*0:1]) |=> @(posedge c3) b));
  c_nest3: cover  property (@(posedge c1) req |-> ((@(posedge c2) a[*0:1]) |=> @(posedge c3) b));
endmodule
";
    let mut nl = lower_src(src);
    let out = nl.compile_properties(&PropertyOptions::default());
    assert!(matches!(out[0], PropertyOutcome::Compiled { .. }), "p_nest3: {out:?}");
    assert!(matches!(out[1], PropertyOutcome::Compiled { .. }), "c_nest3: {out:?}");

    // Assert check (`b = 0`): Step 1 (`c3` before `c2`) must NOT fail; Step 3 (`c3` after `c2`) MUST fail!
    let mut sim_a = StepSim::new(&nl);
    sim_a.set("req", 1);
    sim_a.set("a", 0);
    sim_a.set("b", 0);
    sim_a.step(&[("c1", Edge::Posedge)]); // Step 0: c1
    sim_a.set("req", 0);
    sim_a.step(&[("c3", Edge::Posedge)]); // Step 1: c3 before c2
    assert!(sim_a.failed_asserts.is_empty(), "Step 1 (c3 before c2) must NOT fail p_nest3: {:?}", sim_a.failed_asserts);
    sim_a.step(&[("c2", Edge::Posedge)]); // Step 2: c2 (empty match synchronizes here)
    assert!(sim_a.failed_asserts.is_empty(), "Step 2 (c2 alone) must NOT fail p_nest3: {:?}", sim_a.failed_asserts);
    sim_a.step(&[("c3", Edge::Posedge)]); // Step 3: c3 after c2
    assert!(
        sim_a.failed_asserts.iter().any(|(t, l)| *t == 3 && l == "m.p_nest3"),
        "Step 3 (c3 after c2) must fail p_nest3: {:?}",
        sim_a.failed_asserts
    );

    // Cover check (`b = 1`): Step 1 (`c3` before `c2`) must NOT hit; Step 3 (`c3` after `c2`) MUST hit!
    let mut sim_c = StepSim::new(&nl);
    sim_c.set("req", 1);
    sim_c.set("a", 0);
    sim_c.set("b", 1);
    sim_c.step(&[("c1", Edge::Posedge)]); // Step 0: c1
    sim_c.set("req", 0);
    sim_c.step(&[("c3", Edge::Posedge)]); // Step 1: c3 before c2
    assert!(sim_c.hit_covers.is_empty(), "Step 1 (c3 before c2) must NOT hit c_nest3: {:?}", sim_c.hit_covers);
    sim_c.step(&[("c2", Edge::Posedge)]); // Step 2: c2
    assert!(sim_c.hit_covers.is_empty(), "Step 2 (c2 alone) must NOT hit c_nest3: {:?}", sim_c.hit_covers);
    sim_c.step(&[("c3", Edge::Posedge)]); // Step 3: c3 after c2
    assert!(
        sim_c.hit_covers.iter().any(|(t, l)| *t == 3 && l == "m.c_nest3"),
        "Step 3 (c3 after c2) must hit c_nest3: {:?}",
        sim_c.hit_covers
    );
}

#[test]
fn review_r4_must_fix_3_fusion_hidden_leading_clock_fails_closed() {
    let src = "\
module m(input logic c1, c2, a, b, c);
  p_ant_zero:  assert property (@(posedge c1) (a ##0 (##0 @(posedge c2) b)) |-> c);
  p_ant_nest:  assert property (@(posedge c1) (a ##0 (@(posedge c1) @(posedge c2) b)) |-> c);
  p_bare_zero: assert property (@(posedge c1) a ##0 (##0 @(posedge c2) b));
  p_bare_nest: assert property (@(posedge c1) a ##0 (@(posedge c1) @(posedge c2) b));
endmodule
";
    let mut nl = lower_src(src);
    let out = nl.compile_properties(&PropertyOptions::default());
    assert_eq!(out.len(), 4);
    for (idx, item) in out.iter().enumerate() {
        assert!(
            matches!(item, PropertyOutcome::Unsupported(msg) if msg.contains("fusion (##0) across differing clocks")),
            "prop {idx} must fail closed on hidden cross-clock fusion, got {item:?}"
        );
    }
}

#[test]
fn review_r4_must_fix_4_bounded_s_always_weak_seq_sound_and_s_eventually_weak_seq_fails_closed() {
    // 1. `s_eventually [1:2] weak(a ##1 b)` must fail closed!
    let src_bad = "\
module m_bad(input logic c1, c2, req, a, b);
  p_sev_wk: assert property (@(posedge c1) req |-> @(posedge c2) s_eventually [1:2] weak(a ##1 b));
endmodule
";
    let mut nl_bad = lower_src(src_bad);
    let out_bad = nl_bad.compile_properties(&PropertyOptions::default());
    assert!(
        matches!(
            &out_bad[0],
            PropertyOutcome::Unsupported(msg)
                if msg.contains("strong bounded s_eventually wrapping a non-boolean weak property")
        ),
        "s_eventually [1:2] weak(a ##1 b) must fail closed, got {out_bad:?}"
    );

    // 2. `s_always [1:1] weak(a ##1 b)` must compile soundly: requires `c2` to reach tick 1
    //    (2 ticks total: tick 0 and tick 1), then PASSES even if `c2` stalls forever after tick 1!
    let src_ok = "\
module m_ok(input logic c1, c2, req, a, b);
  p_salw_wk: assert property (@(posedge c1) req |-> @(posedge c2) s_always [1:1] weak(a ##1 b));
endmodule
";
    let mut nl_ok = lower_src(src_ok);
    let out_ok = nl_ok.compile_properties(&PropertyOptions::default());
    assert!(
        matches!(out_ok[0], PropertyOutcome::Compiled { liveness: Some(_), .. }),
        "s_always [1:1] weak(a ##1 b) must emit safety + reach-liveness: {out_ok:?}"
    );

    // Attempt 1: `c2` ticks twice (tick 0, tick 1 with `a=1, b=0`) and then stalls forever -> PASSES!
    let mut sim = StepSim::new(&nl_ok);
    sim.set_undriven_matching("pick", 1);
    sim.set("req", 1);
    sim.set("a", 0);
    sim.set("b", 0);
    sim.step(&[("c1", Edge::Posedge)]);
    sim.set_undriven_matching("pick", 0);
    sim.set("req", 0);
    assert_eq!(sim.step(&[])[0], 1, "stalled c2 before tick 0 keeps liveness=1");
    assert_eq!(sim.step(&[("c2", Edge::Posedge)])[0], 1, "c2 tick 0 still waiting for tick 1");
    sim.set("a", 1);
    assert_eq!(sim.step(&[("c2", Edge::Posedge)])[0], 1, "c2 tick 1 (a=1) clears reach-liveness");
    for idle in 0..4 {
        assert_eq!(sim.step(&[])[0], 0, "idle {idle}: after 2 c2 ticks and stall, liveness must stay 0");
    }
    assert!(
        sim.failed_asserts.is_empty(),
        "s_always [1:1] weak(a ##1 b) must pass when c2 ticks twice and stalls: {:?}",
        sim.failed_asserts
    );

    // Attempt 2: `c2` tick 0, tick 1 (`a=1`), tick 2 (`b=0`) -> FAILS safety!
    let mut sim2 = StepSim::new(&nl_ok);
    sim2.set("req", 1);
    sim2.set("a", 1);
    sim2.set("b", 0);
    sim2.step(&[("c1", Edge::Posedge), ("c2", Edge::Posedge)]); // c2 tick 0
    sim2.set("req", 0);
    sim2.step(&[("c2", Edge::Posedge)]); // c2 tick 1: a=1
    assert!(sim2.failed_asserts.is_empty(), "a=1 at tick 1 must not fail yet");
    sim2.set("a", 0);
    sim2.step(&[("c2", Edge::Posedge)]); // c2 tick 2: b=0 -> fails!
    assert_eq!(sim2.failed_asserts.len(), 1, "b=0 at tick 2 must fail weak(a ##1 b)");

    // Attempt 3: `c2` tick 0, tick 1 (`a=0`) -> FAILS safety immediately at tick 1!
    let mut sim3 = StepSim::new(&nl_ok);
    sim3.set("req", 1);
    sim3.set("a", 0);
    sim3.set("b", 1);
    sim3.step(&[("c1", Edge::Posedge), ("c2", Edge::Posedge)]); // c2 tick 0
    sim3.set("req", 0);
    sim3.step(&[("c2", Edge::Posedge)]); // c2 tick 1: a=0 -> fails!
    assert_eq!(sim3.failed_asserts.len(), 1, "a=0 at tick 1 must fail weak(a ##1 b)");
}

#[test]
fn review_r4_signoff_must_fix_1_nested_seq_clocked_peels_all_layers() {
    let src = "\
module m(input logic c1, c2, c3, req, a, b);
  p_seq: assert property (@(posedge c1) req |=> ((@(posedge c1) @(posedge c2) a) ##1 @(posedge c3) b));
  p_imp: assert property (@(posedge c1) req |-> ((@(posedge c2) @(posedge c3) a) |-> b));
endmodule
";
    let mut nl = lower_src(src);
    let out = nl.compile_properties(&PropertyOptions::default());
    assert!(matches!(out[0], PropertyOutcome::Compiled { liveness: None, .. }), "p_seq: {out:?}");
    assert!(matches!(out[1], PropertyOutcome::Compiled { liveness: None, .. }), "p_imp: {out:?}");

    // 1. `p_seq`: `c1@0 req=1`, `c2@1 a=1`, `c3@2 b=0` (NO second `c1` tick!) -> MUST fail at Step 2!
    let mut sim1 = StepSim::new(&nl);
    sim1.set("req", 1);
    sim1.set("a", 1);
    sim1.set("b", 0);
    sim1.step(&[("c1", Edge::Posedge)]); // Step 0
    assert!(sim1.failed_asserts.is_empty(), "step 0 must not fail: {:?}", sim1.failed_asserts);
    sim1.set("req", 0);
    sim1.step(&[("c2", Edge::Posedge)]); // Step 1 (no second c1!)
    assert!(sim1.failed_asserts.is_empty(), "step 1 must not fail: {:?}", sim1.failed_asserts);
    sim1.set("a", 0);
    sim1.step(&[("c3", Edge::Posedge)]); // Step 2 (no second c1!)
    assert!(
        sim1.failed_asserts.iter().any(|(t, l)| *t == 2 && l == "m.p_seq"),
        "p_seq must fail at Step 2 without a second c1 tick: {:?}",
        sim1.failed_asserts
    );

    // 2. `p_imp`: `c1@0 req=1`, then `c3@1 a=1, b=0` with ZERO `c2` ticks -> MUST fail at Step 1!
    let mut sim2 = StepSim::new(&nl);
    sim2.set("req", 1);
    sim2.set("a", 0);
    sim2.set("b", 0);
    sim2.step(&[("c1", Edge::Posedge)]); // Step 0
    assert!(sim2.failed_asserts.is_empty(), "step 0 must not fail: {:?}", sim2.failed_asserts);
    sim2.set("req", 0);
    sim2.set("a", 1);
    sim2.step(&[("c3", Edge::Posedge)]); // Step 1 (no c2 tick ever!)
    assert!(
        sim2.failed_asserts.iter().any(|(t, l)| *t == 1 && l == "m.p_imp"),
        "p_imp must fail directly on c3 at Step 1 without waiting for c2: {:?}",
        sim2.failed_asserts
    );

    // 3. `p_imp` on simultaneous `c1 + c3` at Step 0 (`req=1, a=1, b=0`, zero `c2` ticks) -> fails at Step 0!
    let mut sim3 = StepSim::new(&nl);
    sim3.set("req", 1);
    sim3.set("a", 1);
    sim3.set("b", 0);
    sim3.step(&[("c1", Edge::Posedge), ("c3", Edge::Posedge)]);
    assert!(
        sim3.failed_asserts.iter().any(|(t, l)| *t == 0 && l == "m.p_imp"),
        "p_imp must fire aligned on simultaneous c1+c3 without c2: {:?}",
        sim3.failed_asserts
    );
}

#[test]
fn review_r4_signoff_must_fix_2_bounded_always_and_nexttime_wrapping_strong_seq() {
    // 1. `always [0:1] strong(a ##[1:$] b)`: must keep strong liveness on both k=0 and k=1,
    //    while passing vacuously if `c2` stalls before tick 0!
    let src_unb = "\
module m_unb(input logic c1, c2, req, a, b);
  p_alw_unb: assert property (@(posedge c1) req |-> @(posedge c2) always [0:1] strong(a ##[1:$] b));
endmodule
";
    let mut nl_unb = lower_src(src_unb);
    let out_unb = nl_unb.compile_properties(&PropertyOptions::default());
    assert!(
        matches!(out_unb[0], PropertyOutcome::Compiled { liveness: Some(_), .. }),
        "always [0:1] strong(a ##[1:$] b) must emit BOTH safety and liveness: {out_unb:?}"
    );

    // 1a. `c2` never ticks -> weak `always [0:1]` passes vacuously (`liveness == 0`).
    let mut sim_vac = StepSim::new(&nl_unb);
    sim_vac.set_undriven_matching("pick", 1);
    sim_vac.set("req", 1);
    sim_vac.set("a", 0);
    sim_vac.set("b", 0);
    sim_vac.step(&[("c1", Edge::Posedge)]);
    sim_vac.set("req", 0);
    for idle in 0..3 {
        assert_eq!(sim_vac.step(&[])[0], 0, "idle {idle}: 0 c2 ticks must not trigger weak always [0:1] liveness");
    }
    assert!(sim_vac.failed_asserts.is_empty());

    // 1b. `c2` tick 0 (`a=1, b=0`) -> k=0 waits for `b`; tick 1 (`a=1, b=1`) -> k=0 clears, k=1 waits for `b`;
    //     stalling after tick 1 keeps liveness=1; tick 2 (`b=1`) clears k=1 -> liveness=0!
    let mut sim_u = StepSim::new(&nl_unb);
    sim_u.set_undriven_matching("pick", 1);
    sim_u.set("req", 1);
    sim_u.set("a", 1);
    sim_u.set("b", 0);
    sim_u.step(&[("c1", Edge::Posedge)]);
    sim_u.set("req", 0);
    sim_u.step(&[("c2", Edge::Posedge)]); // c2 tick 0: a=1, b=0 -> k=0 live
    assert_eq!(sim_u.step(&[])[0], 1, "after c2 tick 0 with b=0, k=0 strong liveness must be 1");
    sim_u.set("b", 1);
    sim_u.step(&[("c2", Edge::Posedge)]); // c2 tick 1: a=1, b=1 -> k=0 clears, k=1 starts live
    sim_u.set_undriven_matching("pick", 0);
    assert_eq!(sim_u.step(&[])[0], 1, "after c2 tick 1, k=1 strong liveness must still be 1");
    sim_u.set("a", 0);
    sim_u.set("b", 1);
    sim_u.step(&[("c2", Edge::Posedge)]); // c2 tick 2: b=1 clears k=1
    assert_eq!(sim_u.step(&[])[0], 0, "after c2 tick 2 with b=1, liveness must clear to 0");
    assert!(sim_u.failed_asserts.is_empty());

    // 2. `always [1:2] strong(a ##1 b)`: stalling `c2` at tick 0 (before tick 1) MUST pass (`liveness == 0`);
    //    reaching tick 1 (`a=1`) and stalling MUST fail liveness (`liveness == 1`)!
    let src_fin = "\
module m_fin(input logic c1, c2, req, a, b);
  p_alw_fin: assert property (@(posedge c1) req |-> @(posedge c2) always [1:2] strong(a ##1 b));
endmodule
";
    let mut nl_fin = lower_src(src_fin);
    let out_fin = nl_fin.compile_properties(&PropertyOptions::default());
    assert!(
        matches!(out_fin[0], PropertyOutcome::Compiled { liveness: Some(_), .. }),
        "always [1:2] strong(a ##1 b) must emit BOTH safety and liveness: {out_fin:?}"
    );

    // 2a. `c2` ticks ONCE (tick 0, `a=0, b=0`) and stalls forever -> passes safety AND liveness == 0!
    let mut sim_f0 = StepSim::new(&nl_fin);
    sim_f0.set_undriven_matching("pick", 1);
    sim_f0.set("req", 1);
    sim_f0.set("a", 0);
    sim_f0.set("b", 0);
    sim_f0.step(&[("c1", Edge::Posedge)]);
    sim_f0.set("req", 0);
    sim_f0.step(&[("c2", Edge::Posedge)]); // c2 tick 0 only
    for idle in 0..3 {
        assert_eq!(sim_f0.step(&[])[0], 0, "idle {idle}: stalling before tick 1 must keep always [1:2] liveness=0");
    }
    assert!(sim_f0.failed_asserts.is_empty(), "stalling before tick 1 must pass safety");

    // 2b. `c2` reaches tick 1 (`a=1`), stalls -> liveness=1; tick 2 (`a=1, b=1`), stalls -> liveness=1;
    //     tick 3 (`b=1`) -> liveness=0!
    let mut sim_f1 = StepSim::new(&nl_fin);
    sim_f1.set_undriven_matching("pick", 1);
    sim_f1.set("req", 1);
    sim_f1.set("a", 1);
    sim_f1.set("b", 1);
    sim_f1.step(&[("c1", Edge::Posedge)]);
    sim_f1.set("req", 0);
    sim_f1.step(&[("c2", Edge::Posedge)]); // tick 0
    assert_eq!(sim_f1.step(&[])[0], 0, "before tick 1, liveness must be 0");
    sim_f1.step(&[("c2", Edge::Posedge)]); // tick 1: k=1 starts
    assert_eq!(sim_f1.step(&[])[0], 1, "stalling after tick 1 must keep k=1 strong liveness=1");
    sim_f1.step(&[("c2", Edge::Posedge)]); // tick 2: k=1 done, k=2 starts
    sim_f1.set_undriven_matching("pick", 0);
    assert_eq!(sim_f1.step(&[])[0], 1, "stalling after tick 2 must keep k=2 strong liveness=1");
    sim_f1.step(&[("c2", Edge::Posedge)]); // tick 3: k=2 done
    assert_eq!(sim_f1.step(&[])[0], 0, "after tick 3 with b=1, liveness must clear to 0");
    assert!(sim_f1.failed_asserts.is_empty());

    // 2c. Safety failure at tick 2 (`a=1` at tick 1, `b=0` at tick 2):
    let mut sim_f2 = StepSim::new(&nl_fin);
    sim_f2.set("req", 1);
    sim_f2.set("a", 1);
    sim_f2.set("b", 0);
    sim_f2.step(&[("c1", Edge::Posedge), ("c2", Edge::Posedge)]); // tick 0
    sim_f2.set("req", 0);
    sim_f2.step(&[("c2", Edge::Posedge)]); // tick 1: a=1
    assert!(sim_f2.failed_asserts.is_empty());
    sim_f2.step(&[("c2", Edge::Posedge)]); // tick 2: b=0 -> fails!
    assert_eq!(sim_f2.failed_asserts.len(), 1, "b=0 at tick 2 must fail always [1:2] strong(a ##1 b)");

    // 3. NICE-TO-HAVE #1: weak `nexttime [2] strong(a ##1 b)` must NOT over-constrain stalled `c2` before tick 2!
    let src_nxt = "\
module m_nxt(input logic c1, c2, req, a, b);
  p_nxt: assert property (@(posedge c1) req |-> @(posedge c2) nexttime [2] strong(a ##1 b));
endmodule
";
    let mut nl_nxt = lower_src(src_nxt);
    let out_nxt = nl_nxt.compile_properties(&PropertyOptions::default());
    assert!(
        matches!(out_nxt[0], PropertyOutcome::Compiled { liveness: Some(_), .. }),
        "nexttime [2] strong(a ##1 b) must emit safety + liveness: {out_nxt:?}"
    );
    let mut sim_n = StepSim::new(&nl_nxt);
    sim_n.set_undriven_matching("pick", 1);
    sim_n.set("req", 1);
    sim_n.set("a", 1);
    sim_n.set("b", 1);
    sim_n.step(&[("c1", Edge::Posedge)]);
    sim_n.set("req", 0);
    sim_n.step(&[("c2", Edge::Posedge)]); // tick 0
    sim_n.step(&[("c2", Edge::Posedge)]); // tick 1
    assert_eq!(sim_n.step(&[])[0], 0, "stalling before tick 2 must keep weak nexttime [2] strong(...) liveness=0");
    sim_n.step(&[("c2", Edge::Posedge)]); // tick 2: strong(a ##1 b) starts!
    sim_n.set_undriven_matching("pick", 0);
    assert_eq!(sim_n.step(&[])[0], 1, "stalling after tick 2 must keep strong(a ##1 b) liveness=1");
    sim_n.step(&[("c2", Edge::Posedge)]); // tick 3: b=1 completes strong(a ##1 b)
    assert_eq!(sim_n.step(&[])[0], 0, "after tick 3 with b=1, liveness must clear to 0");
    assert!(sim_n.failed_asserts.is_empty());
}

#[test]
fn review_r4_signoff_must_fix_3_nested_implication_uniform_lead_clk_and_mixed_fail_closed() {
    let src = "\
module m(input logic c1, c2, c3, req, a, b);
  p_imp2: assert property (@(posedge c1) req |=> ((@(posedge c2) a) |-> b));
  c_imp2: cover  property (@(posedge c1) req |=> ((@(posedge c2) a) |-> b));
  p_emp3: assert property (@(posedge c1) req |=> ((@(posedge c2) a[*0:1]) |=> @(posedge c3) b));
  c_emp3: cover  property (@(posedge c1) req |=> ((@(posedge c2) a[*0:1]) |=> @(posedge c3) b));
endmodule
";
    let mut nl = lower_src(src);
    let out = nl.compile_properties(&PropertyOptions::default());
    for (i, o) in out.iter().enumerate() {
        assert!(matches!(o, PropertyOutcome::Compiled { .. }), "prop {i} failed to compile: {o:?}");
    }

    // 1. `p_imp2` (assert, `b=0`): simultaneous `c1+c2` at Step 0 defers to strictly next `c2` at Step 1 (no 2nd `c1`!).
    let mut sim_a2 = StepSim::new(&nl);
    sim_a2.set("req", 1);
    sim_a2.set("a", 1);
    sim_a2.set("b", 0);
    sim_a2.step(&[("c1", Edge::Posedge), ("c2", Edge::Posedge)]); // Step 0
    assert!(sim_a2.failed_asserts.is_empty(), "step 0 simultaneous c1+c2 must defer outer |=>");
    sim_a2.set("req", 0);
    sim_a2.step(&[("c2", Edge::Posedge)]); // Step 1 (NO second c1 tick!)
    assert!(
        sim_a2.failed_asserts.iter().any(|(t, l)| *t == 1 && l == "m.p_imp2"),
        "p_imp2 must fail at Step 1 on c2 without a second c1 tick: {:?}",
        sim_a2.failed_asserts
    );

    // 2. `c_imp2` (cover, `b=1`): simultaneous `c1+c2` at Step 0 defers; strictly next `c2` at Step 1 hits!
    let mut sim_c2 = StepSim::new(&nl);
    sim_c2.set("req", 1);
    sim_c2.set("a", 1);
    sim_c2.set("b", 1);
    sim_c2.step(&[("c1", Edge::Posedge), ("c2", Edge::Posedge)]); // Step 0
    assert!(sim_c2.hit_covers.is_empty(), "step 0 simultaneous c1+c2 must not hit c_imp2 yet");
    sim_c2.set("req", 0);
    sim_c2.step(&[("c2", Edge::Posedge)]); // Step 1 (NO second c1 tick!)
    assert!(
        sim_c2.hit_covers.iter().any(|(t, l)| *t == 1 && l == "m.c_imp2"),
        "c_imp2 must hit at Step 1 on c2 without a second c1 tick: {:?}",
        sim_c2.hit_covers
    );

    // 3. `p_emp3` (assert, empty-match arm `a=0, b=0`):
    //    Step 0: c1+c2+c3 (defers outer |=>); Step 1: c3 before c2 (no fail);
    //    Step 2: c2 alone (NO 2nd c1! arms aligned c2->c3); Step 3: c3 alone -> FAILS at Step 3!
    let mut sim_a3 = StepSim::new(&nl);
    sim_a3.set("req", 1);
    sim_a3.set("a", 0);
    sim_a3.set("b", 0);
    sim_a3.step(&[("c1", Edge::Posedge), ("c2", Edge::Posedge), ("c3", Edge::Posedge)]); // Step 0
    assert!(sim_a3.failed_asserts.is_empty(), "step 0 must not fail p_emp3: {:?}", sim_a3.failed_asserts);
    sim_a3.set("req", 0);
    sim_a3.step(&[("c3", Edge::Posedge)]); // Step 1: c3 before c2
    assert!(sim_a3.failed_asserts.is_empty(), "step 1 (c3 before c2) must not fail p_emp3");
    sim_a3.step(&[("c2", Edge::Posedge)]); // Step 2: c2 alone (NO 2nd c1!)
    assert!(sim_a3.failed_asserts.is_empty(), "step 2 (c2 alone) must not fail p_emp3");
    sim_a3.step(&[("c3", Edge::Posedge)]); // Step 3: c3 after c2
    assert!(
        sim_a3.failed_asserts.iter().any(|(t, l)| *t == 3 && l == "m.p_emp3"),
        "p_emp3 must fail at Step 3 without a second c1 tick: {:?}",
        sim_a3.failed_asserts
    );

    // 4. `c_emp3` (cover, empty-match arm `a=0, b=1`): same 4-step trace hits at Step 3 without a 2nd c1 tick!
    let mut sim_c3 = StepSim::new(&nl);
    sim_c3.set("req", 1);
    sim_c3.set("a", 0);
    sim_c3.set("b", 1);
    sim_c3.step(&[("c1", Edge::Posedge), ("c2", Edge::Posedge), ("c3", Edge::Posedge)]); // Step 0
    assert!(sim_c3.hit_covers.is_empty(), "step 0 must not hit c_emp3");
    sim_c3.set("req", 0);
    sim_c3.step(&[("c3", Edge::Posedge)]); // Step 1
    assert!(sim_c3.hit_covers.is_empty(), "step 1 (c3 before c2) must not hit c_emp3");
    sim_c3.step(&[("c2", Edge::Posedge)]); // Step 2 (NO 2nd c1!)
    assert!(sim_c3.hit_covers.is_empty(), "step 2 (c2 alone) must not hit c_emp3");
    sim_c3.step(&[("c3", Edge::Posedge)]); // Step 3
    assert!(
        sim_c3.hit_covers.iter().any(|(t, l)| *t == 3 && l == "m.c_emp3"),
        "c_emp3 must hit at Step 3 without a second c1 tick: {:?}",
        sim_c3.hit_covers
    );

    // 5. Mixed leading clocks on nested implication after `|=>` must fail closed for both assert and cover!
    let src_bad = "\
module m_bad(input logic c1, c2, c3, req, a, b, d);
  p_mix: assert property (@(posedge c1) req |=> (((@(posedge c2) a) or (@(posedge c3) d)) |-> b));
  c_mix: cover  property (@(posedge c1) req |=> (((@(posedge c2) a) or (@(posedge c3) d)) |-> b));
endmodule
";
    let mut nl_bad = lower_src(src_bad);
    let out_bad = nl_bad.compile_properties(&PropertyOptions::default());
    assert_eq!(out_bad.len(), 2);
    for (i, item) in out_bad.iter().enumerate() {
        assert!(
            matches!(item, PropertyOutcome::Unsupported(msg) if msg.contains("mixed leading clocks")),
            "prop {i} must fail closed on mixed leading clocks after |=>, got {item:?}"
        );
    }
}

#[test]
fn review_r5_must_fix_1_and_2_bounded_always_range_and_weak_eventually_strong_inner() {
    // 1. Multi-tick bounded `always [0:1] b`, `s_always [1:2] b`, and `always [0:1] (a ##1 b)`
    //    must compile cleanly via exact unrolling (previously failed in `SeqNfaBuilder::And`).
    let src_ok = "\
module m_ok(input logic c1, c2, req, a, b);
  p_w_alw:   assert property (@(posedge c1) req |-> @(posedge c2) always [0:1] b);
  p_s_alw:   assert property (@(posedge c1) req |-> @(posedge c2) s_always [1:2] b);
  p_seq_alw: assert property (@(posedge c1) req |-> @(posedge c2) always [0:1] (a ##1 b));
endmodule
";
    let mut nl = lower_src(src_ok);
    let outcomes = nl.compile_properties(&PropertyOptions::default());
    assert_eq!(outcomes.len(), 3);
    assert!(matches!(outcomes[0], PropertyOutcome::Compiled { liveness: None, .. }), "{:?}", outcomes[0]);
    let s_live_idx = match outcomes[1] {
        PropertyOutcome::Compiled { liveness: Some(li), .. } => li,
        ref other => panic!("p_s_alw must emit both safety and reach liveness, got {other:?}"),
    };
    assert!(matches!(outcomes[2], PropertyOutcome::Compiled { liveness: None, .. }), "{:?}", outcomes[2]);

    // Verify `p_w_alw` fails when b==0 on c2 tick 1 (m < n), and passes when b==1 on ticks 0 and 1.
    let mut sim = StepSim::new(&nl);
    sim.set("req", 1);
    sim.set("a", 1);
    sim.set("b", 1);
    sim.step(&[("c1", Edge::Posedge), ("c2", Edge::Posedge)]); // c2#0: b=1, a=1
    assert!(sim.failed_asserts.is_empty());
    sim.set("req", 0);
    sim.set("b", 0);
    sim.step(&[("c2", Edge::Posedge)]); // c2#1: b=0 -> p_w_alw, p_s_alw, p_seq_alw all fail!
    assert!(sim.failed_asserts.iter().any(|(_, l)| l == "m_ok.p_w_alw"), "{:?}", sim.failed_asserts);
    assert!(sim.failed_asserts.iter().any(|(_, l)| l == "m_ok.p_s_alw"), "{:?}", sim.failed_asserts);
    assert!(sim.failed_asserts.iter().any(|(_, l)| l == "m_ok.p_seq_alw"), "{:?}", sim.failed_asserts);

    // Verify `p_s_alw` reach-liveness stays true if c2 stalls before tick 2, and clears once tick 2 occurs.
    let mut sim_live = StepSim::new(&nl);
    sim_live.set_undriven_matching("pick", 1);
    sim_live.set("req", 1);
    sim_live.set("a", 1);
    sim_live.set("b", 1);
    sim_live.step(&[("c1", Edge::Posedge), ("c2", Edge::Posedge)]); // c2#0
    sim_live.set("req", 0);
    sim_live.step(&[("c2", Edge::Posedge)]); // c2#1 (still short of tick 2)
    let lv_before = sim_live.step(&[]);
    assert_eq!(lv_before[s_live_idx], 1, "p_s_alw liveness must stay 1 before c2 tick 2");
    sim_live.step(&[("c2", Edge::Posedge)]); // c2#2 reached -> cleared!
    let lv_after = sim_live.step(&[]);
    assert_eq!(lv_after[s_live_idx], 0, "p_s_alw liveness must clear once c2 tick 2 occurs");
    assert!(sim_live.failed_asserts.is_empty(), "p_s_alw safety must pass when b==1: {:?}", sim_live.failed_asserts);

    // 2. Weak bounded `eventually [1:2]` wrapping `strong(...)` or `not weak(...)` must fail closed.
    let src_bad = "\
module m_bad(input logic c1, c2, req, a, b);
  p_ev_sseq: assert property (@(posedge c1) req |-> @(posedge c2) eventually [1:2] strong(a ##1 b));
  p_ev_sboo: assert property (@(posedge c1) req |-> @(posedge c2) eventually [1:2] strong(b));
  p_ev_nwk:  assert property (@(posedge c1) req |-> @(posedge c2) eventually [1:2] (not weak(a ##[1:$] b)));
endmodule
";
    let mut nl_bad = lower_src(src_bad);
    let out_bad = nl_bad.compile_properties(&PropertyOptions::default());
    assert_eq!(out_bad.len(), 3);
    for (i, item) in out_bad.iter().enumerate() {
        assert!(
            matches!(item, PropertyOutcome::Unsupported(msg) if msg.contains("weak bounded eventually")),
            "prop {i} must fail closed for weak bounded eventually wrapping strong/compound inner, got {item:?}"
        );
    }
}

#[test]
fn multiclock_unbounded_delay_and_s_eventually_over_single_clock_nfa() {
    // 1. Unbounded delay `##[0:$]` and `##[1:$]` in multiclock antecedents, covers, and consequents:
    let src_del = "\
module m_unb(input logic c1, c2, req, a, b, d, ack);
  p_ant_0:   assert property (@(posedge c1) (a ##[0:$] (b ##1 @(posedge c2) ack)) |-> d);
  p_ant_1:   assert property (@(posedge c1) (a ##[1:$] (b ##1 @(posedge c2) ack)) |-> d);
  p_lead_0:  assert property (@(posedge c1) (##[0:$] @(posedge c2) ack) |-> d);
  p_cons_1:  assert property (@(posedge c1) req |-> strong(##[1:$] @(posedge c2) ack));
  c_lead_0:  cover  property (@(posedge c1) req |-> ##[0:$] @(posedge c2) ack);
endmodule
";
    let mut nl = lower_src(src_del);
    let out = nl.compile_properties(&PropertyOptions::default());
    assert_eq!(out.len(), 5);
    assert!(matches!(out[0], PropertyOutcome::Compiled { liveness: None, .. }), "p_ant_0: {out:?}");
    assert!(matches!(out[1], PropertyOutcome::Compiled { liveness: None, .. }), "p_ant_1: {out:?}");
    assert!(matches!(out[2], PropertyOutcome::Compiled { liveness: None, .. }), "p_lead_0: {out:?}");
    let cons_live_idx = match out[3] {
        PropertyOutcome::Liveness { index } | PropertyOutcome::Compiled { liveness: Some(index), .. } => index,
        ref other => panic!("p_cons_1 must compile with liveness, got {other:?}"),
    };
    assert!(matches!(out[4], PropertyOutcome::Compiled { .. }), "c_lead_0: {out:?}");

    // Verify `p_ant_0` vs `p_ant_1`: `a=1, b=1` on SAME `c1` tick triggers `p_ant_0` (NOT `p_ant_1`),
    // while `b=1` two `c1` ticks later triggers BOTH `p_ant_0` and `p_ant_1`!
    let mut sim = StepSim::new(&nl);
    sim.set_undriven_matching("pick", 1);
    sim.set("req", 1);
    sim.set("a", 1);
    sim.set("b", 1);
    sim.set("ack", 0);
    sim.set("d", 0);
    sim.step(&[("c1", Edge::Posedge)]); // c1#0: a=1, b=1 -> p_ant_0 arms handoff to c2; p_ant_1 does NOT!
    sim.set("req", 0);
    sim.set("a", 0);
    sim.set("b", 0);
    sim.set("ack", 1);
    sim.step(&[("c2", Edge::Posedge)]); // c2#0: ack=1, d=0 -> p_ant_0 fails, p_ant_1 does NOT!
    assert!(
        sim.failed_asserts.iter().any(|(_, l)| l == "m_unb.p_ant_0"),
        "p_ant_0 must fail: {:?}",
        sim.failed_asserts
    );
    assert!(
        !sim.failed_asserts.iter().any(|(_, l)| l == "m_unb.p_ant_1"),
        "p_ant_1 must NOT fire at d=0: {:?}",
        sim.failed_asserts
    );
    assert!(sim.hit_covers.iter().any(|(_, l)| l == "m_unb.c_lead_0"), "c_lead_0 must hit: {:?}", sim.hit_covers);
    // p_cons_1 needs at least 1 c1 tick after req before ack clears it!
    let lv_before = sim.step(&[]);
    assert_eq!(lv_before[cons_live_idx], 1, "p_cons_1 liveness must remain 1 before c1#1");

    // Advance c1#1 with b=1 (after d>=1 from a=1) and ack=1 on next c2 -> p_ant_1 fires AND p_cons_1 clears!
    sim.set("b", 1);
    sim.set("ack", 0);
    sim.step(&[("c1", Edge::Posedge)]); // c1#1
    sim.set("b", 0);
    sim.set("ack", 1);
    sim.step(&[("c2", Edge::Posedge)]); // c2#1: ack=1, d=0 -> p_ant_1 fails AND p_cons_1 clears!
    assert!(
        sim.failed_asserts.iter().any(|(_, l)| l == "m_unb.p_ant_1"),
        "p_ant_1 must fail at d=1: {:?}",
        sim.failed_asserts
    );
    let lv_after = sim.step(&[]);
    assert_eq!(lv_after[cons_live_idx], 0, "p_cons_1 liveness must clear once ack holds after c1#1");

    // 2. Cross-clock `s_eventually` over single-clock NFA consequents (`a ##1 b`, `strong(ack[->1])`,
    //    `a s_until b`, and inner-clock-switched `s_eventually (@(c2) (a ##1 b))` / `s_eventually [1:$] (@(c2) strong(a ##[0:$] b))`):
    let src_ev = "\
module m_ev(input logic c1, c2, req, a, b, ack);
  p_same_seq:   assert property (@(posedge c1) req |-> @(posedge c2) s_eventually (a ##1 b));
  p_same_goto:  assert property (@(posedge c1) req |-> @(posedge c2) s_eventually strong(ack[->1]));
  p_same_until: assert property (@(posedge c1) req |-> @(posedge c2) s_eventually (a s_until b));
  p_ic_seq:     assert property (@(posedge c1) req |-> s_eventually (@(posedge c2) (a ##1 b)));
  p_ic_strong:  assert property (@(posedge c1) req |-> s_eventually [1:$] (@(posedge c2) strong(a ##[0:$] b)));
  p_ic_bad_wk:  assert property (@(posedge c1) req |-> s_eventually (@(posedge c2) weak(a ##[1:$] b)));
endmodule
";
    let mut nl_ev = lower_src(src_ev);
    let out_ev = nl_ev.compile_properties(&PropertyOptions::default());
    assert_eq!(out_ev.len(), 6);
    for (i, name) in ["p_same_seq", "p_same_goto", "p_same_until", "p_ic_seq", "p_ic_strong"].iter().enumerate() {
        assert!(
            matches!(out_ev[i], PropertyOutcome::Liveness { .. } | PropertyOutcome::Compiled { liveness: Some(_), .. }),
            "{name} must compile with liveness, got {:?}",
            out_ev[i]
        );
    }
    assert!(
        matches!(out_ev[5], PropertyOutcome::Unsupported(ref m) if m.contains("weak sequence with unbounded wait")),
        "p_ic_bad_wk must fail closed on weak unbounded sequence, got {:?}",
        out_ev[5]
    );

    let ic_seq_live = match out_ev[3] {
        PropertyOutcome::Liveness { index } | PropertyOutcome::Compiled { liveness: Some(index), .. } => index,
        _ => unreachable!(),
    };
    let same_until_live = match out_ev[2] {
        PropertyOutcome::Liveness { index } | PropertyOutcome::Compiled { liveness: Some(index), .. } => index,
        _ => unreachable!(),
    };
    let mut sim_ev = StepSim::new(&nl_ev);
    sim_ev.set_undriven_matching("pick", 1);
    sim_ev.set("req", 1);
    sim_ev.set("a", 1);
    sim_ev.set("b", 0);
    sim_ev.set("ack", 0);
    // Step 0: c1 + c2 both fire with req=1, a=1, b=0 -> `a ##1 b` started on c2, not yet finished!
    sim_ev.step(&[("c1", Edge::Posedge), ("c2", Edge::Posedge)]);
    sim_ev.set("req", 0);
    let lv0 = sim_ev.step(&[]);
    assert_eq!(lv0[ic_seq_live], 1, "p_ic_seq liveness must stay 1 while waiting for b");
    assert_eq!(lv0[same_until_live], 1, "p_same_until liveness must stay 1 before b");
    // Step 1: c2 fires with b=1 -> BOTH `a ##1 b` and `a s_until b` complete and clear liveness!
    sim_ev.set("a", 0);
    sim_ev.set("b", 1);
    sim_ev.step(&[("c2", Edge::Posedge)]);
    let lv1 = sim_ev.step(&[]);
    assert_eq!(lv1[ic_seq_live], 0, "p_ic_seq liveness must clear once a ##1 b matches on c2");
    assert_eq!(lv1[same_until_live], 0, "p_same_until liveness must clear once b holds on c2");

    // 3. `s_eventually (@(c2) (a s_until[_with] b))` MUST fail closed when `c2 != cur_clk`,
    //    while succeeding when `c2 == cur_clk` (exact single-clock LTL equivalence).
    let src_until_ic = "\
module m_until_ic(input logic c1, c2, req, a, b);
  p_diff_u:  assert property (@(posedge c1) req |-> s_eventually (@(posedge c2) (a s_until b)));
  p_diff_uw: assert property (@(posedge c1) req |-> s_eventually (@(posedge c2) (a s_until_with b)));
  p_same_u:  assert property (@(posedge c1) req |-> @(posedge c2) s_eventually (@(posedge c2) (a s_until b)));
  p_same_uw: assert property (@(posedge c1) req |-> @(posedge c2) s_eventually (@(posedge c2) (a s_until_with b)));
endmodule
";
    let mut nl_uic = lower_src(src_until_ic);
    let out_uic = nl_uic.compile_properties(&PropertyOptions::default());
    assert_eq!(out_uic.len(), 4);
    assert!(matches!(out_uic[0], PropertyOutcome::Unsupported(_)), "c2!=c1 s_until must fail closed: {:?}", out_uic[0]);
    assert!(
        matches!(out_uic[1], PropertyOutcome::Unsupported(_)),
        "c2!=c1 s_until_with must fail closed: {:?}",
        out_uic[1]
    );
    assert!(
        matches!(out_uic[2], PropertyOutcome::Liveness { .. } | PropertyOutcome::Compiled { liveness: Some(_), .. }),
        "c2==cur_clk s_until must compile: {:?}",
        out_uic[2]
    );
    assert!(
        matches!(out_uic[3], PropertyOutcome::Liveness { .. } | PropertyOutcome::Compiled { liveness: Some(_), .. }),
        "c2==cur_clk s_until_with must compile: {:?}",
        out_uic[3]
    );
}
