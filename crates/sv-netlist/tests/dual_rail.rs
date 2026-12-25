//! Unit and integration tests for decision modifiers (`unique`/`unique0`/`priority`),
//! `BranchMux` metadata, `XSourceManifest`, and the pure `Netlist -> Netlist` dual-rail
//! 4-state lowering pass (`lower_dual_rail`).

mod sim;

use sim::{assert_topological_order, NetlistSim};
use sv_netlist::{
    lower_dual_rail, lower_trees, BranchOrigin, BranchXMode, DecisionModifier, DualRailConfig, LowerConfig, NetOp,
    Netlist, ValueKind,
};

fn lower_with(src: &str, cfg: &LowerConfig) -> Netlist {
    let tree = sv_syntax::parse_source(src, "test.sv", sv_syntax::Options::default());
    lower_trees(&[tree], &[], &[], cfg).unwrap_netlist()
}

fn assert_pure_two_state(nl: &Netlist) {
    assert_topological_order(nl);
    for v in &nl.values {
        assert!(!v.four_state, "dual-rail value v{} still marked four_state", v.id.0);
        match &v.kind {
            ValueKind::Const(c) => {
                assert!(c.known(), "dual-rail const v{} still has X/Z bits: {c:?}", v.id.0);
            }
            ValueKind::Op { op, .. } => {
                assert!(
                    !matches!(
                        op,
                        NetOp::IsUnknown
                            | NetOp::CaseEq
                            | NetOp::CaseNeq
                            | NetOp::WildEq { .. }
                            | NetOp::WildNeq { .. }
                            | NetOp::CastFourState { .. }
                    ),
                    "dual-rail netlist must not retain 4-state op {op:?} at v{}",
                    v.id.0
                );
            }
            _ => {}
        }
    }
    for s in &nl.states {
        assert!(!s.four_state, "dual-rail state {} still marked four_state", s.name);
        if let Some(init) = &s.init {
            assert!(init.known(), "dual-rail state {} init still has X/Z bits", s.name);
        }
    }
    for p in &nl.inputs {
        assert!(!p.four_state, "dual-rail input {} still marked four_state", p.name);
    }
    for o in &nl.outputs {
        assert!(!o.four_state, "dual-rail output {} still marked four_state", o.name);
    }
}

fn eval_comb_rails(nl: &Netlist, inputs: &[(&str, u64)], out: &str) -> (u64, u64) {
    let mut s = NetlistSim::new(nl);
    for &(name, val) in inputs {
        s.set_u(name, val.into());
    }
    let v = s.out_i(&format!("{out}$v")) as u64;
    let u = s.out_i(&format!("{out}$u")) as u64;
    (v, u)
}

#[test]
fn decision_modifier_preserved_on_if_and_case_and_distinct_from_ternary() {
    let src = "\
module mods(
    input  logic       c0, c1,
    input  logic [1:0] sel,
    input  logic [3:0] a, b, c, d,
    output logic [3:0] y_tern,
    output logic [3:0] y_if_plain,
    output logic [3:0] y_if_uniq,
    output logic [3:0] y_case_uniq0,
    output logic [3:0] y_case_prio
);
    assign y_tern = c0 ? a : b;

    always_comb begin
        if (c0) y_if_plain = a;
        else    y_if_plain = b;
    end

    always_comb begin
        unique if (c0)      y_if_uniq = a;
        else if (c1)        y_if_uniq = b;
        else                y_if_uniq = c;
    end

    always_comb begin
        y_case_uniq0 = d;
        unique0 case (sel)
            2'b00: y_case_uniq0 = a;
            2'b01: y_case_uniq0 = b;
        endcase
    end

    always_comb begin
        priority case (sel)
            2'b00:   y_case_prio = a;
            2'b01:   y_case_prio = b;
            default: y_case_prio = c;
        endcase
    end
endmodule
";
    let nl = lower_with(src, &LowerConfig::default());

    // Ternary output must NOT be recorded as a procedural BranchMux.
    let y_tern_vid = nl.outputs.iter().find(|o| o.name == "y_tern").unwrap().value;
    assert!(matches!(nl.value(y_tern_vid).kind, ValueKind::Op { op: NetOp::Mux, .. }));
    assert!(nl.branch_mux(y_tern_vid).is_none(), "ternary Mux must not be tagged as procedural BranchMux");

    // Plain `if`: BranchOrigin::If, DecisionModifier::None.
    let y_if_plain_vid = nl.outputs.iter().find(|o| o.name == "y_if_plain").unwrap().value;
    let bm_plain = nl.branch_mux(y_if_plain_vid).expect("plain if must record BranchMux");
    assert_eq!(bm_plain.origin, BranchOrigin::If);
    assert_eq!(bm_plain.modifier, DecisionModifier::None);
    assert_eq!(bm_plain.modifier.as_str(), "");

    // `unique if ... else if ...`: both outer and chained `else if` muxes inherit `Unique`.
    let y_if_uniq_vid = nl.outputs.iter().find(|o| o.name == "y_if_uniq").unwrap().value;
    let bm_uniq = nl.branch_mux(y_if_uniq_vid).expect("unique if must record BranchMux");
    assert_eq!(bm_uniq.origin, BranchOrigin::If);
    assert_eq!(bm_uniq.modifier, DecisionModifier::Unique);
    assert_eq!(bm_uniq.modifier.as_str(), "unique");
    if let ValueKind::Op { op: NetOp::Mux, args } = &nl.value(y_if_uniq_vid).kind {
        let chained = nl.branch_mux(args[2]).expect("chained else-if mux must record BranchMux");
        assert_eq!(chained.origin, BranchOrigin::If);
        assert_eq!(chained.modifier, DecisionModifier::Unique);
    } else {
        panic!("expected Mux for y_if_uniq");
    }

    // `unique0 case`: BranchOrigin::Case, DecisionModifier::Unique0.
    let y_case_u0_vid = nl.outputs.iter().find(|o| o.name == "y_case_uniq0").unwrap().value;
    let bm_u0 = nl.branch_mux(y_case_u0_vid).expect("unique0 case must record BranchMux");
    assert_eq!(bm_u0.origin, BranchOrigin::Case);
    assert_eq!(bm_u0.modifier, DecisionModifier::Unique0);
    assert_eq!(bm_u0.modifier.as_str(), "unique0");

    // `priority case`: BranchOrigin::Case, DecisionModifier::Priority.
    let y_case_pr_vid = nl.outputs.iter().find(|o| o.name == "y_case_prio").unwrap().value;
    let bm_pr = nl.branch_mux(y_case_pr_vid).expect("priority case must record BranchMux");
    assert_eq!(bm_pr.origin, BranchOrigin::Case);
    assert_eq!(bm_pr.modifier, DecisionModifier::Priority);
    assert_eq!(bm_pr.modifier.as_str(), "priority");
}

