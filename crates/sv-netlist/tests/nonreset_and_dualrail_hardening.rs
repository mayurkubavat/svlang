//! Adversarial regression tests for Wave 1 Phase A hardening in `sv-netlist`:
//! - NR-9: `TwoStateInitPolicy` (`IeeeZero` vs `HardwareFree`), `x_sources.uninit_states`, and dual-rail 2-state init.
//! - NR-4: `Memory::default_init` propagation through `lower_dual_rail` and `blast_memories`.
//! - NR-5: `build_sec_miter` `TwoState` mode cycle-0 equality assumptions on matched uninitialized flops.
//! - SVL-C3: `blast_memories` write-port `hit` 2-state coercion (X/Z address or enable is a no-op under `lower_dual_rail`).
//! - SVL-C5: `dual_rail` `prop_expr_values` and `tristate_buses` coerce `1'bz` (`v=1, u=1`) to `0`.
//! - SVL-M1: `dual_rail` 4-state `$past` / `$rose` / `$fell` / `$stable` / `$changed` pre-history X initialization.

use std::collections::HashMap;

use sv_netlist::{
    build_sec_miter, lower_dual_rail, lower_trees, BranchXMode, CheckKind, DualRailConfig, LowerConfig, NetOp, Netlist,
    SecComparisonMode, SecMiterConfig, TwoStateInitPolicy, ValueId, ValueKind,
};
use sv_semantic::SampledKind;
use sv_syntax::{parse_source, Options};

fn lower_with(src: &str, cfg: &LowerConfig) -> Netlist {
    let tree = parse_source(src, "test.sv", Options::default());
    lower_trees(&[tree], &[], &[], cfg).unwrap_netlist()
}

fn mask_u64(w: u32) -> u64 {
    if w >= 64 {
        u64::MAX
    } else {
        (1u64 << w) - 1
    }
}

/// Minimal cycle-accurate 2-state evaluator for pure 2-state (including dual-rail) `Netlist`s.
struct Sim2<'a> {
    nl: &'a Netlist,
    states: Vec<u64>,
    past: Vec<Vec<u64>>,
}

impl<'a> Sim2<'a> {
    fn new(nl: &'a Netlist) -> Self {
        let states = nl
            .states
            .iter()
            .map(|st| st.init.as_ref().map_or(0, |cv| cv.bits_v().to_i128().unwrap_or(0) as u64 & mask_u64(st.width)))
            .collect();
        let past = nl.sampled.iter().map(|sn| vec![0u64; sn.depth.max(1) as usize]).collect();
        Self { nl, states, past }
    }

    fn eval_values(&self, inputs: &HashMap<&str, u64>) -> Vec<u64> {
        let mut vals = vec![0u64; self.nl.values.len()];
        for (i, vn) in self.nl.values.iter().enumerate() {
            let m = mask_u64(vn.width);
            vals[i] = match &vn.kind {
                ValueKind::Input(pi) => inputs.get(self.nl.inputs[*pi].name.as_str()).copied().unwrap_or(0) & m,
                ValueKind::Const(cv) => (cv.bits_v().to_i128().unwrap_or(0) as u64) & m,
                ValueKind::StateOut(sid) => self.states[sid.0 as usize] & m,
                ValueKind::Undriven(_) => 0,
                ValueKind::Sampled(si) => {
                    let sn = &self.nl.sampled[*si];
                    match sn.kind {
                        SampledKind::Sampled => vals[sn.expr.0 as usize] & m,
                        SampledKind::Past => *self.past[*si].last().unwrap_or(&0) & m,
                        SampledKind::Rose => {
                            let cur = vals[sn.expr.0 as usize] & 1;
                            let prev = *self.past[*si].last().unwrap_or(&0) & 1;
                            u64::from(prev == 0 && cur == 1)
                        }
                        SampledKind::Fell => {
                            let cur = vals[sn.expr.0 as usize] & 1;
                            let prev = *self.past[*si].last().unwrap_or(&0) & 1;
                            u64::from(prev == 1 && cur == 0)
                        }
                        SampledKind::Stable => {
                            let cur = vals[sn.expr.0 as usize];
                            let prev = *self.past[*si].last().unwrap_or(&0);
                            u64::from(cur == prev)
                        }
                        SampledKind::Changed => {
                            let cur = vals[sn.expr.0 as usize];
                            let prev = *self.past[*si].last().unwrap_or(&0);
                            u64::from(cur != prev)
                        }
                    }
                }
                ValueKind::MemRead { .. } => panic!("unexpected unblasted MemRead in Sim2"),
                ValueKind::ClockEdge(_) => 1,
                ValueKind::Op { op, args } => {
                    let a = |k: usize| vals[args[k].0 as usize];
                    match op {
                        NetOp::Not => (!a(0)) & m,
                        NetOp::And => (a(0) & a(1)) & m,
                        NetOp::Or => (a(0) | a(1)) & m,
                        NetOp::Xor => (a(0) ^ a(1)) & m,
                        NetOp::Xnor => (!(a(0) ^ a(1))) & m,
                        NetOp::Add => a(0).wrapping_add(a(1)) & m,
                        NetOp::Sub => a(0).wrapping_sub(a(1)) & m,
                        NetOp::Eq => u64::from(a(0) == a(1)),
                        NetOp::Neq => u64::from(a(0) != a(1)),
                        NetOp::ULt => u64::from(a(0) < a(1)),
                        NetOp::ULe => u64::from(a(0) <= a(1)),
                        NetOp::SLt | NetOp::SLe => {
                            let aw = self.nl.value(args[0]).width;
                            let sext = |x: u64| -> i64 {
                                if aw >= 64 {
                                    x as i64
                                } else {
                                    let sh = 64 - aw;
                                    ((x << sh) as i64) >> sh
                                }
                            };
                            if matches!(op, NetOp::SLt) {
                                u64::from(sext(a(0)) < sext(a(1)))
                            } else {
                                u64::from(sext(a(0)) <= sext(a(1)))
                            }
                        }
                        NetOp::SignExt { .. } => {
                            let aw = self.nl.value(args[0]).width;
                            let sh = 64u32.saturating_sub(aw);
                            (((a(0) << sh) as i64) >> sh) as u64 & m
                        }
                        NetOp::RedOr => u64::from(a(0) != 0),
                        NetOp::RedAnd => {
                            let aw = self.nl.value(args[0]).width;
                            u64::from((a(0) & mask_u64(aw)) == mask_u64(aw))
                        }
                        NetOp::LogNot => u64::from(a(0) == 0),
                        NetOp::LogAnd => u64::from(a(0) != 0 && a(1) != 0),
                        NetOp::LogOr => u64::from(a(0) != 0 || a(1) != 0),
                        NetOp::Mux => {
                            if a(0) != 0 {
                                a(1) & m
                            } else {
                                a(2) & m
                            }
                        }
                        NetOp::Slice { hi, lo } => (a(0) >> lo) & mask_u64(hi - lo + 1),
                        NetOp::ZeroExt { .. } => a(0) & m,
                        NetOp::CastFourState { .. } => a(0) & m,
                        NetOp::Concat => {
                            let mut acc = 0u64;
                            for &arg in args {
                                let aw = self.nl.value(arg).width;
                                acc = (acc << aw) | (vals[arg.0 as usize] & mask_u64(aw));
                            }
                            acc & m
                        }
                        other => panic!("unsupported NetOp in Sim2: {other:?}"),
                    }
                }
            };
        }
        vals
    }

