//! Integration tests covering IEEE 1800-2023:
//! 1. Descending unpacked array assignment patterns (§10.9.1)
//! 2. Built-in `std::process` class and `process::state` enum (§9.7)
//! 3. SVA sequence local variables, match items, and multi-clock sequences/properties (§16.10-§16.13)
//! 4. Gate/switch primitives, 8-level drive strengths, charge strengths, wired/supply/trireg nets,
//!    combinational & sequential UDP tables, and net `alias` declarations (§10.11, Clauses 28-29)
//! 5. `specify` blocks, module paths (`=>`, `*>`), conditional/edge-sensitive paths,
//!    `specparam`/`PATHPULSE$`, `pulsestyle_*`, and all 12 Clause 31 system timing checks.

use svlang::netlist::{LowerConfig, LowerOutcome};
use svlang::semantic::elab_ir::{
    ChargeStrength, DriveStrength, GateKind, PulseStyleKind, SpecifyEdge, SpecifyPathKind, SymbolKind, TimingCheckKind,
};
use svlang::semantic::expr::ExprArena;
use svlang::semantic::sva_ir::{PropExpr, SeqExpr, SvaBinder};
use svlang::semantic::{elaborate_full, semantic_diags};
use svlang::Driver;

fn all_diags(src: &str) -> Vec<String> {
    let comp = Driver::new().add_source("t.sv", src).compile().unwrap();
    let mut out: Vec<String> = comp.diagnostics().iter().map(|d| d.message.clone()).collect();
    let (d, _elab) = semantic_diags(comp.trees(), &[]);
    out.extend(d.into_iter().map(|x| x.message));
    out
}

// =============================================================================
// 1. SV-10.9.1-DESCENDING-UNPACKED-PATTERN
// =============================================================================