#[test]
fn x_source_manifest_tracks_uninit_states_x_consts_and_undriven() {
    let src = "\
module xs(
    input  logic       clk,
    input  logic [3:0] d,
    output logic [3:0] q_uninit,
    output logic [3:0] q_init,
    output logic [3:0] y_const,
    output logic [3:0] y_undrv,
    output logic [3:0] y_anyseq
);
    logic [3:0] r_uninit;
    logic [3:0] r_init = 4'd5;
    logic [3:0] w_undrv;
    (* anyseq *) logic [3:0] w_anyseq;

    always_ff @(posedge clk) begin
        r_uninit <= d;
        r_init   <= d;
    end

    assign q_uninit = r_uninit;
    assign q_init   = r_init;
    assign y_const  = d | 4'b10xz;
    assign y_undrv  = w_undrv;
    assign y_anyseq = w_anyseq;
endmodule
";
    let nl = lower_with(src, &LowerConfig::default());
    let m = nl.x_source_manifest();
    assert!(!m.is_empty());

    // Only `r_uninit` is uninitialized; `r_init = 4'd5` has a known initial value.
    assert_eq!(m.uninit_states.len(), 1);
    assert_eq!(m.uninit_states[0].name, "xs.r_uninit");
    assert_eq!(m.uninit_states[0].width, 4);
    assert!(m.uninit_states[0].four_state);
    assert!(!m.uninit_states[0].is_latch);

    // `4'b10xz` has 1 X bit and 1 Z bit.
    assert_eq!(m.x_const_inputs.len(), 1);
    assert_eq!(m.x_const_inputs[0].width, 4);
    assert_eq!(m.x_const_inputs[0].x_bits, 1);
    assert_eq!(m.x_const_inputs[0].z_bits, 1);

    // Plain undriven `w_undrv` is recorded; `(* anyseq *)` `w_anyseq` is excluded.
    assert_eq!(m.undriven_inputs.len(), 1);
    assert_eq!(m.undriven_inputs[0].signal, "xs.w_undrv");
    assert_eq!((m.undriven_inputs[0].hi, m.undriven_inputs[0].lo), (3, 0));
}