    fn eval_out(&self, vals: &[u64], name: &str) -> u64 {
        let po = self.nl.outputs.iter().find(|o| o.name == name).unwrap_or_else(|| panic!("missing output {name}"));
        vals[po.value.0 as usize]
    }

    fn eval_val(&self, vals: &[u64], id: ValueId) -> u64 {
        vals[id.0 as usize]
    }

    fn step(&mut self, inputs: &HashMap<&str, u64>) -> Vec<u64> {
        let vals = self.eval_values(inputs);
        let next_states: Vec<u64> =
            self.nl.states.iter().map(|st| vals[st.next.0 as usize] & mask_u64(st.width)).collect();
        for (si, sn) in self.nl.sampled.iter().enumerate() {
            let gate_ok = sn.gate.is_none_or(|g| vals[g.0 as usize] != 0);
            if gate_ok && !self.past[si].is_empty() {
                let sample = vals[sn.expr.0 as usize] & mask_u64(self.nl.value(sn.expr).width);
                let buf = &mut self.past[si];
                for k in (1..buf.len()).rev() {
                    buf[k] = buf[k - 1];
                }
                buf[0] = sample;
            }
        }
        self.states = next_states;
        vals
    }
}

#[test]
fn nr9_two_state_init_policy_and_x_sources_and_dual_rail() {
    let src = "\
module m(
    input  logic       clk,
    input  logic [7:0] d4,
    input  bit   [7:0] d2,
    output bit   [7:0] q2,
    output bit   [7:0] q2_init,
    output logic [7:0] q4,
    output bit   [3:0] st_a,
    output logic [3:0] st_b
);
    typedef struct {
        bit   [3:0] a;
        logic [3:0] b;
    } pair_t;

    bit   [7:0] r2;
    bit   [7:0] r2_init = 8'hA5;
    logic [7:0] r4;
    pair_t      p;

    always_ff @(posedge clk) begin
        r2      <= d2;
        r2_init <= d2;
        r4      <= d4;
        p.a     <= d2[3:0];
        p.b     <= d4[3:0];
    end

    assign q2      = r2;
    assign q2_init = r2_init;
    assign q4      = r4;
    assign st_a    = p.a;
    assign st_b    = p.b;
endmodule
";

    // Default policy: `TwoStateInitPolicy::IeeeZero` (IEEE 1800-2023 §6.8 Table 6-7).
    let cfg_ieee = LowerConfig::default();
    assert_eq!(cfg_ieee.two_state_init, TwoStateInitPolicy::IeeeZero);
    let nl_ieee = lower_with(src, &cfg_ieee);

    fn find_st<'a>(nl: &'a Netlist, name: &str) -> &'a sv_netlist::State {
        nl.states.iter().find(|s| s.name == name).unwrap()
    }
    let r2 = find_st(&nl_ieee, "m.r2");
    assert_eq!(r2.init.as_ref().map(|c| c.bits_v().to_i128()), Some(Some(0)));
    assert!(!r2.four_state);
    let r2_init = find_st(&nl_ieee, "m.r2_init");
    assert_eq!(r2_init.init.as_ref().map(|c| c.bits_v().to_i128()), Some(Some(0xA5)));
    let pa = find_st(&nl_ieee, "m.p.a");
    assert_eq!(pa.init.as_ref().map(|c| c.bits_v().to_i128()), Some(Some(0)));
    assert!(find_st(&nl_ieee, "m.r4").init.is_none());
    assert!(find_st(&nl_ieee, "m.p.b").init.is_none());

    let xs_ieee: Vec<&str> = nl_ieee.x_source_manifest().uninit_states.iter().map(|u| u.name.as_str()).collect();
    assert_eq!(xs_ieee, vec!["m.r4", "m.p.b"]);

    // `TwoStateInitPolicy::HardwareFree`: 2-state flops have `init == None`, but NEVER enter `x_sources.uninit_states`.
    let cfg_hw = LowerConfig { two_state_init: TwoStateInitPolicy::HardwareFree, ..Default::default() };
    let nl_hw = lower_with(src, &cfg_hw);
    assert!(find_st(&nl_hw, "m.r2").init.is_none());
    assert!(find_st(&nl_hw, "m.p.a").init.is_none());
    assert_eq!(find_st(&nl_hw, "m.r2_init").init.as_ref().map(|c| c.bits_v().to_i128()), Some(Some(0xA5)));
    let xs_hw: Vec<&str> = nl_hw.x_source_manifest().uninit_states.iter().map(|u| u.name.as_str()).collect();
    assert_eq!(xs_hw, vec!["m.r4", "m.p.b"], "2-state flops must never enter x_sources.uninit_states");

    // Dual-rail with `preserve_two_state = false` under `HardwareFree`:
    // 2-state `r2$v` stays `init == None` (free 2-state) while `r2$u` initializes to `0` (NEVER X!).
    let dr_hw =
        lower_dual_rail(&nl_hw, &DualRailConfig { branch_mode: BranchXMode::TMerge, preserve_two_state: false });
    assert!(find_st(&dr_hw, "m.r2$v").init.is_none());
    assert_eq!(find_st(&dr_hw, "m.r2$u").init.as_ref().map(|c| c.bits_v().to_i128()), Some(Some(0)));
    assert_eq!(find_st(&dr_hw, "m.r4$v").init.as_ref().map(|c| c.bits_v().to_i128()), Some(Some(0)));
    assert_eq!(find_st(&dr_hw, "m.r4$u").init.as_ref().map(|c| c.bits_v().to_i128()), Some(Some(0xFF)));
}

