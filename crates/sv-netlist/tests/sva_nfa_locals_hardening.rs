//! Adversarial regression tests for `sva_nfa` and `sva_locals` hardening:
//! - SVL-M4: 4-state `case` property uses case-equality (`===`), not 4-state `==`.
//! - SVL-C6: `sva_nfa/norm.rs` never strengthens `weak` to `strong` on mixed polarity.
//! - SVL-H4: `cover property` with local-variable implication uses non-vacuous `Or(FollowedBy)`.
//! - SVL-H5: prophecy local-variable lowering rejects `first_match` containing assignments/locals.
//! - SVL-M2: `sva_nfa/nfa.rs` rejects `first_match` after variable-latency prefixes.

mod sim;

use sim::{lower_src, NetlistSim};
use sv_netlist::{Netlist, PropertyOptions, PropertyOutcome};
use sv_semantic::CVal;

fn compile_single(src: &str) -> (Netlist, PropertyOutcome) {
    let mut nl = lower_src(src).unwrap_netlist();
    let mut out = nl.compile_properties(&PropertyOptions::default());
    assert_eq!(out.len(), 1, "expected 1 property, got {out:?}");
    (nl, out.pop().unwrap())
}

#[test]
fn svl_m4_property_case_matches_four_state_xz_via_case_eq() {
    let src = r#"
module m(
    input logic clk,
    input logic [1:0] sel,
    input logic a,
    input logic b
);
    p: assert property (@(posedge clk)
        case (sel)
            2'b0x: a;
            default: b;
        endcase);
endmodule
"#;
    let (nl, outcome) = compile_single(src);
    assert!(matches!(outcome, PropertyOutcome::Compiled { .. }), "{outcome:?}");

    let mut sim = NetlistSim::new(&nl);
    // Tick 0: sel = 2'b0x, a = 1, b = 0 -> matches `2'b0x` arm (a=1), passes!
    sim.set_cval("sel", CVal::parse_literal("2'b0x").unwrap());
    sim.set_u("a", 1);
    sim.set_u("b", 0);
    sim.tick_posedge("clk");
    assert!(sim.failed_asserts.is_empty(), "tick 0 should match 2'b0x arm");

    // Tick 1: sel = 2'b0x, a = 0, b = 1 -> matches `2'b0x` arm (a=0), fails!
    sim.set_cval("sel", CVal::parse_literal("2'b0x").unwrap());
    sim.set_u("a", 0);
    sim.set_u("b", 1);
    sim.tick_posedge("clk");
    assert_eq!(sim.failed_asserts.len(), 1, "tick 1 should fail in 2'b0x arm");

    // Tick 2: sel = 2'b00, a = 0, b = 1 -> falls through to `default` (b=1), passes!
    sim.set_u("sel", 0);
    sim.set_u("a", 0);
    sim.set_u("b", 1);
    sim.tick_posedge("clk");
    assert_eq!(sim.failed_asserts.len(), 1, "tick 2 should pass in default arm");

    // Tick 3: sel = 2'b00, a = 1, b = 0 -> falls through to `default` (b=0), fails!
    sim.set_u("sel", 0);
    sim.set_u("a", 1);
    sim.set_u("b", 0);
    sim.tick_posedge("clk");
    assert_eq!(sim.failed_asserts.len(), 2, "tick 3 should fail in default arm");
}