#[test]
fn dual_rail_isunknown_case_eq_wild_eq_and_cast() {
    let src = "\
module ops4(
    input  logic [3:0] a, b,
    input  bit   [3:0] k,
    output bit         u_a,
    output bit         u_k,
    output bit         ceq,
    output bit         cneq,
    output logic       weq,
    output logic       wneq,
    output bit   [3:0] cast2
);
    typedef bit [3:0] u4_t;
    assign u_a   = $isunknown(a);
    assign u_k   = $isunknown(k);
    assign ceq   = (a === b);
    assign cneq  = (a !== b);
    assign weq   = (a ==? 4'b1?0?);
    assign wneq  = (a !=? 4'b1?0?);
    assign cast2 = u4_t'(a);
endmodule
";
    let cfg4 = LowerConfig { allow_four_state_ops: true, ..LowerConfig::default() };
    let nl = lower_with(src, &cfg4);

    let dr = lower_dual_rail(&nl, &DualRailConfig::default());
    assert_pure_two_state(&dr);

    // `preserve_two_state: true` keeps `k`, `u_a`, `u_k`, `ceq`, `cneq`, `cast2` single-rail,
    // while 4-state `a`, `b`, `weq`, `wneq` get `$v`/`$u` rails.
    assert!(dr.inputs.iter().any(|p| p.name == "a$v"));
    assert!(dr.inputs.iter().any(|p| p.name == "a$u"));
    assert!(dr.inputs.iter().any(|p| p.name == "k"));
    assert!(!dr.inputs.iter().any(|p| p.name == "k$u"));

    // Verify `preserve_two_state: false` duplicates 2-state ports too.
    let dr_all = lower_dual_rail(&nl, &DualRailConfig { preserve_two_state: false, ..DualRailConfig::default() });
    assert_pure_two_state(&dr_all);
    assert!(dr_all.inputs.iter().any(|p| p.name == "k$v"));
    assert!(dr_all.inputs.iter().any(|p| p.name == "k$u"));

    let mut s = NetlistSim::new(&dr);

    // Case 1: a = 4'b1001 (v=9, u=0), b = 4'b1001 (v=9, u=0), k = 4'b0101
    s.set_u("a$v", 0b1001);
    s.set_u("a$u", 0b0000);
    s.set_u("b$v", 0b1001);
    s.set_u("b$u", 0b0000);
    s.set_u("k", 0b0101);
    assert_eq!(s.out_i("u_a"), 0);
    assert_eq!(s.out_i("u_k"), 0);
    assert_eq!(s.out_i("ceq"), 1);
    assert_eq!(s.out_i("cneq"), 0);
    assert_eq!((s.out_i("weq$v"), s.out_i("weq$u")), (1, 0));
    assert_eq!((s.out_i("wneq$v"), s.out_i("wneq$u")), (0, 0));
    assert_eq!(s.out_i("cast2"), 0b1001);

    // Case 2: a = 4'b1x0z (v=0b1001, u=0b0101) — X/Z are ONLY in wildcard `?` positions of 4'b1?0?!
    // So `weq` is KNOWN 1 (`1'b1`), `u_a` is 1, `cast2` strips X/Z to 0 (`4'b1000`), and `a === b` iff b == 4'b1x0z!
    s.set_u("a$v", 0b1001);
    s.set_u("a$u", 0b0101);
    s.set_u("b$v", 0b1001);
    s.set_u("b$u", 0b0101);
    assert_eq!(s.out_i("u_a"), 1);
    assert_eq!(s.out_i("ceq"), 1, "4'b1x0z === 4'b1x0z must be 1");
    assert_eq!(s.out_i("cneq"), 0);
    assert_eq!((s.out_i("weq$v"), s.out_i("weq$u")), (1, 0), "4'b1x0z ==? 4'b1?0? must be known 1");
    assert_eq!((s.out_i("wneq$v"), s.out_i("wneq$u")), (0, 0));
    assert_eq!(s.out_i("cast2"), 0b1000, "bit'(4'b1x0z) must map both X and Z to 0");

    // Case 3: b = 4'b1x0x (differs from a = 4'b1x0z at bit 0: X vs Z!) -> `===` must be 0!
    s.set_u("b$v", 0b1000);
    s.set_u("b$u", 0b0101);
    assert_eq!(s.out_i("ceq"), 0, "4'b1x0z === 4'b1x0x must be 0 (X !== Z)");
    assert_eq!(s.out_i("cneq"), 1);

    // Case 4: a = 4'bx000 (X in non-wildcard bit 3 of 4'b1?0?) -> `weq` is 1'bx, `wneq` is 1'bx!
    s.set_u("a$v", 0b0000);
    s.set_u("a$u", 0b1000);
    assert_eq!((s.out_i("weq$v"), s.out_i("weq$u")), (0, 1));
    assert_eq!((s.out_i("wneq$v"), s.out_i("wneq$u")), (0, 1));

    // Case 5: a = 4'bx010 (bit 3 is X, bit 1 is known 1 vs expected 0) -> definite mismatch: `weq=0, wneq=1`!
    s.set_u("a$v", 0b0010);
    s.set_u("a$u", 0b1000);
    assert_eq!((s.out_i("weq$v"), s.out_i("weq$u")), (0, 0));
    assert_eq!((s.out_i("wneq$v"), s.out_i("wneq$u")), (1, 0));
}

#[test]
fn dual_rail_bitwise_reduction_shifts_arith_and_countones() {
    let src = "\
module alu4(
    input  logic [3:0] a, b,
    input  logic [1:0] sh,
    output logic [3:0] y_and, y_or, y_xor, y_not, y_add, y_div, y_shl,
    output logic       r_and, r_or, r_xor, y_eq, y_lt,
    output int         cnt1
);
    assign y_and = a & b;
    assign y_or  = a | b;
    assign y_xor = a ^ b;
    assign y_not = ~a;
    assign y_add = a + b;
    assign y_div = a / b;
    assign y_shl = a << sh;
    assign r_and = &a;
    assign r_or  = |a;
    assign r_xor = ^a;
    assign y_eq  = (a == b);
    assign y_lt  = (a < b);
    assign cnt1  = $countones(a);
endmodule
";
    let nl = lower_with(src, &LowerConfig { allow_four_state_ops: true, ..LowerConfig::default() });
    let dr = lower_dual_rail(&nl, &DualRailConfig::default());
    assert_pure_two_state(&dr);

    let mut s = NetlistSim::new(&dr);
    // a = 4'b10xz (v=1001, u=0011), b = 4'b0101 (v=0101, u=0000), sh = 2'b01 (known 1)
    s.set_u("a$v", 0b1001);
    s.set_u("a$u", 0b0011);
    s.set_u("b$v", 0b0101);
    s.set_u("b$u", 0b0000);
    s.set_u("sh$v", 1);
    s.set_u("sh$u", 0);

    // a & b: b3=1&0=0, b2=0&1=0, b1=x&0=0, b0=z&1=x -> 4'b000x (v=0000, u=0001)
    assert_eq!((s.out_i("y_and$v"), s.out_i("y_and$u")), (0b0000, 0b0001));
    // a | b: b3=1|0=1, b2=0|1=1, b1=x|0=x, b0=z|1=1 -> 4'b11x1 (v=1101, u=0010)
    assert_eq!((s.out_i("y_or$v"), s.out_i("y_or$u")), (0b1101, 0b0010));
    // a ^ b: b3=1, b2=1, b1=x, b0=x -> 4'b11xx (v=1100, u=0011)
    assert_eq!((s.out_i("y_xor$v"), s.out_i("y_xor$u")), (0b1100, 0b0011));
    // ~a: b3=0, b2=1, b1=x, b0=x -> 4'b01xx (v=0100, u=0011)
    assert_eq!((s.out_i("y_not$v"), s.out_i("y_not$u")), (0b0100, 0b0011));
    // a + b: any X/Z -> all_x (v=0000, u=1111)
    assert_eq!((s.out_i("y_add$v"), s.out_i("y_add$u")), (0b0000, 0b1111));
    // a << 1: shifts both planes and canonicalizes Z -> X (IEEE 1800-2023 §11.4.10) -> v=0000, u=0110 (4'b0xx0)
    assert_eq!((s.out_i("y_shl$v"), s.out_i("y_shl$u")), (0b0000, 0b0110));
    // Reductions on 4'b10xz: &a = 0 (has known 0), |a = 1 (has known 1), ^a = x
    assert_eq!((s.out_i("r_and$v"), s.out_i("r_and$u")), (0, 0));
    assert_eq!((s.out_i("r_or$v"), s.out_i("r_or$u")), (1, 0));
    assert_eq!((s.out_i("r_xor$v"), s.out_i("r_xor$u")), (0, 1));
    // Logical equality (IEEE 1800-2023 §11.4.5): a=4'b10xz vs b=4'b0101 has known mismatches
    // at bits 3 and 2 -> unambiguous 1'b0; relational `<` (§11.4.4) with any X/Z -> 1'bx.
    assert_eq!((s.out_i("y_eq$v"), s.out_i("y_eq$u")), (0, 0));
    assert_eq!((s.out_i("y_lt$v"), s.out_i("y_lt$u")), (0, 1));
    // $countones(4'b10xz) == 1 (Z bit must NOT be counted as 1!)
    assert_eq!(s.out_i("cnt1"), 1);

    // Ambiguous logical equality: a=4'b10xz vs b=4'b1001 (known bits match, unknown on [1:0]) -> 1'bx!
    s.set_u("b$v", 0b1001);
    s.set_u("b$u", 0b0000);
    assert_eq!((s.out_i("y_eq$v"), s.out_i("y_eq$u")), (0, 1));
    // Restore b for subsequent checks
    s.set_u("b$v", 0b0101);
    s.set_u("b$u", 0b0000);

    // Unknown shift amount sh = 2'b0x -> a << sh is all_x!
    s.set_u("sh$v", 0);
    s.set_u("sh$u", 1);
    assert_eq!((s.out_i("y_shl$v"), s.out_i("y_shl$u")), (0b0000, 0b1111));

    // Division by zero with known operands -> all_x!
    s.set_u("a$v", 0b0110);
    s.set_u("a$u", 0b0000);
    s.set_u("b$v", 0b0000);
    s.set_u("b$u", 0b0000);
    assert_eq!((s.out_i("y_div$v"), s.out_i("y_div$u")), (0b0000, 0b1111));
    assert_eq!((s.out_i("y_add$v"), s.out_i("y_add$u")), (0b0110, 0b0000));
}