#[test]
fn nr4_dual_rail_memory_default_init_and_blast_memories() {
    let src = "\
module mem_init(
    input  logic       clk, we,
    input  logic [1:0] wa, ra,
    input  logic [7:0] wd,
    output logic [7:0] rd
);
    logic [7:0] mem [0:3];
    initial mem[1] = 8'h5A;
    always_ff @(posedge clk) begin
        if (we) mem[wa] <= wd;
    end
    assign rd = mem[ra];
endmodule
";
    let nl = lower_with(src, &LowerConfig::default());
    assert_eq!(nl.memories.len(), 1);
    assert!(nl.memories[0].default_init.is_none());

    let dr = lower_dual_rail(&nl, &DualRailConfig::default());
    assert_eq!(dr.memories.len(), 2);
    let mv = dr.memories.iter().find(|m| m.name == "mem_init.mem$v").unwrap();
    let mu = dr.memories.iter().find(|m| m.name == "mem_init.mem$u").unwrap();
    assert_eq!(mv.default_init.as_ref().map(|c| c.bits_v().to_i128()), Some(Some(0)));
    assert_eq!(mu.default_init.as_ref().map(|c| c.bits_v().to_i128()), Some(Some(0xFF)));
    assert_eq!(mv.init.len(), 1);
    assert_eq!(mv.init[0].0, 1);
    assert_eq!(mv.init[0].1.bits_v().to_i128(), Some(0x5A));
    assert_eq!(mu.init[0].0, 1);
    assert_eq!(mu.init[0].1.bits_v().to_i128(), Some(0));

    let dumped = dr.dump();
    assert!(dumped.contains("default_init=8'b11111111"), "missing default_init in dump:\n{dumped}");

    // Blasting the dual-rail netlist must propagate `default_init` to every uninitialized word!
    let mut blasted = dr.clone();
    blasted.blast_memories(8);
    assert!(blasted.memories.is_empty());
    for w_idx in 0..4 {
        let sv = blasted.states.iter().find(|s| s.name == format!("mem_init.mem$v[{w_idx}]")).unwrap();
        let su = blasted.states.iter().find(|s| s.name == format!("mem_init.mem$u[{w_idx}]")).unwrap();
        if w_idx == 1 {
            assert_eq!(sv.init.as_ref().map(|c| c.bits_v().to_i128()), Some(Some(0x5A)));
            assert_eq!(su.init.as_ref().map(|c| c.bits_v().to_i128()), Some(Some(0)));
        } else {
            assert_eq!(sv.init.as_ref().map(|c| c.bits_v().to_i128()), Some(Some(0)));
            assert_eq!(su.init.as_ref().map(|c| c.bits_v().to_i128()), Some(Some(0xFF)));
        }
    }
}

#[test]
fn svl_c3_blasted_memory_xz_write_addr_or_enable_is_noop_under_dual_rail() {
    let src = "\
module ram4(
    input  logic       clk, we,
    input  logic [1:0] wa, ra,
    input  logic [7:0] wd,
    output logic [7:0] rd
);
    logic [7:0] mem [0:3];
    initial begin
        mem[0] = 8'h11;
        mem[1] = 8'h22;
        mem[2] = 8'h33;
        mem[3] = 8'h44;
    end
    always_ff @(posedge clk) begin
        if (we) mem[wa] <= wd;
    end
    assign rd = mem[ra];
endmodule
";
    for mode in [BranchXMode::IeeeOptimistic, BranchXMode::TMerge, BranchXMode::XMerge] {
        let cfg = LowerConfig {
            blast_memories_up_to: Some(8),
            allow_four_state_ops: true,
            branch_x_mode: mode,
            ..Default::default()
        };
        let nl = lower_with(src, &cfg);
        let dr = lower_dual_rail(&nl, &DualRailConfig { branch_mode: mode, preserve_two_state: true });
        let mut sim = Sim2::new(&dr);

        let check_all = |sim: &Sim2, expected: [u64; 4], tag: &str| {
            for (addr, &want) in expected.iter().enumerate() {
                let ins = HashMap::from([("ra$v", addr as u64), ("ra$u", 0)]);
                let vals = sim.eval_values(&ins);
                assert_eq!(sim.eval_out(&vals, "rd$v"), want, "{mode:?} {tag} word[{addr}] $v");
                assert_eq!(sim.eval_out(&vals, "rd$u"), 0, "{mode:?} {tag} word[{addr}] $u must stay known");
            }
        };

        check_all(&sim, [0x11, 0x22, 0x33, 0x44], "initial");

        // Write with X in write address (`wa = 2'b0x`): MUST be a no-op!
        sim.step(&HashMap::from([
            ("we$v", 1),
            ("we$u", 0),
            ("wa$v", 0b00),
            ("wa$u", 0b01),
            ("wd$v", 0xFF),
            ("wd$u", 0),
        ]));
        check_all(&sim, [0x11, 0x22, 0x33, 0x44], "after X write addr");

        // Write with X in write enable (`we = 1'bx`): MUST be a no-op!
        sim.step(&HashMap::from([("we$v", 0), ("we$u", 1), ("wa$v", 1), ("wa$u", 0), ("wd$v", 0xEE), ("wd$u", 0)]));
        check_all(&sim, [0x11, 0x22, 0x33, 0x44], "after X write enable");

        // Write with Z in write enable (`we = 1'bz`): MUST be a no-op!
        sim.step(&HashMap::from([("we$v", 1), ("we$u", 1), ("wa$v", 2), ("wa$u", 0), ("wd$v", 0xDD), ("wd$u", 0)]));
        check_all(&sim, [0x11, 0x22, 0x33, 0x44], "after Z write enable");

        // Known valid write to word 2: MUST succeed cleanly!
        sim.step(&HashMap::from([("we$v", 1), ("we$u", 0), ("wa$v", 2), ("wa$u", 0), ("wd$v", 0x99), ("wd$u", 0)]));
        check_all(&sim, [0x11, 0x22, 0x99, 0x44], "after valid write");
    }
}

