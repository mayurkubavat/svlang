//! Adversarial regression tests for Wave 1 Phase A netlist lowering hardening:
//! - SVL-C1: nested loop jump-scope gating after dynamic outer `break`/`continue`
//! - SVL-C2: task/subroutine call-statement gating after dynamic `break`/`continue`/`return`
//! - SVL-H1: nested `PackedDynSlice`/`PackedIndexedSlice` RMW and local unpacked array X-index no-op
//! - SVL-H2: `inside` wildcard pattern width/signedness extension before `NetOp::WildEq`
//! - SVL-H3: `ConsistentReadWrite` memory abstraction multi-clock / unclocked fallback soundness
//! - SVL-H6: edge-triggered sequential UDP async reset extraction, ambiguous-control rejection, and unmatched `1'bx`
//! - SVL-M3: `always_latch` splitting bit runs by distinct `write_cond`
//! - SVL-L1: 4-state preservation in combinational loop breaking (`preserve_four_state_mux`)

mod sim;

use sim::{assert_topological_order, lower_src, lower_src_cfg, NetlistSim};
use sv_netlist::{
    lower_dual_rail, AbstractionKind, BranchXMode, DualRailConfig, Edge, LowerConfig, LowerOutcome, MemoryAbstractMode,
    NetOp, ValueKind,
};
use sv_semantic::{BitState, CVal};

fn expect_lowered(outcome: LowerOutcome) -> sv_netlist::Netlist {
    let nl = outcome.unwrap_netlist();
    assert_topological_order(&nl);
    nl
}

// ============================================================================
// SVL-C1: Nested loops after dynamic outer `break` / `continue`
// ============================================================================

#[test]
fn svl_c1_nested_loops_gated_after_dynamic_break_and_continue() {
    let src = r#"
module nested_loop_guard (
    input  logic       brk,
    input  logic       cont,
    output logic [7:0] cnt_for,
    output logic [7:0] cnt_while,
    output logic [7:0] cnt_do,
    output logic [7:0] cnt_repeat,
    output logic [7:0] cnt_forever,
    output logic [7:0] cnt_foreach
);
    logic [7:0] arr [0:1];

    always_comb begin
        arr[0]      = 8'd1;
        arr[1]      = 8'd2;
        cnt_for     = 8'd0;
        cnt_while   = 8'd0;
        cnt_do      = 8'd0;
        cnt_repeat  = 8'd0;
        cnt_forever = 8'd0;
        cnt_foreach = 8'd0;

        for (int i = 0; i < 2; i++) begin
            if (brk) break;
            if (cont && (i == 0)) continue;

            for (int j = 0; j < 2; j++) begin
                cnt_for = cnt_for + 8'd1;
            end

            begin
                automatic int w = 0;
                while (w < 2) begin
                    cnt_while = cnt_while + 8'd1;
                    w = w + 1;
                end
            end

            begin
                automatic int d = 0;
                do begin
                    cnt_do = cnt_do + 8'd1;
                    d = d + 1;
                end while (d < 2);
            end

            repeat (2) begin
                cnt_repeat = cnt_repeat + 8'd1;
            end

            begin
                automatic int f = 0;
                forever begin
                    cnt_forever = cnt_forever + 8'd1;
                    f = f + 1;
                    if (f == 2) break;
                end
            end

            foreach (arr[k]) begin
                cnt_foreach = cnt_foreach + arr[k];
            end
        end
    end
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    let mut sim = NetlistSim::new(&nl);

    // Neither break nor continue: outer runs 2 iterations, each inner adds 2 (foreach adds 1+2=3).
    sim.set_u("brk", 0);
    sim.set_u("cont", 0);
    assert_eq!(sim.out_i("cnt_for"), 4);
    assert_eq!(sim.out_i("cnt_while"), 4);
    assert_eq!(sim.out_i("cnt_do"), 4);
    assert_eq!(sim.out_i("cnt_repeat"), 4);
    assert_eq!(sim.out_i("cnt_forever"), 4);
    assert_eq!(sim.out_i("cnt_foreach"), 6);

    // Dynamic break on iteration 0: ALL six inner loops must execute 0 times.
    sim.set_u("brk", 1);
    sim.set_u("cont", 0);
    assert_eq!(sim.out_i("cnt_for"), 0);
    assert_eq!(sim.out_i("cnt_while"), 0);
    assert_eq!(sim.out_i("cnt_do"), 0);
    assert_eq!(sim.out_i("cnt_repeat"), 0);
    assert_eq!(sim.out_i("cnt_forever"), 0);
    assert_eq!(sim.out_i("cnt_foreach"), 0);

    // Dynamic continue on iteration 0 only: iteration 1 executes once.
    sim.set_u("brk", 0);
    sim.set_u("cont", 1);
    assert_eq!(sim.out_i("cnt_for"), 2);
    assert_eq!(sim.out_i("cnt_while"), 2);
    assert_eq!(sim.out_i("cnt_do"), 2);
    assert_eq!(sim.out_i("cnt_repeat"), 2);
    assert_eq!(sim.out_i("cnt_forever"), 2);
    assert_eq!(sim.out_i("cnt_foreach"), 3);
}

#[test]
fn svl_c1_return_inside_nested_loop_preserves_outer_break_gate() {
    let src = r#"
module nested_loop_return (
    input  logic       brk,
    input  logic       ret_inner,
    output logic [7:0] y
);
    function automatic logic [7:0] compute(input logic b, input logic r);
        logic [7:0] acc;
        acc = 8'h10;
        for (int i = 0; i < 2; i++) begin
            if (b) break;
            for (int j = 0; j < 2; j++) begin
                if (r) return 8'hAA;
                acc = acc + 8'd1;
            end
        end
        return acc + 8'h05;
    endfunction

    always_comb begin
        y = compute(brk, ret_inner);
    end
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    let mut sim = NetlistSim::new(&nl);

    // When outer breaks before inner loop, inner `return 8'hAA` MUST NOT fire!
    sim.set_u("brk", 1);
    sim.set_u("ret_inner", 1);
    assert_eq!(sim.out_i("y"), 0x15);

    // When outer does not break and inner returns, `8'hAA` MUST be returned!
    sim.set_u("brk", 0);
    sim.set_u("ret_inner", 1);
    assert_eq!(sim.out_i("y"), 0xAA);

    // Normal completion: 0x10 + 4 + 0x05 = 0x19.
    sim.set_u("brk", 0);
    sim.set_u("ret_inner", 0);
    assert_eq!(sim.out_i("y"), 0x19);
}

// ============================================================================
// SVL-C2: Task call statements after dynamic `break` / `continue` / `return`
// ============================================================================

#[test]
fn svl_c2_task_call_gated_on_caller_local_reach() {
    let src = r#"
module task_call_guard (
    input  logic       brk,
    input  logic       skip,
    input  logic       callee_ret,
    output logic [7:0] g_out,
    output logic [7:0] out_arg,
    output logic [7:0] io_arg,
    output logic [7:0] after_loop
);
    task automatic mutate(input logic early, output logic [7:0] o, inout logic [7:0] io);
        g_out = g_out + 8'd10;
        o     = 8'h55;
        io    = io + 8'd3;
        if (early) return;
        g_out = g_out + 8'd1;
    endtask

    always_comb begin
        g_out      = 8'd1;
        out_arg    = 8'h22;
        io_arg     = 8'd4;
        after_loop = 8'h00;

        for (int i = 0; i < 2; i++) begin
            if (brk) break;
            if (skip && (i == 0)) continue;
            mutate(callee_ret, out_arg, io_arg);
        end

        // Callee's `return;` must NEVER suppress statements in the caller!
        after_loop = 8'h99;
    end
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    let mut sim = NetlistSim::new(&nl);

    // Dynamic `brk = 1`: task must NOT modify `g_out`, `out_arg`, or `io_arg`.
    sim.set_u("brk", 1);
    sim.set_u("skip", 0);
    sim.set_u("callee_ret", 0);
    assert_eq!(sim.out_i("g_out"), 1);
    assert_eq!(sim.out_i("out_arg"), 0x22);
    assert_eq!(sim.out_i("io_arg"), 4);
    assert_eq!(sim.out_i("after_loop"), 0x99);

    // `skip = 1, callee_ret = 1`: task runs once (on i=1), returns early inside callee,
    // adds 10 (not 11) to `g_out`, writes `out_arg = 0x55`, `io_arg = 7`, and caller continues!
    sim.set_u("brk", 0);
    sim.set_u("skip", 1);
    sim.set_u("callee_ret", 1);
    assert_eq!(sim.out_i("g_out"), 11);
    assert_eq!(sim.out_i("out_arg"), 0x55);
    assert_eq!(sim.out_i("io_arg"), 7);
    assert_eq!(sim.out_i("after_loop"), 0x99);

    // Normal 2 iterations with `callee_ret = 0`: g_out = 1 + 11 + 11 = 23, io_arg = 4 + 3 + 3 = 10.
    sim.set_u("brk", 0);
    sim.set_u("skip", 0);
    sim.set_u("callee_ret", 0);
    assert_eq!(sim.out_i("g_out"), 23);
    assert_eq!(sim.out_i("out_arg"), 0x55);
    assert_eq!(sim.out_i("io_arg"), 10);
    assert_eq!(sim.out_i("after_loop"), 0x99);
}