#[test]
fn dual_rail_ternary_tmerge_vs_xmerge() {
    let src = "\
module tern(
    input  logic       sel,
    input  logic [3:0] a, b,
    output logic [3:0] y
);
    assign y = sel ? a : b;
endmodule
";
    let nl = lower_with(src, &LowerConfig { allow_four_state_ops: true, ..LowerConfig::default() });
    let dr_tm = lower_dual_rail(&nl, &DualRailConfig { branch_mode: BranchXMode::TMerge, preserve_two_state: true });
    let dr_opt =
        lower_dual_rail(&nl, &DualRailConfig { branch_mode: BranchXMode::IeeeOptimistic, preserve_two_state: true });
    let dr_xm = lower_dual_rail(&nl, &DualRailConfig { branch_mode: BranchXMode::XMerge, preserve_two_state: true });
    assert_pure_two_state(&dr_tm);
    assert_pure_two_state(&dr_opt);
    assert_pure_two_state(&dr_xm);

    // sel = X (0,1), a = 4'b1010, b = 4'b1100 -> agree on bit3=1 and bit0=0, differ on bits 2,1!
    let inputs = [("sel$v", 0), ("sel$u", 1), ("a$v", 0b1010), ("a$u", 0), ("b$v", 0b1100), ("b$u", 0)];
    // IEEE 1800 §11.4.11: ternary ALWAYS T-merges under IeeeOptimistic and TMerge -> 4'b1xx0 (v=1000, u=0110)
    assert_eq!(eval_comb_rails(&dr_tm, &inputs, "y"), (0b1000, 0b0110));
    assert_eq!(eval_comb_rails(&dr_opt, &inputs, "y"), (0b1000, 0b0110));
    // Under XMerge: conservative all-X -> 4'bxxxx (v=0000, u=1111)
    assert_eq!(eval_comb_rails(&dr_xm, &inputs, "y"), (0b0000, 0b1111));
}

#[test]
fn dual_rail_if_and_case_under_ieee_optimistic_tmerge_and_xmerge() {
    let src = "\
module br(
    input  logic       cond,
    input  logic [1:0] sel,
    input  logic [3:0] a, b, c, d,
    output logic [3:0] y_if,
    output logic [3:0] y_case
);
    always_comb begin
        if (cond) y_if = a;
        else      y_if = b;
    end

    always_comb begin
        case (sel)
            2'b00:   y_case = a;
            2'b01:   y_case = b;
            2'b10:   y_case = c;
            default: y_case = d;
        endcase
    end