#[test]
fn svl_c5_dual_rail_prop_expr_values_and_tristate_buses_coerce_z_to_zero() {
    let src = "\
module tri_and_sva(
    input  logic clk,
    input  logic en1, en2,
    input  logic d1, d2,
    input  logic p_sig,
    output logic bus_out
);
    wire bus;
    assign bus = en1 ? d1 : 1'bz;
    assign bus = en2 ? d2 : 1'bz;
    assign bus_out = bus;

    p_z: assert property (@(posedge clk) p_sig);
endmodule
";
    let cfg = LowerConfig { allow_four_state_ops: true, ..Default::default() };
    let nl = lower_with(src, &cfg);
    assert_eq!(nl.tristate_buses.len(), 1);
    assert_eq!(nl.properties.len(), 1);

    let dr = lower_dual_rail(&nl, &DualRailConfig::default());
    let sim = Sim2::new(&dr);

    // 1. Tristate bus `any_enable` and `conflict` when enables are `1'bz` (`v=1, u=1`):
    //    must coerce to `0`, NOT `1`!
    let tb = &dr.tristate_buses[0];
    let vals_z = sim.eval_values(&HashMap::from([
        ("en1$v", 1),
        ("en1$u", 1), // 1'bz
        ("en2$v", 1),
        ("en2$u", 1), // 1'bz
        ("d1$v", 1),
        ("d1$u", 0),
        ("d2$v", 0),
        ("d2$u", 0),
        ("p_sig$v", 1),
        ("p_sig$u", 1), // 1'bz
    ]));
    assert_eq!(sim.eval_val(&vals_z, tb.any_enable), 0, "1'bz enable must coerce to 0 in tristate any_enable");
    if let Some(conf) = tb.conflict {
        assert_eq!(sim.eval_val(&vals_z, conf), 0, "1'bz enables must not report contention");
    }

    // 2. `prop_expr_values` for `p_sig`: `1'bz` (`v=1, u=1`) must evaluate to `0` (IEEE §16.6),
    //    while known `1'b1` (`v=1, u=0`) evaluates to `1`.
    let prop_val = dr
        .prop_expr_values
        .iter()
        .filter_map(|&v| v)
        .find(|&v| {
            let vals_1 = sim.eval_values(&HashMap::from([("p_sig$v", 1), ("p_sig$u", 0)]));
            let vals_0 = sim.eval_values(&HashMap::from([("p_sig$v", 0), ("p_sig$u", 0)]));
            sim.eval_val(&vals_1, v) == 1 && sim.eval_val(&vals_0, v) == 0
        })
        .expect("expected lowered prop_expr_value for p_sig");
    assert_eq!(sim.eval_val(&vals_z, prop_val), 0, "1'bz in prop_expr_values must coerce to 0");
}

#[test]
fn nr5_sec_miter_two_state_equates_matched_uninit_flops_on_first_step() {
    let spec_src = "\
module spec(input logic clk, input logic [7:0] d, output logic [7:0] q);
    logic [7:0] r;
    always_ff @(posedge clk) r <= r + d;
    assign q = r;
endmodule
";
    let impl_src = "\
module impl_m(input logic clk, input logic [7:0] d, output logic [7:0] q);
    logic [7:0] r;
    always_ff @(posedge clk) r <= d + r;
    assign q = r;
endmodule
";
    let spec_nl = lower_with(spec_src, &LowerConfig::default());
    let impl_nl = lower_with(impl_src, &LowerConfig::default());
    let res = build_sec_miter(
        &spec_nl,
        &impl_nl,
        &SecMiterConfig { mode: SecComparisonMode::TwoState, ..Default::default() },
    )
    .expect("build TwoState SEC miter");

    let first_step = res
        .miter
        .states
        .iter()
        .find(|s| s.name == "sec._first_step")
        .expect("TwoState SEC miter with matched uninit flops must allocate sec._first_step");
    assert_eq!(first_step.width, 1);
    assert_eq!(first_step.init.as_ref().map(|c| c.bits_v().to_i128()), Some(Some(1)));
    assert!(matches!(res.miter.value(first_step.next).kind, ValueKind::Const(ref c) if c.bits_v().is_zero()));

    let init_assume = res
        .miter
        .checks
        .iter()
        .find(|c| c.kind == CheckKind::Assume && c.enable == first_step.out)
        .expect("expected cycle-0 Assume equating spec.r == impl.r");
    assert!(init_assume.label.as_deref().is_some_and(|l| l.contains("init_eq_r")));

    // Mismatched init (`spec` initialized, `impl` uninitialized) must NOT emit an init_eq assume.
    let spec_init_src = "\
module spec(input logic clk, input logic [7:0] d, output logic [7:0] q);
    logic [7:0] r = 8'd0;
    always_ff @(posedge clk) r <= r + d;
    assign q = r;
endmodule
";
    let spec_init_nl = lower_with(spec_init_src, &LowerConfig::default());
    let res_mismatch = build_sec_miter(
        &spec_init_nl,
        &impl_nl,
        &SecMiterConfig { mode: SecComparisonMode::TwoState, ..Default::default() },
    )
    .expect("build TwoState SEC miter with mismatched init");
    assert!(
        !res_mismatch.miter.states.iter().any(|s| s.name == "sec._first_step"),
        "must not equate states when only one has init == None"
    );

    // Non-zero latency offset (`latency_offset != 0`) must NOT emit cycle-0 init_eq assume.
    let res_retimed = build_sec_miter(
        &spec_nl,
        &impl_nl,
        &SecMiterConfig { mode: SecComparisonMode::TwoState, impl_latency_offset: 1, ..Default::default() },
    )
    .expect("build retimed TwoState SEC miter");
    assert!(
        !res_retimed.miter.states.iter().any(|s| s.name == "sec._first_step"),
        "must not equate states across non-zero latency_offset"
    );
}