// ============================================================================
// SVL-H1: Nested dynamic packed slices & local unpacked array X-index no-op
// ============================================================================

#[test]
fn svl_h1_nested_packed_dyn_and_indexed_slice_on_local() {
    let src = r#"
module nested_packed_local (
    input  logic [1:0] row,
    input  logic [2:0] bit_idx,
    input  logic [3:0] nib,
    input  logic       bval,
    output logic [31:0] y_dyn,
    output logic [31:0] y_idx
);
    always_comb begin
        logic [3:0][7:0] a;
        logic [3:0][7:0] b;
        a = 32'hA0_B0_C0_D0;
        a[row][3:0] = nib;
        a[row][bit_idx] = bval;
        y_dyn = a;

        b = 32'h11_22_33_44;
        b[row +: 2][3:0] = nib;
        y_idx = b;
    end
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    let mut sim = NetlistSim::new(&nl);

    // row = 1 (byte 1 = 0xC0): set [3:0] = 4'h5 -> 0xC5, then set bit 7 = 0 -> 0x45.
    // Other bytes (0xA0, 0xB0, 0xD0) and bits [6:4] of byte 1 must remain intact!
    sim.set_u("row", 1);
    sim.set_u("bit_idx", 7);
    sim.set_u("nib", 0x5);
    sim.set_u("bval", 0);
    assert_eq!(sim.out_i("y_dyn") as u32, 0xA0_B0_45_D0);

    // b[1 +: 2] selects {b[2], b[1]} = 16'h2233; bits [3:0] := 4'h5 -> 16'h2235 -> b = 32'h11_22_35_44!
    // b[2] (0x22), b[3] (0x11), b[0] (0x44), and b[1][7:4] (0x3) must all remain intact!
    assert_eq!(sim.out_i("y_idx") as u32, 0x11_22_35_44);

    // Partial OOB indexed part-select: row = 3 -> b[3 +: 2] has lane 0 = b[3] (in bounds), lane 1 OOB.
    sim.set_u("row", 3);
    sim.set_u("nib", 0x9);
    assert_eq!(sim.out_i("y_idx") as u32, 0x19_22_33_44);
}

#[test]
fn svl_h1_local_unpacked_array_x_index_write_is_noop() {
    let src = r#"
module local_unpacked_x_idx (
    input  logic [1:0] idx,
    input  logic [7:0] wval,
    output logic [7:0] o0,
    output logic [7:0] o1,
    output logic [7:0] o2,
    output logic [7:0] o3
);
    always_comb begin
        logic [7:0] arr [0:3];
        arr[0] = 8'h11;
        arr[1] = 8'h22;
        arr[2] = 8'h33;
        arr[3] = 8'h44;
        arr[idx] = wval;
        o0 = arr[0];
        o1 = arr[1];
        o2 = arr[2];
        o3 = arr[3];
    end
endmodule
"#;
    let cfg = LowerConfig { allow_four_state_ops: true, branch_x_mode: BranchXMode::TMerge, ..LowerConfig::default() };
    let nl = expect_lowered(lower_src_cfg(src, &[], &cfg));

    // Direct 4-state netlist sim with unknown index `2'bxx`.
    let mut sim = NetlistSim::new(&nl);
    sim.set_cval("idx", CVal::all_x(2, false));
    sim.set_u("wval", 0xFF);
    assert_eq!(sim.out_cval("o0"), CVal::new(8, false, 0x11));
    assert_eq!(sim.out_cval("o1"), CVal::new(8, false, 0x22));
    assert_eq!(sim.out_cval("o2"), CVal::new(8, false, 0x33));
    assert_eq!(sim.out_cval("o3"), CVal::new(8, false, 0x44));

    // Dual-rail 4-state check: X index produces 0 unknown bits on every element!
    let dr = lower_dual_rail(&nl, &DualRailConfig { branch_mode: BranchXMode::TMerge, ..Default::default() });
    let mut dr_sim = NetlistSim::new(&dr);
    dr_sim.set_u("idx$v", 0);
    dr_sim.set_u("idx$u", 0b11); // all-X index
    dr_sim.set_u("wval$v", 0xFF);
    dr_sim.set_u("wval$u", 0);
    assert_eq!((dr_sim.out_i("o0$v"), dr_sim.out_i("o0$u")), (0x11, 0));
    assert_eq!((dr_sim.out_i("o1$v"), dr_sim.out_i("o1$u")), (0x22, 0));
    assert_eq!((dr_sim.out_i("o2$v"), dr_sim.out_i("o2$u")), (0x33, 0));
    assert_eq!((dr_sim.out_i("o3$v"), dr_sim.out_i("o3$u")), (0x44, 0));

    // Valid index `2'd2` updates only element 2.
    dr_sim.set_u("idx$v", 2);
    dr_sim.set_u("idx$u", 0);
    assert_eq!((dr_sim.out_i("o2$v"), dr_sim.out_i("o2$u")), (0xFF, 0));
    assert_eq!((dr_sim.out_i("o1$v"), dr_sim.out_i("o1$u")), (0x22, 0));
}

// ============================================================================
// SVL-H2: `inside` wildcard width & signedness extension
// ============================================================================