endmodule
";
    let nl = lower_with(src, &LowerConfig { allow_four_state_ops: true, ..LowerConfig::default() });
    let dr_opt =
        lower_dual_rail(&nl, &DualRailConfig { branch_mode: BranchXMode::IeeeOptimistic, preserve_two_state: true });
    let dr_tm = lower_dual_rail(&nl, &DualRailConfig { branch_mode: BranchXMode::TMerge, preserve_two_state: true });
    let dr_xm = lower_dual_rail(&nl, &DualRailConfig { branch_mode: BranchXMode::XMerge, preserve_two_state: true });
    assert_pure_two_state(&dr_opt);
    assert_pure_two_state(&dr_tm);
    assert_pure_two_state(&dr_xm);

    // 1. `if (cond)` with cond = X, a = 4'b1010, b = 4'b1100:
    let if_inputs = [
        ("cond$v", 0),
        ("cond$u", 1),
        ("sel$v", 0),
        ("sel$u", 0),
        ("a$v", 0b1010),
        ("a$u", 0),
        ("b$v", 0b1100),
        ("b$u", 0),
        ("c$v", 0b0000),
        ("c$u", 0),
        ("d$v", 0b1111),
        ("d$u", 0),
    ];
    // IeeeOptimistic: X takes `else` -> b = 4'b1100
    assert_eq!(eval_comb_rails(&dr_opt, &if_inputs, "y_if"), (0b1100, 0b0000));
    // TMerge: TMerge(4'b1010, 4'b1100) = 4'b1xx0 (v=1000, u=0110)
    assert_eq!(eval_comb_rails(&dr_tm, &if_inputs, "y_if"), (0b1000, 0b0110));
    // XMerge: all-X (v=0000, u=1111)
    assert_eq!(eval_comb_rails(&dr_xm, &if_inputs, "y_if"), (0b0000, 0b1111));

    // 2. `case (sel)` with sel = 2'bxx (v=0, u=3), a=1010, b=1100, c=1000, d=1010:
    // Bit 3 is 1 across all 4 arms; bit 0 is 0 across all 4 arms; bits 2,1 differ!
    let case_xx = [
        ("cond$v", 0),
        ("cond$u", 0),
        ("sel$v", 0b00),
        ("sel$u", 0b11),
        ("a$v", 0b1010),
        ("a$u", 0),
        ("b$v", 0b1100),
        ("b$u", 0),
        ("c$v", 0b1000),
        ("c$u", 0),
        ("d$v", 0b1010),
        ("d$u", 0),
    ];
    // IeeeOptimistic: `===` matches none -> default `d = 4'b1010`
    assert_eq!(eval_comb_rails(&dr_opt, &case_xx, "y_case"), (0b1010, 0b0000));
    // TMerge: bitwise join across arms -> 4'b1xx0 (v=1000, u=0110)
    assert_eq!(eval_comb_rails(&dr_tm, &case_xx, "y_case"), (0b1000, 0b0110));
    // XMerge: all-X (v=0000, u=1111)
    assert_eq!(eval_comb_rails(&dr_xm, &case_xx, "y_case"), (0b0000, 0b1111));

    // 3. Partial-X `case (sel)` with sel = 2'b0x (v=0b00, u=0b01), a=1010, b=1010, c=0101, d=1010:
    // Arm `2'b10` (`c = 0101`) has known mismatch on bit 1, so under TMerge `c` is EXCLUDED
    // and TMerge(a, b, d) == 4'b1010 (all known)!
    let case_0x = [
        ("cond$v", 0),
        ("cond$u", 0),
        ("sel$v", 0b00),
        ("sel$u", 0b01),
        ("a$v", 0b1010),
        ("a$u", 0),
        ("b$v", 0b1010),
        ("b$u", 0),
        ("c$v", 0b0101),
        ("c$u", 0),
        ("d$v", 0b1010),
        ("d$u", 0),
    ];
    assert_eq!(eval_comb_rails(&dr_tm, &case_0x, "y_case"), (0b1010, 0b0000));
}

#[test]
fn dual_rail_sequential_uninit_ff_starts_at_x_and_clears_on_reset() {
    let src = "\
module ff4(
    input  logic       clk,
    input  logic       rst,
    input  logic [3:0] d,
    output logic [3:0] q,
    output bit         q_is_x
);
    always_ff @(posedge clk or posedge rst) begin
        if (rst) q <= 4'd0;
        else     q <= d;
    end
    assign q_is_x = $isunknown(q);
endmodule
";
    let nl = lower_with(src, &LowerConfig { allow_four_state_ops: true, ..LowerConfig::default() });
    let dr = lower_dual_rail(&nl, &DualRailConfig::default());
    assert_pure_two_state(&dr);

    let mut s = NetlistSim::new(&dr);
    // Cycle 0 with rst = 0 (no reset yet): uninitialized 4-state FF starts at X = (0, 0xF)!
    s.set_u("rst$v", 0);
    s.set_u("rst$u", 0);
    s.set_u("d$v", 0b0101);
    s.set_u("d$u", 0b0000);
    assert_eq!((s.out_i("q$v"), s.out_i("q$u")), (0b0000, 0b1111));
    assert_eq!(s.out_i("q_is_x"), 1);

    // Assert async reset (rst = 1): q immediately becomes known 4'd0!
    s.set_u("rst$v", 1);
    assert_eq!((s.out_i("q$v"), s.out_i("q$u")), (0b0000, 0b0000));
    assert_eq!(s.out_i("q_is_x"), 0);

    // Release reset and clock in d = 4'b01x1 (v=0101, u=0010).
    s.set_u("rst$v", 0);
    s.set_u("d$v", 0b0101);
    s.set_u("d$u", 0b0010);
    s.tick_posedge("clk$v");
    assert_eq!((s.out_i("q$v"), s.out_i("q$u")), (0b0101, 0b0010));
    assert_eq!(s.out_i("q_is_x"), 1);
}

#[test]
fn xmerge_preserves_equal_arm_mux_and_two_state_sinks_coerce_z_to_zero() {
    let src = "\
module m(
    input  logic       clk,
    input  logic       cond,
    input  logic [3:0] a,
    input  logic [3:0] z_in,
    input  logic signed sbit,
    output logic [3:0] y_eq_arm,
    output bit   [3:0] out2,
    output bit   [3:0] q2,
    output logic signed s_and
);
    assign y_eq_arm = cond ? a : a;
    assign out2     = z_in;
    assign s_and    = 1'sb1 & sbit;
    always_ff @(posedge clk) q2 <= z_in;
endmodule
";
    let nl = lower_with(src, &LowerConfig { allow_four_state_ops: true, ..LowerConfig::default() });
    let dr = lower_dual_rail(&nl, &DualRailConfig { branch_mode: BranchXMode::XMerge, preserve_two_state: true });
    assert_pure_two_state(&dr);

    let mut s = NetlistSim::new(&dr);
    // `cond = 1'bx` (v=0, u=1), `a = 4'b1010` (known): under XMerge, `cond ? a : a` MUST be all-X!
    // `z_in = 4'b10z0` (v=0b1010, u=0b0010): Z at bit 1 must coerce to 0 in both `out2` and `q2`!
    s.set_u("cond$v", 0);
    s.set_u("cond$u", 1);
    s.set_u("a$v", 0b1010);
    s.set_u("a$u", 0b0000);
    s.set_u("z_in$v", 0b1010);
    s.set_u("z_in$u", 0b0010);
    s.set_u("sbit$v", 1);
    s.set_u("sbit$u", 0);

    assert_eq!((s.out_i("y_eq_arm$v"), s.out_i("y_eq_arm$u")), (0b0000, 0b1111));
    assert_eq!(s.out_i("out2"), 0b1000, "2-state PortOutput must coerce Z=(1,1) to 0");
    assert_eq!((s.out_i("s_and$v") & 1, s.out_i("s_and$u") & 1), (1, 0));

    s.tick_posedge("clk$v");
    assert_eq!(s.out_i("q2"), 0b1000, "2-state State must coerce Z=(1,1) to 0");
}