#[test]
fn svl_m1_dual_rail_sampled_past_and_rose_fell_stable_initialize_to_x_for_4state() {
    let src = "\
module smp(
    input  logic       clk,
    input  logic [3:0] d4,
    input  logic       b4,
    input  bit   [3:0] d2,
    output logic [3:0] p4,
    output bit   [3:0] p2,
    output logic       rose_b,
    output logic       fell_b,
    output logic       stable_d4
);
    always_ff @(posedge clk) begin
        p4        <= $past(d4, 2);
        p2        <= $past(d2, 1);
        rose_b    <= $rose(b4);
        fell_b    <= $fell(b4);
        stable_d4 <= $stable(d4);
    end
endmodule
";
    let nl = lower_with(src, &LowerConfig { allow_four_state_ops: true, ..Default::default() });
    let dr = lower_dual_rail(&nl, &DualRailConfig::default());
    let mut sim = Sim2::new(&dr);

    // Cycle 0: d4 = 4'd0 (known), b4 = 1'b0 (known), d2 = 4'd7.
    // Before cycle 0, 4-state `$past(d4, 2)` is X (`v=0, u=0xF`), 2-state `$past(d2, 1)` is `0`,
    // `$fell(1'b0)` from X -> 0 is `1` (IEEE §16.9.3), `$rose(1'b0)` is `0`, `$stable(4'd0)` from X -> 0 is `0`!
    sim.step(&HashMap::from([("d4$v", 0), ("d4$u", 0), ("b4$v", 0), ("b4$u", 0), ("d2", 7)]));
    let v1 = sim.eval_values(&HashMap::from([("d4$v", 5), ("d4$u", 0), ("b4$v", 1), ("b4$u", 0), ("d2", 9)]));
    assert_eq!(sim.eval_out(&v1, "p4$v"), 0);
    assert_eq!(sim.eval_out(&v1, "p4$u"), 0xF, "cycle-0 $past(d4, 2) must be all-X");
    assert_eq!(sim.eval_out(&v1, "p2"), 0, "cycle-0 2-state $past(d2, 1) must be 0");
    assert_eq!(sim.eval_out(&v1, "rose_b$v"), 0);
    assert_eq!(sim.eval_out(&v1, "fell_b$v"), 1, "X -> 0 on 4-state b4 must be $fell == 1");
    assert_eq!(sim.eval_out(&v1, "stable_d4$v"), 0, "X -> 0 on 4-state d4 must be $stable == 0");

    // Cycle 1: d4 = 5 (known), b4 = 1 (0 -> 1 => $rose == 1), d2 = 9 ($past(d2,1) == 7).
    // `$past(d4, 2)` is STILL X at cycle 1 (depth = 2)!
    sim.step(&HashMap::from([("d4$v", 5), ("d4$u", 0), ("b4$v", 1), ("b4$u", 0), ("d2", 9)]));
    let v2 = sim.eval_values(&HashMap::from([("d4$v", 5), ("d4$u", 0), ("b4$v", 1), ("b4$u", 0), ("d2", 3)]));
    assert_eq!(sim.eval_out(&v2, "p4$u"), 0xF, "cycle-1 $past(d4, 2) must still be all-X");
    assert_eq!(sim.eval_out(&v2, "p2"), 7, "cycle-1 $past(d2, 1) must equal cycle-0 d2");
    assert_eq!(sim.eval_out(&v2, "rose_b$v"), 1, "0 -> 1 must be $rose == 1");
    assert_eq!(sim.eval_out(&v2, "fell_b$v"), 0);
    assert_eq!(sim.eval_out(&v2, "stable_d4$v"), 0);

    // Cycle 2: d4 = 5 (5 -> 5 => $stable == 1); `$past(d4, 2)` now reads cycle-0 d4 = (0, 0)!
    sim.step(&HashMap::from([("d4$v", 5), ("d4$u", 0), ("b4$v", 1), ("b4$u", 0), ("d2", 3)]));
    let v3 = sim.eval_values(&HashMap::new());
    assert_eq!(sim.eval_out(&v3, "p4$v"), 0);
    assert_eq!(sim.eval_out(&v3, "p4$u"), 0, "cycle-2 $past(d4, 2) must now be known cycle-0 d4");
    assert_eq!(sim.eval_out(&v3, "stable_d4$v"), 1, "5 -> 5 must be $stable == 1");
}