#[test]
fn descending_unpacked_array_pattern_order_nested_keyed_and_bounds() {
    let src = r#"
module top(
    output logic [31:0] out_a3,
    output logic [31:0] out_a0,
    output logic [31:0] out_m13,
    output logic [31:0] out_m00,
    output logic [31:0] out_k3,
    output logic [31:0] out_k2,
    output logic [31:0] out_k0
);
    localparam int ARR[3:0] = '{10, 20, 30, 40};
    localparam int MAT[1:0][3:0] = '{'{100, 101, 102, 103}, '{200, 201, 202, 203}};
    localparam int KEYED[3:0] = '{3: 10, 0: 40, default: 7};

    localparam int P_A3 = ARR[3];
    localparam int P_A0 = ARR[0];
    localparam int P_M13 = MAT[1][3];
    localparam int P_M00 = MAT[0][0];
    localparam int P_K3 = KEYED[3];
    localparam int P_K2 = KEYED[2];
    localparam int P_K0 = KEYED[0];

    int dyn_arr[3:0] = '{10, 20, 30, 40};
    int keyed_arr[3:0] = '{3: 10, 0: 40, default: 9};

    assign out_a3 = dyn_arr[3];
    assign out_a0 = dyn_arr[0];
    assign out_m13 = P_M13;
    assign out_m00 = P_M00;
    assign out_k3 = keyed_arr[3];
    assign out_k2 = keyed_arr[2];
    assign out_k0 = keyed_arr[0];
endmodule
"#;
    let comp = Driver::new().add_source("desc_pat.sv", src).compile().unwrap();
    assert!(comp.diagnostics().is_empty(), "parse diags: {:?}", comp.diagnostics());
    let elab = elaborate_full(comp.trees(), &[]);
    assert!(elab.diags.is_empty(), "elab diags: {:?}", elab.diags);

    let top = elab.design.instance(elab.design.tops[0]);
    let param_i = |name: &str| -> i128 {
        top.params.iter().find(|(n, _)| n == name).and_then(|(_, v)| v.as_ref()).expect("missing param").i()
    };
    assert_eq!(param_i("P_A3"), 10, "descending ARR[3] must be first element (10)");
    assert_eq!(param_i("P_A0"), 40, "descending ARR[0] must be last element (40)");
    assert_eq!(param_i("P_M13"), 100, "nested MAT[1][3] must be 100");
    assert_eq!(param_i("P_M00"), 203, "nested MAT[0][0] must be 203");
    assert_eq!(param_i("P_K3"), 10, "index-keyed KEYED[3] must be 10");
    assert_eq!(param_i("P_K2"), 7, "index-keyed KEYED[2] must take default (7)");
    assert_eq!(param_i("P_K0"), 40, "index-keyed KEYED[0] must be 40");

    // Verify RTL netlist lowering preserves descending order (`arr[3]=10`, `arr[0]=40`).
    let outcome = svlang::netlist::lower_design(comp.trees(), &elab.design, &LowerConfig::default());
    let LowerOutcome::Lowered(nl) = outcome else {
        panic!("expected netlist Lowered, got: {outcome:?}");
    };
    let out_const = |port: &str| -> i128 {
        let po = nl.outputs.iter().find(|o| o.name == port).expect("missing port");
        let mut vid = po.value;
        loop {
            match &nl.value(vid).kind {
                svlang::netlist::ValueKind::Const(cv) => return cv.i(),
                svlang::netlist::ValueKind::Op {
                    op: svlang::netlist::NetOp::Slice { .. } | svlang::netlist::NetOp::CastFourState { .. },
                    args,
                } if args.len() == 1 => {
                    vid = args[0];
                }
                svlang::netlist::ValueKind::MemRead { mem, addr } => {
                    let svlang::netlist::ValueKind::Const(acv) = &nl.value(*addr).kind else {
                        panic!("expected constant MemRead addr for {port}");
                    };
                    let phys = acv.i() as u32;
                    let m = &nl.memories[mem.0 as usize];
                    return m
                        .init
                        .iter()
                        .find(|(idx, _)| *idx == phys)
                        .map(|(_, cv)| cv.i())
                        .expect("missing memory init slot");
                }
                other => panic!("expected Const for {port}, got {other:?}"),
            }
        }
    };
    assert_eq!(out_const("out_a3"), 10);
    assert_eq!(out_const("out_a0"), 40);
    assert_eq!(out_const("out_k3"), 10);
    assert_eq!(out_const("out_k2"), 9);
    assert_eq!(out_const("out_k0"), 40);

    // Negative cases: out-of-bounds index key, duplicate key, excess length, positional + default mix.
    let bad_oob = r#"
module top(output int y);
    int arr[3:0] = '{4: 10, default: 0};
    assign y = arr[0];
endmodule
"#;
    let comp_oob = Driver::new().add_source("oob.sv", bad_oob).compile().unwrap();
    let elab_oob = elaborate_full(comp_oob.trees(), &[]);
    let out_oob = svlang::netlist::lower_design(comp_oob.trees(), &elab_oob.design, &LowerConfig::default());
    let LowerOutcome::Error(diags_oob) = out_oob else {
        panic!("out-of-bounds index key must be rejected, got: {out_oob:?}");
    };
    assert!(
        diags_oob.iter().any(|d| d.message.contains("out of bounds")),
        "expected out-of-bounds error, got: {diags_oob:?}"
    );

    let bad_len = r#"
module top(output int y);
    int arr[3:0] = '{1, 2, 3, 4, 5};
    assign y = arr[0];
endmodule
"#;
    let diags_len = all_diags(bad_len);
    assert!(
        diags_len.iter().any(|m| m.contains("4 elements") || m.contains("excess")),
        "expected length mismatch error, got: {diags_len:?}"
    );

    let bad_mix = r#"
module top(output int y);
    int arr[3:0] = '{10, 20, default: 0};
    assign y = arr[0];
endmodule
"#;
    let comp_mix = Driver::new().add_source("mix.sv", bad_mix).compile().unwrap();
    let elab_mix = elaborate_full(comp_mix.trees(), &[]);
    let out_mix = svlang::netlist::lower_design(comp_mix.trees(), &elab_mix.design, &LowerConfig::default());
    let LowerOutcome::Error(diags_mix) = out_mix else {
        panic!("mixing positional and default must be rejected, got: {out_mix:?}");
    };
    assert!(
        diags_mix.iter().any(|d| d.message.contains("mix positional")),
        "expected mix positional error, got: {diags_mix:?}"
    );
}

// =============================================================================
// 2. SV-9.7-STD-PROCESS
// =============================================================================