#[test]
fn dual_rail_casez_casex_symmetric_four_state_wildcards() {
    let src = "\
module czx(
    input  logic [1:0] sel,
    output logic [1:0] y_cz,
    output logic [1:0] y_cx
);
    always_comb begin
        casez (sel)
            2'b1?:   y_cz = 2'd1;
            default: y_cz = 2'd3;
        endcase
        casex (sel)
            2'b10:   y_cx = 2'd1;
            default: y_cx = 2'd3;
        endcase
    end
endmodule
";
    let nl = lower_with(src, &LowerConfig { allow_four_state_ops: true, ..LowerConfig::default() });
    let dr = lower_dual_rail(&nl, &DualRailConfig::default());
    assert_pure_two_state(&dr);

    // sel = 2'bzz (v=11, u=11): Z in selector acts as don't-care in BOTH casez and casex -> 2'd1!
    assert_eq!(eval_comb_rails(&dr, &[("sel$v", 0b11), ("sel$u", 0b11)], "y_cz"), (1, 0));
    assert_eq!(eval_comb_rails(&dr, &[("sel$v", 0b11), ("sel$u", 0b11)], "y_cx"), (1, 0));

    // sel = 2'bxx (v=00, u=11): X is NOT a wildcard in casez (bit 1: X != 1 -> default 3),
    // but IS a wildcard in casex -> 2'd1!
    assert_eq!(eval_comb_rails(&dr, &[("sel$v", 0b00), ("sel$u", 0b11)], "y_cz"), (3, 0));
    assert_eq!(eval_comb_rails(&dr, &[("sel$v", 0b00), ("sel$u", 0b11)], "y_cx"), (1, 0));

    // sel = 2'b1x (v=10, u=01): bit 1 is 1==1, bit 0 is wildcard in casez (2'b1?) and in casex (X) -> 2'd1!
    assert_eq!(eval_comb_rails(&dr, &[("sel$v", 0b10), ("sel$u", 0b01)], "y_cz"), (1, 0));
    assert_eq!(eval_comb_rails(&dr, &[("sel$v", 0b10), ("sel$u", 0b01)], "y_cx"), (1, 0));

    // sel = 2'b0z (v=01, u=01): bit 1 is known 0 != 1 -> default 3 in BOTH!
    assert_eq!(eval_comb_rails(&dr, &[("sel$v", 0b01), ("sel$u", 0b01)], "y_cz"), (3, 0));
    assert_eq!(eval_comb_rails(&dr, &[("sel$v", 0b01), ("sel$u", 0b01)], "y_cx"), (3, 0));
}

#[test]
fn dual_rail_exhaustive_case_preserves_pre_case_and_ff_hold_on_xz() {
    let src = "\
module ex_case(
    input  logic       clk,
    input  logic       sel,
    output logic [7:0] y,
    output logic [7:0] q
);
    logic [7:0] r = 8'h55;
    always_comb begin
        y = 8'hAA;
        case (sel)
            1'b0: y = 8'h11;
            1'b1: y = 8'h22;
        endcase
    end
    always_ff @(posedge clk) begin
        case (sel)
            1'b0: r <= 8'h11;
            1'b1: r <= 8'h22;
        endcase
    end
    assign q = r;
endmodule
";
    let nl = lower_with(src, &LowerConfig { allow_four_state_ops: true, ..LowerConfig::default() });
    let dr = lower_dual_rail(&nl, &DualRailConfig::default());
    assert_pure_two_state(&dr);

    let mut s = NetlistSim::new(&dr);
    // sel = 1'bx (v=0, u=1): neither 1'b0 nor 1'b1 matches -> y keeps pre-case 8'hAA, r holds 8'h55!
    s.set_u("sel$v", 0);
    s.set_u("sel$u", 1);
    assert_eq!((s.out_i("y$v"), s.out_i("y$u")), (0xAA, 0));
    s.tick_posedge("clk$v");
    assert_eq!((s.out_i("q$v"), s.out_i("q$u")), (0x55, 0));

    // sel = 1'bz (v=1, u=1): neither matches -> y = 8'hAA, r holds 8'h55!
    s.set_u("sel$v", 1);
    s.set_u("sel$u", 1);
    assert_eq!((s.out_i("y$v"), s.out_i("y$u")), (0xAA, 0));
    s.tick_posedge("clk$v");
    assert_eq!((s.out_i("q$v"), s.out_i("q$u")), (0x55, 0));

    // sel = 1'b1 -> y = 8'h22, r updates to 8'h22!
    s.set_u("sel$v", 1);
    s.set_u("sel$u", 0);
    assert_eq!((s.out_i("y$v"), s.out_i("y$u")), (0x22, 0));
    s.tick_posedge("clk$v");
    assert_eq!((s.out_i("q$v"), s.out_i("q$u")), (0x22, 0));
}

#[test]
fn dual_rail_exhaustive_case_partial_pre_case_write_and_post_case_read() {
    let src = "\
module partial_pre_case(
    input  logic       sel,
    output logic [7:0] y,
    output logic [7:0] z
);
    always_comb begin
        y[3:0] = 4'hA;
        case (sel)
            1'b0: y[7:4] = 4'h1;
            1'b1: y[7:4] = 4'h2;
        endcase
        z = y;
    end