#[test]
fn review_r2_must_fix_6_multiclock_two_state_sec_miter_not_vacuous_and_partial_x_init() {
    // Spec and buggy impl with TWO clocks (`clk_slow`, `clk_fast`) and uninitialized flops:
    // `impl` has a bug on `clk_fast` (`r_fast - d_fast` instead of `r_fast + d_fast`).
    let spec_src = "\
module spec(
    input  logic       clk_slow,
    input  logic       clk_fast,
    input  logic [7:0] d_slow,
    input  logic [7:0] d_fast,
    output logic [7:0] q_slow,
    output logic [7:0] q_fast
);
    logic [7:0] r_slow;
    logic [7:0] r_fast;
    always_ff @(posedge clk_slow) r_slow <= r_slow + d_slow;
    always_ff @(posedge clk_fast) r_fast <= r_fast + d_fast;
    assign q_slow = r_slow;
    assign q_fast = r_fast;
endmodule
";
    let impl_src = "\
module impl_m(
    input  logic       clk_slow,
    input  logic       clk_fast,
    input  logic [7:0] d_slow,
    input  logic [7:0] d_fast,
    output logic [7:0] q_slow,
    output logic [7:0] q_fast
);
    logic [7:0] r_slow;
    logic [7:0] r_fast;
    always_ff @(posedge clk_slow) r_slow <= r_slow + d_slow;
    always_ff @(posedge clk_fast) r_fast <= r_fast - d_fast;
    assign q_slow = r_slow;
    assign q_fast = r_fast;
endmodule
";
    let spec_nl = lower_with(spec_src, &LowerConfig::default());
    let impl_nl = lower_with(impl_src, &LowerConfig::default());
    let res = build_sec_miter(
        &spec_nl,
        &impl_nl,
        &SecMiterConfig { mode: SecComparisonMode::TwoState, ..Default::default() },
    )
    .expect("build multi-clock TwoState SEC miter");

    let clk_slow_val = res.miter.inputs.iter().find(|p| p.name == "clk_slow").unwrap().value;
    let clk_fast_val = res.miter.inputs.iter().find(|p| p.name == "clk_fast").unwrap().value;

    // Must allocate TWO distinct per-clock first-step latches!
    let fs_latches: Vec<_> = res.miter.states.iter().filter(|s| s.name.starts_with("sec._first_step")).collect();
    assert_eq!(fs_latches.len(), 2, "expected 2 per-clock first_step latches, got {fs_latches:?}");
    let fs_slow = fs_latches
        .iter()
        .find(|s| s.clock == Some(sv_netlist::ClockSpec::simple(clk_slow_val, sv_netlist::Edge::Posedge)))
        .expect("missing first_step latch on clk_slow");
    let fs_fast = fs_latches
        .iter()
        .find(|s| s.clock == Some(sv_netlist::ClockSpec::simple(clk_fast_val, sv_netlist::Edge::Posedge)))
        .expect("missing first_step latch on clk_fast");

    // Verify `init_eq_r_slow` is gated by `fs_slow` and `init_eq_r_fast` is gated by `fs_fast`!
    let assume_slow = res
        .miter
        .checks
        .iter()
        .find(|c| c.kind == CheckKind::Assume && c.label.as_deref() == Some("sec.init_eq_r_slow"))
        .expect("missing sec.init_eq_r_slow");
    let assume_fast = res
        .miter
        .checks
        .iter()
        .find(|c| c.kind == CheckKind::Assume && c.label.as_deref() == Some("sec.init_eq_r_fast"))
        .expect("missing sec.init_eq_r_fast");
    assert_eq!(assume_slow.enable, fs_slow.out);
    assert_eq!(assume_fast.enable, fs_fast.out);

    // Multi-clock simulation: step ONLY `clk_fast` with `d_fast = 1` (while `clk_slow` has NOT ticked!).
    // Start all uninit flops from `0x10` (so cycle-0 assumes hold).
    let mut sim = Sim2::new(&res.miter);
    for (idx, st) in res.miter.states.iter().enumerate() {
        if st.init.is_none() {
            sim.states[idx] = 0x10;
        }
    }
    let inputs = HashMap::from([("d_slow", 0u64), ("d_fast", 1u64)]);
    // Cycle 0: both assumptions hold, both asserts pass (`0x10 == 0x10`).
    let v0 = sim.eval_values(&inputs);
    for chk in &res.miter.checks {
        if chk.kind == CheckKind::Assume && v0[chk.enable.0 as usize] != 0 {
            assert_ne!(v0[chk.expr.0 as usize], 0, "cycle 0 assume {:?} failed", chk.label);
        }
    }
    // Tick ONLY `clk_fast` (leave `clk_slow` states untouched!):
    let next_states: Vec<u64> = res
        .miter
        .states
        .iter()
        .enumerate()
        .map(|(i, st)| {
            if st.clock == Some(sv_netlist::ClockSpec::simple(clk_fast_val, sv_netlist::Edge::Posedge)) {
                v0[st.next.0 as usize] & mask_u64(st.width)
            } else {
                sim.states[i]
            }
        })
        .collect();
    sim.states = next_states;

    // Cycle 1 (after clk_fast edge, BEFORE any clk_slow edge):
    // - ALL active `Assume` checks MUST STILL HOLD (NOT vacuous!): `fs_fast` is now 0, `fs_slow` is still 1 with `r_slow` unchanged!
    // - `sec.eq_q_fast` MUST FAIL (`0x11 != 0x0F`), proving the buggy impl is caught!
    let v1 = sim.eval_values(&inputs);
    for chk in &res.miter.checks {
        if chk.kind == CheckKind::Assume && v1[chk.enable.0 as usize] != 0 {
            assert_ne!(
                v1[chk.expr.0 as usize], 0,
                "non-vacuity violated: assume {:?} failed after clk_fast!",
                chk.label
            );
        }
    }
    let q_fast_assert = res
        .miter
        .checks
        .iter()
        .find(|c| c.kind == CheckKind::Assert && c.label.as_deref() == Some("sec.eq_q_fast"))
        .expect("missing sec.eq_q_fast assert");
    assert_ne!(v1[q_fast_assert.enable.0 as usize], 0);
    assert_eq!(v1[q_fast_assert.expr.0 as usize], 0, "buggy impl on clk_fast MUST fail sec.eq_q_fast!");

    // NICE-TO-HAVE #6: identical partial-X initializers (`8'b1010_xxxx`) ARE equated, while differing
    // partial-X initializers (`8'b1010_xxxx` vs `8'b0101_xxxx`) and mismatched clocks are NOT equated!
    let px_spec = "\
module spec(input logic clk1, clk2, input logic [7:0] d, output logic [7:0] q);
    logic [7:0] p_same = 8'b1010_xxxx;
    logic [7:0] p_diff = 8'b1010_xxxx;
    logic [7:0] c_diff;
    always_ff @(posedge clk1) begin p_same <= p_same ^ d; p_diff <= p_diff ^ d; c_diff <= c_diff ^ d; end
    assign q = p_same ^ p_diff ^ c_diff;