#[test]
fn svl_c6_mixed_strong_weak_polarities_never_strengthen_weak() {
    let wrap = |prop: &str| {
        format!(
            "module m(input logic clk, input logic a, input logic b, input logic c);\n\
               p: assert property (@(posedge clk) {prop});\n\
             endmodule\n"
        )
    };

    // 1. `NormProp::Or` with differing strong/weak polarities must fail closed.
    for bad in [
        "strong(a ##[1:$] b) or weak(c ##[1:$] a)",
        "strong(a) or weak(b ##[1:$] c)",
        "strong(a ##[1:$] b) and weak(c ##[1:$] a)",
    ] {
        let (_, outcome) = compile_single(&wrap(bad));
        assert!(
            matches!(outcome, PropertyOutcome::Unsupported(_)),
            "mixed strong/weak `{bad}` must fail closed, got {outcome:?}"
        );
    }

    let has_liveness = |nl: &Netlist| !nl.liveness.is_empty();
    let is_compiled =
        |o: &PropertyOutcome| matches!(o, PropertyOutcome::Compiled { .. } | PropertyOutcome::Liveness { .. });

    // Matching polarities in `or` still compile, preserving liveness only for `strong`.
    let (nl_or_s, or_strong) = compile_single(&wrap("strong(a ##[1:$] b) or strong(c ##[1:$] a)"));
    assert!(is_compiled(&or_strong) && has_liveness(&nl_or_s), "{or_strong:?}");
    let (nl_or_w, or_weak) = compile_single(&wrap("weak(a ##[1:$] b) or weak(c ##[1:$] a)"));
    assert!(matches!(or_weak, PropertyOutcome::Compiled { .. }) && !has_liveness(&nl_or_w), "{or_weak:?}");

    // 2. Finite `s_nexttime [k]` wrapping `weak(unbounded_seq)` must keep weak polarity (no liveness).
    let (nl_sn_w, snext_weak) = compile_single(&wrap("s_nexttime [2] weak(a ##[1:$] b)"));
    assert!(
        matches!(snext_weak, PropertyOutcome::Compiled { .. }) && !has_liveness(&nl_sn_w),
        "s_nexttime [2] weak(a ##[1:$] b) must remain safety-only (not strengthened to Liveness), got {snext_weak:?}"
    );
    let (nl_sn_s, snext_strong) = compile_single(&wrap("s_nexttime [2] strong(a ##[1:$] b)"));
    assert!(is_compiled(&snext_strong) && has_liveness(&nl_sn_s), "{snext_strong:?}");

    // 3. Unbounded `s_eventually` wrapping a weak sequence with unbounded wait must fail closed.
    for bad in ["s_eventually weak(a ##[1:$] b)", "s_eventually (a ##[1:$] b)"] {
        let (_, outcome) = compile_single(&wrap(bad));
        assert!(
            matches!(outcome, PropertyOutcome::Unsupported(_)),
            "`{bad}` must fail closed rather than strengthening weak to strong, got {outcome:?}"
        );
    }
    // Positive controls: `s_eventually strong(...)` and `s_eventually (bounded_seq)` still compile with liveness.
    let (nl_ev_s, sev_strong) = compile_single(&wrap("s_eventually strong(a ##[1:$] b)"));
    assert!(is_compiled(&sev_strong) && has_liveness(&nl_ev_s), "{sev_strong:?}");
    let (nl_ev_b, sev_bounded) = compile_single(&wrap("s_eventually (a ##1 b)"));
    assert!(is_compiled(&sev_bounded) && has_liveness(&nl_ev_b), "{sev_bounded:?}");

    // 4. `reduce_followed_by`: unbounded LHS + weak unbounded RHS must fail closed.
    for bad in ["(a ##[1:$] b) #-# weak(b ##[1:$] c)", "(a ##[1:$] b) #=# (b ##[1:$] c)"] {
        let (_, outcome) = compile_single(&wrap(bad));
        assert!(matches!(outcome, PropertyOutcome::Unsupported(_)), "`{bad}` must fail closed, got {outcome:?}");
    }
    // Positive controls: unbounded LHS + strong RHS or bounded RHS still compile with liveness.
    let (nl_fb_s, fb_strong) = compile_single(&wrap("(a ##[1:$] b) #-# strong(b ##[1:$] c)"));
    assert!(is_compiled(&fb_strong) && has_liveness(&nl_fb_s), "{fb_strong:?}");
    let (nl_fb_b, fb_bounded) = compile_single(&wrap("(a ##[1:$] b) #-# c"));
    assert!(is_compiled(&fb_bounded) && has_liveness(&nl_fb_b), "{fb_bounded:?}");
}