endmodule
";
    // Must lower cleanly without a spurious combinational self-loop on `y`!
    let nl = lower_with(src, &LowerConfig { allow_four_state_ops: true, ..LowerConfig::default() });
    let dr = lower_dual_rail(&nl, &DualRailConfig::default());
    assert_pure_two_state(&dr);

    // sel = 1'b0 -> y == z == 8'h1A
    assert_eq!(eval_comb_rails(&dr, &[("sel$v", 0), ("sel$u", 0)], "y"), (0x1A, 0));
    assert_eq!(eval_comb_rails(&dr, &[("sel$v", 0), ("sel$u", 0)], "z"), (0x1A, 0));

    // sel = 1'b1 -> y == z == 8'h2A
    assert_eq!(eval_comb_rails(&dr, &[("sel$v", 1), ("sel$u", 0)], "y"), (0x2A, 0));
    assert_eq!(eval_comb_rails(&dr, &[("sel$v", 1), ("sel$u", 0)], "z"), (0x2A, 0));

    // sel = 1'bx -> low nibble keeps pre-case 4'hA, and post-case blocking read `z = y` matches `y`!
    let (yv, yu) = eval_comb_rails(&dr, &[("sel$v", 0), ("sel$u", 1)], "y");
    let (zv, zu) = eval_comb_rails(&dr, &[("sel$v", 0), ("sel$u", 1)], "z");
    assert_eq!((yv & 0x0F, yu & 0x0F), (0xA, 0));
    assert_eq!((zv, zu), (yv, yu));
}