endmodule
";
    let px_impl = "\
module impl_m(input logic clk1, clk2, input logic [7:0] d, output logic [7:0] q);
    logic [7:0] p_same = 8'b1010_xxxx;
    logic [7:0] p_diff = 8'b0101_xxxx;
    logic [7:0] c_diff;
    always_ff @(posedge clk1) begin p_same <= p_same ^ d; p_diff <= p_diff ^ d; end
    always_ff @(posedge clk2) c_diff <= c_diff ^ d;
    assign q = p_same ^ p_diff ^ c_diff;
endmodule
";
    let px_s_nl = lower_with(px_spec, &LowerConfig::default());
    let px_i_nl = lower_with(px_impl, &LowerConfig::default());
    let px_res = build_sec_miter(
        &px_s_nl,
        &px_i_nl,
        &SecMiterConfig { mode: SecComparisonMode::TwoState, ..Default::default() },
    )
    .expect("build partial-X SEC miter");
    let assume_labels: Vec<&str> =
        px_res.miter.checks.iter().filter(|c| c.kind == CheckKind::Assume).filter_map(|c| c.label.as_deref()).collect();
    assert!(
        assume_labels.contains(&"sec.init_eq_p_same"),
        "identical partial-X pair must be equated: {assume_labels:?}"
    );
    assert!(
        !assume_labels.contains(&"sec.init_eq_p_diff"),
        "differing partial-X pair must NOT be equated: {assume_labels:?}"
    );
    assert!(
        !assume_labels.contains(&"sec.init_eq_c_diff"),
        "mismatched-clock pair must NOT be equated: {assume_labels:?}"
    );
    assert!(
        px_res.miter.states.iter().any(|s| s.name == "sec._first_step"),
        "single-clock eligible group must preserve name sec._first_step"
    );
}

#[test]
fn review_r2_must_fix_7_large_two_state_memory_gets_ieee_zero_default_init() {
    let src = "\
module big_mem(
    input  logic        clk,
    input  logic        we,
    input  logic [12:0] addr,
    input  bit   [7:0]  din,
    output bit   [7:0]  dout2,
    output logic [7:0]  dout4
);
    bit   [7:0] mem2 [0:8191];
    logic [7:0] mem4 [0:8191];
    always_ff @(posedge clk) begin
        if (we) begin
            mem2[addr] <= din;
            mem4[addr] <= din;
        end
    end
    assign dout2 = mem2[addr];
    assign dout4 = mem4[addr];
endmodule
";
    let nl_zero = lower_with(src, &LowerConfig { two_state_init: TwoStateInitPolicy::IeeeZero, ..Default::default() });
    assert_eq!(nl_zero.memories.len(), 2, "large arrays must lower as Memory");
    let m2 = nl_zero.memories.iter().find(|m| m.name.ends_with(".mem2")).expect("mem2");
    let m4 = nl_zero.memories.iter().find(|m| m.name.ends_with(".mem4")).expect("mem4");
    assert!(!m2.four_state);
    assert_eq!(
        m2.default_init.as_ref().map(|c| (c.w, c.bits_v().to_i128())),
        Some((8, Some(0))),
        "2-state Memory under IeeeZero must get default_init = 8'd0"
    );
    assert!(m4.four_state);
    assert!(m4.default_init.is_none(), "4-state Memory must keep default_init = None");

    let nl_sym =
        lower_with(src, &LowerConfig { two_state_init: TwoStateInitPolicy::HardwareFree, ..Default::default() });
    let m2_sym = nl_sym.memories.iter().find(|m| m.name.ends_with(".mem2")).expect("mem2 sym");
    assert!(m2_sym.default_init.is_none(), "2-state Memory under Symbolic must keep default_init = None");
}