#[test]
fn svl_h4_cover_property_local_var_implication_is_non_vacuous() {
    let src = r#"
module m(
    input logic clk,
    input logic req,
    input logic valid,
    input logic [7:0] din,
    input logic [7:0] dout
);
    property p_cov_ov;
        logic [7:0] v;
        (req, v = din) ##[1:2] valid |-> (dout == v);
    endproperty
    property p_cov_nov;
        logic [7:0] v;
        (req, v = din) |=> (dout == v);
    endproperty
    c_ov:  cover property (@(posedge clk) p_cov_ov);
    c_nov: cover property (@(posedge clk) p_cov_nov);
endmodule
"#;
    let mut nl = lower_src(src).unwrap_netlist();
    let outcomes = nl.compile_properties(&PropertyOptions::default());
    assert_eq!(outcomes.len(), 2);
    assert!(outcomes.iter().all(|o| matches!(o, PropertyOutcome::Compiled { .. })), "{outcomes:?}");

    let mut sim = NetlistSim::new(&nl);
    // 4 idle cycles (`req = 0, valid = 0`): NEITHER cover may vacuously hit!
    for _ in 0..4 {
        sim.set_u("req", 0);
        sim.set_u("valid", 0);
        sim.set_u("din", 0);
        sim.set_u("dout", 0);
        sim.tick_posedge("clk");
    }
    assert!(sim.hit_covers.is_empty(), "idle cycles must never hit covers, got {:?}", sim.hit_covers);

    // Mismatched transaction: req=1, din=0xAA; next tick valid=1, dout=0x55 -> no hit.
    sim.set_u("req", 1);
    sim.set_u("valid", 0);
    sim.set_u("din", 0xAA);
    sim.set_u("dout", 0x00);
    sim.tick_posedge("clk");

    sim.set_u("req", 0);
    sim.set_u("valid", 1);
    sim.set_u("din", 0x00);
    sim.set_u("dout", 0x55);
    sim.tick_posedge("clk");

    sim.set_u("req", 0);
    sim.set_u("valid", 0);
    sim.set_u("dout", 0x55);
    sim.tick_posedge("clk");
    assert!(sim.hit_covers.is_empty(), "mismatched local-var value must not hit covers, got {:?}", sim.hit_covers);

    // Matching transaction for `c_nov` (1 cycle later) and `c_ov` (2 cycles later):
    sim.set_u("req", 1);
    sim.set_u("valid", 0);
    sim.set_u("din", 0x3C);
    sim.set_u("dout", 0x00);
    sim.tick_posedge("clk");

    // +1 cycle: dout == 0x3C hits `c_nov`, valid=0 so `c_ov` does not hit yet.
    sim.set_u("req", 0);
    sim.set_u("valid", 0);
    sim.set_u("din", 0x00);
    sim.set_u("dout", 0x3C);
    sim.tick_posedge("clk");
    assert_eq!(sim.hit_covers, vec!["m.c_nov"]);

    // +2 cycles: valid=1, dout == 0x3C hits `c_ov`!
    sim.set_u("req", 0);
    sim.set_u("valid", 1);
    sim.set_u("dout", 0x3C);
    sim.tick_posedge("clk");
    assert_eq!(sim.hit_covers, vec!["m.c_nov", "m.c_ov"]);
}