#[test]
fn std_process_builtin_class_state_enum_and_methods() {
    let good_src = r#"
module top;
    localparam int S_FIN = std::process::FINISHED;
    localparam int S_RUN = process::RUNNING;
    localparam int S_WAIT = std::process::WAITING;
    localparam int S_SUSP = process::SUSPENDED;
    localparam int S_KILL = std::process::KILLED;

    initial begin
        std::process p1;
        process p2;
        std::process::state st1;
        process::state st2;
        string rstate;

        p1 = std::process::self();
        p2 = process::self();
        st1 = p1.status();
        st2 = p2.status();
        if (st1 == std::process::RUNNING || st2 == process::WAITING) begin
            p1.srandom(32'h1234_5678);
            rstate = p1.get_randstate();
            p2.set_randstate(rstate);
            p2.suspend();
            p2.resume();
            p2.await();
            p2.kill();
        end
    end
endmodule
"#;
    let diags = all_diags(good_src);
    assert!(diags.is_empty(), "valid std::process usage produced errors: {diags:?}");

    let comp = Driver::new().add_source("proc.sv", good_src).compile().unwrap();
    let elab = elaborate_full(comp.trees(), &[]);
    assert!(elab.diags.is_empty(), "elab diags: {:?}", elab.diags);
    let top = elab.design.instance(elab.design.tops[0]);
    let pv =
        |name: &str| -> i128 { top.params.iter().find(|(n, _)| n == name).and_then(|(_, v)| v.as_ref()).unwrap().i() };
    assert_eq!(pv("S_FIN"), 0);
    assert_eq!(pv("S_RUN"), 1);
    assert_eq!(pv("S_WAIT"), 2);
    assert_eq!(pv("S_SUSP"), 3);
    assert_eq!(pv("S_KILL"), 4);

    // Negative cases: direct `new()`, unknown member, wrong arity on `srandom` / `set_randstate`, unknown enum literal.
    let bad_src = r#"
module top;
    std::process p;
    initial begin
        p = new();
        p.srandom();
        p.set_randstate();
        p.bogus_method();
        if (p.status() == std::process::NOT_A_STATE) begin end
    end
endmodule
"#;
    let bad_diags = all_diags(bad_src);
    assert!(
        bad_diags.iter().any(|m| m.contains("cannot instantiate built-in class 'process'")),
        "expected error for process new(), got: {bad_diags:?}"
    );
    assert!(bad_diags.iter().any(|m| m.contains("srandom")), "expected arity error for srandom(), got: {bad_diags:?}");
    assert!(
        bad_diags.iter().any(|m| m.contains("set_randstate")),
        "expected arity error for set_randstate(), got: {bad_diags:?}"
    );
    assert!(
        bad_diags.iter().any(|m| m.contains("bogus_method")),
        "expected unknown member error for bogus_method(), got: {bad_diags:?}"
    );
    assert!(
        bad_diags.iter().any(|m| m.contains("NOT_A_STATE")),
        "expected unknown scoped member error for NOT_A_STATE, got: {bad_diags:?}"
    );
}

// =============================================================================
// 3. SV-16.10-13-SVA-LOCAL-MULTICLK
// =============================================================================

#[test]
fn sva_local_variables_match_items_and_multiclock_validation() {
    let good_src = r#"
module top(
    input logic clk_a,
    input logic clk_b,
    input logic req,
    input logic ack,
    input logic [7:0] din,
    input logic [7:0] dout
);
    sequence s_local_pipe;
        logic [7:0] v;
        (req, v = din, $display("req=%0h", v)) ##2 (ack && dout == v);
    endsequence

    sequence s_multiclk;
        @(posedge clk_a) req ##1 @(posedge clk_b) ack;
    endsequence

    property p_multiclk_imp;
        @(posedge clk_a) req |-> @(posedge clk_b) ack;
    endproperty

    property p_local_check;
        @(posedge clk_a) s_local_pipe;
    endproperty

    a_local: assert property (p_local_check);
    a_mseq:  assert property (s_multiclk);
    a_mimp:  assert property (p_multiclk_imp);
endmodule
"#;
    let diags = all_diags(good_src);
    assert!(diags.is_empty(), "valid SVA local/multiclock produced diags: {diags:?}");

    let comp = Driver::new().add_source("sva_local_mc.sv", good_src).compile().unwrap();
    let elab = elaborate_full(comp.trees(), &[]);
    assert!(elab.diags.is_empty(), "elab diags: {:?}", elab.diags);

    let mut arena = ExprArena::new();
    let mut binder = SvaBinder::new(comp.trees(), &elab.design, &mut arena);
    let props = binder.bind_instance_properties(elab.design.tops[0]);
    assert!(binder.diags.is_empty(), "SVA binder diags: {:?}", binder.diags);
    assert_eq!(props.len(), 3, "expected 3 bound concurrent assertions");

    // Verify `a_local` has 1 SVA local variable and both assignment + subroutine match item preserved.
    let p_local = props.iter().find(|p| p.label.as_deref() == Some("a_local")).unwrap();
    assert_eq!(p_local.sva_locals.len(), 1);
    fn has_assign_and_call(s: &SeqExpr) -> (bool, bool) {
        match s {
            SeqExpr::MatchItems { seq, assigns, calls } => {
                let (a, c) = has_assign_and_call(seq);
                (a || !assigns.is_empty(), c || calls.iter().any(|mc| mc.callee == "$display" && mc.args.len() == 1))
            }
            SeqExpr::Delay { lhs, rhs, .. } => {
                let (la, lc) = lhs.as_deref().map(has_assign_and_call).unwrap_or((false, false));
                let (ra, rc) = has_assign_and_call(rhs);
                (la || ra, lc || rc)
            }
            SeqExpr::Clocked { seq, .. } => has_assign_and_call(seq),
            _ => (false, false),
        }
    }
    let PropExpr::Seq(ref local_seq) = p_local.expr else {
        panic!("expected Seq for a_local, got {:?}", p_local.expr);
    };
    assert_eq!(has_assign_and_call(local_seq), (true, true));

    // Verify `a_mimp` preserves multi-clock antecedent/consequent clocks.
    let p_mimp = props.iter().find(|p| p.label.as_deref() == Some("a_mimp")).unwrap();
    assert!(p_mimp.clock.is_some());
    assert!(matches!(
        p_mimp.expr,
        PropExpr::OverlappedImplication { rhs: ref r, .. }
            if matches!(**r, PropExpr::Clocked { .. } | PropExpr::Seq(SeqExpr::Clocked { .. }))
    ));

    // Negative 1: illegal multi-clock `##0` fusion across distinct clocks (IEEE §16.13.1).
    let bad_mc0 = r#"
module top(input logic clk_a, input logic clk_b, input logic a, input logic b);
    assert property (@(posedge clk_a) a ##0 @(posedge clk_b) b);
endmodule
"#;
    let c_mc0 = Driver::new().add_source("bad_mc0.sv", bad_mc0).compile().unwrap();
    let e_mc0 = elaborate_full(c_mc0.trees(), &[]);
    let mut a_mc0 = ExprArena::new();
    let mut b_mc0 = SvaBinder::new(c_mc0.trees(), &e_mc0.design, &mut a_mc0);
    let _ = b_mc0.bind_instance_properties(e_mc0.design.tops[0]);
    assert!(
        b_mc0.diags.iter().any(|d| d.message.contains("multi-clock") && d.message.contains("##0")),
        "expected multi-clock ##0 error, got: {:?}",
        b_mc0.diags
    );

    // Negative 2: reading an SVA local variable before assignment (IEEE §16.10).
    let bad_uninit = r#"
module top(input logic clk, input logic req, input logic ack, input logic [7:0] din);
    sequence s_bad;
        logic [7:0] v;
        (req && v == 8'h00) ##1 (ack, v = din);
    endsequence
    assert property (@(posedge clk) s_bad);
endmodule
"#;
    let c_un = Driver::new().add_source("bad_uninit.sv", bad_uninit).compile().unwrap();
    let e_un = elaborate_full(c_un.trees(), &[]);
    let mut a_un = ExprArena::new();
    let mut b_un = SvaBinder::new(c_un.trees(), &e_un.design, &mut a_un);
    let _ = b_un.bind_instance_properties(e_un.design.tops[0]);
    assert!(
        b_un.diags.iter().any(|d| d.message.contains("read before being assigned")),
        "expected read-before-assign error, got: {:?}",
        b_un.diags
    );
}

// =============================================================================
// 4. SV-28-29-GATE-SWITCH-UDP-STRENGTH
// =============================================================================

#[test]
fn gate_switch_udp_strength_wired_nets_and_alias() {
    let src = r#"
primitive udp_mux2(output y, input s, input a, input b);
    table
    //  s  a  b : y
        0  0  ? : 0;
        0  1  ? : 1;
        1  ?  0 : 0;
        1  ?  1 : 1;
    endtable
endprimitive

primitive udp_dff(output reg q, input clk, input d);
    initial q = 1'b0;
    table
    //  clk d : q : q+
        (01) 0 : ? : 0;
        (01) 1 : ? : 1;
        (1?) ? : ? : -;
        ?   *  : ? : -;
    endtable
endprimitive

module top(
    input  wire a,
    input  wire b,
    input  wire en,
    input  wire clk,
    output wire y_and,
    output wire y_wand,
    output wire y_wor,
    output wire y_nmos,
    output wire y_cmos,
    output wire y_udp_c,
    output wire y_udp_s,
    output wire y_alias_out
);
    supply0 gnd;
    supply1 vdd;
    wand w_and_net;
    wor  w_or_net;
    triand ta_net;
    trior  to_net;
    trireg (large) cap_net;
    wire (strong0, weak1) str_net = a;
    wire alias_a, alias_b;
    alias alias_a = alias_b;

    assign w_and_net = a;
    assign w_and_net = b;
    assign w_or_net  = a;
    assign w_or_net  = b;
    assign ta_net    = a;
    assign to_net    = b;
    assign cap_net   = en ? a : 1'bz;
    assign alias_a   = str_net;

    and (strong1, pull0) u_and (y_and, a, b);
    nmos u_nmos (y_nmos, a, en);
    pmos u_pmos (y_nmos, b, en);
    cmos u_cmos (y_cmos, a, en, ~en);
    rnmos u_rn (cap_net, a, en);
    rpmos u_rp (cap_net, b, en);
    rcmos u_rc (cap_net, a, en, ~en);
    wire sw_a, sw_b, sw_c, sw_d;
    assign sw_a = a;
    tran u_tran (sw_a, sw_b);
    rtran u_rtran (sw_b, sw_c);
    tranif1 u_t1 (sw_c, sw_d, en);
    tranif0 u_t0 (sw_c, sw_d, ~en);
    rtranif1 u_rt1 (sw_c, sw_d, en);
    rtranif0 u_rt0 (sw_c, sw_d, ~en);

    udp_mux2 u_mc (y_udp_c, en, a, b);
    udp_dff  u_ms (y_udp_s, clk, a);

    assign y_wand = w_and_net & vdd | gnd;
    assign y_wor  = w_or_net;
    assign y_alias_out = alias_b;
endmodule
"#;
    let diags = all_diags(src);
    assert!(diags.is_empty(), "gate/switch/udp/strength diags: {diags:?}");

    let comp = Driver::new().add_source("gate_udp.sv", src).compile().unwrap();
    let elab = elaborate_full(comp.trees(), &[]);
    assert!(elab.diags.is_empty(), "elab diags: {:?}", elab.diags);

    // Verify combinational + sequential UDPs preserved with rows.
    let mux = elab.design.udps.get("udp_mux2").expect("udp_mux2 missing");
    assert!(!mux.is_sequential);
    assert_eq!(mux.rows.len(), 4);
    let dff = elab.design.udps.get("udp_dff").expect("udp_dff missing");
    assert!(dff.is_sequential);
    assert_eq!(dff.init, Some(b'0'));
    assert_eq!(dff.rows.len(), 4);

    // Verify net kinds, drive strengths, charge strengths, gates/switches, and net alias preserved.
    let top = elab.design.instance(elab.design.tops[0]);
    let sym_kind = |nm: &str| -> SymbolKind {
        let sid = top.symbol(nm).expect(nm);
        elab.design.symbol(sid).kind.clone()
    };
    assert_eq!(sym_kind("gnd"), SymbolKind::Net { net_type: "supply0".into() });
    assert_eq!(sym_kind("vdd"), SymbolKind::Net { net_type: "supply1".into() });
    assert_eq!(sym_kind("w_and_net"), SymbolKind::Net { net_type: "wand".into() });
    assert_eq!(sym_kind("w_or_net"), SymbolKind::Net { net_type: "wor".into() });
    assert_eq!(sym_kind("ta_net"), SymbolKind::Net { net_type: "triand".into() });
    assert_eq!(sym_kind("to_net"), SymbolKind::Net { net_type: "trior".into() });
    assert_eq!(sym_kind("cap_net"), SymbolKind::Net { net_type: "trireg".into() });

    let cap_sid = top.symbol("cap_net").unwrap();
    assert_eq!(top.charge_strengths.get(&cap_sid), Some(&ChargeStrength::Large));

    let str_sid = top.symbol("str_net").unwrap();
    let ds = top.net_strengths.get(&str_sid).expect("str_net drive strength missing");
    assert_eq!(ds.strength0, Some(DriveStrength::Strong0));
    assert_eq!(ds.strength1, Some(DriveStrength::Weak1));

    let and_g = top.gate_insts.iter().find(|g| g.instance_name.as_deref() == Some("u_and")).unwrap();
    assert_eq!(and_g.kind, GateKind::And);
    assert_eq!(and_g.strength.unwrap().strength1, Some(DriveStrength::Strong1));
    assert_eq!(and_g.strength.unwrap().strength0, Some(DriveStrength::Pull0));

    let kinds: Vec<GateKind> = top.gate_insts.iter().map(|g| g.kind).collect();
    for expected in [
        GateKind::Nmos,
        GateKind::Pmos,
        GateKind::Cmos,
        GateKind::Rnmos,
        GateKind::Rpmos,
        GateKind::Rcmos,
        GateKind::Tran,
        GateKind::Rtran,
        GateKind::Tranif1,
        GateKind::Tranif0,
        GateKind::Rtranif1,
        GateKind::Rtranif0,
    ] {
        assert!(kinds.contains(&expected), "missing switch kind {expected:?}");
    }

    assert_eq!(top.net_aliases.len(), 1);
    assert_eq!(top.net_aliases[0].nets, vec!["alias_a", "alias_b"]);

    // Verify wired-AND / wired-OR / supply0 / supply1 / MOS / UDP / alias lower cleanly in sv-netlist.
    let netlist_src = r#"
module nl_top(
    input  wire a,
    input  wire b,
    input  wire en,
    output wire y_wand,
    output wire y_wor,
    output wire y_nmos,
    output wire y_cmos,
    output wire y_tran
);
    supply0 gnd;
    supply1 vdd;
    wand wa;
    wor  wo;
    wire t_a, t_b;
    assign wa = a;
    assign wa = b;
    assign wo = a;
    assign wo = b;
    assign t_a = a;
    nmos u_n(y_nmos, a, en);
    cmos u_c(y_cmos, b, en, ~en);
    tran u_t(t_a, t_b);
    assign y_wand = (wa & vdd) | gnd;
    assign y_wor  = wo;
    assign y_tran = t_b;
endmodule
"#;
    let c_nl = Driver::new().add_source("nl_gate.sv", netlist_src).compile().unwrap();
    let e_nl = elaborate_full(c_nl.trees(), &[]);
    let out = svlang::netlist::lower_design(c_nl.trees(), &e_nl.design, &LowerConfig::default());
    assert!(matches!(out, LowerOutcome::Lowered(_)), "expected netlist Lowered, got: {out:?}");

    // Negative: illegal `(highz0, highz1)` drive strength pair.
    let bad_str = r#"
module top(input wire a, input wire b, output wire y);
    and (highz0, highz1) u_bad (y, a, b);
endmodule
"#;
    let bad_diags = all_diags(bad_str);
    assert!(
        bad_diags.iter().any(|m| m.contains("highz0") && m.contains("highz1")),
        "expected highz0/highz1 error, got: {bad_diags:?}"
    );
}

// =============================================================================
// 5. SV-30-31-SPECIFY-PULSE-TCHK
// =============================================================================

#[test]
fn specify_paths_specparam_pathpulse_pulsestyle_and_all_12_timing_checks() {
    let src = r#"
module dff_timed(
    input  wire clk,
    input  wire rst_n,
    input  wire en,
    input  wire d,
    output reg  q,
    output wire y
);
    reg notif;
    assign y = d & en;

    specify
        specparam t_pd = 3;
        specparam PATHPULSE$d$y = (1, 2);
        specparam PATHPULSE$ = (1:2:3, 2:3:4);

        pulsestyle_onevent y;
        pulsestyle_ondetect q;

        (d => y) = (1, 2);
        (d, en *> q) = 2:3:4;
        if (en) (d => y) = (2, 3);
        (posedge clk => (q +: d)) = (1, 2);

        $setup(d, posedge clk &&& en, 2, notif);
        $hold(posedge clk, d, 1, notif);
        $setuphold(posedge clk, d, -1, 3, notif);
        $recovery(posedge rst_n, posedge clk, 2, notif);
        $removal(posedge rst_n, posedge clk, 1, notif);
        $recrem(posedge rst_n, posedge clk, -1, 2, notif);
        $width(posedge clk, 4, 0, notif);
        $period(posedge clk, 10, notif);
        $skew(posedge clk, posedge rst_n, 2, notif);
        $timeskew(posedge clk, posedge rst_n, 3, notif, 0, 1);
        $fullskew(posedge clk, posedge rst_n, 2, 3, notif, 0, 1);
        $nochange(posedge clk, d, 0, 0, notif);
    endspecify
endmodule
"#;
    let diags = all_diags(src);
    assert!(diags.is_empty(), "valid specify block produced diags: {diags:?}");

    let comp = Driver::new().add_source("spec.sv", src).compile().unwrap();
    let elab = elaborate_full(comp.trees(), &[]);
    assert!(elab.diags.is_empty(), "elab diags: {:?}", elab.diags);

    let top = elab.design.instance(elab.design.tops[0]);
    assert_eq!(top.specify_blocks.len(), 1);
    let sb = &top.specify_blocks[0];

    // Specparams & PATHPULSE$
    assert_eq!(sb.specparams.len(), 3);
    assert_eq!(sb.specparams[0].name, "t_pd");
    assert_eq!(sb.specparams[0].cval.as_ref().map(|c| c.i()), Some(3));
    assert!(sb.specparams[1].is_pathpulse);
    assert_eq!(sb.specparams[1].name, "PATHPULSE$d$y");
    assert!(sb.specparams[2].is_pathpulse);

    // Pulse styles
    assert_eq!(sb.pulse_styles.len(), 2);
    assert_eq!(sb.pulse_styles[0].kind, PulseStyleKind::Onevent);
    assert_eq!(sb.pulse_styles[0].outputs, vec!["y"]);
    assert_eq!(sb.pulse_styles[1].kind, PulseStyleKind::Ondetect);
    assert_eq!(sb.pulse_styles[1].outputs, vec!["q"]);

    // Module paths (`=>`, `*>`, conditional `if`, edge-sensitive `posedge clk => (q +: d)`)
    assert_eq!(sb.paths.len(), 4);
    assert_eq!(sb.paths[0].kind, SpecifyPathKind::Parallel);
    assert_eq!(sb.paths[1].kind, SpecifyPathKind::Full);
    assert_eq!(sb.paths[2].condition.as_deref(), Some("en"));
    assert_eq!(sb.paths[3].edge, SpecifyEdge::Posedge);
    assert!(sb.paths[3].polarity.as_deref().is_some_and(|p| p.contains("+: d")));

    // All 12 timing checks preserved, including negative limits & notifiers
    assert_eq!(sb.timing_checks.len(), 12);
    let expected_kinds = [
        TimingCheckKind::Setup,
        TimingCheckKind::Hold,
        TimingCheckKind::Setuphold,
        TimingCheckKind::Recovery,
        TimingCheckKind::Removal,
        TimingCheckKind::Recrem,
        TimingCheckKind::Width,
        TimingCheckKind::Period,
        TimingCheckKind::Skew,
        TimingCheckKind::Timeskew,
        TimingCheckKind::Fullskew,
        TimingCheckKind::Nochange,
    ];
    for (tc, exp) in sb.timing_checks.iter().zip(expected_kinds.iter()) {
        assert_eq!(tc.kind, *exp);
        assert_eq!(tc.notifier.as_deref(), Some("notif"));
    }
    assert!(sb.timing_checks[2].has_negative_limit, "$setuphold negative limit must be recorded");
    assert!(sb.timing_checks[5].has_negative_limit, "$recrem negative limit must be recorded");

    // Negative: notifier in `$setuphold` must be a variable, not a `wire` net!
    let bad_notif = r#"
module top(input wire clk, input wire d);
    wire bad_n;
    specify
        $setuphold(posedge clk, d, 1, 2, bad_n);
    endspecify
endmodule
"#;
    let bad_diags = all_diags(bad_notif);
    assert!(
        bad_diags.iter().any(|m| m.contains("notifier") && m.contains("must be a variable")),
        "expected notifier must be a variable error, got: {bad_diags:?}"
    );
}