#[test]
fn review_r3_must_fix_3_sec_miter_first_step_async_reset_avoids_vacuity() {
    // Case A: Shared async reset on uninitialized flop where `impl` has an async-reset value bug.
    // `sec._first_step` must inherit the async reset so asserting `arst` without a clock edge
    // clears `sec._first_step` to 0 instead of making `sec.init_eq_r` vacuous!
    let spec_a = "\
module spec(input logic clk, arst, input logic [7:0] d, output logic [7:0] q);
    logic [7:0] r;
    always_ff @(posedge clk or posedge arst) begin
        if (arst) r <= 8'h00;
        else      r <= d;
    end
    assign q = r;
endmodule
";
    let impl_a = "\
module impl_m(input logic clk, arst, input logic [7:0] d, output logic [7:0] q);
    logic [7:0] r;
    always_ff @(posedge clk or posedge arst) begin
        if (arst) r <= 8'hFF;
        else      r <= d;
    end
    assign q = r;
endmodule
";
    let s_nl_a = lower_with(spec_a, &LowerConfig::default());
    let i_nl_a = lower_with(impl_a, &LowerConfig::default());
    let res_a =
        build_sec_miter(&s_nl_a, &i_nl_a, &SecMiterConfig { mode: SecComparisonMode::TwoState, ..Default::default() })
            .expect("build async-reset SEC miter");

    let arst_val = res_a.miter.inputs.iter().find(|p| p.name == "arst").unwrap().value;
    let fs_a = res_a.miter.states.iter().find(|s| s.name == "sec._first_step").expect("single group keeps name");
    let fs_arst = fs_a.async_reset.expect("sec._first_step must attach matching AsyncReset");
    assert_eq!(fs_arst.signal, arst_val);
    assert!(fs_arst.active_high);

    // Step with `arst = 1` and NO `clk` edge (applying only async resets across states):
    let mut sim_a = Sim2::new(&res_a.miter);
    for (idx, st) in res_a.miter.states.iter().enumerate() {
        if st.init.is_none() {
            sim_a.states[idx] = 0x42;
        }
    }
    let inputs_rst = HashMap::from([("arst", 1u64), ("d", 0x11u64)]);
    let v0 = sim_a.eval_values(&inputs_rst);
    let next_states: Vec<u64> = res_a
        .miter
        .states
        .iter()
        .enumerate()
        .map(|(i, st)| {
            if let Some(ar) = st.async_reset {
                let active = (v0[ar.signal.0 as usize] != 0) == ar.active_high;
                if active {
                    return v0[ar.value.0 as usize] & mask_u64(st.width);
                }
            }
            sim_a.states[i]
        })
        .collect();
    sim_a.states = next_states;
    let v1 = sim_a.eval_values(&inputs_rst);
    // After async reset with NO clock edge:
    // - `sec._first_step` is now 0, so `sec.init_eq_r` is DISABLED (NOT vacuous!).
    // - `sec.eq_q` FAILS (`8'h00 != 8'hFF`), catching the async-reset bug!
    assert_eq!(v1[fs_a.out.0 as usize], 0, "sec._first_step must clear on async reset without a clock edge");
    for chk in &res_a.miter.checks {
        if chk.kind == CheckKind::Assume && v1[chk.enable.0 as usize] != 0 {
            assert_ne!(v1[chk.expr.0 as usize], 0, "assume {:?} became vacuous after async reset", chk.label);
        }
    }
    let eq_q = res_a
        .miter
        .checks
        .iter()
        .find(|c| c.kind == CheckKind::Assert && c.label.as_deref() == Some("sec.eq_q"))
        .expect("sec.eq_q");
    assert_eq!(v1[eq_q.expr.0 as usize], 0, "async-reset bug must fail sec.eq_q");

    // Case B: Two reset groups on the SAME clock — one pair has NO async reset (`r_plain`),
    // and one pair has DISTINCT async resets (`posedge arst_a` in spec vs `negedge arst_b_n` in impl).
    let spec_b = "\
module spec(input logic clk, arst_a, arst_b_n, input logic [7:0] d, output logic [7:0] q);
    logic [7:0] r_plain;
    logic [7:0] r_mix;
    always_ff @(posedge clk) r_plain <= r_plain ^ d;
    always_ff @(posedge clk or posedge arst_a) begin
        if (arst_a) r_mix <= 8'h00;
        else        r_mix <= r_mix ^ d;
    end
    assign q = r_plain ^ r_mix;
endmodule
";
    let impl_b = "\
module impl_m(input logic clk, arst_a, arst_b_n, input logic [7:0] d, output logic [7:0] q);
    logic [7:0] r_plain;
    logic [7:0] r_mix;
    always_ff @(posedge clk) r_plain <= r_plain ^ d;
    always_ff @(posedge clk or negedge arst_b_n) begin
        if (!arst_b_n) r_mix <= 8'h00;
        else           r_mix <= r_mix ^ d;
    end
    assign q = r_plain ^ r_mix;
endmodule
";
    let s_nl_b = lower_with(spec_b, &LowerConfig::default());
    let i_nl_b = lower_with(impl_b, &LowerConfig::default());
    let res_b =
        build_sec_miter(&s_nl_b, &i_nl_b, &SecMiterConfig { mode: SecComparisonMode::TwoState, ..Default::default() })
            .expect("build multi-reset-group SEC miter");

    let fs_b: Vec<_> = res_b.miter.states.iter().filter(|s| s.name.starts_with("sec._first_step")).collect();
    assert_eq!(fs_b.len(), 2, "distinct reset keys on same clock must allocate 2 first_step latches: {fs_b:?}");
    let fs_plain = fs_b.iter().find(|s| s.async_reset.is_none()).expect("plain group has no async reset");
    let fs_mix = fs_b.iter().find(|s| s.async_reset.is_some()).expect("mixed-reset group has combined async reset");
    let mix_ar = fs_mix.async_reset.unwrap();
    assert!(mix_ar.active_high, "combined distinct async reset must be normalized active_high = true");

    // Verify `mix_ar.signal == (arst_a || !arst_b_n)` across all 4 combinations:
    let sim_b = Sim2::new(&res_b.miter);
    for arst_a in 0..=1u64 {
        for arst_b_n in 0..=1u64 {
            let vals = sim_b.eval_values(&HashMap::from([("arst_a", arst_a), ("arst_b_n", arst_b_n), ("d", 0)]));
            let expected = u64::from(arst_a != 0 || arst_b_n == 0);
            assert_eq!(
                vals[mix_ar.signal.0 as usize], expected,
                "combined async reset mismatch for arst_a={arst_a}, arst_b_n={arst_b_n}"
            );
        }
    }
    let assume_plain = res_b
        .miter
        .checks
        .iter()
        .find(|c| c.kind == CheckKind::Assume && c.label.as_deref() == Some("sec.init_eq_r_plain"))
        .expect("sec.init_eq_r_plain");
    let assume_mix = res_b
        .miter
        .checks
        .iter()
        .find(|c| c.kind == CheckKind::Assume && c.label.as_deref() == Some("sec.init_eq_r_mix"))
        .expect("sec.init_eq_r_mix");
    assert_eq!(assume_plain.enable, fs_plain.out);
    assert_eq!(assume_mix.enable, fs_mix.out);
}