#[test]
fn svl_h5_prophecy_locals_reject_first_match_with_assigns_or_local_refs() {
    // 1. Unbounded `first_match` containing a local-variable match-item assignment must fail closed.
    let src_assign = r#"
module m(
    input logic clk,
    input logic req,
    input logic valid,
    input logic [7:0] din,
    input logic [7:0] dout
);
    property p_fm_assign;
        logic [7:0] v;
        first_match(req ##[1:$] (valid, v = din)) |-> (dout == v);
    endproperty
    a_fm_assign: assert property (@(posedge clk) p_fm_assign);
endmodule
"#;
    let (_, out_assign) = compile_single(src_assign);
    assert!(
        matches!(out_assign, PropertyOutcome::Unsupported(_)),
        "prophecy local assign inside first_match must fail closed, got {out_assign:?}"
    );

    // 2. Unbounded `first_match` referencing a prophecy local variable must fail closed.
    let src_ref = r#"
module m(
    input logic clk,
    input logic req,
    input logic valid,
    input logic ok,
    input logic [7:0] din,
    input logic [7:0] dout
);
    property p_fm_ref;
        logic [7:0] v;
        (req, v = din) ##1 first_match(##[1:$] (valid && dout == v)) |-> ok;
    endproperty
    a_fm_ref: assert property (@(posedge clk) p_fm_ref);
endmodule
"#;
    let (_, out_ref) = compile_single(src_ref);
    assert!(
        matches!(out_ref, PropertyOutcome::Unsupported(_)),
        "prophecy local ref inside first_match must fail closed, got {out_ref:?}"
    );

    // 3. Control: bounded `first_match` with local variable still compiles via bounded Pass A.
    let src_bounded = r#"
module m(
    input logic clk,
    input logic req,
    input logic valid,
    input logic [7:0] din,
    input logic [7:0] dout
);
    property p_fm_bounded;
        logic [7:0] v;
        first_match(req ##[1:2] (valid, v = din)) |-> (dout == v);
    endproperty
    a_fm_bounded: assert property (@(posedge clk) p_fm_bounded);
endmodule
"#;
    let (nl, out_bounded) = compile_single(src_bounded);
    assert!(matches!(out_bounded, PropertyOutcome::Compiled { .. }), "{out_bounded:?}");
    let mut sim = NetlistSim::new(&nl);
    // req=1 at tick 0; valid=1, din=0x11, dout=0x11 at tick 1 (first match passes!);
    // valid=1, din=0x22, dout=0x99 at tick 2 (suppressed by first_match, must NOT fail!).
    for (req, valid, din, dout) in [(1, 0, 0x00, 0x00), (0, 1, 0x11, 0x11), (0, 1, 0x22, 0x99)] {
        sim.set_u("req", req);
        sim.set_u("valid", valid);
        sim.set_u("din", din);
        sim.set_u("dout", dout);
        sim.tick_posedge("clk");
    }
    assert!(sim.failed_asserts.is_empty(), "bounded first_match should suppress later match: {:?}", sim.failed_asserts);
}

#[test]
fn svl_m2_first_match_rejects_variable_latency_prefixes_in_nfa() {
    let wrap = |prop: &str| {
        format!(
            "module m(input logic clk, input logic a, input logic b, input logic c);\n\
               p: assert property (@(posedge clk) {prop});\n\
             endmodule\n"
        )
    };

    // Variable-latency prefixes can spawn overlapping `first_match` sub-attempts; must fail closed.
    for bad in [
        "a |-> ##[1:2] first_match(b ##[1:$] c) ##1 a",
        "a |-> (b ##[1:2] c) ##1 first_match(b ##[1:$] c)",
        "a |-> (b ##[1:2] c) ##0 first_match(b ##[1:$] c)",
        "a |-> (b or (b ##1 c)) ##1 first_match(b ##[1:$] c)",
        "a |-> (b [*1:2]) ##1 first_match(b ##[1:$] c)",
    ] {
        let (_, outcome) = compile_single(&wrap(bad));
        assert!(
            matches!(outcome, PropertyOutcome::Unsupported(_)),
            "`{bad}` must fail closed to prevent first_match from killing overlapping sub-attempts, got {outcome:?}"
        );
    }

    // Deterministic fixed-latency prefixes must still compile cleanly.
    for good in [
        "a |-> ##2 first_match(b ##[1:$] c)",
        "a |-> b ##1 first_match(b ##[1:$] c)",
        "a |-> (b [*2]) ##0 first_match(b ##[1:$] c)",
    ] {
        let (_, outcome) = compile_single(&wrap(good));
        assert!(
            matches!(outcome, PropertyOutcome::Compiled { .. }),
            "fixed-latency prefix `{good}` should compile cleanly, got {outcome:?}"
        );
    }
}