#[test]
fn dual_rail_two_state_packed_slice_and_array_read_never_produce_x() {
    let src = "\
module two_state_idx(
    input  logic       clk,
    input  bit   [7:0] v,
    input  logic [2:0] idx,
    input  bit   [7:0] wd,
    input  bit         we,
    output bit         unk_bit,
    output bit         eq0_bit,
    output bit         unk_part,
    output bit         eq0_part,
    output bit         unk_mem,
    output bit         eq0_mem,
    output bit         unk_elem,
    output bit         eq0_elem
);
    bit [7:0] mem [0:3];
    bit [7:0] arr [0:3];
    always_ff @(posedge clk) begin
        if (we) mem[idx[1:0]] <= wd;
    end
    always_comb begin
        arr[0] = v;
        arr[1] = v;
        arr[2] = v;
        arr[3] = v;
    end
    assign unk_bit  = $isunknown(v[idx]);
    assign eq0_bit  = (v[idx] === 1'b0);
    assign unk_part = $isunknown(v[idx +: 2]);
    assign eq0_part = (v[idx +: 2] === 2'b00);
    assign unk_mem  = $isunknown(mem[idx]);
    assign eq0_mem  = (mem[idx] === 8'd0);
    assign unk_elem = $isunknown(arr[idx]);
    assign eq0_elem = (arr[idx] === 8'd0);
endmodule
";
    let nl = lower_with(src, &LowerConfig { allow_four_state_ops: true, ..LowerConfig::default() });
    let dr = lower_dual_rail(&nl, &DualRailConfig::default());
    assert_pure_two_state(&dr);

    let mut s = NetlistSim::new(&dr);
    s.set_u("v", 0xFF);
    s.set_u("wd", 0xFF);
    s.set_u("we", 0);
    // idx = 3'bxxx (v=000, u=111): 2-state packed slices & array reads MUST yield known 0, never X!
    s.set_u("idx$v", 0b000);
    s.set_u("idx$u", 0b111);
    assert_eq!(s.out_i("unk_bit"), 0, "$isunknown(v[3'bxxx]) must be 0 for 2-state v");
    assert_eq!(s.out_i("eq0_bit"), 1, "v[3'bxxx] === 1'b0 must be 1 for 2-state v");
    assert_eq!(s.out_i("unk_part"), 0, "$isunknown(v[3'bxxx +: 2]) must be 0 for 2-state v");
    assert_eq!(s.out_i("eq0_part"), 1, "v[3'bxxx +: 2] === 2'b00 must be 1 for 2-state v");
    assert_eq!(s.out_i("unk_mem"), 0, "$isunknown(mem[3'bxxx]) must be 0 for 2-state mem");
    assert_eq!(s.out_i("eq0_mem"), 1, "mem[3'bxxx] === 8'd0 must be 1 for 2-state mem");
    assert_eq!(s.out_i("unk_elem"), 0, "$isunknown(arr[3'bxxx]) must be 0 for 2-state unpacked arr");
    assert_eq!(s.out_i("eq0_elem"), 1, "arr[3'bxxx] === 8'd0 must be 1 for 2-state unpacked arr");
}

#[test]
fn dual_rail_shifts_canonicalize_z_to_x() {
    let src = "\
module shz(
    input  logic        [3:0] a,
    input  logic signed [3:0] sa,
    input  logic        [1:0] sh,
    output logic        [3:0] y_shl,
    output logic        [3:0] y_lshr,
    output logic signed [3:0] y_ashr
);
    assign y_shl  = a << sh;
    assign y_lshr = a >> sh;
    assign y_ashr = sa >>> sh;
endmodule
";
    let nl = lower_with(src, &LowerConfig { allow_four_state_ops: true, ..LowerConfig::default() });
    let dr = lower_dual_rail(&nl, &DualRailConfig::default());
    assert_pure_two_state(&dr);

    let mut s = NetlistSim::new(&dr);
    // a = 4'b1z0z (v=1101, u=0101), sa = 4'sbz01z (v=1011, u=1001), sh = 1
    s.set_u("a$v", 0b1101);
    s.set_u("a$u", 0b0101);
    s.set_u("sa$v", 0b1011);
    s.set_u("sa$u", 0b1001);
    s.set_u("sh$v", 1);
    s.set_u("sh$u", 0);

    // Shl: 4'b1z0z << 1 = 4'bx0x0 -> v=0000, u=1010 (NO Z bits: v & u == 0!)
    assert_eq!((s.out_i("y_shl$v"), s.out_i("y_shl$u")), (0b0000, 0b1010));
    // LShr: 4'b1z0z >> 1 = 4'b01x0 -> v=0100, u=0010 (NO Z bits: v & u == 0!)
    assert_eq!((s.out_i("y_lshr$v"), s.out_i("y_lshr$u")), (0b0100, 0b0010));
    // AShr: 4'sbz01z >>> 1 = 4'sbxx01 -> v=0001, u=1100 (sign-replicated Z canonicalized to X!)
    assert_eq!((s.out_i("y_ashr$v") & 0xF, s.out_i("y_ashr$u") & 0xF), (0b0001, 0b1100));

    // Even shift by 0 canonicalizes Z -> X per IEEE 1800-2023 §11.4.10!
    s.set_u("sh$v", 0);
    assert_eq!((s.out_i("y_shl$v"), s.out_i("y_shl$u")), (0b1000, 0b0101));
    assert_eq!((s.out_i("y_lshr$v"), s.out_i("y_lshr$u")), (0b1000, 0b0101));
    assert_eq!((s.out_i("y_ashr$v") & 0xF, s.out_i("y_ashr$u") & 0xF), (0b0010, 0b1001));
}

#[test]
fn dual_rail_partial_memory_nba_with_unknown_prior_address_does_not_corrupt() {
    let src = "\
module part_mem_4s(
    input  logic       clk,
    input  logic [1:0] a1,
    input  logic [1:0] a2,
    input  logic [3:0] lo,
    input  logic [3:0] hi,
    output logic [7:0] q
);
    logic [7:0] mem [0:3] = '{8'h00, 8'h11, 8'h22, 8'h33};
    always_ff @(posedge clk) begin
        mem[a1][3:0] <= lo;
        mem[a2][7:4] <= hi;
    end
    assign q = mem[2'd1];
endmodule
";
    let nl = lower_with(src, &LowerConfig { allow_four_state_ops: true, ..LowerConfig::default() });
    assert_eq!(nl.memories.len(), 1);
    let dr = lower_dual_rail(&nl, &DualRailConfig::default());
    assert_pure_two_state(&dr);

    let mut s = NetlistSim::new(&dr);
    // a1 = 2'bxx (unknown -> write 1 is disabled!), a2 = 2'd1 (known), lo = 4'hA, hi = 4'hB.
    // Because `same_addr` is properly coerced to 2-state 0 when a1 is X, write 2 MUST read
    // existing mem[1][3:0] = 4'h1 and write 8'hB1 (NOT X in low nibble!).
    s.set_u("a1$v", 0);
    s.set_u("a1$u", 0b11);
    s.set_u("a2$v", 1);
    s.set_u("a2$u", 0);
    s.set_u("lo$v", 0xA);
    s.set_u("lo$u", 0);
    s.set_u("hi$v", 0xB);
    s.set_u("hi$u", 0);
    s.tick_posedge("clk$v");
    assert_eq!((s.out_i("q$v"), s.out_i("q$u")), (0xB1, 0x00));
}

#[test]
fn xmerge_single_arm_exhaustive_case_and_untouched_slot_consistency() {
    // 1. 1-arm exhaustive 4-state `case` without `default` under `BranchXMode::XMerge`:
    //    `sel = 1'bx` must yield `y === 4'bxxxx` (shared `Rc<SlotWriteState>` must not skip the XMerge mux).
    let case_src = "\
module single_arm_ex_case(
    input  logic       sel,
    output logic [3:0] y
);
    always_comb begin
        case (sel)
            1'b0, 1'b1: y = 4'hA;
        endcase
    end
endmodule
";
    let cfg = LowerConfig { allow_four_state_ops: true, branch_x_mode: BranchXMode::XMerge, ..LowerConfig::default() };
    let nl_case = lower_with(case_src, &cfg);
    let dr_case =
        lower_dual_rail(&nl_case, &DualRailConfig { branch_mode: BranchXMode::XMerge, preserve_two_state: true });
    assert_pure_two_state(&dr_case);
    assert_eq!(eval_comb_rails(&dr_case, &[("sel$v", 0), ("sel$u", 0)], "y"), (0xA, 0x0));
    assert_eq!(eval_comb_rails(&dr_case, &[("sel$v", 1), ("sel$u", 0)], "y"), (0xA, 0x0));
    assert_eq!(
        eval_comb_rails(&dr_case, &[("sel$v", 0), ("sel$u", 1)], "y"),
        (0x0, 0xF),
        "1-arm exhaustive case under XMerge with sel=1'bx must yield 4'bxxxx"
    );

    // 2. Untouched pre-written slot alongside a conditional write under `BranchXMode::XMerge`:
    //    `slot_writes` and `cur_syms` must stay consistent (`a === c`) when `cond = 1'bx`.
    let if_src = "\
module xmerge_slot_consistency(
    input  logic       cond,
    output logic [7:0] a,
    output logic [7:0] b,
    output logic [7:0] c
);
    always_comb begin
        a = 8'h55;
        b = 8'hAA;
        if (cond) b = 8'h11;
        c = a;
    end
endmodule
";
    let nl_if = lower_with(if_src, &cfg);
    let dr_if = lower_dual_rail(&nl_if, &DualRailConfig { branch_mode: BranchXMode::XMerge, preserve_two_state: true });
    assert_pure_two_state(&dr_if);
    assert_eq!(eval_comb_rails(&dr_if, &[("cond$v", 0), ("cond$u", 0)], "a"), (0x55, 0x00));
    assert_eq!(eval_comb_rails(&dr_if, &[("cond$v", 0), ("cond$u", 0)], "c"), (0x55, 0x00));
    assert_eq!(eval_comb_rails(&dr_if, &[("cond$v", 1), ("cond$u", 0)], "b"), (0x11, 0x00));
    let a_x = eval_comb_rails(&dr_if, &[("cond$v", 0), ("cond$u", 1)], "a");
    let c_x = eval_comb_rails(&dr_if, &[("cond$v", 0), ("cond$u", 1)], "c");
    assert_eq!(a_x, c_x, "a and c must stay consistent under XMerge when cond=1'bx");
}