#[test]
fn svl_h2_inside_wildcard_width_and_signedness_extension() {
    let src = r#"
module inside_wild_ext (
    input  logic        [7:0] ux,
    input  logic signed [7:0] sx,
    input  logic        [3:0] n4,
    output logic              hit_u_narrow,
    output logic              hit_s_narrow,
    output logic              hit_u_vs_signed_pat,
    output logic              hit_wide_pat
);
    assign hit_u_narrow        = ux inside { 4'b10?? };
    assign hit_s_narrow        = sx inside { 4'sb10?? };
    assign hit_u_vs_signed_pat = ux inside { 4'sb10?? };
    assign hit_wide_pat        = n4 inside { 8'b0000_10?? };
endmodule
"#;
    let nl = expect_lowered(lower_src(src));

    // Structural IR invariant: every `NetOp::WildEq` operand width must equal `rhs.w`.
    let mut wild_count = 0usize;
    for v in &nl.values {
        if let ValueKind::Op { op: NetOp::WildEq { rhs }, args } = &v.kind {
            wild_count += 1;
            assert_eq!(
                nl.value(args[0]).width,
                rhs.w,
                "WildEq operand width {} must equal pattern width {}",
                nl.value(args[0]).width,
                rhs.w
            );
            assert_eq!(rhs.w, 8);
        }
    }
    assert_eq!(wild_count, 4);

    let mut sim = NetlistSim::new(&nl);

    // 8'b0000_1011 matches zero-extended 4'b10?? and unsigned-promoted 4'sb10??;
    // 8'sb1111_1001 matches sign-extended 4'sb10??; 4'b1010 matches 8'b0000_10??.
    sim.set_u("ux", 0b0000_1011);
    sim.set_cval("sx", CVal::new(8, true, -7)); // 8'b1111_1001
    sim.set_u("n4", 0b1010);
    assert_eq!(sim.out_i("hit_u_narrow"), 1);
    assert_eq!(sim.out_i("hit_s_narrow"), 1);
    assert_eq!(sim.out_i("hit_u_vs_signed_pat"), 1);
    assert_eq!(sim.out_i("hit_wide_pat"), 1);

    // Non-zero upper bits on unsigned `ux` must NOT match zero-extended `4'b10??` or `4'sb10??`.
    // Positive `sx = +9` (8'b0000_1001) must NOT match sign-extended `4'sb10??` (8'sb1111_10??).
    sim.set_u("ux", 0b1111_1011);
    sim.set_cval("sx", CVal::new(8, true, 9));
    sim.set_u("n4", 0b0110);
    assert_eq!(sim.out_i("hit_u_narrow"), 0);
    assert_eq!(sim.out_i("hit_s_narrow"), 0);
    assert_eq!(sim.out_i("hit_u_vs_signed_pat"), 0);
    assert_eq!(sim.out_i("hit_wide_pat"), 0);
}

// ============================================================================
// SVL-H3: `ConsistentReadWrite` memory abstraction soundness
// ============================================================================

#[test]
fn svl_h3_consistent_rw_falls_back_on_multiclk_and_unclocked_writes() {
    let base_src = r#"
module dual_clk_ram (
    input  logic       clk_a,
    input  logic       clk_b,
    input  logic       we_a,
    input  logic       we_b,
    input  logic [2:0] wa_a,
    input  logic [2:0] wa_b,
    input  logic [7:0] wd_a,
    input  logic [7:0] wd_b,
    input  logic [2:0] ra,
    output logic [7:0] rd
);
    logic [7:0] mem [0:7];
    always_ff @(posedge clk_a) if (we_a) mem[wa_a] <= wd_a;
    assign rd = mem[ra];
endmodule
"#;
    let base_nl = expect_lowered(lower_src(base_src));
    assert_eq!(base_nl.memories.len(), 1);
    let clk_b = base_nl.inputs.iter().find(|p| p.name == "clk_b").unwrap().value;
    let we_b = base_nl.inputs.iter().find(|p| p.name == "we_b").unwrap().value;
    let wa_b = base_nl.inputs.iter().find(|p| p.name == "wa_b").unwrap().value;
    let wd_b = base_nl.inputs.iter().find(|p| p.name == "wd_b").unwrap().value;
    let loc = base_nl.memories[0].loc;

    // Multi-clock memory: second write port on `clk_b` must force fallback to `UnconstrainedRead`.
    let mut mc_nl = base_nl.clone();
    mc_nl.memories[0].writes.push(sv_netlist::MemWritePort {
        clock: Some(sv_netlist::ClockSpec::simple(clk_b, Edge::Posedge)),
        addr: wa_b,
        data: wd_b,
        enable: we_b,
        loc,
    });
    let entry = mc_nl
        .abstract_memory("mem", MemoryAbstractMode::ConsistentReadWrite { tracked_slots: 2 })
        .expect("multi-clock memory abstraction must fall back cleanly");
    assert_eq!(
        entry.kind,
        AbstractionKind::MemoryAbstract(MemoryAbstractMode::UnconstrainedRead),
        "multi-clock memory must fall back to UnconstrainedRead rather than skipping a write clock"
    );
    assert!(entry.sound_over_approx);
    assert!(
        mc_nl.states.iter().all(|s| !s.name.contains("_abs_slot")),
        "multi-clock fallback must not install stale tracked slot registers"
    );
    mc_nl.verify_abstraction_soundness().expect("fallback abstraction must be sound");

    // Mixed clocked + unclocked memory write ports must also fall back cleanly to `UnconstrainedRead`.
    let mut uc_nl = base_nl;
    uc_nl.memories[0].writes.push(sv_netlist::MemWritePort { clock: None, addr: wa_b, data: wd_b, enable: we_b, loc });
    let uc_entry = uc_nl
        .abstract_memory("mem", MemoryAbstractMode::ConsistentReadWrite { tracked_slots: 1 })
        .expect("mixed clocked/unclocked memory abstraction must fall back cleanly");
    assert_eq!(uc_entry.kind, AbstractionKind::MemoryAbstract(MemoryAbstractMode::UnconstrainedRead));
    assert!(uc_nl.states.iter().all(|s| !s.name.contains("_abs_slot")));
    uc_nl.verify_abstraction_soundness().expect("unclocked fallback abstraction must be sound");

    // Control: single-clock multi-write-port memory DOES install tracked slots cleanly.
    let single_clk_src = r#"
module single_clk_2w_ram (
    input  logic       clk,
    input  logic       we0,
    input  logic       we1,
    input  logic [2:0] wa0,
    input  logic [2:0] wa1,
    input  logic [7:0] wd0,
    input  logic [7:0] wd1,
    input  logic [2:0] ra,
    output logic [7:0] rd
);
    logic [7:0] mem [0:7];
    always_ff @(posedge clk) begin
        if (we0) mem[wa0] <= wd0;
        if (we1) mem[wa1] <= wd1;
    end
    assign rd = mem[ra];
endmodule
"#;
    let mut sc_nl = expect_lowered(lower_src(single_clk_src));
    let sc_entry = sc_nl
        .abstract_memory("mem", MemoryAbstractMode::ConsistentReadWrite { tracked_slots: 2 })
        .expect("single-clock memory must support ConsistentReadWrite");
    assert_eq!(
        sc_entry.kind,
        AbstractionKind::MemoryAbstract(MemoryAbstractMode::ConsistentReadWrite { tracked_slots: 2 })
    );
    assert_eq!(sc_nl.states.len(), 6);
    sc_nl.verify_abstraction_soundness().expect("single-clock ConsistentReadWrite must be sound");
}

// ============================================================================
// SVL-H6: Edge-triggered sequential UDP async reset, ambiguous reject, X default
// ============================================================================

#[test]
fn svl_h6_sequential_udp_async_reset_and_unmatched_x() {
    let src = r#"
primitive dff_arst (q, clk, rst_n, d);
    output reg q;
    input clk, rst_n, d;
    initial q = 1;
    table
        ?    0 ? : ? : 0;
        (01) 1 0 : ? : 0;
        (01) 1 1 : ? : 1;
        (10) 1 ? : ? : -;
        ?    1 * : ? : -;
    endtable
endprimitive

primitive dff_hold (q, clk, d);
    output reg q;
    input clk, d;
    initial q = 1;
    table
        (01) 0 : ? : 0;
        (01) 1 : ? : 1;
        (0?) ? : ? : -;
        ?    * : ? : -;
    endtable
endprimitive

module udp_top (
    input  logic clk,
    input  logic rst_n,
    input  logic d,
    output logic q_arst,
    output logic q_hold
);
    dff_arst u_arst (q_arst, clk, rst_n, d);
    dff_hold u_hold (q_hold, clk, d);
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    let st_arst = nl.states.iter().find(|s| s.name.contains("u_arst")).expect("u_arst state");
    assert_eq!(st_arst.clock.expect("clock").edge, Edge::Posedge);
    let ar = st_arst.async_reset.expect("unambiguous active-low async reset must be extracted");
    assert!(!ar.active_high, "rst_n == 0 must lower as active_high = false");

    let mut sim = NetlistSim::new(&nl);
    // Active-low async reset forces q_arst = 0 immediately without any clock edge!
    sim.set_u("rst_n", 0);
    sim.set_u("d", 1);
    assert_eq!(sim.out_i("q_arst"), 0);

    // Release reset and clock in d = 1 -> q_arst = 1, q_hold = 1.
    sim.set_u("rst_n", 1);
    sim.tick_posedge("clk");
    assert_eq!(sim.out_i("q_arst"), 1);
    assert_eq!(sim.out_i("q_hold"), 1);

    // Drive d = 1'bx on posedge clk:
    // - `dff_arst` has NO active-edge `-` hold rule -> unmatched combination drives `1'bx`!
    // - `dff_hold` HAS `(0?) ? : ? : -;` -> holds `1`!
    sim.set_cval("d", CVal::all_x(1, false));
    sim.tick_posedge("clk");
    assert_eq!(sim.out_cval("q_arst").bit_state(0), BitState::X);
    assert_eq!(sim.out_cval("q_hold").bit_state(0), BitState::One);
}

#[test]
fn svl_h6_sequential_udp_multiple_async_controls_rejected_as_unsupported() {
    let src = r#"
primitive dff_sr (q, clk, rst, set, d);
    output reg q;
    input clk, rst, set, d;
    table
        ?    1 0 ? : ? : 0;
        ?    0 1 ? : ? : 1;
        (01) 0 0 0 : ? : 0;
        (01) 0 0 1 : ? : 1;
    endtable
endprimitive

module udp_sr_top (
    input  logic clk,
    input  logic rst,
    input  logic set,
    input  logic d,
    output logic q
);
    dff_sr u_sr (q, clk, rst, set, d);
endmodule
"#;
    match lower_src(src) {
        LowerOutcome::Unsupported(ds) => {
            assert!(
                ds.iter().any(|d| d.message.contains("dff_sr")),
                "expected Unsupported mentioning dff_sr, got {ds:#?}"
            );
        }
        other => panic!("expected LowerOutcome::Unsupported for multi-async sequential UDP, got {other:#?}"),
    }
}

// ============================================================================
// SVL-M3: `always_latch` splits bit runs by distinct `write_cond`
// ============================================================================

#[test]
fn svl_m3_always_latch_splits_runs_by_distinct_write_cond() {
    let src = r#"
module split_latch (
    input  logic       en_lo,
    input  logic       en_hi,
    input  logic [7:0] d,
    output logic [7:0] q
);
    always_latch begin
        if (en_lo) q[3:0] = d[3:0];
        if (en_hi) q[7:4] = d[7:4];
    end
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    assert_eq!(nl.states.len(), 2, "distinct per-slice latch enables must emit 2 separate latch states");

    let st_lo = nl.states.iter().find(|s| s.name.ends_with("[3:0]")).expect("q[3:0] latch");
    let st_hi = nl.states.iter().find(|s| s.name.ends_with("[7:4]")).expect("q[7:4] latch");
    assert_eq!(st_lo.width, 4);
    assert_eq!(st_hi.width, 4);

    let le_lo = st_lo.latch_enable.expect("q[3:0] latch enable");
    let le_hi = st_hi.latch_enable.expect("q[7:4] latch enable");
    assert_ne!(le_lo, le_hi, "distinct bit-slice latches must not share a merged enable");

    let mut sim = NetlistSim::new(&nl);
    // Verify each split latch enable tracks ONLY its own enable input across all 4 combinations.
    for en_lo in 0..=1 {
        for en_hi in 0..=1 {
            sim.set_u("en_lo", en_lo);
            sim.set_u("en_hi", en_hi);
            sim.eval_comb();
            assert_eq!(sim.vals[le_lo.0 as usize].i(), en_lo, "q[3:0] enable must equal en_lo");
            assert_eq!(sim.vals[le_hi.0 as usize].i(), en_hi, "q[7:4] enable must equal en_hi");
        }
    }

    sim.set_u("en_lo", 1);
    sim.set_u("en_hi", 0);
    sim.set_u("d", 0xAB);
    assert_eq!(sim.out_cval("q").slice(0, 4, false), CVal::new(4, false, 0xB));

    sim.set_u("en_lo", 0);
    sim.set_u("en_hi", 1);
    sim.set_u("d", 0xCD);
    assert_eq!(sim.out_i("q"), 0xCB, "q[3:0] must hold 0xB while q[7:4] loads 0xC");

    sim.set_u("en_lo", 0);
    sim.set_u("en_hi", 0);
    sim.set_u("d", 0x00);
    assert_eq!(sim.out_i("q"), 0xCB, "both latch halves must hold when disabled");
}

// ============================================================================
// SVL-L1: 4-state preservation in combinational loop breaking
// ============================================================================

#[test]
fn svl_l1_comb_loop_preserves_four_state_x_propagation() {
    let four_state_loop = r#"
module xor_self_loop_4s (
    input  logic d,
    output logic y
);
    logic a;
    assign a = (a ^ a) | d;
    assign y = a;
endmodule
"#;
    // Default 2-state mode: `a ^ a` folds to 0 via ROBDD false-loop breaking.
    let nl_2s = expect_lowered(lower_src(four_state_loop));
    let mut sim_2s = NetlistSim::new(&nl_2s);
    sim_2s.set_u("d", 0);
    assert_eq!(sim_2s.out_i("y"), 0);
    sim_2s.set_u("d", 1);
    assert_eq!(sim_2s.out_i("y"), 1);

    // 4-state mode (`allow_four_state_ops = true`): `a ^ a` is NOT collapsed to 0, so
    // the 4-state X-propagating self-cycle is preserved and reported rather than silently erased.
    let cfg_4s = LowerConfig { allow_four_state_ops: true, ..LowerConfig::default() };
    match lower_src_cfg(four_state_loop, &[], &cfg_4s) {
        LowerOutcome::Error(ds) => {
            assert!(
                ds.iter().any(|d| d.message.to_lowercase().contains("loop")),
                "expected combinational loop diagnostic under 4-state mode, got {ds:#?}"
            );
        }
        other => panic!("expected combinational loop error under allow_four_state_ops, got {other:#?}"),
    }

    // XMerge mode (`preserve_four_state_mux = true`): also skips 2-state ROBDD loop erasure on 4-state nodes.
    let cfg_xm = LowerConfig { branch_x_mode: BranchXMode::XMerge, ..LowerConfig::default() };
    assert!(
        matches!(lower_src_cfg(four_state_loop, &[], &cfg_xm), LowerOutcome::Error(_)),
        "expected 4-state loop preserved under BranchXMode::XMerge"
    );

    // Pure 2-state (`bit`) false loop STILL breaks cleanly even with `allow_four_state_ops = true`.
    let two_state_loop = r#"
module xor_self_loop_2s (
    input  bit d,
    output bit y
);
    bit a;
    assign a = (a ^ a) | d;
    assign y = a;
endmodule
"#;
    let nl_bit = expect_lowered(lower_src_cfg(two_state_loop, &[], &cfg_4s));
    let mut sim_bit = NetlistSim::new(&nl_bit);
    sim_bit.set_u("d", 1);
    assert_eq!(sim_bit.out_i("y"), 1);
}

#[test]
fn review_r2_must_fix_8_sequential_udp_opposite_edge_wildcard_rejected_as_unsupported() {
    let src = r#"
primitive dff_wild_neg (q, clk, d);
    output reg q;
    input clk, d;
    table
        (01) 0 : ? : 0;
        (01) 1 : ? : 1;
        (?0) ? : ? : 0;
    endtable
endprimitive

module udp_wild_top (
    input  logic clk,
    input  logic d,
    output logic q
);
    dff_wild_neg u_dff (q, clk, d);
endmodule
"#;
    match lower_src(src) {
        LowerOutcome::Unsupported(ds) => {
            assert!(
                ds.iter().any(|d| d.message.contains("dff_wild_neg")),
                "expected Unsupported mentioning dff_wild_neg, got {ds:#?}"
            );
        }
        other => panic!("expected LowerOutcome::Unsupported for posedge UDP with (?0) row, got {other:#?}"),
    }
}

#[test]
fn review_r3_must_fix_4_sequential_udp_wildcard_any_edge_rejected() {
    // 1. `(??)` matches BOTH posedge and negedge with non-NoChange output (disjoint `en=0`) -> MUST fail closed!
    let src_qq = r#"
primitive dff_qq (q, clk, en, d);
    output reg q;
    input clk, en, d;
    table
        (01) 1 0 : ? : 0;
        (01) 1 1 : ? : 1;
        (??) 0 ? : ? : 0;
    endtable
endprimitive

module udp_qq_top (input logic clk, en, d, output logic q);
    dff_qq u_dff (q, clk, en, d);
endmodule
"#;
    match lower_src(src_qq) {
        LowerOutcome::Unsupported(ds) => {
            assert!(
                ds.iter().any(|d| d.message.contains("dff_qq")),
                "expected Unsupported mentioning dff_qq, got {ds:#?}"
            );
        }
        other => panic!("expected LowerOutcome::Unsupported for posedge UDP with (??) non-hold row, got {other:#?}"),
    }

    // 2. `*` (`EdgeAny`) on the clock column with non-NoChange output (disjoint `en=0`) -> MUST fail closed!
    let src_star = r#"
primitive dff_star (q, clk, en, d);
    output reg q;
    input clk, en, d;
    table
        (01) 1 0 : ? : 0;
        (01) 1 1 : ? : 1;
        *    0 ? : ? : 1;
    endtable
endprimitive

module udp_star_top (input logic clk, en, d, output logic q);
    dff_star u_dff (q, clk, en, d);
endmodule
"#;
    match lower_src(src_star) {
        LowerOutcome::Unsupported(ds) => {
            assert!(
                ds.iter().any(|d| d.message.contains("dff_star")),
                "expected Unsupported mentioning dff_star, got {ds:#?}"
            );
        }
        other => panic!("expected LowerOutcome::Unsupported for posedge UDP with `*` non-hold row, got {other:#?}"),
    }
}

// ============================================================================
// Subroutine formal/return packed_bounds (inline, ascending, implicit, typedef)
// ============================================================================

#[test]
fn subroutine_formal_and_return_packed_bounds_non_zero_lsb() {
    let src = r#"
package addr_pkg;
    typedef logic [63:6] pkg_addr_t;

    function automatic logic [4:0] pkg_lo5(input pkg_addr_t a);
        return a[10:6];
    endfunction
endpackage

module sub_pbounds (
    input  logic [63:6] addr,
    input  logic [6:13] asc_in,
    output logic        b6,
    output logic [4:0]  lo5,
    output logic [3:0]  idx_ps,
    output logic [3:0]  asc_hi,
    output logic        asc_lsb,
    output logic [7:0]  ret_assigned,
    output logic [7:0]  imp_ret,
    output logic [4:0]  pkg_td_lo5,
    output logic [4:0]  mod_td_lo5,
    output logic [7:0]  task_out,
    output logic [7:0]  task_io
);
    typedef logic [63:6] mod_addr_t;

    function automatic logic get_bit6(input logic [63:6] a);
        return a[6];
    endfunction

    function automatic logic [4:0] get_lo5(input logic [63:6] a);
        return a[10:6];
    endfunction

    function automatic logic [3:0] get_idx_ps(input logic [63:6] a);
        return a[6 +: 4];
    endfunction

    function automatic logic [3:0] get_asc_hi(input logic [6:13] x);
        return x[6:9];
    endfunction

    function automatic logic get_asc_lsb(input logic [6:13] x);
        return x[13];
    endfunction

    function automatic logic [13:6] build_ret(input logic [3:0] hi, input logic [3:0] lo);
        build_ret = '0;
        build_ret[13:10] = hi;
        build_ret[9:6]   = lo;
    endfunction

    function automatic [13:6] build_imp(input logic [3:0] hi, input logic [3:0] lo);
        build_imp = '0;
        build_imp[13:10] = hi;
        build_imp[9:6]   = lo;
    endfunction

    function automatic logic [4:0] get_mod_td(input mod_addr_t a);
        mod_addr_t tmp;
        tmp = a;
        return tmp[10:6];
    endfunction

    task automatic write_slices(
        input  logic [13:6] src,
        output logic [13:6] dst,
        inout  logic [13:6] io
    );
        dst = '0;
        dst[9:6]   = src[13:10];
        dst[13:10] = src[9:6];
        io[9:6]    = ~io[9:6];
    endtask

    always_comb begin
        logic [13:6] io_tmp;
        b6           = get_bit6(addr);
        lo5          = get_lo5(addr);
        idx_ps       = get_idx_ps(addr);
        asc_hi       = get_asc_hi(asc_in);
        asc_lsb      = get_asc_lsb(asc_in);
        ret_assigned = build_ret(4'hA, 4'h5);
        imp_ret      = build_imp(4'hC, 4'h3);
        pkg_td_lo5   = addr_pkg::pkg_lo5(addr);
        mod_td_lo5   = get_mod_td(addr);
        io_tmp       = 8'hF0;
        write_slices(8'h3C, task_out, io_tmp);
        task_io      = io_tmp;
    end
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    let mut sim = NetlistSim::new(&nl);
    // `addr` is [63:6] (58 bits). Physical bits [4:0] correspond to SV [10:6].
    // Put 5'b10110 (0x16) in physical bits [4:0] and non-zero pattern above so wrong-offset bugs show immediately.
    sim.set_u("addr", (0xDEAD_BEEFi128 << 5) | 0b1_0110);
    // `asc_in` is [6:13] (8 bits): SV bit 6 is physical MSB (bit 7), SV bit 13 is physical LSB (bit 0).
    sim.set_u("asc_in", 0b1010_0001);

    assert_eq!(sim.out_i("b6"), 0, "a[6] is physical bit 0");
    assert_eq!(sim.out_i("lo5"), 0b1_0110, "a[10:6] is physical bits [4:0]");
    assert_eq!(sim.out_i("idx_ps"), 0b0110, "a[6 +: 4] is physical bits [3:0]");
    assert_eq!(sim.out_i("asc_hi"), 0b1010, "asc[6:9] is physical MSB nibble [7:4]");
    assert_eq!(sim.out_i("asc_lsb"), 1, "asc[13] is physical LSB bit 0");
    assert_eq!(sim.out_i("ret_assigned"), 0xA5, "function return local [13:10]/[9:6] writes");
    assert_eq!(sim.out_i("imp_ret"), 0xC3, "implicit vector return [13:6] writes");
    assert_eq!(sim.out_i("pkg_td_lo5"), 0b1_0110, "package typedef [63:6] formal bounds");
    assert_eq!(sim.out_i("mod_td_lo5"), 0b1_0110, "module typedef [63:6] formal & local bounds");
    assert_eq!(sim.out_i("task_out"), 0xC3, "task output [13:6] slice writes");
    assert_eq!(sim.out_i("task_io"), 0xFF, "task inout [13:6] read-modify-write on [9:6]");
}

// ============================================================================
// Instance-array wide port actual slicing (IEEE 1800-2023 §23.3.3.5)
// ============================================================================

#[test]
fn instance_array_wide_port_slicing_packed_unpacked_expr_and_inout() {
    let src = r#"
module lane (
    input  logic [7:0] a,
    input  logic [7:0] mask,
    output logic [7:0] y
);
    assign y = a ^ mask;
endmodule

module io_lane (
    input  logic en,
    input  logic d,
    inout  wire  pad,
    output logic obs
);
    assign pad = en ? d : 1'bz;
    assign obs = pad;
endmodule

module inst_arr_top (
    input  logic [31:0]      in_bus,
    input  logic [35:0]      wider_bus,
    input  logic [15:0]      hi16,
    input  logic [15:0]      lo16,
    input  logic [7:0]       mask,
    input  logic [3:0][7:0]  md_in,
    input  logic [7:0]       u_asc_in [0:3],
    input  logic [7:0]       u_desc_in [3:0],
    input  logic [3:0]       io_en,
    input  logic [3:0]       io_d,
    output logic [31:0]      out_desc,
    output logic [31:0]      out_asc,
    output logic [31:0]      out_slice_expr,
    output logic [15:0]      out_hi16,
    output logic [15:0]      out_lo16,
    output logic [3:0][7:0]  md_out,
    output logic [7:0]       u_asc_out [0:3],
    output logic [7:0]       u_desc_out [3:0],
    output logic [3:0]       io_obs
);
    // 1. Descending instance array [3:0] with wide packed input/output + scalar fanout `mask`.
    lane u_desc [3:0] (
        .a    (in_bus),
        .mask (mask),
        .y    (out_desc)
    );

    // 2. Ascending instance array [0:3]: u_asc[3] is rightmost -> LSB [7:0], u_asc[0] -> MSB [31:24].
    //    Since both input & output slice consistently, out_asc == in_bus ^ {4{mask}} and
    //    we also check slice-expr input `wider_bus[35:4]` and concat input/output.
    lane u_asc [0:3] (
        .a    (in_bus),
        .mask (mask),
        .y    (out_asc)
    );

    // 3. Non-symbol packed expressions: part-select actual input and concatenation actual input/output.
    lane u_expr [3:0] (
        .a    (wider_bus[35:4]),
        .mask (8'h0F),
        .y    (out_slice_expr)
    );

    lane u_concat [3:0] (
        .a    ({hi16, lo16}),
        .mask (8'hFF),
        .y    ({out_hi16, out_lo16})
    );

    // 4. Multi-dimensional packed array [3:0][7:0] (32 bits total).
    lane u_md [3:0] (
        .a    (md_in),
        .mask (8'h55),
        .y    (md_out)
    );

    // 5. Unpacked array connections: ascending [0:3] and descending [3:0].
    lane u_unp_asc [0:3] (
        .a    (u_asc_in),
        .mask (8'h01),
        .y    (u_asc_out)
    );
    lane u_unp_desc [3:0] (
        .a    (u_desc_in),
        .mask (8'h02),
        .y    (u_desc_out)
    );

    // 6. Wide packed `inout` wire bus sliced across 4 instances.
    wire [3:0] pad_bus;
    io_lane u_io [3:0] (
        .en  (io_en),
        .d   (io_d),
        .pad (pad_bus),
        .obs (io_obs)
    );
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    let mut sim = NetlistSim::new(&nl);
    sim.set_u("in_bus", 0x1234_5678);
    sim.set_u("wider_bus", 0xA_BCDE_F010);
    sim.set_u("hi16", 0x1122);
    sim.set_u("lo16", 0x3344);
    sim.set_u("mask", 0xAA);
    sim.set_u("md_in", 0x0102_0304);
    sim.set_u("u_asc_in[0]", 0x10);
    sim.set_u("u_asc_in[1]", 0x20);
    sim.set_u("u_asc_in[2]", 0x30);
    sim.set_u("u_asc_in[3]", 0x40);
    sim.set_u("u_desc_in[0]", 0x50);
    sim.set_u("u_desc_in[1]", 0x60);
    sim.set_u("u_desc_in[2]", 0x70);
    sim.set_u("u_desc_in[3]", 0x80);
    sim.set_u("io_en", 0b1111);
    sim.set_u("io_d", 0b1010);

    assert_eq!(sim.out_i("out_desc"), 0x1234_5678 ^ 0xAAAA_AAAA);
    assert_eq!(sim.out_i("out_asc"), 0x1234_5678 ^ 0xAAAA_AAAA);
    assert_eq!(sim.out_i("out_slice_expr"), 0xABCD_EF01 ^ 0x0F0F_0F0F);
    assert_eq!(sim.out_i("out_hi16"), 0x1122 ^ 0xFFFF);
    assert_eq!(sim.out_i("out_lo16"), 0x3344 ^ 0xFFFF);
    assert_eq!(sim.out_i("md_out"), 0x0102_0304 ^ 0x5555_5555);
    assert_eq!(sim.out_i("u_asc_out[0]"), 0x11);
    assert_eq!(sim.out_i("u_asc_out[1]"), 0x21);
    assert_eq!(sim.out_i("u_asc_out[2]"), 0x31);
    assert_eq!(sim.out_i("u_asc_out[3]"), 0x41);
    assert_eq!(sim.out_i("u_desc_out[0]"), 0x52);
    assert_eq!(sim.out_i("u_desc_out[1]"), 0x62);
    assert_eq!(sim.out_i("u_desc_out[2]"), 0x72);
    assert_eq!(sim.out_i("u_desc_out[3]"), 0x82);
    assert_eq!(sim.out_i("io_obs"), 0b1010);
}

#[test]
fn instance_array_lane_ordering_distinguishes_ascending_and_descending() {
    // Distinct per-instance behavior: child outputs its own input mixed with a wide packed input,
    // while connecting a descending unpacked array to a wide packed output verifies exact lane order.
    let src = r#"
module pass8 (
    input  logic [7:0] a,
    output logic [7:0] y
);
    assign y = a;
endmodule

module arr_order (
    input  logic [7:0]  asc_in  [0:3],
    input  logic [7:0]  desc_in [3:0],
    output logic [31:0] from_asc_inst,
    output logic [31:0] from_desc_inst
);
    // Ascending instance array u0[0:3]:
    //   u0[0] is leftmost  -> asc_in[0] -> MSB [31:24]
    //   u0[3] is rightmost -> asc_in[3] -> LSB [7:0]
    pass8 u0 [0:3] (.a(asc_in), .y(from_asc_inst));

    // Descending instance array u1[3:0]:
    //   u1[3] is leftmost  -> desc_in[3] -> MSB [31:24]
    //   u1[0] is rightmost -> desc_in[0] -> LSB [7:0]
    pass8 u1 [3:0] (.a(desc_in), .y(from_desc_inst));
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    let mut sim = NetlistSim::new(&nl);
    sim.set_u("asc_in[0]", 0xAA);
    sim.set_u("asc_in[1]", 0xBB);
    sim.set_u("asc_in[2]", 0xCC);
    sim.set_u("asc_in[3]", 0xDD);
    sim.set_u("desc_in[3]", 0x11);
    sim.set_u("desc_in[2]", 0x22);
    sim.set_u("desc_in[1]", 0x33);
    sim.set_u("desc_in[0]", 0x44);

    assert_eq!(sim.out_i("from_asc_inst"), 0xAABB_CCDD, "leftmost asc_in[0] -> MSB, rightmost asc_in[3] -> LSB");
    assert_eq!(sim.out_i("from_desc_inst"), 0x1122_3344, "leftmost desc_in[3] -> MSB, rightmost desc_in[0] -> LSB");
}

#[test]
fn review_must_fix_typedef_shadowing_array_elem_bounds_and_inst_arr_fanout() {
    // 1. Inner `typedef int shadow_t` must NOT inherit `[63:6]` bounds from outer package `shadow_t`,
    //    and indexing an element of `input logic [63:6] arr [0:1]` (`arr[0][10:6]`) must preserve `[63:6]`.
    let src_pbounds = r#"
package outer_shadow_pkg;
    typedef logic [63:6] shadow_t;
endpackage

module shadow_and_arr_bounds (
    input  int          x_in,
    input  logic [63:6] arr_in [0:1],
    output logic        shadow_lsb,
    output logic [4:0]  arr0_lo5,
    output logic [4:0]  arr1_lo5
);
    import outer_shadow_pkg::*;
    typedef int shadow_t;

    function automatic logic get_shadow_lsb(input shadow_t v);
        return v[0];
    endfunction

    function automatic logic [4:0] get_arr_lo5(input logic [63:6] a [0:1], input logic sel);
        return sel ? a[1][10:6] : a[0][10:6];
    endfunction

    always_comb begin
        shadow_lsb = get_shadow_lsb(x_in);
        arr0_lo5   = get_arr_lo5(arr_in, 1'b0);
        arr1_lo5   = get_arr_lo5(arr_in, 1'b1);
    end
endmodule
"#;
    let nl_pb = expect_lowered(lower_src(src_pbounds));
    let mut sim_pb = NetlistSim::new(&nl_pb);
    sim_pb.set_u("x_in", 1);
    sim_pb.set_u("arr_in[0]", 0b1_0101);
    sim_pb.set_u("arr_in[1]", 0b0_1010);
    assert_eq!(sim_pb.out_i("shadow_lsb"), 1, "shadowed `int` must index bit 0 as LSB, not OOB under [63:6]");
    assert_eq!(sim_pb.out_i("arr0_lo5"), 0b1_0101, "arr[0][10:6] must preserve [63:6] bounds");
    assert_eq!(sim_pb.out_i("arr1_lo5"), 0b0_1010, "arr[1][10:6] must preserve [63:6] bounds");

    // 2. Whole-UnpackedArray fanout (even when ulen == array_len), UnpackedStruct fanout, and `'0` literal fanout.
    let src_fanout = r#"
typedef struct {
    logic [7:0] a;
    logic [7:0] b;
} pair_u_t;

module fan_leaf (
    input  logic [7:0] tbl [0:1],
    input  pair_u_t    cfg,
    input  logic [7:0] fill,
    output logic [7:0] y
);
    assign y = tbl[0] ^ tbl[1] ^ cfg.a ^ cfg.b ^ fill;
endmodule

module fan_top (
    input  logic [7:0]  parent_tbl [0:1],
    input  pair_u_t     parent_cfg,
    output logic [15:0] y_bus
);
    fan_leaf u [1:0] (
        .tbl  (parent_tbl),
        .cfg  (parent_cfg),
        .fill ('0),
        .y    (y_bus)
    );
endmodule
"#;
    let nl_fan = expect_lowered(lower_src(src_fanout));
    let mut sim_fan = NetlistSim::new(&nl_fan);
    sim_fan.set_u("parent_tbl[0]", 0x12);
    sim_fan.set_u("parent_tbl[1]", 0x34);
    sim_fan.set_u("parent_cfg.a", 0x56);
    sim_fan.set_u("parent_cfg.b", 0x78);
    let expected = 0x12 ^ 0x34 ^ 0x56 ^ 0x78;
    assert_eq!(sim_fan.out_i("y_bus"), (expected << 8) | expected);

    // 3. Incompatible unpacked array length on instance array must fail closed (not silently disconnect).
    let src_bad_unp = r#"
module leaf8 (input logic [7:0] a, output logic [7:0] y);
    assign y = a;
endmodule

module bad_unp_top (
    input  logic [7:0]  bad_in [0:5],
    output logic [31:0] y_bus
);
    leaf8 u [3:0] (.a(bad_in), .y(y_bus));
endmodule
"#;
    assert!(
        matches!(lower_src(src_bad_unp), LowerOutcome::Error(_)),
        "mismatched unpacked array length [0:5] on 4-element instance array must fail closed"
    );

    // 4. Packed actual connected to an unpacked-array port on an instance array must fail closed
    //    (never silently leave the child port disconnected).
    let src_packed_to_unp = r#"
module unp_leaf (input logic [7:0] tbl [0:1], output logic [7:0] y);
    assign y = tbl[0] ^ tbl[1];
endmodule

module bad_packed_to_unp_top (
    input  logic [7:0]  packed_x,
    output logic [15:0] y_bus
);
    unp_leaf u [1:0] (.tbl(packed_x), .y(y_bus));
endmodule
"#;
    assert!(
        matches!(lower_src(src_packed_to_unp), LowerOutcome::Error(_)),
        "packed actual to unpacked-array port on instance array must fail closed"
    );
}

// ============================================================================
// ProcKind::Initial (folded from ProcCtx::in_initial)
// ============================================================================

#[test]
fn proc_kind_initial_blocking_nba_loop_and_func_inlining() {
    let src = r#"
module init_kind_dut (
    input  logic       clk,
    input  logic [1:0] addr,
    output logic [7:0] q_blk,
    output logic [7:0] q_nba,
    output logic [7:0] mem_rd
);
    logic [7:0] mem [0:3];

    function automatic logic [7:0] seed_val(input int idx);
        return 8'(idx * 8'd10 + 8'd5);
    endfunction

    initial begin
        q_blk = 8'h10;
        q_blk <= 8'h2A;
        q_nba <= 8'h55;
        for (int i = 0; i < 4; i = i + 1) begin
            mem[i] = seed_val(i);
        end
    end

    always_ff @(posedge clk) begin
        q_blk <= q_blk + 8'd1;
        q_nba <= q_nba + 8'd2;
    end

    assign mem_rd = mem[addr];
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    let s_blk = nl.states.iter().find(|s| s.name.ends_with("q_blk")).expect("q_blk state");
    let s_nba = nl.states.iter().find(|s| s.name.ends_with("q_nba")).expect("q_nba state");
    assert_eq!(s_blk.init.as_ref().expect("q_blk init").i(), 0x2A);
    assert_eq!(s_nba.init.as_ref().expect("q_nba init").i(), 0x55);

    let mut sim = NetlistSim::new(&nl);
    assert_eq!(sim.out_i("q_blk"), 0x2A);
    assert_eq!(sim.out_i("q_nba"), 0x55);
    for idx in 0..4i128 {
        sim.set_u("addr", idx);
        assert_eq!(sim.out_i("mem_rd"), idx * 10 + 5);
    }
    sim.tick_posedge("clk");
    assert_eq!(sim.out_i("q_blk"), 0x2B);
    assert_eq!(sim.out_i("q_nba"), 0x57);

    // Non-constant assignment inside `initial` must still fail closed as Unsupported.
    let src_nonconst_init = r#"
module bad_init (input logic [7:0] d, output logic [7:0] q);
    initial q = d;
endmodule
"#;
    assert!(
        matches!(lower_src(src_nonconst_init), LowerOutcome::Unsupported(_)),
        "non-constant initial assignment must be rejected as Unsupported"
    );

    // Non-blocking assignment inside `always_comb` must remain an error.
    let src_comb_nba = r#"
module bad_comb_nba (input logic a, output logic y);
    always_comb y <= a;
endmodule
"#;
    assert!(
        matches!(lower_src(src_comb_nba), LowerOutcome::Error(_)),
        "NBA in always_comb must still be rejected as Error"
    );

    // Mixing blocking and non-blocking assignments to the same signal in `always_ff` must remain an error.
    let src_ff_mix = r#"
module bad_ff_mix (input logic clk, input logic d, output logic q);
    always_ff @(posedge clk) begin
        q = d;
        q <= ~d;
    end
endmodule
"#;
    assert!(
        matches!(lower_src(src_ff_mix), LowerOutcome::Error(_)),
        "mixing '=' and '<=' in always_ff must still be rejected as Error"
    );
}

#[test]
fn packed_param_bounds_and_signed_unsigned_constant_selects() {
    let src = r#"
package p_vec;
    localparam logic [3:-4] PKG_DESC = 8'hA5;
    localparam logic [-4:3] PKG_ASC  = 8'hA5;

    function automatic logic [1:0] pkg_fn_slice();
        return PKG_DESC[0:-1];
    endfunction
endpackage

localparam logic [3:-4] UNIT_DESC = 8'hA5;

module m (
    input  logic signed [3:0] dyn_idx,
    output logic [1:0] o1,
    output logic [1:0] o2,
    output logic       o3,
    output logic [1:0] o4,
    output logic [1:0] o_desc_minus_colon,
    output logic       o_desc_msb,
    output logic       o_desc_lsb,
    output logic [3:0] o_asc_hi,
    output logic [3:0] o_asc_lo,
    output logic       o_asc_neg1,
    output logic       o_asc_neg2,
    output logic [1:0] o_asc_plus_colon,
    output logic [1:0] o_asc_minus_colon,
    output logic [3:0] o_asc07_hi,
    output logic [2:0] o_asc07_plus,
    output logic [2:0] o_asc07_minus,
    output logic [1:0] o_pkg_scoped,
    output logic [1:0] o_pkg_imp,
    output logic [1:0] o_pkg_fn,
    output logic [1:0] o_unit,
    output logic [1:0] o_td,
    output logic [1:0] o_imp_dt,
    output logic       o_sh_neg,
    output logic       o_s4_neg,
    output logic       o_u4_in_u16,
    output logic       o_u4_oob_v,
    output logic       o_dyn_param,
    output logic signed [31:0] o_left,
    output logic signed [31:0] o_right,
    output logic signed [31:0] o_asc_left,
    output logic signed [31:0] o_asc_right
);
    import p_vec::*;

    typedef logic [3:-4] desc_vec_t;
    localparam logic [3:-4] V   = 8'hA5; // 8'b1010_0101 -> [3:0]=1010, [-1:-4]=0101
    localparam logic [-4:3] A   = 8'hA5; // 8'b1010_0101 -> [-4:-1]=1010, [0:3]=0101
    localparam logic [0:7]  B   = 8'hA5; // 8'b1010_0101 -> [0:3]=1010, [4:7]=0101
    localparam desc_vec_t   TV  = 8'hA5;
    localparam [3:-4]       IV  = 8'hA5;
    localparam logic [15:0] U16 = 16'h8001;
    localparam logic signed [3:0] S_NEG1 = -1;

    assign o1                 = V[0:-1];
    assign o2                 = V[-1:-2];
    assign o3                 = V[-1];
    assign o4                 = V[-1 +: 2];
    assign o_desc_minus_colon = V[0 -: 2];
    assign o_desc_msb         = V[3];
    assign o_desc_lsb         = V[-4];

    assign o_asc_hi           = A[-4:-1];
    assign o_asc_lo           = A[0:3];
    assign o_asc_neg1         = A[-1];
    assign o_asc_neg2         = A[-2];
    assign o_asc_plus_colon   = A[-1 +: 2];
    assign o_asc_minus_colon  = A[-1 -: 2];

    assign o_asc07_hi         = B[0:3];
    assign o_asc07_plus       = B[2 +: 3];
    assign o_asc07_minus      = B[4 -: 3];

    assign o_pkg_scoped       = p_vec::PKG_DESC[0:-1];
    assign o_pkg_imp          = PKG_ASC[-1 -: 2];
    assign o_pkg_fn           = p_vec::pkg_fn_slice();
    assign o_unit             = UNIT_DESC[-1:-2];
    assign o_td               = TV[-1:-2];
    assign o_imp_dt           = IV[-1:-2];

    assign o_sh_neg           = V[32'shffff_ffff];
    assign o_s4_neg           = V[S_NEG1];
    assign o_u4_in_u16        = U16[4'hF];
    assign o_u4_oob_v         = V[4'hF];
    assign o_dyn_param        = V[dyn_idx];

    assign o_left             = $left(V);
    assign o_right            = $right(V);
    assign o_asc_left         = $left(A);
    assign o_asc_right        = $right(A);
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    let mut sim = NetlistSim::new(&nl);

    // Core descending [3:-4] repro checks (8'hA5 = 8'b1010_0101)
    assert_eq!(sim.out_i("o1"), 0b00, "V[0:-1]");
    assert_eq!(sim.out_i("o2"), 0b01, "V[-1:-2]");
    assert_eq!(sim.out_i("o3"), 0b0, "V[-1]");
    assert_eq!(sim.out_i("o4"), 0b00, "V[-1 +: 2]");
    assert_eq!(sim.out_i("o_desc_minus_colon"), 0b00, "V[0 -: 2]");
    assert_eq!(sim.out_i("o_desc_msb"), 1, "V[3]");
    assert_eq!(sim.out_i("o_desc_lsb"), 1, "V[-4]");

    // Ascending [-4:3] and [0:7] packed parameters
    assert_eq!(sim.out_i("o_asc_hi"), 0xA, "A[-4:-1]");
    assert_eq!(sim.out_i("o_asc_lo"), 0x5, "A[0:3]");
    assert_eq!(sim.out_i("o_asc_neg1"), 0, "A[-1]");
    assert_eq!(sim.out_i("o_asc_neg2"), 1, "A[-2]");
    assert_eq!(sim.out_i("o_asc_plus_colon"), 0b00, "A[-1 +: 2] = A[-1:0]");
    assert_eq!(sim.out_i("o_asc_minus_colon"), 0b10, "A[-1 -: 2] = A[-2:-1]");
    assert_eq!(sim.out_i("o_asc07_hi"), 0xA, "B[0:3]");
    assert_eq!(sim.out_i("o_asc07_plus"), 0b100, "B[2 +: 3] = B[2:4]");
    assert_eq!(sim.out_i("o_asc07_minus"), 0b100, "B[4 -: 3] = B[2:4]");

    // Package, imported, $unit, typedef, and implicit-type ranged parameters
    assert_eq!(sim.out_i("o_pkg_scoped"), 0b00, "p_vec::PKG_DESC[0:-1]");
    assert_eq!(sim.out_i("o_pkg_imp"), 0b10, "PKG_ASC[-1 -: 2]");
    assert_eq!(sim.out_i("o_pkg_fn"), 0b00, "pkg_fn_slice()");
    assert_eq!(sim.out_i("o_unit"), 0b01, "UNIT_DESC[-1:-2]");
    assert_eq!(sim.out_i("o_td"), 0b01, "typedef-backed TV[-1:-2]");
    assert_eq!(sim.out_i("o_imp_dt"), 0b01, "implicit-type IV[-1:-2]");

    // Signed negative vs unsigned positive indices (4'hF == +15, NOT -1)
    assert_eq!(sim.out_i("o_sh_neg"), 0, "V[32'shffff_ffff] == V[-1]");
    assert_eq!(sim.out_i("o_s4_neg"), 0, "V[S_NEG1] == V[-1]");
    assert_eq!(sim.out_i("o_u4_in_u16"), 1, "U16[4'hF] == U16[15]");
    let oob_cv = sim.out_cval("o_u4_oob_v");
    assert!(!oob_cv.known(), "V[4'hF] (+15) must be out-of-bounds X on [3:-4], got {oob_cv:?}");

    // Array query system functions on packed parameters
    assert_eq!(sim.out_i("o_left"), 3);
    assert_eq!(sim.out_i("o_right"), -4);
    assert_eq!(sim.out_i("o_asc_left"), -4);
    assert_eq!(sim.out_i("o_asc_right"), 3);

    // Dynamic signed index into packed parameter
    for (idx, exp) in [(3i128, 1), (2, 0), (1, 1), (0, 0), (-1, 0), (-2, 1), (-3, 0), (-4, 1)] {
        sim.set_u("dyn_idx", idx);
        assert_eq!(sim.out_i("o_dyn_param"), exp, "V[{idx}] dynamic");
    }
}

#[test]
fn unit_let_preserves_unit_packed_param_bounds_and_four_state() {
    let src = r#"
localparam logic [3:-4] UNIT_DESC = 8'hA5;
let unit_slice() = UNIT_DESC[0:-1];
let unit_oob() = UNIT_DESC[4'hF];
module m (
    output logic [1:0] o,
    output logic       o_oob
);
    assign o     = unit_slice();
    assign o_oob = unit_oob();
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    let mut sim = NetlistSim::new(&nl);
    assert_eq!(sim.out_i("o"), 0b00, "unit_slice() must fold UNIT_DESC[0:-1] to 2'b00");
    let oob_cv = sim.out_cval("o_oob");
    assert!(!oob_cv.known(), "unit_oob() must preserve 4-state logic type and fold OOB to X, got {oob_cv:?}");
}

#[test]
fn partial_oob_dynamic_and_const_indexed_part_select_writes() {
    let src = r#"
module partial_oob_idx_wr (
    input  integer            idx,
    input  logic        [1:0] row,
    input  logic        [3:0] nib,
    output logic        [7:0] wv_plus,
    output logic        [7:0] wv_minus,
    output logic        [0:7] asc_plus,
    output logic [3:0][7:0]   mod_nested,
    output logic        [7:0] cont_w
);
    assign cont_w[6 +: 4]  = 4'b1101;
    assign cont_w[5:2]     = 4'b1010;
    assign cont_w[-2 +: 4] = 4'b1011;

    always_comb begin
        wv_plus = 8'b1010_0101;
        wv_plus[idx +: 4] = 4'b1101;

        wv_minus = 8'b1010_0101;
        wv_minus[idx -: 4] = 4'b1011;

        asc_plus = 8'b1010_0101;
        asc_plus[idx +: 4] = 4'b1101;

        mod_nested = 32'h11_22_33_44;
        mod_nested[row +: 2][3:0] = nib;
    end
endmodule
"#;
    let cfg = LowerConfig { allow_four_state_ops: true, ..LowerConfig::default() };
    let nl = expect_lowered(lower_src_cfg(src, &[], &cfg));
    let mut sim = NetlistSim::new(&nl);

    // Continuous partial-OOB assigns: [7:6]=2'b01, [5:2]=4'b1010, [1:0]=2'b10 -> 8'b0110_1010 = 0x6A.
    sim.set_u("idx", 6);
    sim.set_u("row", 1);
    sim.set_u("nib", 0x5);
    assert_eq!(sim.out_i("cont_w"), 0b0110_1010, "continuous partial OOB indexed part-selects");

    // idx = 6:
    //   wv_plus[6 +: 4] writes wv_plus[7:6] = 2'b01 -> 8'b01_100101 = 0x65.
    //   wv_minus[6 -: 4] writes wv_minus[6:3] = 4'b1011 -> 8'b1_1011_101 = 0xDD.
    //   asc_plus[6 +: 4] on [0:7] writes asc_plus[6]=1 (phys bit 1), asc_plus[7]=1 (phys bit 0) -> 8'b1010_0111 = 0xA7.
    assert_eq!(sim.out_i("wv_plus"), 0b0110_0101, "wv_plus[6 +: 4] partial OOB high");
    assert_eq!(sim.out_i("wv_minus"), 0b1101_1101, "wv_minus[6 -: 4] in-bounds");
    assert_eq!(sim.out_i("asc_plus"), 0b1010_0111, "asc_plus[6 +: 4] partial OOB ascending");
    // Nested module-signal write: mod_nested[1 +: 2][3:0] = 4'h5 -> only byte 1 [3:0] changes!
    assert_eq!(sim.out_i("mod_nested") as u32, 0x11_22_35_44, "nested module-signal PackedIndexedSlice");

    // idx = -2:
    //   wv_plus[-2 +: 4] writes wv_plus[1:0] = rhs[3:2] = 2'b11 -> 8'b1010_0111 = 0xA7.
    //   wv_minus[-2 -: 4] is completely OOB [-2:-5] -> untouched 8'b1010_0101 = 0xA5.
    //   asc_plus[-2 +: 4] writes asc_plus[0]=rhs[1]=0 (phys 7), asc_plus[1]=rhs[0]=1 (phys 6) -> 8'b0110_0101 = 0x65.
    sim.set_cval("idx", CVal::new(32, true, -2));
    sim.set_u("row", 3);
    sim.set_u("nib", 0x9);
    assert_eq!(sim.out_i("wv_plus"), 0b1010_0111, "wv_plus[-2 +: 4] partial OOB low");
    assert_eq!(sim.out_i("wv_minus"), 0b1010_0101, "wv_minus[-2 -: 4] full OOB no-op");
    assert_eq!(sim.out_i("asc_plus"), 0b0110_0101, "asc_plus[-2 +: 4] partial OOB low ascending");
    assert_eq!(sim.out_i("mod_nested") as u32, 0x19_22_33_44, "nested module-signal partial OOB row=3");

    // idx = 1 for `-:`: wv_minus[1 -: 4] writes wv_minus[1:0] = rhs[3:2] = 2'b10 -> 8'b1010_0110 = 0xA6.
    sim.set_cval("idx", CVal::new(32, true, 1));
    assert_eq!(sim.out_i("wv_minus"), 0b1010_0110, "wv_minus[1 -: 4] partial OOB low");

    // idx = 9 for `-:`: wv_minus[9 -: 4] writes wv_minus[7:6] = rhs[1:0] = 2'b11 -> 8'b1110_0101 = 0xE5.
    sim.set_cval("idx", CVal::new(32, true, 9));
    assert_eq!(sim.out_i("wv_minus"), 0b1110_0101, "wv_minus[9 -: 4] partial OOB high");

    // Unknown X index must be a complete no-op with zero X corruption.
    sim.set_cval("idx", CVal::all_x(32, true));
    assert_eq!(sim.out_cval("wv_plus"), CVal::new(8, false, 0b1010_0101), "X index must not corrupt wv_plus");
    assert_eq!(sim.out_cval("wv_minus"), CVal::new(8, false, 0b1010_0101), "X index must not corrupt wv_minus");
}

#[test]
fn nested_partial_oob_continuous_assign_slices() {
    let src = r#"
module nested_oob_cont (
    output logic [7:0]      w,
    output logic [1:0][7:0] arr
);
    // Out-of-bounds nested selects on `w[6 +: 4]` must be no-ops (never panic in add_driver).
    assign w[6 +: 4][3:2] = 2'b11;
    assign w[6 +: 4][2]   = 1'b1;
    // Partially in-bounds nested select `w[6 +: 4][2:1]` drives only w[7] = RHS[0] = 1'b1.
    assign w[6 +: 4][2:1] = 2'b01;
    // In-bounds nested bit-select `w[6 +: 4][0]` drives w[6] = 1'b0.
    assign w[6 +: 4][0]   = 1'b0;
    assign w[5:0]         = 6'b10_0101;

    // `arr[-1 +: 2]` maps virtual [15:8] -> arr[0][7:0], virtual [7:0] -> OOB(-1).
    // `[11:8]` lies completely in bounds and must drive arr[0][3:0] = 4'h5.
    assign arr[-1 +: 2][11:8] = 4'h5;
    assign arr[0][7:4]        = 4'hA;
    assign arr[1]             = 8'h3C;
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    let mut sim = NetlistSim::new(&nl);
    assert_eq!(sim.out_i("w"), 0b1010_0101, "nested partial-OOB continuous assigns on w");
    assert_eq!(sim.out_i("arr") as u32, 0x3C_A5, "nested partial-OOB continuous assign arr[-1 +: 2][11:8]");
}
