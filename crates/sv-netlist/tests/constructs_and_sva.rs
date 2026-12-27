//! Integration tests for P1 (1 to 10) and P2 (11 to 14) RTL constructs, cycle-accurate
//! simulation equivalence (`blast_memories`), combinational loop & fail-closed checks,
//! and bound SVA property/sequence trees (`BoundProperty`, `PropExpr`, `SeqExpr`).

mod sim;

use sim::{lower_src, lower_src_cfg, lower_testdata, NetlistSim};
use sv_netlist::{Edge, LowerConfig, LowerOutcome};
use sv_semantic::{CycleBound, CycleRange, PropExpr, PropKind, RepeatKind, SampledKind, SeqExpr, SvaEdge};

fn expect_lowered(out: LowerOutcome) -> sv_netlist::Netlist {
    match out {
        LowerOutcome::Lowered(nl) => nl,
        LowerOutcome::Unsupported(d) => panic!("unexpected Unsupported: {d:#?}"),
        LowerOutcome::Error(d) => panic!("unexpected Error: {d:#?}"),
    }
}

// ============================================================================
// P1 #1: Memories (`fifo.sv`) & `blast_memories` cycle-accurate equivalence
// ============================================================================

#[test]
fn p1_01_fifo_memory_and_blast_equivalence() {
    let nl_mem = expect_lowered(lower_testdata("fifo.sv", &[], &LowerConfig::default()));
    assert_eq!(nl_mem.top, "sync_fifo");
    assert_eq!(nl_mem.memories.len(), 1);
    assert_eq!(nl_mem.memories[0].depth, 4);
    assert_eq!(nl_mem.memories[0].width, 8);
    assert_eq!(nl_mem.properties.len(), 1);
    assert_eq!(nl_mem.properties[0].label.as_deref(), Some("p_full_count"));

    let mut nl_blasted = nl_mem.clone();
    nl_blasted.blast_memories(16);
    assert!(nl_blasted.memories.is_empty(), "depth-4 FIFO memory should be blasted into State registers");
    assert!(nl_blasted.states.len() >= nl_mem.states.len() + 4);

    // Run identical cycle stimulus against both the Memory netlist and the blasted register netlist!
    for nl in [&nl_mem, &nl_blasted] {
        let mut s = NetlistSim::new(nl);
        // Synchronous reset
        s.set_u("rst", 1);
        s.set_u("push", 0);
        s.set_u("pop", 0);
        s.set_u("wdata", 0);
        s.tick_posedge("clk");
        assert_eq!(s.out_i("empty"), 1);
        assert_eq!(s.out_i("full"), 0);
        assert_eq!(s.out_i("count"), 0);

        // Push 4 items: 0x11, 0x22, 0x33, 0x44
        s.set_u("rst", 0);
        for (i, val) in [0x11, 0x22, 0x33, 0x44].into_iter().enumerate() {
            s.set_u("push", 1);
            s.set_u("wdata", val);
            s.tick_posedge("clk");
            assert_eq!(s.out_i("count"), (i + 1) as i128);
        }
        assert_eq!(s.out_i("full"), 1);
        assert_eq!(s.out_i("empty"), 0);

        // Attempt overflow push (guarded by `let do_push = push && !full`)
        s.set_u("push", 1);
        s.set_u("wdata", 0x99);
        s.tick_posedge("clk");
        assert_eq!(s.out_i("count"), 4);
        assert_eq!(s.out_i("rdata"), 0x11);

        // Pop 2 items (`0x11`, `0x22`)
        s.set_u("push", 0);
        s.set_u("pop", 1);
        assert_eq!(s.out_i("rdata"), 0x11);
        s.tick_posedge("clk");
        assert_eq!(s.out_i("rdata"), 0x22);
        assert_eq!(s.out_i("count"), 3);
        s.tick_posedge("clk");
        assert_eq!(s.out_i("rdata"), 0x33);
        assert_eq!(s.out_i("count"), 2);

        // Simultaneous push (`0x55`) + pop (`0x33`) with wraparound
        s.set_u("push", 1);
        s.set_u("pop", 1);
        s.set_u("wdata", 0x55);
        s.tick_posedge("clk");
        assert_eq!(s.out_i("count"), 2);
        assert_eq!(s.out_i("rdata"), 0x44);

        // Drain remaining 2 items (`0x44`, `0x55`)
        s.set_u("push", 0);
        s.set_u("pop", 1);
        s.tick_posedge("clk");
        assert_eq!(s.out_i("rdata"), 0x55);
        assert_eq!(s.out_i("count"), 1);
        s.tick_posedge("clk");
        assert_eq!(s.out_i("count"), 0);
        assert_eq!(s.out_i("empty"), 1);
        assert!(s.failed_asserts.is_empty(), "FIFO assertion failed: {:?}", s.failed_asserts);
    }
}

// ============================================================================
// P1 #2: Static loop unrolling (`for`, `while`, `do...while`, `repeat`, `foreach`, `break`/`continue`)
// ============================================================================

#[test]
fn p1_02_static_loops_for_while_do_repeat_foreach_break_continue() {
    let src = r#"
module loop_suite (
    input  logic [7:0] x,
    input  logic [2:0] stop_at,
    output logic [7:0] rev,
    output logic [7:0] sum_even,
    output logic [3:0] first_set,
    output logic [7:0] rep_acc,
    output logic [7:0] asc_copy
);
    logic [0:7] asc_tmp;

    // 1. Multi-init / comma-step `for`: bit reversal
    always_comb begin
        rev = '0;
        for (int i = 0, j = 7; i < 8; i++, j--) begin
            rev[j] = x[i];
        end
    end

    // 2. `while` + `continue`: sum indices 0,2,4,6 where x[i] is set
    always_comb begin
        int k;
        k = 0;
        sum_even = '0;
        while (k < 8) begin
            int cur;
            cur = k;
            k = k + 1;
            if (cur[0]) continue;
            if (x[cur]) sum_even = sum_even + cur[7:0] + 8'd1;
        end
    end

    // 3. Dynamic `break` inside `for`: find first set bit up to `stop_at`
    always_comb begin
        first_set = 4'd8;
        for (int i = 0; i < 8; i++) begin
            if (i[2:0] == stop_at) break;
            if (x[i]) begin
                first_set = i[3:0];
                break;
            end
        end
    end

    // 4. `do...while` + `repeat`
    always_comb begin
        int n;
        n = 0;
        rep_acc = x;
        do begin
            rep_acc = rep_acc + 8'd2;
            n++;
        end while (n < 2);
        repeat (3) begin
            rep_acc = rep_acc + 8'd1;
        end
    end

    // 5. `foreach` over ascending `[0:7]` packed vector
    always_comb begin
        foreach (asc_tmp[idx]) begin
            asc_tmp[idx] = x[idx];
        end
        asc_copy = asc_tmp;
    end
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    let mut sim = NetlistSim::new(&nl);
    sim.set_u("x", 0b1011_0100);
    sim.set_u("stop_at", 7);
    assert_eq!(sim.out_i("rev"), 0b0010_1101);
    // Even indices set in 0b1011_0100: bit 2 (val 3), bit 4 (val 5) -> 8
    assert_eq!(sim.out_i("sum_even"), 8);
    // Lowest set bit is index 2 (< stop_at=7)
    assert_eq!(sim.out_i("first_set"), 2);
    // If stop_at == 2, loop breaks before seeing bit 2 -> stays 8!
    sim.set_u("stop_at", 2);
    assert_eq!(sim.out_i("first_set"), 8);
    // do..while (+4) + repeat(3) (+3) = x + 7
    assert_eq!(sim.out_i("rep_acc"), 0b1011_0100 + 7);
    // asc_tmp[0] (MSB of [0:7]) = x[0] (LSB of [7:0]) -> bit-reversed!
    assert_eq!(sim.out_i("asc_copy"), 0b0010_1101);

    // Verify bounded loop guard returns `LowerOutcome::Unsupported` when exceeding `max_loop_iters`.
    let unbounded = r#"
module too_many (input logic [7:0] a, output logic [7:0] b);
    always_comb begin
        b = a;
        for (int i = 0; i < 64; i++) b = b + 8'd1;
    end
endmodule
"#;
    let cfg = LowerConfig { max_loop_iters: 16, ..LowerConfig::default() };
    match lower_src_cfg(unbounded, &[], &cfg) {
        LowerOutcome::Unsupported(d) => assert!(d.iter().any(|e| e.message.contains("loop"))),
        other => panic!("expected Unsupported on exceeded max_loop_iters, got {other:?}"),
    }
}

// ============================================================================
// P1 #3: Timing-free `function` & `task` inlining (incl. package fn, early `return`, `output`/`inout`)
// ============================================================================

#[test]
fn p1_03_function_and_task_inlining_and_fail_closed() {
    let src = r#"
package math_pkg;
    function automatic logic [7:0] clamp_add(input logic [7:0] a, input logic [7:0] b);
        logic [8:0] sum;
        sum = {1'b0, a} + {1'b0, b};
        if (sum[8]) return 8'hFF;
        clamp_add = sum[7:0];
    endfunction
endpackage

module sub_top (
    input  logic [7:0] a,
    input  logic [7:0] b,
    output logic [7:0] sat,
    output logic [7:0] swapped_hi,
    output logic [7:0] swapped_lo
);
    function automatic logic [3:0] nibble_xor(input logic [7:0] v);
        nibble_xor = v[7:4] ^ v[3:0];
    endfunction

    task automatic accum_and_swap(
        inout  logic [7:0] x,
        inout  logic [7:0] y,
        output logic [7:0] s
    );
        logic [7:0] tmp;
        s = math_pkg::clamp_add(x, y);
        tmp = x;
        x = y ^ {4'h0, nibble_xor(tmp)};
        y = tmp;
    endtask

    always_comb begin
        logic [7:0] lx, ly;
        lx = a;
        ly = b;
        accum_and_swap(lx, ly, sat);
        swapped_hi = lx;
        swapped_lo = ly;
    end
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    let mut sim = NetlistSim::new(&nl);
    sim.set_u("a", 0xF0);
    sim.set_u("b", 0x25);
    assert_eq!(sim.out_i("sat"), 0xFF); // 0xF0 + 0x25 = 0x115 -> saturated to 0xFF
    assert_eq!(sim.out_i("swapped_lo"), 0xF0);
    assert_eq!(sim.out_i("swapped_hi"), 0x25 ^ 0x0F); // nibble_xor(0xF0) = 0xF

    sim.set_u("a", 0x12);
    sim.set_u("b", 0x34);
    assert_eq!(sim.out_i("sat"), 0x46);
    assert_eq!(sim.out_i("swapped_lo"), 0x12);
    assert_eq!(sim.out_i("swapped_hi"), 0x34 ^ 0x03);

    // Recursive function must fail closed with `LowerOutcome::Error`.
    let rec = r#"
module rec_bad (input logic [3:0] x, output logic [3:0] y);
    function automatic logic [3:0] f(input logic [3:0] n);
        if (n == 0) return 0;
        return f(n - 1);
    endfunction
    assign y = f(x);
endmodule
"#;
    assert!(matches!(lower_src(rec), LowerOutcome::Error(_)));

    // Task with timing control `#1` must fail closed with `LowerOutcome::Unsupported`.
    let timed = r#"
module timed_bad (input logic a, output logic b);
    task automatic t(output logic o);
        #1 o = a;
    endtask
    always_comb t(b);
endmodule
"#;
    assert!(matches!(lower_src(timed), LowerOutcome::Unsupported(_)));
}

// ============================================================================
// P1 #4: Nested packed/unpacked `struct` & `union packed` RMW
// ============================================================================

#[test]
fn p1_04_packed_unpacked_structs_and_unions() {
    let src = r#"
module struct_union_top (
    input  logic        sel_raw,
    input  logic [15:0] raw_in,
    input  logic [7:0]  hi_override,
    output logic [7:0]  out_hi,
    output logic [7:0]  out_lo,
    output logic [7:0]  unp_sum
);
    typedef struct packed {
        logic [7:0] hi;
        logic [7:0] lo;
    } pair_t;

    typedef union packed {
        logic [15:0] raw;
        pair_t       pair;
    } view_u;

    typedef struct {
        logic [7:0] a;
        logic [7:0] b;
    } unp_s;

    view_u u;
    unp_s  rec;

    always_comb begin
        u.raw = raw_in;
        if (!sel_raw) begin
            u.pair.hi = hi_override;
        end
        out_hi = u.pair.hi;
        out_lo = u.pair.lo;

        rec.a = u.pair.hi;
        rec.b = u.pair.lo;
        unp_sum = rec.a + rec.b;
    end
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    let mut sim = NetlistSim::new(&nl);
    sim.set_u("raw_in", 0xABCD);
    sim.set_u("hi_override", 0x42);
    sim.set_u("sel_raw", 1);
    assert_eq!(sim.out_i("out_hi"), 0xAB);
    assert_eq!(sim.out_i("out_lo"), 0xCD);
    assert_eq!(sim.out_i("unp_sum"), (0xAB + 0xCD) & 0xFF);

    sim.set_u("sel_raw", 0);
    assert_eq!(sim.out_i("out_hi"), 0x42);
    assert_eq!(sim.out_i("out_lo"), 0xCD);
    assert_eq!(sim.out_i("unp_sum"), (0x42 + 0xCD) & 0xFF);
}

// ============================================================================
// P1 #5: Compound `op=` & `++`/`--` (including signed `>>>=` and array element RMW)
// ============================================================================

#[test]
fn p1_05_compound_assign_and_inc_dec() {
    let src = r#"
module compound_ops (
    input  logic               clk,
    input  logic               rst,
    input  logic [1:0]         idx,
    input  logic signed [7:0]  sin,
    output logic signed [7:0]  ashr_out,
    output logic [7:0]         elem_out
);
    logic [7:0] arr [0:3];

    always_comb begin
        logic signed [7:0] tmp;
        tmp = sin;
        tmp >>>= 2;
        tmp += 8'sd1;
        ashr_out = tmp;
    end

    always_ff @(posedge clk) begin
        if (rst) begin
            for (int i = 0; i < 4; i++) arr[i] <= 8'd10;
        end else begin
            arr[idx] += 8'd5;
        end
    end

    assign elem_out = arr[idx];
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    let mut sim = NetlistSim::new(&nl);
    // -16 (0xF0) >>> 2 = -4, + 1 = -3
    sim.set_u("sin", -16);
    assert_eq!(sim.out_i("ashr_out"), -3);

    sim.set_u("rst", 1);
    sim.set_u("idx", 2);
    sim.tick_posedge("clk");
    assert_eq!(sim.out_i("elem_out"), 10);

    sim.set_u("rst", 0);
    sim.tick_posedge("clk");
    assert_eq!(sim.out_i("elem_out"), 15);
    sim.tick_posedge("clk");
    assert_eq!(sim.out_i("elem_out"), 20);
    sim.set_u("idx", 1);
    assert_eq!(sim.out_i("elem_out"), 10);
}

// ============================================================================
// P1 #6: `case inside`, `casez`, `casex`, `always_comb` latch check, and `always_latch`
// ============================================================================

#[test]
fn p1_06_case_inside_casez_latch_error_and_always_latch() {
    let src = r#"
module case_and_latch (
    input  logic [3:0] x,
    input  logic       latch_en,
    input  logic [3:0] latch_d,
    output logic [1:0] cls,
    output logic [1:0] cz,
    output logic [3:0] latch_q
);
    always_comb begin
        case (x) inside
            [4'd1 : 4'd3]: cls = 2'd1;
            4'b1?0?:       cls = 2'd2;
            default:       cls = 2'd0;
        endcase
    end

    always_comb begin
        casez (x)
            4'b11??: cz = 2'd3;
            4'b01?1: cz = 2'd2;
            default: cz = 2'd1;
        endcase
    end

    always_latch begin
        if (latch_en) latch_q <= latch_d;
    end
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    assert!(nl.states.iter().any(|s| s.clock.is_none() && s.latch_enable.is_some()));
    let mut sim = NetlistSim::new(&nl);
    sim.set_u("x", 2);
    assert_eq!(sim.out_i("cls"), 1);
    sim.set_u("x", 0b1101);
    assert_eq!(sim.out_i("cls"), 2);
    assert_eq!(sim.out_i("cz"), 3);
    sim.set_u("x", 0b0101);
    assert_eq!(sim.out_i("cz"), 2);

    // Transparent latch holds when `latch_en == 0` and passes through when `latch_en == 1`!
    sim.set_u("latch_en", 1);
    sim.set_u("latch_d", 0xA);
    assert_eq!(sim.out_i("latch_q"), 0xA);
    sim.set_u("latch_en", 0);
    sim.set_u("latch_d", 0x5);
    assert_eq!(sim.out_i("latch_q"), 0xA);

    // Accidental latch in `always_comb` MUST fail closed with `"inferred latch"`!
    let bad_comb = r#"
module bad_latch (input logic en, input logic [3:0] d, output logic [3:0] q);
    always_comb begin
        if (en) q = d;
    end
endmodule
"#;
    match lower_src(bad_comb) {
        LowerOutcome::Error(diags) => {
            assert!(diags.iter().any(|d| d.message.contains("inferred latch")), "got {diags:?}");
        }
        other => panic!("expected Error on inferred latch in always_comb, got {other:?}"),
    }
}

// ============================================================================
// P1 #7: Indexed part-selects (`+:`, `-:`) & `[0:N]` ascending bit-order vectors
// ============================================================================

#[test]
fn p1_07_indexed_part_selects_and_ascending_ranges() {
    let src = r#"
module part_selects (
    input  logic [15:0] data,
    input  logic [3:0]  base,
    input  logic [3:0]  patch,
    output logic [3:0]  plus_rd,
    output logic [3:0]  minus_rd,
    output logic [15:0] patched,
    output logic [3:0]  asc_hi_nibble
);
    logic [0:7] asc;

    always_comb begin
        plus_rd  = data[base +: 4];
        minus_rd = data[base -: 4];

        patched = data;
        patched[base +: 4] = patch;

        asc = data[7:0];
        // In `logic [0:7] asc`, index 0 is the MSB and `[0:3]` is the upper nibble (`data[7:4]`)!
        asc_hi_nibble = asc[0:3];
    end
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    let mut sim = NetlistSim::new(&nl);
    sim.set_u("data", 0xABCD);
    sim.set_u("base", 4);
    sim.set_u("patch", 0xE);
    assert_eq!(sim.out_i("plus_rd"), 0xC); // bits [7:4] of 0xABCD
    assert_eq!(sim.out_i("patched"), 0xABED);
    assert_eq!(sim.out_i("asc_hi_nibble"), 0xC); // upper nibble of 0xCD

    sim.set_u("base", 7);
    assert_eq!(sim.out_i("minus_rd"), 0xC); // bits [7:4] via `[7 -: 4]`
}

// ============================================================================
// P1 #8: System functions (`$clog2`, `$bits`, `$countones`, `$onehot`, `$onehot0`, `$past`, `$rose`, `$fell`, `$stable`, `$changed`)
// ============================================================================

#[test]
fn p1_08_system_functions_and_sampled_value_nodes() {
    let src = r#"
module sys_and_sampled (
    input  logic       clk,
    input  logic       en,
    input  logic [7:0] x,
    output logic [31:0] clog_dyn,
    output logic [31:0] struct_bits,
    output logic [31:0] ones,
    output logic        oh,
    output logic        oh0,
    output logic [7:0]  past2,
    output logic        rose_lsb,
    output logic        fell_lsb,
    output logic        stable_x,
    output logic        changed_x
);
    typedef struct packed {
        logic [4:0] a;
        logic [2:0] b;
    } s8_t;
    s8_t dummy;

    assign clog_dyn    = $clog2(x);
    assign struct_bits = $bits(dummy);
    assign ones        = $countones(x);
    assign oh          = $onehot(x);
    assign oh0         = $onehot0(x);

    always_ff @(posedge clk) begin
        past2     <= $past(x, 2, en);
        rose_lsb  <= $rose(x[0]);
        fell_lsb  <= $fell(x[0]);
        stable_x  <= $stable(x);
        changed_x <= $changed(x);
    end
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    assert_eq!(nl.sampled.len(), 5);
    assert!(nl
        .sampled
        .iter()
        .any(|s| s.kind == SampledKind::Past && s.depth == 2 && s.gate.is_some() && s.clock.is_some()));
    assert!(nl.sampled.iter().any(|s| s.kind == SampledKind::Rose));
    assert!(nl.sampled.iter().any(|s| s.kind == SampledKind::Fell));
    assert!(nl.sampled.iter().any(|s| s.kind == SampledKind::Stable));
    assert!(nl.sampled.iter().any(|s| s.kind == SampledKind::Changed));

    let mut sim = NetlistSim::new(&nl);
    assert_eq!(sim.out_i("struct_bits"), 8);
    for (v, exp_clog) in [(0, 0), (1, 0), (2, 1), (3, 2), (4, 2), (5, 3), (8, 3), (9, 4)] {
        sim.set_u("x", v);
        assert_eq!(sim.out_i("clog_dyn"), exp_clog, "$clog2({v})");
    }

    sim.set_u("x", 0);
    assert_eq!(sim.out_i("ones"), 0);
    assert_eq!(sim.out_i("oh"), 0);
    assert_eq!(sim.out_i("oh0"), 1);

    sim.set_u("x", 0b0010_0000);
    assert_eq!(sim.out_i("ones"), 1);
    assert_eq!(sim.out_i("oh"), 1);
    assert_eq!(sim.out_i("oh0"), 1);

    sim.set_u("x", 0b0010_0101);
    assert_eq!(sim.out_i("ones"), 3);
    assert_eq!(sim.out_i("oh"), 0);
    assert_eq!(sim.out_i("oh0"), 0);

    // Step sampled-value history across clock ticks!
    sim.set_u("en", 1);
    sim.set_u("x", 0x11); // LSB = 1
    sim.tick_posedge("clk");
    sim.set_u("x", 0x20); // LSB = 0 (fell!)
    sim.tick_posedge("clk");
    assert_eq!(sim.out_i("fell_lsb"), 1);
    assert_eq!(sim.out_i("changed_x"), 1);
    sim.set_u("x", 0x20); // unchanged -> stable!
    sim.tick_posedge("clk");
    assert_eq!(sim.out_i("stable_x"), 1);
    assert_eq!(sim.out_i("past2"), 0x11);
}

// ============================================================================
// P1 #9 & #10: Bound SVA Property & Sequence Trees (`BoundProperty`, `PropExpr`, `SeqExpr`)
// ============================================================================

#[test]
fn p1_09_10_bound_sva_sequences_properties_clocking_let_and_lrm_ch16() {
    let src = r#"
module sva_suite (
    input logic clk,
    input logic rst_n,
    input logic req,
    input logic gnt,
    input logic done,
    input logic abort
);
    default clocking cb @(posedge clk); endclocking
    default disable iff (!rst_n);

    let handshake_ok = gnt && !abort;

    sequence s_req_gnt(r, g);
        r ##[1:3] g;
    endsequence

    property p_proto(r, g, d);
        s_req_gnt(r, g) |=> (!abort throughout d[->1]);
    endproperty

    a_proto:   assert   property (p_proto(req, handshake_ok, done));
    m_no_abrt: assume   property (req |-> ##0 !abort[*2]);
    c_fusion:  cover    property ((req ##1 gnt) #-# s_eventually done);
    r_until:   restrict property (accept_on(abort) (gnt implies (req until done)));
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    assert_eq!(nl.properties.len(), 4);

    // 1. `a_proto`: inherits `default clocking cb @(posedge clk)` and `default disable iff (!rst_n)`
    let a_proto = nl.properties.iter().find(|p| p.label.as_deref() == Some("a_proto")).unwrap();
    assert_eq!(a_proto.kind, PropKind::Assert);
    assert_eq!(a_proto.clock.as_ref().map(|c| c.edge), Some(SvaEdge::Posedge));
    assert!(a_proto.disable_iff.is_some(), "should inherit default disable iff (!rst_n)");
    match &a_proto.expr {
        PropExpr::NonOverlappedImplication { lhs, rhs } => {
            match lhs {
                SeqExpr::Delay { range, lhs: Some(_), rhs: _ } => {
                    assert_eq!(*range, CycleRange { min: 1, max: CycleBound::Const(3) });
                }
                other => panic!("expected expanded s_req_gnt Delay[1:3], got {other:?}"),
            }
            match rhs.as_ref() {
                PropExpr::Seq(SeqExpr::Throughout { seq, .. }) => match seq.as_ref() {
                    SeqExpr::Repeat { kind: RepeatKind::Goto, range, .. } => {
                        assert_eq!(*range, CycleRange::exact(1));
                    }
                    other => panic!("expected Goto[->1], got {other:?}"),
                },
                other => panic!("expected Throughout sequence property, got {other:?}"),
            }
        }
        other => panic!("expected NonOverlappedImplication, got {other:?}"),
    }

    // 2. `m_no_abrt`: `req |-> ##0 !abort[*2]` (`Fusion` + `Consecutive` repeat)
    let m_no = nl.properties.iter().find(|p| p.label.as_deref() == Some("m_no_abrt")).unwrap();
    assert_eq!(m_no.kind, PropKind::Assume);
    match &m_no.expr {
        PropExpr::OverlappedImplication { rhs, .. } => match rhs.as_ref() {
            PropExpr::Seq(SeqExpr::Delay { range, lhs: None, rhs: rep }) if *range == CycleRange::exact(0) => {
                assert!(matches!(rep.as_ref(), SeqExpr::Repeat { kind: RepeatKind::Consecutive, .. }));
            }
            PropExpr::Seq(SeqExpr::Repeat { kind: RepeatKind::Consecutive, .. })
            | PropExpr::Seq(SeqExpr::Fusion(_, _)) => {}
            other => panic!("unexpected m_no_abrt rhs: {other:?}"),
        },
        other => panic!("expected OverlappedImplication, got {other:?}"),
    }

    // 3. `c_fusion`: `#-#` (`FollowedBy { overlapped: true }`) + `Eventually { strong: true }`
    let c_fus = nl.properties.iter().find(|p| p.label.as_deref() == Some("c_fusion")).unwrap();
    assert_eq!(c_fus.kind, PropKind::Cover);
    assert!(matches!(
        &c_fus.expr,
        PropExpr::FollowedBy { overlapped: true, rhs, .. }
            if matches!(rhs.as_ref(), PropExpr::Eventually { strong: true, .. })
    ));

    // 4. `r_until`: `AcceptOn` + `Implies` + `Until`
    let r_until = nl.properties.iter().find(|p| p.label.as_deref() == Some("r_until")).unwrap();
    assert_eq!(r_until.kind, PropKind::Restrict);
    assert!(matches!(&r_until.expr, PropExpr::AcceptOn { .. }));

    // Also parse & elaborate `testdata/conformance/lrm/ch16_assertions.sv` and verify SvaBinder never panics!
    let ch16_path =
        std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("../../testdata/conformance/lrm/ch16_assertions.sv");
    let ch16_tree = sv_syntax::parse_file(&ch16_path, sv_syntax::Options::default());
    let (_, elab) = sv_semantic::semantic_diags_with_params(std::slice::from_ref(&ch16_tree), &[], &[]);
    assert!(!elab.design.tops.is_empty());
    let mut arena = sv_semantic::ExprArena::new();
    let mut binder = sv_semantic::SvaBinder::new(std::slice::from_ref(&ch16_tree), &elab.design, &mut arena);
    let mut bound_count = 0usize;
    for inst in &elab.design.instances {
        for item in &inst.items {
            if item.kind == sv_semantic::elab_ir::ElabItemKind::ConcurrentAssert
                && binder
                    .bind_concurrent_assert(item.tree, item.node, inst.id, &item.scope_prefix, &item.gen_consts, None)
                    .is_some()
            {
                bound_count += 1;
            }
        }
    }
    assert!(bound_count > 0, "expected ch16_assertions.sv concurrent properties to bind cleanly");
}

// ============================================================================
// P2 #11 & #12: `interface` + `modport` flattening & Aggregate top-level ports
// ============================================================================

#[test]
fn p2_11_interface_and_modport_flattening_and_direction_check() {
    let src = r#"
interface bus_if #(parameter int W = 8) (input logic clk);
    logic         valid;
    logic [W-1:0] data;
    logic [W-1:0] resp;

    modport master (output valid, output data, input resp, input clk);
    modport slave  (input  valid, input  data, output resp, input clk);
endinterface

module producer (bus_if.master bus, input logic en, input logic [7:0] din);
    assign bus.valid = en;
    assign bus.data  = din + 8'd1;
endmodule

module consumer (bus_if.slave bus);
    always_ff @(posedge bus.clk) begin
        if (bus.valid) bus.resp <= bus.data ^ 8'hFF;
    end
endmodule

module soc_top (
    input  logic       clk,
    input  logic       en,
    input  logic [7:0] din,
    output logic [7:0] dout
);
    bus_if #(.W(8)) u_bus (.clk(clk));
    producer u_prod (.bus(u_bus), .en(en), .din(din));
    consumer u_cons (.bus(u_bus));
    assign dout = u_bus.resp;
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    assert_eq!(nl.states.len(), 1);
    assert_eq!(nl.states[0].clock.map(|c| c.edge), Some(Edge::Posedge));

    let mut sim = NetlistSim::new(&nl);
    sim.set_u("en", 1);
    sim.set_u("din", 0x41); // bus.data = 0x42 -> bus.resp = 0x42 ^ 0xFF = 0xBD
    sim.tick_posedge("clk");
    assert_eq!(sim.out_i("dout"), 0xBD);

    // Driving a `modport` `input` signal must fail closed!
    let bad_mp = r#"
interface sif;
    logic a;
    modport rd (input a);
endinterface
module writer (sif.rd p);
    assign p.a = 1'b1;
endmodule
module top (output logic y);
    sif u();
    writer w(u);
    assign y = u.a;
endmodule
"#;
    assert!(matches!(lower_src(bad_mp), LowerOutcome::Error(_)));
}

#[test]
fn p2_12_aggregate_top_level_ports_scalarized() {
    let src = r#"
package types_pkg;
    typedef struct {
        logic [3:0] a;
        logic [3:0] b;
    } req_s;
endpackage

module agg_top (
    input  types_pkg::req_s req,
    input  logic [7:0]      vec_in [0:1],
    output types_pkg::req_s resp,
    output logic [7:0]      sum_out
);
    always_comb begin
        resp.a  = req.b;
        resp.b  = req.a;
        sum_out = vec_in[0] + vec_in[1] + {4'h0, req.a};
    end
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    let in_names: Vec<&str> = nl.inputs.iter().map(|p| p.name.as_str()).collect();
    let out_names: Vec<&str> = nl.outputs.iter().map(|p| p.name.as_str()).collect();
    assert!(in_names.contains(&"req.a") && in_names.contains(&"req.b"), "inputs: {in_names:?}");
    assert!(in_names.contains(&"vec_in[0]") && in_names.contains(&"vec_in[1]"), "inputs: {in_names:?}");
    assert!(out_names.contains(&"resp.a") && out_names.contains(&"resp.b"), "outputs: {out_names:?}");

    let mut sim = NetlistSim::new(&nl);
    sim.set_u("req.a", 0x3);
    sim.set_u("req.b", 0x9);
    sim.set_u("vec_in[0]", 10);
    sim.set_u("vec_in[1]", 20);
    assert_eq!(sim.out_i("resp.a"), 0x9);
    assert_eq!(sim.out_i("resp.b"), 0x3);
    assert_eq!(sim.out_i("sum_out"), 33);
}

// ============================================================================
// Combinational loop SCC cycle detection & Non-synthesizable fail-closed checks
// ============================================================================

#[test]
fn comb_loop_and_non_synthesizable_fail_closed() {
    match lower_testdata("comb_loop.sv", &[], &LowerConfig::default()) {
        LowerOutcome::Error(diags) => {
            assert!(
                diags.iter().any(|d| d.message.contains("combinational loop")
                    && d.message.contains("comb_loop.a")
                    && d.message.contains("comb_loop.b")),
                "expected cycle path naming comb_loop.a and comb_loop.b, got {diags:?}"
            );
        }
        other => panic!("expected combinational loop Error, got {other:?}"),
    }

    // `real` variable in RTL module -> fail-closed Error/Unsupported
    let real_mod = "module m (input logic clk, output logic y); real r; assign y = clk; endmodule";
    assert!(!matches!(lower_src(real_mod), LowerOutcome::Lowered(_)));

    // `string` variable in RTL module -> fail-closed Error/Unsupported
    let str_mod = "module m (input logic clk, output logic y); string s; assign y = clk; endmodule";
    assert!(!matches!(lower_src(str_mod), LowerOutcome::Lowered(_)));

    // `inout` tri-state port splits into `io$in` + `(io$oe, io$out)` and resolves `io = io$oe ? io$out : io$in`
    let inout_mod =
        "module m (inout wire io, input logic en, output logic rx); assign io = en ? 1'b1 : 1'bz; assign rx = io; endmodule";
    let io_nl = expect_lowered(lower_src(inout_mod));
    assert!(io_nl.inputs.iter().any(|i| i.name == "io$in" && i.width == 1));
    assert!(io_nl.outputs.iter().any(|o| o.name == "io$oe" && o.width == 1));
    assert!(io_nl.outputs.iter().any(|o| o.name == "io$out" && o.width == 1));
    // `inout logic` (variable, not net) -> fail-closed Error per IEEE 1800 §23.3.3.2
    let bad_inout_var = "module m (inout var logic io); endmodule";
    assert!(matches!(lower_src(bad_inout_var), LowerOutcome::Error(_)));
}

#[test]
fn regression_past_feedback_and_sva_guards() {
    let past_fb = r#"
module past_fb (input bit clk, input bit [7:0] x, output bit [7:0] y);
    assign y = $past(y, 1, , @(posedge clk)) + x;
endmodule
"#;
    let nl = expect_lowered(lower_src(past_fb));
    let samp_id = nl
        .values
        .iter()
        .find(|v| matches!(v.kind, sv_netlist::ValueKind::Sampled(_)))
        .map(|v| v.id)
        .expect("Sampled ValueNode");
    let add_id = nl
        .values
        .iter()
        .find(|v| matches!(v.kind, sv_netlist::ValueKind::Op { op: sv_netlist::NetOp::Add, .. }))
        .map(|v| v.id)
        .expect("Add ValueNode");
    assert!(samp_id.0 < add_id.0, "Sampled ValueId ({samp_id:?}) must precede Add ValueId ({add_id:?})");
    let mut sim = NetlistSim::new(&nl);
    sim.set_u("x", 5);
    assert_eq!(sim.out_i("y"), 5);
    sim.tick_posedge("clk");
    assert_eq!(sim.out_i("y"), 10);

    let cond_ca = "module m (input logic clk, en, a); always_ff @(posedge clk) if (en) assert property (a); endmodule";
    // Under a condition: lowered, with the path condition kept for the property.
    let cond_nl = lower_src(cond_ca).unwrap_netlist();
    assert!(cond_nl.property_enables[0].is_some());
    assert!(cond_nl.dump().contains(" when=v"), "{}", cond_nl.dump());
    let loop_ca =
        "module m (input logic clk, a); always_ff @(posedge clk) for (int i=0;i<2;i++) assert property (a); endmodule";
    let loop_nl = lower_src(loop_ca).unwrap_netlist();
    assert_eq!(loop_nl.properties.len(), 2);
    assert_eq!(loop_nl.property_names, ["m._assert_1", "m._assert_2"]);
    let init_ca = "module m (input logic clk, a); initial assert property (@(posedge clk) a); endmodule";
    assert!(matches!(lower_src(init_ca), LowerOutcome::Unsupported(_)));

    let sva_isunk = "module m (input logic clk, a); assert property (@(posedge clk) !$isunknown(a)); endmodule";
    assert!(matches!(lower_src(sva_isunk), LowerOutcome::Unsupported(_)));
    let nl_4 = expect_lowered(lower_src_cfg(
        sva_isunk,
        &[],
        &LowerConfig { allow_four_state_ops: true, ..LowerConfig::default() },
    ));
    assert_eq!(nl_4.properties.len(), 1);
    assert!(nl_4
        .values
        .iter()
        .any(|v| matches!(v.kind, sv_netlist::ValueKind::Op { op: sv_netlist::NetOp::IsUnknown, .. })));
}

#[test]
fn regression_signed_cast_casez_and_exhaustive_case() {
    let src = r#"
module signed_and_case (
    input  logic        [3:0] u4,
    input  logic        [3:0] cz_sel,
    input  logic signed [1:0] sel2,
    output logic signed [7:0] acc_out,
    output logic              case_neg1,
    output logic              in_neg,
    output logic        [1:0] cz_out,
    output logic        [1:0] s2_out,
    output logic              all_ones
);
    always_comb begin
        logic signed [7:0] acc;
        acc = 8'sd10;
        acc += $signed(u4);
        acc_out = acc;
        case ($signed(u4))
            -4'sd1:  case_neg1 = 1'b1;
            default: case_neg1 = 1'b0;
        endcase
        in_neg = ($signed(u4) inside {[-4:-1]});
        casez (cz_sel)
            4'b10xx: cz_out = 2'd1;
            4'b10zz: cz_out = 2'd2;
            default: cz_out = 2'd3;
        endcase
        case (sel2)
            -2: s2_out = 2'd0;
            -1: s2_out = 2'd1;
             0: s2_out = 2'd2;
             1: s2_out = 2'd3;
        endcase
        case (u4)
            '1:      all_ones = 1'b1;
            default: all_ones = 1'b0;
        endcase
    end
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    let mut sim = NetlistSim::new(&nl);
    sim.set_u("u4", 0xF);
    sim.set_u("cz_sel", 0b1010);
    sim.set_u("sel2", -2);
    assert_eq!(sim.out_i("acc_out"), 9);
    assert_eq!(sim.out_i("case_neg1"), 1);
    assert_eq!(sim.out_i("in_neg"), 1);
    assert_eq!(sim.out_i("cz_out"), 2);
    assert_eq!(sim.out_i("s2_out"), 0);
    assert_eq!(sim.out_i("all_ones"), 1);
    sim.set_u("u4", 1);
    assert_eq!(sim.out_i("all_ones"), 0);
}

#[test]
fn regression_memories_descending_rom_partial_nba_and_scalarize() {
    let src = r#"
module sub_reader (input logic [7:0] arr [0:1], output logic [7:0] s);
    assign s = arr[0] + arr[1];
endmodule

module mem_cases (
    input  logic       clk,
    input  logic [1:0] raddr,
    input  logic [1:0] waddr,
    input  logic [3:0] lo_nib,
    input  logic [3:0] hi_nib,
    output logic [7:0] rom_val,
    output logic [7:0] ram_val,
    output logic [7:0] port_sum
);
    logic [7:0] rom [3:0] = '{8'hAA, 8'hBB, 8'hCC, 8'hDD};
    assign rom_val = rom[raddr];

    logic [7:0] ram [0:3];
    always_ff @(posedge clk) begin
        ram[waddr][3:0] <= lo_nib;
        ram[waddr][7:4] <= hi_nib;
    end
    assign ram_val = ram[raddr];

    logic [7:0] passed [0:1];
    assign passed[0] = 8'd12;
    assign passed[1] = 8'd30;
    sub_reader u_sub (.arr(passed), .s(port_sum));
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    assert_eq!(nl.memories.len(), 2, "rom and ram stay Memory; passed scalarizes to Elems");
    let states_before = nl.states.len();
    let mut rom_only = expect_lowered(lower_src(
        "module rom_m (input logic [1:0] a, output logic [7:0] y);\
           logic [7:0] rom [3:0] = '{8'hAA, 8'hBB, 8'hCC, 8'hDD};\
           assign y = rom[a];\
         endmodule",
    ));
    rom_only.blast_memories(16);
    assert_eq!(rom_only.states.len(), 0, "blasting ROM must create zero State registers");
    assert_eq!(states_before, 0);

    let mut sim = NetlistSim::new(&nl);
    for (addr, exp) in [(3, 0xAA), (2, 0xBB), (1, 0xCC), (0, 0xDD)] {
        sim.set_u("raddr", addr);
        assert_eq!(sim.out_i("rom_val"), exp);
    }
    assert_eq!(sim.out_i("port_sum"), 42);
    sim.set_u("waddr", 2);
    sim.set_u("lo_nib", 0x5);
    sim.set_u("hi_nib", 0xA);
    sim.tick_posedge("clk");
    sim.set_u("raddr", 2);
    assert_eq!(sim.out_i("ram_val"), 0xA5);
}

#[test]
fn regression_interface_task_async_reset_check_multibit_clk_oob_and_foreach() {
    let src = r#"
interface pkt_if;
    logic [7:0] data;
    task automatic write_pkt(input logic [7:0] v);
        data <= v;
    endtask
endinterface

module drv (pkt_if bus, input logic clk, input logic [7:0] din);
    always_ff @(posedge clk) bus.write_pkt(din);
endmodule

module misc_top (
    input  logic        clk,
    input  logic        rst,
    input  logic        rst_ok,
    input  logic [1:0]  clk_vec,
    input  logic [7:0]  din,
    input  logic [3:0]  nib,
    output logic [7:0]  if_out,
    output logic [7:0]  ar_q,
    output logic [7:0]  mb_q,
    output bit   [7:0]  oob_wr,
    output bit   [3:0]  oob_rd,
    output bit   [39:0] wide_dec,
    output bit   [7:0]  mat_sum
);
    pkt_if u_if();
    drv u_drv (.bus(u_if), .clk(clk), .din(din));
    assign if_out = u_if.data;

    always_ff @(posedge clk or posedge rst) begin
        if (rst) begin
            assert (rst_ok);
            ar_q <= 8'd0;
        end else begin
            ar_q <= din;
        end
    end

    always_ff @(posedge clk_vec) mb_q <= din;

    always_comb begin
        bit [7:0] v;
        bit [39:0] w40;
        bit [7:0] mat [0:1][0:1];
        bit [7:0] s;
        v = 8'b0011_0101;
        v[9:6] = nib;
        oob_wr = v;
        oob_rd = v[6 +: 4];
        w40 = 40'd0;
        w40 += -1;
        wide_dec = w40;
        mat[0][0] = 8'd1; mat[0][1] = 8'd2;
        mat[1][0] = 8'd3; mat[1][1] = 8'd4;
        s = 8'd0;
        foreach (mat[i, j]) s += mat[i][j];
        mat_sum = s;
    end
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    let mut sim = NetlistSim::new(&nl);
    sim.set_u("din", 0x77);
    sim.set_u("nib", 0b1110); // writes v[7:6] = 2'b10 -> v = 8'b1011_0101 = 0xB5; v[6 +: 4] = 4'b0010
    sim.set_u("rst", 0);
    sim.set_u("rst_ok", 0);
    sim.tick_posedge("clk");
    assert!(sim.failed_asserts.is_empty(), "rst-branch assert must not fire when rst=0");
    assert_eq!(sim.out_i("if_out"), 0x77);
    assert_eq!(sim.out_i("ar_q"), 0x77);
    assert_eq!(sim.out_i("oob_wr"), 0xB5);
    assert_eq!(sim.out_i("oob_rd"), 0b0010);
    assert_eq!(sim.out_i("wide_dec"), 0xFF_FFFF_FFFF);
    assert_eq!(sim.out_i("mat_sum"), 10);

    // Toggling MSB of `clk_vec` (`00 -> 10`) must NOT trigger `@(posedge clk_vec)`; bit 0 (`10 -> 11`) MUST!
    sim.set_u("din", 0x3C);
    sim.set_u("clk_vec", 0b10);
    sim.eval_comb();
    sim.set_u("clk_vec", 0b11);
    // Drive posedge via NetlistSim state update helper:
    sim.set_u("clk_vec", 0b00);
    sim.tick_posedge("clk_vec"); // sets 0 -> 1 (LSB 0 -> 1)
    assert_eq!(sim.out_i("mb_q"), 0x3C);

    // Asserting `rst = 1` while `rst_ok = 0` triggers the gated reset check on clock evaluation.
    sim.set_u("rst", 1);
    sim.set_u("rst_ok", 0);
    sim.tick_posedge("clk");
    assert!(!sim.failed_asserts.is_empty(), "rst-branch assert must fire when rst=1 and rst_ok=0");
}

// ============================================================================
// Immediate assertions with a null pass statement inside if / else
// ============================================================================

/// `if (c) assume (a); else assume (b);`: the `;` is the assertion's null
/// action block (IEEE 1800-2023 12.4), so the `else` belongs to the `if` and
/// both assumptions are checks, each under its own path condition.
#[test]
fn immediate_assert_null_action_keeps_if_else() {
    let nl = expect_lowered(lower_src(
        "module t(input logic r, input logic [3:0] c);\n\
           always @* if (c == 4'd0) assume (!r); else assume (r);\n\
           always_comb if (c == 4'd1) assert (r); else assert (!r);\n\
         endmodule\n",
    ));
    let kinds: Vec<&str> = nl.checks.iter().map(|c| c.kind.as_str()).collect();
    assert_eq!(kinds, ["assume", "assume", "assert", "assert"]);
    // Each else-branch check is enabled when the if's condition is false.
    for pair in nl.checks.chunks(2) {
        assert_ne!(pair[0].enable, pair[1].enable);
    }
}

// ============================================================================
// Formal attributes (* anyconst *) / (* anyseq *)
// ============================================================================

/// `(* anyconst *)` and `(* anyseq *)` on an undriven declaration mark its
/// undriven slice, so a formal back end can hold an anyconst value for the
/// whole trace (Yosys reads these attributes the same way).
#[test]
fn formal_free_attributes_mark_undriven_slices() {
    let nl = expect_lowered(lower_src(
        "module t(input wire clk);\n\
           (* anyconst *) wire [4:0] chk;\n\
           (* anyseq *) wire [3:0] d, e;\n\
           wire [1:0] plain;\n\
           reg [4:0] q;\n\
           always @(posedge clk) q <= chk ^ {1'b0, d} ^ {1'b0, e} ^ {3'b0, plain};\n\
         endmodule\n",
    ));
    let kind = |name: &str| nl.undriven.iter().find(|u| u.signal == name).map(|u| u.free);
    assert_eq!(kind("t.chk"), Some(sv_netlist::FreeKind::AnyConst));
    assert_eq!(kind("t.d"), Some(sv_netlist::FreeKind::AnySeq));
    assert_eq!(kind("t.e"), Some(sv_netlist::FreeKind::AnySeq));
    assert_eq!(kind("t.plain"), Some(sv_netlist::FreeKind::Undriven));
}

/// An attribute that says "free" on a signal something drives is a contradiction.
#[test]
fn formal_free_attribute_on_driven_signal_is_an_error() {
    let out = lower_src(
        "module t(input wire a);\n\
           (* anyconst *) wire c;\n\
           assign c = a;\n\
         endmodule\n",
    );
    assert!(matches!(out, LowerOutcome::Error(_)), "{out:?}");
}

// ============================================================================
// Cut points (`LowerConfig::cut_points`)
// ============================================================================

/// A cut point disconnects a signal from its drivers: its readers get a free
/// value (`FreeKind::Cut`), and the signals that drive it or share its driver
/// are untouched.
#[test]
fn cut_points_free_a_signal_for_its_readers_only() {
    let src = "module child(input wire [3:0] i, output wire [3:0] o);\n\
                 assign o = i + 4'd1;\n\
               endmodule\n\
               module t(input wire clk, input wire [3:0] d,\n\
                        output wire [3:0] y_q, y_w, y_alias, y_o);\n\
                 reg [3:0] q;\n\
                 always @(posedge clk) q <= d;\n\
                 wire [3:0] w = d ^ 4'h5;\n\
                 wire [3:0] alias_of_w = w;\n\
                 wire [3:0] o;\n\
                 child u(.i(d), .o(o));\n\
                 assign y_q = q;\n\
                 assign y_w = w;\n\
                 assign y_alias = alias_of_w;\n\
                 assign y_o = o;\n\
               endmodule\n";
    let cfg =
        LowerConfig { cut_points: vec!["t.q".into(), "t.alias_of_w".into(), "t.u.o".into()], ..LowerConfig::default() };
    let nl = expect_lowered(lower_src_cfg(src, &[], &cfg));
    let cut = |name: &str| {
        nl.undriven.iter().find(|u| u.signal == name && u.free == sv_netlist::FreeKind::Cut).map(|u| u.value)
    };
    let out = |name: &str| nl.outputs.iter().find(|o| o.name == name).map(|o| o.value).unwrap();
    // The register and the alias are cut: their readers see the free values.
    assert_eq!(Some(out("y_q")), cut("t.q"));
    assert_eq!(Some(out("y_alias")), cut("t.alias_of_w"));
    // `w`, which the alias merely copied, still has its own driver.
    assert_eq!(cut("t.w"), None);
    assert_ne!(Some(out("y_w")), cut("t.alias_of_w"));
    // A child's output port: the parent net it drives no longer follows the child.
    assert!(cut("t.u.o").is_some());
    let plain = expect_lowered(lower_src(src));
    assert!(plain.undriven.is_empty());
}

/// A cut point that names nothing is an error, not a silent no-op.
#[test]
fn cut_point_that_names_no_signal_is_an_error() {
    let cfg = LowerConfig { cut_points: vec!["t.typo".into()], ..LowerConfig::default() };
    let out = lower_src_cfg("module t(input wire a, output wire b);\n assign b = a;\nendmodule\n", &[], &cfg);
    match out {
        LowerOutcome::Error(ds) => assert!(ds[0].message.contains("cut point 't.typo'"), "{ds:?}"),
        other => panic!("expected an error, got {other:?}"),
    }
}

// ============================================================================
// Black boxes (`LowerConfig::black_box_modules`, `black_box_instances`)
// ============================================================================

const BLACK_BOX_SRC: &str = "module leaf(input wire clk, input wire [3:0] i, output reg [3:0] o);\n\
                               reg [3:0] mem [0:7];\n\
                               always @(posedge clk) begin mem[i[2:0]] <= i; o <= mem[i[2:0]] + 4'd1; end\n\
                             endmodule\n\
                             module mid(input wire clk, input wire [3:0] i, output wire [3:0] o);\n\
                               wire [3:0] t;\n\
                               leaf l(.clk(clk), .i(i), .o(t));\n\
                               assign o = ~t;\n\
                             endmodule\n\
                             module t(input wire clk, input wire [3:0] d, output wire [3:0] y1, y2);\n\
                               mid a(.clk(clk), .i(d), .o(y1));\n\
                               mid b(.clk(clk), .i(d), .o(y2));\n\
                             endmodule\n";

/// A black-boxed module keeps its ports and loses its body: no registers or
/// memories from inside it, and its outputs are free values.
#[test]
fn black_box_by_module_drops_the_body_and_frees_the_outputs() {
    let plain = expect_lowered(lower_src(BLACK_BOX_SRC));
    assert_eq!(plain.states.len() + plain.memories.len(), 4, "two leaves: a register and a memory each");

    let cfg = LowerConfig { black_box_modules: vec!["leaf".into()], ..LowerConfig::default() };
    let nl = expect_lowered(lower_src_cfg(BLACK_BOX_SRC, &[], &cfg));
    assert!(nl.states.is_empty() && nl.memories.is_empty());
    let cut: Vec<&str> =
        nl.undriven.iter().filter(|u| u.free == sv_netlist::FreeKind::Cut).map(|u| u.signal.as_str()).collect();
    assert_eq!(cut, ["t.a.l.o", "t.b.l.o"]);
    // Nothing inside the box is a signal of the netlist; its ports are.
    assert!(!nl.traces.iter().any(|s| s.name.starts_with("t.a.l.mem")));
    assert!(nl.traces.iter().any(|s| s.name == "t.a.l.i"));
}

/// By instance path: only that instance, and everything below it.
#[test]
fn black_box_by_instance_path_takes_the_subtree() {
    let cfg = LowerConfig { black_box_instances: vec!["t.a".into()], ..LowerConfig::default() };
    let nl = expect_lowered(lower_src_cfg(BLACK_BOX_SRC, &[], &cfg));
    // `t.b` and its leaf are intact; `t.a` is a box, its leaf is gone with it.
    assert_eq!(nl.states.len() + nl.memories.len(), 2);
    let cut: Vec<&str> =
        nl.undriven.iter().filter(|u| u.free == sv_netlist::FreeKind::Cut).map(|u| u.signal.as_str()).collect();
    assert_eq!(cut, ["t.a.o"]);
    assert!(!nl.traces.iter().any(|s| s.name.starts_with("t.a.l.") || s.name == "t.a.t"));
}

/// A black box that names nothing, or the top module, is an error.
#[test]
fn black_box_names_are_checked() {
    for (cfg, want) in [
        (
            LowerConfig { black_box_modules: vec!["typo".into()], ..LowerConfig::default() },
            "no instance of that module",
        ),
        (LowerConfig { black_box_instances: vec!["t.c".into()], ..LowerConfig::default() }, "is not an instance"),
        (LowerConfig { black_box_modules: vec!["t".into()], ..LowerConfig::default() }, "cannot be a black box"),
    ] {
        match lower_src_cfg(BLACK_BOX_SRC, &[], &cfg) {
            LowerOutcome::Error(ds) => assert!(ds[0].message.contains(want), "{ds:?}"),
            other => panic!("expected an error, got {other:?}"),
        }
    }
}

/// A module-level `integer k` used as the loop index of two clocked `always`
/// blocks: nothing reads `k` outside the loops, so which block wrote it last is
/// unobservable and the design lowers. Reading it elsewhere keeps the error.
#[test]
fn shared_loop_index_written_by_two_blocks() {
    let src = |extra: &str| {
        format!(
            "module t(input logic clk, input logic [7:0] d, output logic [7:0] a, b{extra});\n\
               integer k;\n\
               always @(posedge clk) for (k = 0; k < 8; k = k + 1) a[k] <= d[k];\n\
               always @(posedge clk) for (k = 0; k < 8; k = k + 1) b[k] <= d[7 - k];\n\
             {}endmodule\n",
            if extra.is_empty() { "" } else { "  assign o = k[0];\n" }
        )
    };
    expect_lowered(lower_src(&src("")));
    assert!(matches!(lower_src(&src(", output logic o")), LowerOutcome::Error(_)));
}

#[test]
fn phase3_dynamic_sim_streaming_udp_gates_and_checkers() {
    let src = r#"
primitive mux_udp (out, sel, a, b);
    output out;
    input sel, a, b;
    table
        0 0 ? : 0;
        0 1 ? : 1;
        1 ? 0 : 0;
        1 ? 1 : 1;
    endtable
endprimitive

primitive dff_udp (q, clk, d);
    output reg q;
    input clk, d;
    initial q = 0;
    table
        (01) 0 : ? : 0;
        (01) 1 : ? : 1;
        (0?) ? : ? : -;
        ?   (??) : ? : -;
    endtable
endprimitive

checker delay_chk (logic req, logic ack, event clk = $inferred_clock);
    default clocking @clk; endclocking
    bit q_req;
    always_ff @clk q_req <= req;
    a_ok: assert property (q_req |-> ack);
endchecker

module top (
    input  logic       clk,
    input  logic       sel,
    input  logic       din,
    input  logic [7:0] s_in,
    output logic       mux_y,
    output logic       dff_q,
    output logic       tri_y,
    output logic       pull_hi,
    output logic [3:0] arr_and,
    output logic [7:0] rt_3bit,
    output logic [3:0] unp_hi,
    output logic [3:0] unp_lo
);
    default clocking @(posedge clk); endclocking
    wire float_hi;
    pullup (float_hi);
    assign pull_hi = float_hi;

    dff_udp u_dff (dff_q, clk, din);
    mux_udp u_mux (mux_y, sel, din, dff_q);
    bufif1  u_tri (tri_y, din, sel);
    and     u_arr [3:0] (arr_and, s_in[3:0], s_in[7:4]);

    wire [7:0] p3 = {<< 3 {s_in}};
    assign {<< 3 {rt_3bit}} = p3;
    always_comb begin
        {<< 4 {unp_hi, unp_lo}} = s_in;
    end

    delay_chk u_chk (din, dff_q);
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    let mut sim = NetlistSim::new(&nl);
    sim.set_u("sel", 0);
    sim.set_u("din", 1);
    sim.set_u("s_in", 0xA5);
    assert_eq!(sim.out_i("pull_hi"), 1);
    assert_eq!(sim.out_i("dff_q"), 0, "initial q = 0 on sequential UDP");
    assert_eq!(sim.out_i("mux_y"), 1, "sel=0 selects din=1");
    assert_eq!(sim.out_cval("tri_y").bit_state(0), sv_semantic::BitState::Z, "bufif1 disabled drives 1'bz");
    assert_eq!(sim.out_i("arr_and"), 0xA & 0x5);
    assert_eq!(sim.out_i("rt_3bit"), 0xA5, "3-bit streaming pack + unpack is exact identity");
    assert_eq!(sim.out_i("unp_hi"), 0x5);
    assert_eq!(sim.out_i("unp_lo"), 0xA);

    // Clock posedge loads din=1 into dff_udp!
    sim.tick_posedge("clk");
    assert_eq!(sim.out_i("dff_q"), 1);
    sim.set_u("sel", 1);
    assert_eq!(sim.out_i("tri_y"), 1, "bufif1 enabled drives din=1");
    assert_eq!(sim.out_i("mux_y"), 1, "sel=1 selects dff_q=1");
}

#[test]
fn sourceless_black_box_infers_port_directions_and_checks_errors() {
    let src = "\
module top(
    input logic clk,
    input logic [7:0] a,
    output logic [7:0] y,
    output logic [7:0] bus
);
    logic [7:0] mid;
    assign bus[3:0] = a[3:0];
    missing_ip #(.W(8)) u_ip (
        .clk,
        .in_expr(a + 8'd1),
        .mid_out(mid),
        .bus_hi(bus[7:4])
    );
    missing_consumer u_cons (
        .clk(clk),
        .in_mid(mid),
        .out_y(y)
    );
endmodule
";
    // Without `-bbox_m`, instantiating `missing_ip` is an error.
    assert!(matches!(lower_src(src), LowerOutcome::Error(_)));

    let cfg = LowerConfig {
        black_box_modules: vec!["missing_ip".into(), "missing_consumer".into()],
        ..LowerConfig::default()
    };
    let nl = expect_lowered(lower_src_cfg(src, &[], &cfg));
    let cuts: Vec<&str> =
        nl.undriven.iter().filter(|u| u.free == sv_netlist::FreeKind::Cut).map(|u| u.signal.as_str()).collect();
    assert_eq!(cuts, ["top.mid", "top.bus[7:4]", "top.y"]);

    // Undeclared identifier inside a source-less black-box port expression fails closed!
    let bad_src = "module top(input logic clk); missing_ip u(.clk, .bad(no_such_sig)); endmodule\n";
    let bad_cfg = LowerConfig { black_box_modules: vec!["missing_ip".into()], ..LowerConfig::default() };
    match lower_src_cfg(bad_src, &[], &bad_cfg) {
        LowerOutcome::Error(ds) => assert!(ds[0].message.contains("no_such_sig"), "{ds:?}"),
        other => panic!("expected undeclared identifier error, got {other:?}"),
    }

    // Wildcard `.*` on a source-less black-box fails closed as Unsupported.
    let wc_src = "module top(input logic clk); missing_ip u(.*); endmodule\n";
    assert!(matches!(lower_src_cfg(wc_src, &[], &bad_cfg), LowerOutcome::Unsupported(_)));
}

#[test]
fn complexity_auto_boxing_mul_arrays_and_formal_coverage_targets() {
    let src = "\
module top(
    input logic clk,
    input logic sel,
    input logic [15:0] a, b,
    input logic [3:0] c, d,
    input logic [5:0] addr,
    output logic [15:0] prod_wide,
    output logic [15:0] prod_const,
    output logic [3:0] prod_narrow,
    output logic [7:0] mem_big_q,
    output logic [7:0] mem_small_q,
    output logic reg_q
);
    logic [7:0] big_mem [0:63];
    logic [7:0] small_mem [0:3];
    always_ff @(posedge clk) begin
        big_mem[addr] <= a[7:0];
        small_mem[addr[1:0]] <= a[7:0];
        if (sel)
            reg_q <= 1'b1;
        else
            reg_q <= 1'b0;
    end
    assign prod_wide = a * b;
    assign prod_const = a * 16'd3;
    assign prod_narrow = c * d;
    assign mem_big_q = big_mem[addr];
    assign mem_small_q = small_mem[addr[1:0]];
endmodule
";
    let cfg = LowerConfig {
        bbox_mul_width: Some(16),
        bbox_array_words: Some(32),
        blast_memories_up_to: Some(16),
        ..LowerConfig::default()
    };
    let mut nl = expect_lowered(lower_src_cfg(src, &[], &cfg));
    // `big_mem` (64 words >= 32) was boxed; `small_mem` (4 words <= 16) was blasted to 4 states + `reg_q` = 5 states.
    assert!(nl.memories.is_empty());
    assert_eq!(nl.states.len(), 5);
    // `a * b` (16-bit variable*variable) was boxed, while `a * 16'd3` and 4-bit `c * d` remained intact!
    let mul_ops = nl
        .values
        .iter()
        .filter(|v| matches!(v.kind, sv_netlist::ValueKind::Op { op: sv_netlist::NetOp::Mul, .. }))
        .count();
    assert_eq!(mul_ops, 2, "only constant-stride 16-bit mul and narrow 4-bit mul remain");
    assert_eq!(
        nl.undriven.iter().filter(|u| u.free == sv_netlist::FreeKind::Cut).count(),
        2,
        "one cut for wide mul and one cut for 64-word memory read"
    );

    let branch_covs = nl.add_branch_covers(1);
    assert!(branch_covs >= 2, "at least one true/false branch cover pair synthesized");
    let toggle_covs = nl.add_toggle_covers(1);
    assert!(toggle_covs >= 2, "rise/fall toggle covers synthesized on registers");
}

#[test]
fn unrolled_loop_task_concurrent_sva_and_external_prop_user_functions() {
    let src = r#"
package pkt_pkg;
  function automatic logic is_valid_pair(input logic [3:0] hdr, input logic [3:0] mask);
    logic [3:0] masked;
    masked = hdr & mask;
    return ^masked;
  endfunction
endpackage

module lane_chk (
  input  logic       clk,
  input  logic       rst_n,
  input  logic [2:0] en,
  input  logic [2:0] req,
  input  logic [2:0] gnt,
  input  logic [3:0] hdr,
  input  logic [3:0] mask,
  output logic       parity_q
);
  import pkt_pkg::*;

  function automatic logic local_check(input logic [3:0] h, input logic [3:0] m);
    return is_valid_pair(h, m);
  endfunction

  task automatic check_one_lane(input int idx, input logic gate);
    if (gate)
      t_chk: assert property (@(posedge clk) disable iff (!rst_n) req[idx] |-> ##1 gnt[idx]);
  endtask

  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      parity_q <= 1'b0;
    end else begin
      parity_q <= local_check(hdr, mask);
      for (int i = 0; i < 3; i++) begin
        if (en[i])
          a_loop: assert property (disable iff (!rst_n) req[i] |-> ##1 gnt[i]);
      end
      check_one_lane(0, en[0]);
      check_one_lane(2, en[2]);
    end
  end
endmodule
"#;
    let tree = sv_syntax::parse_source(src, "loop_task_sva.sv", sv_syntax::Options::default());
    assert!(tree.errors.is_empty(), "{:?}", tree.errors);
    let trees = vec![tree];
    let elab = sv_semantic::elaborate_with_options(&trees, &["lane_chk".to_string()], &[], &[]);
    assert!(elab.diags.is_empty(), "{:?}", elab.diags);
    let mut nl = expect_lowered(sv_netlist::lower_design(&trees, &elab.design, &LowerConfig::default()));

    // 3 unrolled `for` iterations + 2 task calls = 5 concurrent properties, each gated by `rst_n && en[i]`.
    assert_eq!(nl.properties.len(), 5);
    assert_eq!(
        nl.property_names,
        ["lane_chk.a_loop", "lane_chk.a_loop_2", "lane_chk.a_loop_3", "lane_chk.t_chk", "lane_chk.t_chk_2"]
    );
    assert!(nl.property_enables.iter().all(|e| e.is_some()), "all 5 unrolled properties keep reachability enables");
    let outcomes = nl.compile_properties(&sv_netlist::PropertyOptions::default());
    assert!(outcomes.iter().all(|o| matches!(o, sv_netlist::PropertyOutcome::Compiled { .. })), "{outcomes:?}");

    // External CLI property calling both module function `local_check` and package function `pkt_pkg::is_valid_pair`:
    let ext_src =
        "module __ext; assert property (@(posedge clk) disable iff (!rst_n) (local_check(hdr, mask) |=> parity_q == $past(pkt_pkg::is_valid_pair(hdr, mask)))); endmodule";
    let ext_tree = sv_syntax::parse_source(ext_src, "<ext>", sv_syntax::Options::default());
    let ca_node =
        ext_tree.preorder().into_iter().find(|&n| ext_tree.kind(n) == sv_syntax::SyntaxKind::ConcurrentAssert).unwrap();
    let mut ext_arena = sv_semantic::ExprArena::new();
    let mut binder = sv_semantic::SvaBinder::new(&trees, &elab.design, &mut ext_arena).with_extra_tree(&ext_tree);
    let top_id = elab.design.tops[0];
    let ext_prop = binder.bind_concurrent_assert(trees.len(), ca_node, top_id, "", &[], None).unwrap();
    assert!(binder.diags.is_empty(), "{:?}", binder.diags);

    // Without `trees`, `lower_external_property` still rejects non-constant user functions cleanly;
    // with `trees`, `compile_external_properties_with_trees` inlines both functions!
    assert!(nl.lower_external_property(&elab.design, &ext_arena, &ext_prop, false).is_err());
    let ext_res = nl.compile_external_properties_with_trees(
        &trees,
        &elab.design,
        &[sv_netlist::ExternalProperty {
            arena: &ext_arena,
            property: &ext_prop,
            name: "lane_chk.ext_fn_prop".to_string(),
        }],
        &sv_netlist::PropertyOptions::default(),
    );
    assert!(matches!(ext_res.as_slice(), [Ok(sv_netlist::Compiled::Check(_))]), "{ext_res:?}");
}

#[test]
fn bitwise_op_of_shifted_vectors_is_not_a_loop() {
    // Vectorized code (CIRCT's output for a leading-zero counter): `g0` feeds only bit 0 of
    // `v` and reads only bit 1 of it, which holds `g`. No bit depends on itself.
    let src = r#"
module lzc (input logic [2:0] in_i, output logic [1:0] cnt_o, output logic empty_o);
  wire g; wire g0;
  wire [1:0] v = {g, 1'h0} | {1'h0, g0};
  assign g0 = v[1] | in_i[2];
  assign g = in_i[0] | in_i[1];
  assign cnt_o = {~v[1], v[1] & ~in_i[0]};
  assign empty_o = ~v[0];
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    let mut sim = NetlistSim::new(&nl);
    for x in 0i128..8 {
        sim.set_u("in_i", x);
        let g = (x & 1) | ((x >> 1) & 1);
        let g0 = g | ((x >> 2) & 1);
        assert_eq!(sim.out_i("empty_o"), 1 - g0, "in_i={x}");
        assert_eq!(sim.out_i("cnt_o"), ((1 - g) << 1) | (g & (1 - (x & 1))), "in_i={x}");
    }
}

#[test]
fn bitwise_op_real_loop_is_still_a_loop() {
    // A real loop through a bitwise operation is still one.
    let real = "module m (input logic a, output logic [1:0] y); assign y = {y[0], a} | {1'b0, y[1]}; endmodule";
    assert!(matches!(lower_src(real), LowerOutcome::Error(_)), "y[0] <- y[1] <- y[0] is a loop");
}

#[test]
fn shift_chain_through_alias_is_not_a_loop() {
    // Quartus lpm_divide: a vector built from its own lower bits through an alias.
    let a = "module m (input logic [7:0] d, output logic [15:0] y);\n  wire [15:0] D, Dt;\n  assign D = Dt, Dt = {D[7:0], d};\n  assign y = D;\nendmodule\n";
    let nl = expect_lowered(lower_src(a));
    let mut sim = NetlistSim::new(&nl);
    sim.set_u("d", 0x5a);
    assert_eq!(sim.out_i("y"), 0x5a5a);
}

#[test]
fn or_chain_inside_one_vector_is_not_a_loop() {
    // Each bit ORs the bit below it: a prefix OR kept in one vector.
    let a = "module m (input logic [3:0] d, output logic [3:0] y);\n  wire [3:0] s;\n  assign s = {(s[2] | d[3]), (s[1] | d[2]), (s[0] | d[1]), d[0]};\n  assign y = s;\nendmodule\n";
    let nl = expect_lowered(lower_src(a));
    let mut sim = NetlistSim::new(&nl);
    sim.set_u("d", 2);
    assert_eq!(sim.out_i("y"), 0xe);
}

#[test]
fn long_shift_chain_through_alias_is_not_a_loop() {
    // Nine stages of eight bits, as in a Quartus lpm_divide: bit k+8 is bit k, down to `n`.
    let a = "module m (input logic [7:0] n, output logic [71:0] y);\n  wire [71:0] A, T;\n  assign A = T, T = {A[63:0], n};\n  assign y = A;\nendmodule\n";
    let nl = expect_lowered(lower_src(a));
    let mut sim = NetlistSim::new(&nl);
    sim.set_u("n", 0xa5);
    assert_eq!(sim.out_i("y"), 0x00a5_a5a5_a5a5_a5a5_a5a5);
    // A bit that names itself is still a loop.
    let real = "module m (input logic [7:0] n, output logic [15:0] y);\n  wire [15:0] A, T;\n  assign A = T, T = {A[15:8], n};\n  assign y = A;\nendmodule\n";
    assert!(matches!(lower_src(real), LowerOutcome::Error(_)), "bits 15:8 of T are themselves");
}

#[test]
fn tristate_bus_resolution_inout_hierarchy_gpio_and_formal_checks() {
    // 1. Hierarchical transceiver bus + top-level bidirectional `inout` pad + `tri0`/`tri1` pulls + `bufif1`:
    let src = r#"
module xcvr (
    inout  wire [7:0] bus,
    input  logic      oe,
    input  logic [7:0] tx,
    output logic [7:0] rx
);
    assign bus = oe ? tx : 8'bz;
    assign rx  = bus;
endmodule

module pad_cell (
    inout  wire [7:0] pad,
    input  logic      pad_oe,
    input  logic [7:0] pad_tx,
    output logic [7:0] pad_rx
);
    bufif1 u_drv [7:0] (pad, pad_tx, pad_oe);
    assign pad_rx = pad;
endmodule

module top (
    inout  wire [7:0] ext_io,
    input  logic      ext_oe_a,
    input  logic [7:0] ext_tx_a,
    input  logic      ext_oe_b,
    input  logic [7:0] ext_tx_b,
    output logic [7:0] ext_rx_a,
    output logic [7:0] ext_rx_b,
    input  logic      int_oe0,
    input  logic [3:0] int_d0,
    input  logic      int_oe1,
    input  logic [3:0] int_d1,
    output logic [3:0] int_bus_y,
    output logic [3:0] pull0_y,
    output logic [3:0] pull1_y
);
    // Two child transceivers sharing top-level `ext_io` without combinational loops:
    xcvr     u_a (.bus(ext_io), .oe(ext_oe_a), .tx(ext_tx_a), .rx(ext_rx_a));
    pad_cell u_b (.pad(ext_io), .pad_oe(ext_oe_b), .pad_tx(ext_tx_b), .pad_rx(ext_rx_b));

    // Internal multi-driver tri-state bus + `alias` net:
    wire [3:0] ibus;
    wire [3:0] ibus_tap;
    alias ibus = ibus_tap;
    assign ibus = int_oe0 ? int_d0 : 4'bz;
    assign ibus = int_oe1 ? int_d1 : 4'bz;
    assign int_bus_y = ibus_tap;

    // `tri0` and `tri1` pulled multi-driver buses:
    tri0 [3:0] bus_pd;
    tri1 [3:0] bus_pu;
    assign bus_pd = int_oe0 ? int_d0 : 4'bz;
    assign bus_pu = int_oe1 ? int_d1 : 4'bz;
    assign pull0_y = bus_pd;
    assign pull1_y = bus_pu;
endmodule
"#;
    let cfg =
        LowerConfig { tristate_contention_checks: true, tristate_floating_checks: true, ..LowerConfig::default() };
    let nl = expect_lowered(lower_src_cfg(src, &[], &cfg));
    assert!(nl.inputs.iter().any(|i| i.name == "ext_io$in" && i.width == 8));
    assert!(nl.outputs.iter().any(|o| o.name == "ext_io$oe" && o.width == 8));
    assert!(nl.outputs.iter().any(|o| o.name == "ext_io$out" && o.width == 8));
    // Contention check on `ext_io` + contention & floating checks on `ibus` (`tri0`/`tri1` have pulls, no floating check):
    assert!(
        nl.checks.iter().any(|c| c.label.as_deref().is_some_and(|n| n.ends_with("_tri_contention"))),
        "{:?}",
        nl.checks
    );
    assert!(
        nl.checks
            .iter()
            .any(|c| c.label.as_deref().is_some_and(|n| n.contains("ibus") && n.ends_with("_tri_floating"))),
        "{:?}",
        nl.checks
    );
    assert!(
        !nl.checks.iter().any(|c| c
            .label
            .as_deref()
            .is_some_and(|n| (n.contains("bus_pd") || n.contains("bus_pu")) && n.ends_with("_tri_floating"))),
        "pulled tri0/tri1 nets must not get floating checks: {:?}",
        nl.checks
    );

    let mut sim = NetlistSim::new(&nl);
    sim.set_u("ext_io$in", 0x5A);
    sim.set_u("ext_oe_a", 0);
    sim.set_u("ext_tx_a", 0xC3);
    sim.set_u("ext_oe_b", 0);
    sim.set_u("ext_tx_b", 0x3C);
    sim.set_u("int_oe0", 0);
    sim.set_u("int_d0", 0xA);
    sim.set_u("int_oe1", 0);
    sim.set_u("int_d1", 0x5);

    // Both internal drivers disabled on `ext_io` -> `ext_io$oe == 0`, `ext_io$out == 0` (masked!), `rx == ext_io$in`!
    assert_eq!(sim.out_i("ext_io$oe"), 0x00);
    assert_eq!(sim.out_i("ext_io$out"), 0x00, "disabled datapath must be masked to 0 on io$out");
    assert_eq!(sim.out_i("ext_rx_a"), 0x5A);
    assert_eq!(sim.out_i("ext_rx_b"), 0x5A);
    // Internal `ibus` floats to `'z`, while `tri0` pulls to `0` and `tri1` pulls to `4'hF`:
    for b in 0..4 {
        assert_eq!(sim.out_cval("int_bus_y").bit_state(b), sv_semantic::BitState::Z);
    }
    assert_eq!(sim.out_i("pull0_y"), 0x0);
    assert_eq!(sim.out_i("pull1_y"), 0xF);

    // Enable driver A (`ext_oe_a = 1`, `ext_tx_a = 0xC3`) -> `ext_io$oe == 0xFF`, `ext_io$out == 0xC3`, `rx == 0xC3`:
    sim.set_u("ext_oe_a", 1);
    assert_eq!(sim.out_i("ext_io$oe"), 0xFF);
    assert_eq!(sim.out_i("ext_io$out"), 0xC3);
    assert_eq!(sim.out_i("ext_rx_a"), 0xC3);
    assert_eq!(sim.out_i("ext_rx_b"), 0xC3);

    // Enable BOTH A (`0xC3 = 1100_0011`) and B (`0xCA = 1100_1010`):
    // Agreeing bits `[7:4] = 4'b1100`, `[2] = 0`, `[1] = 1` stay known; disagreeing bits `[3,0]` contend to `'x`!
    sim.set_u("ext_oe_b", 1);
    sim.set_u("ext_tx_b", 0xCA);
    let contended = sim.out_cval("ext_rx_a");
    assert_eq!(contended.bit_state(7), sv_semantic::BitState::One);
    assert_eq!(contended.bit_state(6), sv_semantic::BitState::One);
    assert_eq!(contended.bit_state(5), sv_semantic::BitState::Zero);
    assert_eq!(contended.bit_state(4), sv_semantic::BitState::Zero);
    assert_eq!(contended.bit_state(3), sv_semantic::BitState::X);
    assert_eq!(contended.bit_state(2), sv_semantic::BitState::Zero);
    assert_eq!(contended.bit_state(1), sv_semantic::BitState::One);
    assert_eq!(contended.bit_state(0), sv_semantic::BitState::X);

    // 2. Per-bit GPIO `inout [3:0] gpio` + black-box `inout` cut-points:
    let gpio_src = r#"
module sram_macro (
    inout wire [3:0] dq,
    input logic      ce_n
);
    assign dq = !ce_n ? 4'h9 : 4'bz;
endmodule

module gpio_top (
    inout  wire [3:0] gpio,
    input  logic [3:0] pin_dir,
    input  logic [3:0] pin_out,
    output logic [3:0] pin_in,
    input  logic       host_we,
    input  logic [3:0] host_dq,
    output logic [3:0] mem_rd
);
    genvar g;
    for (g = 0; g < 4; g++) begin : gen_pin
        assign gpio[g] = pin_dir[g] ? pin_out[g] : 1'bz;
    end
    assign pin_in = gpio;

    wire [3:0] dq_bus;
    assign dq_bus = host_we ? host_dq : 4'bz;
    sram_macro u_sram (.dq(dq_bus), .ce_n(host_we));
    assign mem_rd = dq_bus;
endmodule
"#;
    let bb_cfg = LowerConfig { black_box_modules: vec!["sram_macro".to_string()], ..LowerConfig::default() };
    let gpio_nl = expect_lowered(lower_src_cfg(gpio_src, &[], &bb_cfg));
    assert!(
        gpio_nl.undriven.iter().any(|u| u.signal == "gpio_top.u_sram.dq$oe" && u.free == sv_netlist::FreeKind::Cut),
        "{:?}",
        gpio_nl.undriven
    );
    assert!(
        gpio_nl.undriven.iter().any(|u| u.signal == "gpio_top.u_sram.dq$out" && u.free == sv_netlist::FreeKind::Cut),
        "{:?}",
        gpio_nl.undriven
    );
    let mut gsim = NetlistSim::new(&gpio_nl);
    gsim.set_u("gpio$in", 0b1010);
    gsim.set_u("pin_dir", 0b0101);
    gsim.set_u("pin_out", 0b0100);
    // Bits [2,0] driven internally (`1`, `0`), bits [3,1] read from `gpio$in` (`1`, `1`) -> `pin_in == 0b1110`:
    assert_eq!(gsim.out_i("gpio$oe"), 0b0101);
    assert_eq!(gsim.out_i("gpio$out"), 0b0100);
    assert_eq!(gsim.out_i("pin_in"), 0b1110);
}

#[test]
fn inout_edge_cases_slices_packed_struct_non_ansi_and_comb_loop() {
    // 1. Hierarchical `inout` connected to disjoint bit slices of a parent bus
    let slice_src = r#"
module leaf (
    inout  wire [3:0] dq,
    input  logic      oe,
    input  logic [3:0] tx,
    output logic [3:0] rx
);
    assign dq = oe ? tx : 4'bz;
    assign rx = dq;
endmodule
module slice_top (
    inout  wire [7:0] pad,
    input  logic      oe_lo,
    input  logic      oe_hi,
    input  logic [7:0] tx,
    output logic [7:0] rx
);
    leaf u_lo (.dq(pad[3:0]), .oe(oe_lo), .tx(tx[3:0]), .rx(rx[3:0]));
    leaf u_hi (.dq(pad[7:4]), .oe(oe_hi), .tx(tx[7:4]), .rx(rx[7:4]));
endmodule
"#;
    let slice_nl = expect_lowered(lower_src(slice_src));
    let mut ssim = NetlistSim::new(&slice_nl);
    ssim.set_u("pad$in", 0xA5);
    ssim.set_u("oe_lo", 1);
    ssim.set_u("oe_hi", 0);
    ssim.set_u("tx", 0x3C);
    assert_eq!(ssim.out_i("pad$oe"), 0x0F);
    assert_eq!(ssim.out_i("pad$out"), 0x0C);
    assert_eq!(ssim.out_i("rx"), 0xAC);

    // 2. Packed-struct ANSI `inout` and non-ANSI `inout` with explicit `logic`
    let struct_src = r#"
typedef struct packed { logic [3:0] hi; logic [3:0] lo; } pair_t;
module struct_io (
    inout  pair_t p,
    input  logic  oe,
    input  pair_t d,
    output pair_t q
);
    assign p = oe ? d : 'z;
    assign q = p;
endmodule
"#;
    let struct_nl = expect_lowered(lower_src(struct_src));
    let mut stsim = NetlistSim::new(&struct_nl);
    stsim.set_u("p$in", 0x5A);
    stsim.set_u("oe", 0);
    stsim.set_u("d", 0x99);
    assert_eq!(stsim.out_i("q"), 0x5A);
    stsim.set_u("oe", 1);
    assert_eq!(stsim.out_i("q"), 0x99);

    let non_ansi_src = r#"
module non_ansi_io (p, oe, d, q);
    inout [3:0] p;
    logic [3:0] p;
    input logic oe;
    input logic [3:0] d;
    output logic [3:0] q;
    assign p = oe ? d : 4'bz;
    assign q = p;
endmodule
"#;
    let na_nl = expect_lowered(lower_src(non_ansi_src));
    let mut nasim = NetlistSim::new(&na_nl);
    nasim.set_u("p$in", 0x7);
    nasim.set_u("oe", 0);
    nasim.set_u("d", 0xB);
    assert_eq!(nasim.out_i("q"), 0x7);
    nasim.set_u("oe", 1);
    assert_eq!(nasim.out_i("q"), 0xB);

    // 3. True combinational loop through an `inout` must still fail closed
    let loop_src = r#"
module io_loop (
    inout wire [3:0] dq,
    input logic      oe
);
    assign dq = oe ? ~dq : 4'bz;
endmodule
"#;
    match lower_src(loop_src) {
        LowerOutcome::Error(ds) => {
            assert!(ds.iter().any(|d| d.message.contains("combinational loop")), "{ds:#?}");
        }
        other => panic!("expected combinational loop error, got {other:?}"),
    }
}

#[test]
fn false_comb_loops_broken_and_true_loops_still_rejected() {
    // 1. CIRCT OR-of-ANDs cover (`prim_sha2_pad` pattern):
    //    `rvalid` syntactically depends on `rready` via `(g36 & g24) | (~g24 & g36)`
    //    and `(g33 & rready) | (g33 & ~rready)`, while `rready` depends on `rvalid`.
    let sha_pad = r#"
module sha_pad_like (
    input  logic en,
    input  logic g1,
    input  logic g32,
    input  logic g33,
    input  logic g36,
    output logic rvalid,
    output logic rready
);
    wire g24 = rready & g1;
    wire g34 = rready & g33;
    wire g35 = g33 & ~rready;
    wire g37 = ~g24 & g36;
    wire g38 = g36 & g24;
    assign rvalid = en & (g38 | g37 | g35 | g34 | g32);
    assign rready = en & rvalid;
endmodule
"#;
    let nl = expect_lowered(lower_src(sha_pad));
    let mut sim = NetlistSim::new(&nl);
    for bits in 0i128..32 {
        let en = bits & 1;
        let g1 = (bits >> 1) & 1;
        let g32 = (bits >> 2) & 1;
        let g33 = (bits >> 3) & 1;
        let g36 = (bits >> 4) & 1;
        sim.set_u("en", en);
        sim.set_u("g1", g1);
        sim.set_u("g32", g32);
        sim.set_u("g33", g33);
        sim.set_u("g36", g36);
        let expect = en & (g36 | g33 | g32);
        assert_eq!(sim.out_i("rvalid"), expect, "bits={bits:#b}");
        assert_eq!(sim.out_i("rready"), expect, "bits={bits:#b}");
    }

    // 2. CIRCT De Morgan domino + mutually-exclusive mux (`keymgr_dpe_ctrl` pattern):
    //    `p` is `~g0 & ~g1 & ~g2` over mutually exclusive branches on `req0`/`req1`
    //    that cancel identically to `~st`, AND `req0` uses a nested mux on `fault`
    //    whose branches agree when `s26` is active.
    let keymgr_like = r#"
module keymgr_like (
    input  logic s_ee,
    input  logic s_49,
    input  logic s_23,
    input  logic s_26,
    input  logic en,
    input  logic start,
    output logic op_busy,
    output logic fault
);
    wire g10, g38;
    wire eq_req0 = (g38 === 1'b1);
    wire eq_req1 = (g10 === 1'b1);
    wire g18 = ~eq_req0 & s_ee;
    wire g2  = ~eq_req1 & g18;
    wire g1  = g18 & eq_req1;
    wire g0  = s_ee & eq_req0;
    assign op_busy = ~g0 & ~g1 & ~g2;

    wire g52 = ~en | fault;
    wire g53 = s_23 & en;
    wire g57 = ~s_23 & ~s_49;
    wire g65 = s_26 & g57;
    wire g66 = g65 & g52;
    wire g71 = s_23 & ~s_49;
    wire g72 = (~g52 & g65) | (en & g71);
    wire g74 = ~fault & s_49;
    wire g75 = s_49 & fault;
    assign g10 = ~g75 & ~g74 & (g72 ? (~g53 & start) : (g66 ? start : op_busy));
    assign g38 = g10 & start;
    assign fault = g38 | op_busy;
endmodule
"#;
    let knl = expect_lowered(lower_src(keymgr_like));
    let mut ksim = NetlistSim::new(&knl);
    for bits in 0i128..64 {
        let s_ee = bits & 1;
        let s_49 = (bits >> 1) & 1;
        let s_23 = (bits >> 2) & 1;
        let s_26 = (bits >> 3) & 1;
        let en = (bits >> 4) & 1;
        let start = (bits >> 5) & 1;
        ksim.set_u("s_ee", s_ee);
        ksim.set_u("s_49", s_49);
        ksim.set_u("s_23", s_23);
        ksim.set_u("s_26", s_26);
        ksim.set_u("en", en);
        ksim.set_u("start", start);
        let exp_busy = 1 - s_ee;
        // Exact closed form independent of `fault`:
        // g10 = ~s_49 & ((en & s_23) ? 0 : (s_26 & ~s_23) ? start : exp_busy)
        let exp_g10 = if s_49 != 0 || (en & s_23) != 0 {
            0
        } else if (s_26 & (1 - s_23)) != 0 {
            start
        } else {
            exp_busy
        };
        let exp_fault = (exp_g10 & start) | exp_busy;
        assert_eq!(ksim.out_i("op_busy"), exp_busy, "bits={bits:#b}");
        assert_eq!(ksim.out_i("fault"), exp_fault, "bits={bits:#b}");
    }

    // 3. Classic mutually-exclusive mux false loop: `a = sel ? b : x; b = ~sel ? a : y;`
    let mux_false = r#"
module mux_false (input logic sel, x, y, output logic a, b);
    assign a = sel ? b : x;
    assign b = ~sel ? a : y;
endmodule
"#;
    let mnl = expect_lowered(lower_src(mux_false));
    let mut msim = NetlistSim::new(&mnl);
    for bits in 0i128..8 {
        let sel = bits & 1;
        let x = (bits >> 1) & 1;
        let y = (bits >> 2) & 1;
        msim.set_u("sel", sel);
        msim.set_u("x", x);
        msim.set_u("y", y);
        let exp_a = if sel != 0 { y } else { x };
        let exp_b = if sel == 0 { x } else { y };
        assert_eq!(msim.out_i("a"), exp_a, "bits={bits:#b}");
        assert_eq!(msim.out_i("b"), exp_b, "bits={bits:#b}");
    }

    // 4. Genuine combinational loops MUST still fail closed!
    for (label, src) in [
        (
            "same-polarity mux loop",
            "module m (input logic sel, x, y, output logic a, b); assign a = sel ? b : x; assign b = sel ? a : y; endmodule",
        ),
        (
            "self-latched mux loop",
            "module m (input logic sel, d, output logic q); assign q = sel ? q : d; endmodule",
        ),
        (
            "and-or feedback loop",
            "module m (input logic c, d, output logic a, b); assign a = b & c; assign b = a | d; endmodule",
        ),
    ] {
        match lower_src(src) {
            LowerOutcome::Error(ds) => {
                assert!(
                    ds.iter().any(|d| d.message.contains("combinational loop")),
                    "{label}: expected combinational loop error, got {ds:#?}"
                );
            }
            other => panic!("{label}: expected combinational loop Error, got {other:?}"),
        }
    }
}

#[test]
fn regression_seven_ieee_1800_2023_constructs() {
    // 1. Unpacked struct default member initializers (partial patterns + uninitialized declarations).
    let s_src = r#"
package p;
    localparam int K = 5;
    typedef struct {
        int a = K;
        int b = 2;
    } s_t;
endpackage
module top(output int oa, output int ob, output int ua, output int ub);
    p::s_t x;
    p::s_t u;
    always_comb x = '{a: 10};
    assign oa = x.a;
    assign ob = x.b;
    assign ua = u.a;
    assign ub = u.b;
endmodule
"#;
    let snl = expect_lowered(lower_src(s_src));
    let mut ssim = NetlistSim::new(&snl);
    assert_eq!(ssim.out_i("oa"), 10);
    assert_eq!(ssim.out_i("ob"), 2);
    assert_eq!(ssim.out_i("ua"), 5);
    assert_eq!(ssim.out_i("ub"), 2);

    // 2. Multidimensional foreach: omitted dimension (`foreach (a[, j])`), indexed prefix (`arr[0].sub[i, j]`),
    //    and unpacked array of PackedStruct (no spurious bit dimension).
    let f_src = r#"
module top(output logic [7:0] cnt, output logic [7:0] sum, output logic [7:0] psum);
    logic [7:0] a [0:2][0:3];
    typedef struct { logic [7:0] sub [0:1][0:1]; } rec_t;
    rec_t arr [0:1];
    typedef struct packed { logic [3:0] hi; logic [3:0] lo; } ps_t;
    ps_t parr [0:3];
    always_comb begin
        cnt = 8'd0;
        foreach (a[, j]) cnt = cnt + 8'd1;
        arr[0].sub[0][0] = 8'd1; arr[0].sub[0][1] = 8'd2;
        arr[0].sub[1][0] = 8'd3; arr[0].sub[1][1] = 8'd4;
        arr[1].sub[0][0] = 8'd0; arr[1].sub[0][1] = 8'd0;
        arr[1].sub[1][0] = 8'd0; arr[1].sub[1][1] = 8'd0;
        sum = 8'd0;
        foreach (arr[0].sub[i, j]) sum = sum + arr[0].sub[i][j];
        psum = 8'd0;
        foreach (parr[i]) begin
            parr[i] = {4'(i), 4'(i)};
            psum = psum + parr[i].lo;
        end
    end
endmodule
"#;
    let fnl = expect_lowered(lower_src(f_src));
    let mut fsim = NetlistSim::new(&fnl);
    assert_eq!(fsim.out_i("cnt"), 4);
    assert_eq!(fsim.out_i("sum"), 10);
    assert_eq!(fsim.out_i("psum"), 6);

    let bad_foreach = r#"
module top(output logic [7:0] sum);
    typedef struct packed { logic [3:0] hi; logic [3:0] lo; } ps_t;
    ps_t arr [0:3];
    always_comb begin
        sum = 8'd0;
        foreach (arr[i, j]) sum = sum + 8'd1;
    end
endmodule
"#;
    assert!(matches!(lower_src(bad_foreach), LowerOutcome::Error(_)));

    // 4 & 5. Typecast inside packed range + `wire p::C#(8)::vec_t`, `wire p::t signed`, `wire type(x)`.
    let tc_src = r#"
package p;
    typedef logic [7:0] t;
    class C #(parameter int W = 4);
        typedef logic [W-1:0] vec_t;
    endclass
endpackage
module top #(parameter int W = 8) (
    input  logic [int unsigned'(W)-1:0] a,
    input  logic [logic [7:0]'(W)-1:0]  b,
    input  logic [p::t'(W)-1:0]         c,
    output logic [7:0]                  y1,
    output logic signed [7:0]           y2,
    output logic [7:0]                  y3
);
    wire p::C#(8)::vec_t w1 = p::C#(8)::vec_t'(a);
    wire p::t signed     w2 = b;
    wire type(c)         w3 = c;
    assign y1 = w1;
    assign y2 = w2;
    assign y3 = w3;
endmodule
"#;
    let tnl = expect_lowered(lower_src(tc_src));
    let mut tsim = NetlistSim::new(&tnl);
    tsim.set_u("a", 0x5A);
    tsim.set_u("b", 0xF0);
    tsim.set_u("c", 0x3C);
    assert_eq!(tsim.out_i("y1"), 0x5A);
    assert_eq!(tsim.out_i("y2"), -16);
    assert_eq!(tsim.out_i("y3"), 0x3C);

    // 6. Typed assignment patterns in localparams + size-casted assignment patterns (`4'{...}`, `W'{default: ...}`).
    let ap_src = r#"
package p;
    typedef struct packed { logic [3:0] hi; logic [3:0] lo; } s_t;
    localparam s_t PQ = s_t'{hi: 4'hC, lo: 4'h3};
endpackage
module top #(parameter int W = 4) (
    output logic [7:0]   o1,
    output logic [7:0]   o2,
    output logic [3:0]   o3,
    output logic [W-1:0] o4
);
    typedef struct packed { logic [3:0] hi; logic [3:0] lo; } ls_t;
    localparam ls_t P = ls_t'{hi: 4'hA, lo: 4'h5};
    localparam p::s_t Q = p::s_t'{hi: 4'hB, lo: 4'h6};
    localparam logic [3:0] S = 4'{1'b1, 1'b0, 1'b1, 1'b0};
    assign o1 = P;
    assign o2 = Q ^ p::PQ;
    assign o3 = 4'{1'b1, 1'b0, 1'b1, 1'b0} & S;
    assign o4 = W'{default: 1'b1};
endmodule
"#;
    let anl = expect_lowered(lower_src(ap_src));
    let mut asim = NetlistSim::new(&anl);
    assert_eq!(asim.out_i("o1"), 0xA5);
    assert_eq!(asim.out_i("o2"), 0x75);
    assert_eq!(asim.out_i("o3"), 0b1010);
    assert_eq!(asim.out_i("o4"), 0b1111);

    // 7. Parameterized SVA cycle delays (`##p::D`, `##u.D`, `$` via sequence formal).
    let sva_src = r#"
package p;
    localparam int D = 2;
endpackage
module sub;
    localparam int D = 3;
endmodule
module top(input logic clk, input logic a, input logic b);
    sub u();
    sequence s(M);
        a ##[0:M] b;
    endsequence
    p_pkg: assert property (@(posedge clk) a |-> ##p::D b);
    p_hier: assert property (@(posedge clk) a |-> ##u.D b);
    p_inf: assert property (@(posedge clk) s($));
endmodule
"#;
    let svnl = expect_lowered(lower_src(sva_src));
    assert_eq!(svnl.properties.len(), 3);
    let p_pkg = svnl.properties.iter().find(|p| p.label.as_deref() == Some("p_pkg")).unwrap();
    assert!(matches!(
        &p_pkg.expr,
        PropExpr::OverlappedImplication { rhs, .. }
            if matches!(rhs.as_ref(), PropExpr::Seq(SeqExpr::Delay { range, .. }) if *range == CycleRange::exact(2))
    ));
    let p_hier = svnl.properties.iter().find(|p| p.label.as_deref() == Some("p_hier")).unwrap();
    assert!(matches!(
        &p_hier.expr,
        PropExpr::OverlappedImplication { rhs, .. }
            if matches!(rhs.as_ref(), PropExpr::Seq(SeqExpr::Delay { range, .. }) if *range == CycleRange::exact(3))
    ));
    let p_inf = svnl.properties.iter().find(|p| p.label.as_deref() == Some("p_inf")).unwrap();
    assert!(matches!(
        &p_inf.expr,
        PropExpr::Seq(SeqExpr::Delay { range, .. }) if *range == CycleRange::unbounded(0)
    ));
}

#[test]
fn m2_netlist_six_corners_fail_closed() {
    let four_state_cfg = LowerConfig { allow_four_state_ops: true, ..LowerConfig::default() };

    // Corner 1: async-reset-style `always_latch` + `$isunknown` fails closed in default 2-state mode
    // and lowers cleanly as a transparent latch with explicit `isunknown` op when `allow_four_state_ops` is enabled.
    let latch_isunknown = r#"
module m2_latch_isunknown (
    input  logic       rst_n,
    input  logic       en,
    input  logic [3:0] d,
    output logic [3:0] q
);
    always_latch begin
        if (!rst_n) q = 4'd0;
        else if (en) q = $isunknown(d) ? 4'd0 : d;
    end
endmodule
"#;
    match lower_src(latch_isunknown) {
        LowerOutcome::Unsupported(ds) => {
            assert!(
                ds.iter().any(|d| d.message.contains("$isunknown")),
                "corner 1: expected $isunknown Unsupported, got {ds:#?}"
            );
        }
        other => panic!("corner 1: expected Unsupported in 2-state mode, got {other:?}"),
    }
    let l1_nl = expect_lowered(lower_src_cfg(latch_isunknown, &[], &four_state_cfg));
    assert!(l1_nl.states.iter().any(|s| s.latch_enable.is_some()), "corner 1: expected latch state");
    assert!(l1_nl.dump().contains("isunknown("), "corner 1: expected isunknown op in 4-state mode");

    // Corner 2: async-reset-style `always_latch` + 4-state X-prop (`casez` with dynamic pattern under 4-state mode
    // lowers via symmetric 4-state bit comparisons; constant `===` with 4-state literal lowers cleanly with `case_eq`).
    let latch_xprop_dyn = r#"
module m2_latch_xprop_dyn (
    input  logic       rst_n,
    input  logic       en,
    input  logic [3:0] d,
    input  logic [3:0] pat,
    output logic [3:0] q
);
    always_latch begin
        if (!rst_n) q = 4'd0;
        else if (en) begin
            casez (d)
                pat:     q = 4'hA;
                default: q = d;
            endcase
        end
    end
endmodule
"#;
    let l2_dyn_nl = expect_lowered(lower_src_cfg(latch_xprop_dyn, &[], &four_state_cfg));
    assert!(l2_dyn_nl.states.iter().any(|s| s.latch_enable.is_some()), "corner 2a: expected latch state");
    assert!(l2_dyn_nl.dump().contains("case_eq("), "corner 2a: expected symmetric case_eq ops");
    let latch_xprop_const = r#"
module m2_latch_xprop_const (
    input  logic       rst_n,
    input  logic       en,
    input  logic [3:0] d,
    output logic [3:0] q
);
    always_latch begin
        if (!rst_n) q = 4'd0;
        else if (en) q = (d === 4'b1x0z) ? 4'hF : d;
    end
endmodule
"#;
    let l2_nl = expect_lowered(lower_src_cfg(latch_xprop_const, &[], &four_state_cfg));
    assert!(l2_nl.states.iter().any(|s| s.latch_enable.is_some()), "corner 2b: expected latch state");
    assert!(l2_nl.dump().contains("case_eq("), "corner 2b: expected case_eq op");

    // Corner 3: `cont_assign_mem` + `$isunknown` fails closed in default 2-state mode
    // and lowers cleanly with explicit `isunknown` op when `allow_four_state_ops` is enabled.
    let cont_mem_isunknown = r#"
module m2_cont_mem_isunknown (
    input  logic [1:0] addr,
    input  logic [7:0] d0, d1, d2, d3,
    output logic [7:0] y
);
    logic [7:0] mem [0:3];
    assign mem[0] = d0;
    assign mem[1] = d1;
    assign mem[2] = d2;
    assign mem[3] = d3;
    assign y = $isunknown(mem[addr]) ? 8'd0 : mem[addr];
endmodule
"#;
    match lower_src(cont_mem_isunknown) {
        LowerOutcome::Unsupported(ds) => {
            assert!(
                ds.iter().any(|d| d.message.contains("$isunknown")),
                "corner 3: expected $isunknown Unsupported, got {ds:#?}"
            );
        }
        other => panic!("corner 3: expected Unsupported in 2-state mode, got {other:?}"),
    }
    let m3_nl = expect_lowered(lower_src_cfg(cont_mem_isunknown, &[], &four_state_cfg));
    assert!(m3_nl.dump().contains("isunknown("), "corner 3: expected isunknown op in 4-state mode");

    // Corner 4: `cont_assign_mem` + 4-state X-prop (`===` / `'x` propagation on continuous-assigned memory
    // AND fail-closed dynamic-index continuous write to memory).
    let cont_mem_xprop = r#"
module m2_cont_mem_xprop (
    input  logic [1:0] addr,
    input  logic [7:0] d0, d1,
    output logic [7:0] y
);
    logic [7:0] mem [0:3];
    assign mem[0] = (d0 === 8'h5A) ? 8'hAA : 8'hxx;
    assign mem[1] = d1;
    assign mem[2] = 8'h33;
    assign mem[3] = 8'h44;
    assign y = (mem[addr] === 8'hAA) ? 8'h11 : 8'h22;
endmodule
"#;
    let m4_nl = expect_lowered(lower_src_cfg(cont_mem_xprop, &[], &four_state_cfg));
    assert!(m4_nl.dump().contains("case_eq("), "corner 4a: expected case_eq op");
    let cont_mem_dyn_lhs = r#"
module m2_cont_mem_dyn_lhs (
    input  logic [1:0] addr,
    input  logic [7:0] d,
    output logic [7:0] y
);
    logic [7:0] mem [0:3];
    assign mem[addr] = d;
    assign y = mem[0];
endmodule
"#;
    match lower_src(cont_mem_dyn_lhs) {
        LowerOutcome::Error(_) | LowerOutcome::Unsupported(_) => {}
        LowerOutcome::Lowered(nl) => {
            panic!("corner 4b: dynamic-index continuous assign to memory must fail closed, got:\n{}", nl.dump());
        }
    }

    // Corner 5: `always_ff` async reset polarity mismatch combined with 4-state `$isunknown`/X-prop
    // MUST fail closed under both default and 4-state configs.
    let ff_pol_xprop = r#"
module m2_ff_pol_xprop (
    input  logic       clk,
    input  logic       rst_n,
    input  logic [3:0] d,
    output logic [3:0] q
);
    always_ff @(posedge clk or negedge rst_n) begin
        if (rst_n) q <= 4'd0;
        else       q <= $isunknown(d) ? 4'd0 : d;
    end
endmodule
"#;
    for cfg in [LowerConfig::default(), four_state_cfg.clone()] {
        match lower_src_cfg(ff_pol_xprop, &[], &cfg) {
            LowerOutcome::Error(ds) => {
                assert!(
                    ds.iter().any(|d| d.message.contains("asynchronous reset 'if' condition does not match")),
                    "corner 5: expected async reset polarity mismatch error, got {ds:#?}"
                );
            }
            other => panic!("corner 5: expected Error for async reset polarity mismatch + X-prop, got {other:?}"),
        }
    }

    // Corner 6: `always_ff` async reset polarity mismatch combined with multi-driver
    // MUST fail closed cleanly with diagnostics (never emit a netlist).
    let ff_pol_multidrv = r#"
module m2_ff_pol_multidrv (
    input  logic       clk,
    input  logic       rst_n,
    input  logic [3:0] d1,
    input  logic [3:0] d2,
    output logic [3:0] q
);
    always_ff @(posedge clk or negedge rst_n) begin
        if (rst_n) q <= 4'd0;
        else       q <= d1;
    end
    always_ff @(posedge clk) begin
        q <= d2;
    end
endmodule
"#;
    match lower_src(ff_pol_multidrv) {
        LowerOutcome::Error(ds) => {
            assert!(
                ds.iter().any(|d| d.message.contains("asynchronous reset 'if' condition does not match")
                    || d.message.contains("cannot be written by another process")
                    || d.message.contains("overlapping drivers")),
                "corner 6a: expected polarity mismatch or multi-driver error, got {ds:#?}"
            );
        }
        other => panic!("corner 6a: expected Error for always_ff polarity mismatch + multi-driver, got {other:?}"),
    }

    // Legacy `always` bypasses `sv-checks` `always_ff`-only multi-driver check so `sv-netlist`
    // itself must reject the polarity mismatch + overlapping drivers fail-closed.
    let always_pol_multidrv = r#"
module m2_always_pol_multidrv (
    input  logic       clk,
    input  logic       rst_n,
    input  logic [3:0] d1,
    input  logic [3:0] d2,
    output logic [3:0] q
);
    always @(posedge clk or negedge rst_n) begin
        if (rst_n) q <= 4'd0;
        else       q <= d1;
    end
    always @(posedge clk) begin
        q <= d2;
    end
endmodule
"#;
    match lower_src(always_pol_multidrv) {
        LowerOutcome::Error(ds) => {
            assert!(
                ds.iter().any(|d| d.message.contains("asynchronous reset 'if' condition does not match")),
                "corner 6b: expected async reset polarity mismatch error in sv-netlist, got {ds:#?}"
            );
        }
        other => panic!("corner 6b: expected Error for always polarity mismatch + multi-driver, got {other:?}"),
    }
}

#[test]
fn countbits_const_dynamic_and_four_state_lowering() {
    let src = r#"
module cb_mod (
    input  logic [7:0] x,
    input  logic       c1,
    input  logic       c2,
    output int         k_dup,
    output int         k_zero,
    output int         k_both,
    output int         k_xz,
    output int         d_one,
    output int         d_zero,
    output int         d_both,
    output int         d_dup,
    output int         d_c1,
    output int         d_c12
);
    assign k_dup  = $countbits(8'b1010_0011, 1'b1, 1'b1);
    assign k_zero = $countbits(8'b1010_0011, 1'b0);
    assign k_both = $countbits(8'b1010_0011, 1'b0, 1'b1);
    assign k_xz   = $countbits(4'b10xz, 1'bx, 1'bz);

    assign d_one  = $countbits(x, 1'b1);
    assign d_zero = $countbits(x, 1'b0);
    assign d_both = $countbits(x, 1'b0, 1'b1);
    assign d_dup  = $countbits(x, 1'b1, 1'b1);
    assign d_c1   = $countbits(x, c1);
    assign d_c12  = $countbits(x, c1, c2);
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    let mut s = NetlistSim::new(&nl);
    for xv in [0x00u8, 0xff, 0b1010_0011, 0b0101_1100, 0x01] {
        let ones = xv.count_ones() as i128;
        let zeros = 8 - ones;
        for c1 in [0i128, 1] {
            for c2 in [0i128, 1] {
                s.set_u("x", xv as i128);
                s.set_u("c1", c1);
                s.set_u("c2", c2);
                assert_eq!(s.out_i("k_dup"), 4);
                assert_eq!(s.out_i("k_zero"), 4);
                assert_eq!(s.out_i("k_both"), 8);
                assert_eq!(s.out_i("k_xz"), 2);
                assert_eq!(s.out_i("d_one"), ones);
                assert_eq!(s.out_i("d_zero"), zeros);
                assert_eq!(s.out_i("d_both"), 8);
                assert_eq!(s.out_i("d_dup"), ones);
                assert_eq!(s.out_i("d_c1"), if c1 == 1 { ones } else { zeros });
                let want_c12 = match (c1, c2) {
                    (0, 0) => zeros,
                    (1, 1) => ones,
                    _ => 8,
                };
                assert_eq!(s.out_i("d_c12"), want_c12);
            }
        }
    }

    // Dynamic `$countbits` with `x`/`z` control bits fails closed in default 2-state mode.
    let xz_src = r#"
module cb_xz (
    input  logic [3:0] x,
    input  logic       c,
    output int         cx,
    output int         cz,
    output int         cxz,
    output int         c01,
    output int         c1z,
    output int         cdyn
);
    assign cx   = $countbits(x, 1'bx);
    assign cz   = $countbits(x, 1'bz);
    assign cxz  = $countbits(x, 1'bx, 1'bz);
    assign c01  = $countbits(x, 1'b0, 1'b1);
    assign c1z  = $countbits(x, 1'b1, 1'bz);
    assign cdyn = $countbits(x, c);
endmodule
"#;
    match lower_src(xz_src) {
        LowerOutcome::Unsupported(ds) => {
            assert!(
                ds.iter().any(|d| d.message.contains("$countbits with x/z control bit requires allow_four_state_ops")),
                "expected $countbits x/z fail-closed Unsupported, got {ds:#?}"
            );
        }
        other => panic!("expected Unsupported for $countbits(x, 1'bx) in 2-state mode, got {other:?}"),
    }

    // With `isunknown_is_false = true` in 2-state mode, `x`/`z` control bits match 0 bits.
    let unk_false_cfg = LowerConfig { isunknown_is_false: true, ..LowerConfig::default() };
    let nl_unk_false = expect_lowered(lower_src_cfg(xz_src, &[], &unk_false_cfg));
    let mut su = NetlistSim::new(&nl_unk_false);
    su.set_u("x", 0b1011);
    su.set_u("c", 1);
    assert_eq!(su.out_i("cx"), 0);
    assert_eq!(su.out_i("cz"), 0);
    assert_eq!(su.out_i("cxz"), 0);
    assert_eq!(su.out_i("c01"), 4);
    assert_eq!(su.out_i("c1z"), 3);
    assert_eq!(su.out_i("cdyn"), 3);

    // With `allow_four_state_ops = true`, exact 4-state `0`/`1`/`x`/`z` bit counting works for both
    // constant and dynamic control bits.
    let four_cfg = LowerConfig { allow_four_state_ops: true, ..LowerConfig::default() };
    let nl_4s = expect_lowered(lower_src_cfg(xz_src, &[], &four_cfg));
    let mut s4 = NetlistSim::new(&nl_4s);
    let x_10xz = sv_semantic::CVal::parse_literal("4'b10xz").unwrap();
    s4.set_cval("x", x_10xz);
    for (ctrl_lit, expected_dyn) in [("1'b0", 1i128), ("1'b1", 1), ("1'bx", 1), ("1'bz", 1)] {
        s4.set_cval("c", sv_semantic::CVal::parse_literal(ctrl_lit).unwrap());
        assert_eq!(s4.out_i("cx"), 1);
        assert_eq!(s4.out_i("cz"), 1);
        assert_eq!(s4.out_i("cxz"), 2);
        assert_eq!(s4.out_i("c01"), 2);
        assert_eq!(s4.out_i("c1z"), 2);
        assert_eq!(s4.out_i("cdyn"), expected_dyn);
    }
}

#[test]
fn static_procedural_locals_in_always_ff_persist_as_states() {
    let src = r#"
module static_local_ff (
    input  logic       clk,
    input  logic       rst,
    input  logic       rst_n,
    input  logic [7:0] d,
    output logic [7:0] q_nba,
    output logic [7:0] q_blk,
    output logic [7:0] q_arst,
    output logic [7:0] q_auto
);
    // Persistent static local with NBA and synchronous reset.
    always_ff @(posedge clk) begin
        static logic [7:0] acc = 8'd0;
        if (rst) acc <= 8'd0;
        else     acc <= acc + d;
        q_nba <= acc;
    end

    // Second block declaring another `static logic [7:0] acc` with a different init and blocking update.
    always_ff @(posedge clk) begin
        static logic [7:0] acc = 8'd10;
        if (rst) acc = 8'd10;
        else     acc = acc + d;
        q_blk <= acc;
    end

    // Persistent static local inside async-reset `always_ff`.
    always_ff @(posedge clk or negedge rst_n) begin
        static logic [7:0] acc = 8'd5;
        if (!rst_n) begin
            acc    <= 8'd5;
            q_arst <= 8'd0;
        end else begin
            acc    <= acc + d;
            q_arst <= acc;
        end
    end

    // Explicit `automatic` local must remain per-activation (NOT a persistent register).
    always_ff @(posedge clk) begin
        automatic logic [7:0] tmp = 8'd3;
        tmp = tmp + d;
        q_auto <= tmp;
    end
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    let static_states: Vec<&sv_netlist::State> = nl.states.iter().filter(|st| st.name.contains("$static_")).collect();
    assert_eq!(static_states.len(), 3, "expected 3 distinct static-local states, got: {static_states:#?}");
    assert!(
        !nl.states.iter().any(|st| st.name.contains("tmp")),
        "automatic local `tmp` must not become a persistent State"
    );
    let inits: Vec<i128> = static_states.iter().map(|st| st.init.as_ref().expect("static init").i()).collect();
    assert_eq!(inits, vec![0, 10, 5]);
    assert!(static_states[2].async_reset.is_some(), "async-reset static local must carry async_reset");

    let mut s = NetlistSim::new(&nl);
    s.set_u("rst", 0);
    s.set_u("rst_n", 1);
    s.set_u("d", 3);
    // Cycle 1: acc_nba: 0 -> 3 (q_nba <= old 0); acc_blk: 10 -> 13 (q_blk <= new 13);
    //          acc_arst: 5 -> 8 (q_arst <= old 5); q_auto <= 3 + 3 = 6.
    s.tick_posedge("clk");
    assert_eq!(s.out_i("q_nba"), 0);
    assert_eq!(s.out_i("q_blk"), 13);
    assert_eq!(s.out_i("q_arst"), 5);
    assert_eq!(s.out_i("q_auto"), 6);

    // Cycle 2 (d = 4): acc_nba: 3 -> 7 (q_nba <= 3); acc_blk: 13 -> 17 (q_blk <= 17);
    //                  acc_arst: 8 -> 12 (q_arst <= 8); q_auto <= 3 + 4 = 7 (re-initialized!).
    s.set_u("d", 4);
    s.tick_posedge("clk");
    assert_eq!(s.out_i("q_nba"), 3);
    assert_eq!(s.out_i("q_blk"), 17);
    assert_eq!(s.out_i("q_arst"), 8);
    assert_eq!(s.out_i("q_auto"), 7);

    // Cycle 3 (d = 2): acc_nba: 7 -> 9 (q_nba <= 7); acc_blk: 17 -> 19 (q_blk <= 19);
    //                  acc_arst: 12 -> 14 (q_arst <= 12); q_auto <= 3 + 2 = 5.
    s.set_u("d", 2);
    s.tick_posedge("clk");
    assert_eq!(s.out_i("q_nba"), 7);
    assert_eq!(s.out_i("q_blk"), 19);
    assert_eq!(s.out_i("q_arst"), 12);
    assert_eq!(s.out_i("q_auto"), 5);

    // Async reset resets acc_arst to 5 and q_arst to 0 immediately.
    s.set_u("rst_n", 0);
    assert_eq!(s.out_i("q_arst"), 0);
    s.set_u("rst_n", 1);
    s.set_u("d", 1);
    s.tick_posedge("clk");
    assert_eq!(s.out_i("q_arst"), 5);
}

#[test]
fn repeat_loop_rejects_huge_65bit_count_without_truncation() {
    let huge_src = r#"
module m (input logic [7:0] a, output logic [7:0] y);
    localparam logic [127:0] HUGE = (128'd1 << 64) | 128'd2;
    always_comb begin
        y = a;
        repeat (HUGE) y = y + 8'd1;
    end
endmodule
"#;
    match lower_src(huge_src) {
        LowerOutcome::Unsupported(ds) => {
            assert!(ds.iter().any(|d| d.message.contains("max_loop_iters")), "{ds:?}");
        }
        other => panic!("expected Unsupported on 65-bit repeat count, got {other:?}"),
    }

    // Negative signed repeat count executes 0 times cleanly per IEEE 1800 §12.7.2.
    let neg_src = r#"
module m (input logic [7:0] a, output logic [7:0] y);
    always_comb begin
        y = a;
        repeat (-3) y = y + 8'd1;
    end
endmodule
"#;
    let nl = expect_lowered(lower_src(neg_src));
    let mut s = NetlistSim::new(&nl);
    s.set_u("a", 42);
    assert_eq!(s.out_i("y"), 42);
}

#[test]
fn protected_region_redacts_netlist_and_lower_trees_diagnostics() {
    use std::sync::Arc;
    use sv_netlist::lower_trees;
    use sv_syntax::{
        encrypt_protect_envelope, parse_source, Options, ProtectEncoding, ProtectErrorHandling, ProtectRights,
        StaticKeyStore, REDACTED_PROTECTED_DIAG,
    };

    let key = b"0123456789abcdef".to_vec();
    let iv = *b"0123456789abcdef";
    let ks = Arc::new(StaticKeyStore::new().with_key("acme", "k1", key.clone()));
    let pp_opts = Options { protect_key_store: Some(ks), ..Default::default() };

    // 1. Semantic error inside locked protected IP via `lower_trees`: must redact internal signal name!
    let sema_err_rtl = "\
module secret_sema (output logic q);
    assign q = secret_internal_net_777;
endmodule
";
    let sema_env = encrypt_protect_envelope(
        "acme",
        "k1",
        "aes128-cbc",
        ProtectEncoding::Base64,
        &key,
        &iv,
        &ProtectRights::default(),
        sema_err_rtl,
    )
    .unwrap();
    let tree_sema = parse_source(&sema_env, "secret_sema.sv", pp_opts.clone());
    match lower_trees(&[tree_sema], &[], &[], &LowerConfig::default()) {
        LowerOutcome::Error(ds) => {
            assert!(!ds.is_empty());
            for d in &ds {
                assert_eq!(d.message, REDACTED_PROTECTED_DIAG, "lower_trees leaked semantic error: {d:?}");
                assert_eq!(d.loc.column, 0, "redacted diagnostic must zero column: {d:?}");
                assert!(!d.message.contains("secret_internal_net_777"));
            }
        }
        other => panic!("expected Error for semantic error in protected IP, got {other:?}"),
    }

    // 2. Netlist lowering error (inferred latch in `always_comb`) inside locked protected IP via
    // `DesignLowerer`: must redact internal signal name `secret_latch_reg_999`!
    let latch_err_rtl = "\
module secret_latch (input logic en, d, output logic secret_latch_reg_999);
    always_comb begin
        if (en) secret_latch_reg_999 = d;
    end
endmodule
";
    let latch_env = encrypt_protect_envelope(
        "acme",
        "k1",
        "aes128-cbc",
        ProtectEncoding::Base64,
        &key,
        &iv,
        &ProtectRights::default(),
        latch_err_rtl,
    )
    .unwrap();
    let tree_latch = parse_source(&latch_env, "secret_latch.sv", pp_opts.clone());
    match lower_trees(&[tree_latch], &[], &[], &LowerConfig::default()) {
        LowerOutcome::Error(ds) => {
            assert!(!ds.is_empty());
            for d in &ds {
                assert_eq!(d.message, REDACTED_PROTECTED_DIAG, "DesignLowerer leaked latch error: {d:?}");
                assert_eq!(d.loc.column, 0, "redacted netlist diagnostic must zero column: {d:?}");
                assert!(!d.message.contains("secret_latch_reg_999"));
            }
        }
        other => panic!("expected Error for inferred latch in protected IP, got {other:?}"),
    }

    // 3. Explicit debug + plain rights disclose the exact diagnostic.
    let plain_rights = ProtectRights {
        error_handling: ProtectErrorHandling::Plain,
        debug_allowed: true,
        viewports: Vec::new(),
        decrypt_license: None,
    };
    let plain_env = encrypt_protect_envelope(
        "acme",
        "k1",
        "aes128-cbc",
        ProtectEncoding::Base64,
        &key,
        &iv,
        &plain_rights,
        latch_err_rtl,
    )
    .unwrap();
    let tree_plain = parse_source(&plain_env, "secret_latch_plain.sv", pp_opts);
    match lower_trees(&[tree_plain], &[], &[], &LowerConfig::default()) {
        LowerOutcome::Error(ds) => {
            assert!(
                ds.iter().any(|d| d.message.contains("secret_latch_reg_999")),
                "plain+debug rights should disclose diagnostic, got {ds:?}"
            );
        }
        other => panic!("expected Error for plain-rights latch, got {other:?}"),
    }
}

#[test]
fn blocking_and_compound_memory_writes_in_always_ff_forward_raw() {
    let src = r#"
module mem_blk_raw (
    input  logic       clk,
    input  logic [1:0] a,
    input  logic [7:0] d,
    output logic [7:0] q_blk,
    output logic [7:0] q_add
);
    logic [7:0] mem1 [0:3] = '{8'h10, 8'h20, 8'h30, 8'h40};
    logic [7:0] mem2 [0:3] = '{8'h01, 8'h02, 8'h03, 8'h04};

    always_ff @(posedge clk) begin
        mem1[a] = d;
        q_blk <= mem1[a];

        mem2[a] += d;
        q_add <= mem2[a];
    end
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    // Blocking/compound writes must disqualify word-level Memory so RAW forwarding works.
    assert!(nl.memories.is_empty(), "expected blocking-written memories to scalarize, got {:?}", nl.memories);

    let mut s = NetlistSim::new(&nl);
    s.set_u("a", 2);
    s.set_u("d", 0xAB);
    s.tick_posedge("clk");
    assert_eq!(s.out_i("q_blk"), 0xAB, "q_blk must capture newly blocking-written d, not stale 0x30");
    assert_eq!(s.out_i("q_add"), (0x03 + 0xAB) & 0xFF, "q_add must capture mem2[2] + d");

    s.set_u("a", 2);
    s.set_u("d", 0x05);
    s.tick_posedge("clk");
    assert_eq!(s.out_i("q_blk"), 0x05);
    assert_eq!(s.out_i("q_add"), (0x03 + 0xAB + 0x05) & 0xFF);
}

#[test]
fn partial_oob_const_part_select_plus_dynamic_select_lhs_write() {
    let src = r#"
module partial_oob_dyn (
    input  logic [1:0] idx,
    output logic [3:0] v_lo,
    output logic [3:0] v_hi,
    output logic [3:0][7:0] arr_lo,
    output logic [3:0][7:0] arr_hi
);
    always_comb begin
        v_lo = 4'd0;
        // v_lo[2:-1] maps virtual bits 3..0 to v_lo[2], v_lo[1], v_lo[0], OOB(-1).
        v_lo[2:-1][idx] = 1'b1;

        v_hi = 4'd0;
        // v_hi[4:1] maps virtual bits 3..0 to OOB(4), v_hi[3], v_hi[2], v_hi[1].
        v_hi[4:1][idx] = 1'b1;

        arr_lo = 32'd0;
        arr_lo[2:-1][{idx, 3'b000} +: 8] = 8'hAA;

        arr_hi = 32'd0;
        arr_hi[4:1][{idx, 3'b000} +: 8] = 8'h55;
    end
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    let mut s = NetlistSim::new(&nl);

    // idx = 0: low-end OOB (-1) is a no-op; high-end slice idx=0 writes element 1!
    s.set_u("idx", 0);
    assert_eq!(s.out_i("v_lo"), 0b0000, "idx=0 into v_lo[2:-1] is OOB and must be a no-op");
    assert_eq!(s.out_i("v_hi"), 0b0010, "idx=0 into v_hi[4:1] must write v_hi[1]");
    assert_eq!(s.out_i("arr_lo"), 0x0000_0000, "idx=0 into arr_lo[2:-1] is OOB and must be a no-op");
    assert_eq!(s.out_i("arr_hi"), 0x0000_5500, "idx=0 into arr_hi[4:1] must write arr_hi[1]");

    // idx = 1: low-end slice writes element 0; high-end slice writes element 2!
    s.set_u("idx", 1);
    assert_eq!(s.out_i("v_lo"), 0b0001);
    assert_eq!(s.out_i("v_hi"), 0b0100);
    assert_eq!(s.out_i("arr_lo"), 0x0000_00AA);
    assert_eq!(s.out_i("arr_hi"), 0x0055_0000);

    // idx = 2: low-end slice writes element 1; high-end slice writes element 3!
    s.set_u("idx", 2);
    assert_eq!(s.out_i("v_lo"), 0b0010);
    assert_eq!(s.out_i("v_hi"), 0b1000);
    assert_eq!(s.out_i("arr_lo"), 0x0000_AA00);
    assert_eq!(s.out_i("arr_hi"), 0x5500_0000);

    // idx = 3: low-end slice writes element 2; high-end OOB (4) is a no-op!
    s.set_u("idx", 3);
    assert_eq!(s.out_i("v_lo"), 0b0100);
    assert_eq!(s.out_i("v_hi"), 0b0000, "idx=3 into v_hi[4:1] is OOB and must be a no-op");
    assert_eq!(s.out_i("arr_lo"), 0x00AA_0000);
    assert_eq!(s.out_i("arr_hi"), 0x0000_0000, "idx=3 into arr_hi[4:1] is OOB and must be a no-op");
}

#[test]
fn mixed_direction_unpacked_array_assign_ports_and_2d_ieee_7_6_and_23_3_3_6() {
    // IEEE 1800-2023 §7.6 / §23.3.3.6: unpacked array assignment, port connection,
    // procedural local copies, ternaries, function formals, and 2D mixed-direction copies
    // must match elements in left-to-right order (not raw ascending index order).
    let src = r#"
module child_1d (
    input  logic [7:0] cin  [3:0],
    output logic [7:0] cout [3:0],
    output logic [7:0] cin_elem3,
    output logic [7:0] cin_elem0,
    inout  wire  [7:0] cio  [3:0],
    output logic [7:0] cio_elem3,
    output logic [7:0] cio_elem0
);
    // Child sees left-to-right elements at [3], [2], [1], [0].
    assign cout      = cin;
    assign cin_elem3 = cin[3];
    assign cin_elem0 = cin[0];
    assign cio_elem3 = cio[3];
    assign cio_elem0 = cio[0];
endmodule

module child_2d (
    input  logic [7:0] m_in  [1:0][0:3],
    output logic [7:0] m_out [1:0][0:3],
    output logic [7:0] m_1_0,
    output logic [7:0] m_0_3
);
    assign m_out = m_in;
    assign m_1_0 = m_in[1][0];
    assign m_0_3 = m_in[0][3];
endmodule

module top (
    input  logic       clk,
    input  logic       sel,
    input  logic [7:0] a0,
    input  logic [7:0] a1,
    input  logic [7:0] a2,
    input  logic [7:0] a3,
    // 1D continuous assign [0:3] -> [3:0] -> [0:3]
    output logic [31:0] cont_desc_pack,
    output logic [31:0] cont_rt_pack,
    // 1D procedural always_comb (symbol, local, shifted-bounds local, ternary, function)
    output logic [31:0] proc_desc_pack,
    output logic [31:0] proc_rt_pack,
    output logic [31:0] local_desc_pack,
    output logic [7:0]  shifted_loc_hi,
    output logic [7:0]  shifted_loc_lo,
    output logic [31:0] tern_desc_pack,
    output logic [7:0]  fn_elem3,
    // 1D procedural always_ff NBA [0:3] -> [3:0]
    output logic [31:0] ff_desc_pack,
    // 1D child module ports (input, output, inout)
    output logic [31:0] port_rt_pack,
    output logic [7:0]  port_cin_elem3,
    output logic [7:0]  port_cin_elem0,
    output logic [7:0]  port_cio_elem3,
    output logic [7:0]  port_cio_elem0,
    // 2D mixed-direction [0:1][3:0] <-> [1:0][0:3] (continuous, procedural, child port)
    output logic [63:0] cont_2d_pack,
    output logic [63:0] proc_2d_pack,
    output logic [63:0] port_2d_rt_pack,
    output logic [7:0]  port_2d_m_1_0,
    output logic [7:0]  port_2d_m_0_3
);
    logic [7:0] src_asc [0:3];
    assign src_asc[0] = a0;
    assign src_asc[1] = a1;
    assign src_asc[2] = a2;
    assign src_asc[3] = a3;

    // 1. Continuous assign: [0:3] -> [3:0] -> [0:3]
    logic [7:0] c_desc [3:0];
    logic [7:0] c_rt   [0:3];
    assign c_desc = src_asc;
    assign c_rt   = c_desc;
    // Pack in left-to-right SV index order: {c_desc[3], c_desc[2], c_desc[1], c_desc[0]} must be {a0, a1, a2, a3}!
    assign cont_desc_pack = {c_desc[3], c_desc[2], c_desc[1], c_desc[0]};
    assign cont_rt_pack   = {c_rt[0],   c_rt[1],   c_rt[2],   c_rt[3]};

    // 2. Procedural always_comb (symbol, local, shifted-bounds local, ternary, function formal)
    function automatic logic [7:0] pick_leftmost_desc(input logic [7:0] arr [3:0]);
        return arr[3];
    endfunction

    logic [7:0] p_desc [3:0];
    logic [7:0] p_rt   [0:3];
    logic [7:0] alt_desc [3:0];
    assign alt_desc[3] = a3;
    assign alt_desc[2] = a2;
    assign alt_desc[1] = a1;
    assign alt_desc[0] = a0;

    always_comb begin
        automatic logic [7:0] loc_desc [3:0] = src_asc;
        logic [7:0] loc_shift [5:2];
        logic [7:0] tern_out [3:0];
        p_desc = src_asc;
        p_rt   = p_desc;
        loc_shift = src_asc;
        tern_out = sel ? src_asc : alt_desc;
        local_desc_pack = {loc_desc[3], loc_desc[2], loc_desc[1], loc_desc[0]};
        shifted_loc_hi  = loc_shift[5];
        shifted_loc_lo  = loc_shift[2];
        tern_desc_pack  = {tern_out[3], tern_out[2], tern_out[1], tern_out[0]};
        fn_elem3        = pick_leftmost_desc(src_asc);
    end
    assign proc_desc_pack = {p_desc[3], p_desc[2], p_desc[1], p_desc[0]};
    assign proc_rt_pack   = {p_rt[0],   p_rt[1],   p_rt[2],   p_rt[3]};

    // 3. Procedural always_ff NBA [0:3] -> [3:0]
    logic [7:0] ff_desc [3:0];
    always_ff @(posedge clk) begin
        ff_desc <= src_asc;
    end
    assign ff_desc_pack = {ff_desc[3], ff_desc[2], ff_desc[1], ff_desc[0]};

    // 4. Child module ports: parent [0:3] <-> child [3:0] (input, output, inout)
    logic [7:0] port_rt [0:3];
    wire  [7:0] p_io    [0:3];
    assign p_io = src_asc;
    child_1d u1 (
        .cin       (src_asc),
        .cout      (port_rt),
        .cin_elem3 (port_cin_elem3),
        .cin_elem0 (port_cin_elem0),
        .cio       (p_io),
        .cio_elem3 (port_cio_elem3),
        .cio_elem0 (port_cio_elem0)
    );
    assign port_rt_pack = {port_rt[0], port_rt[1], port_rt[2], port_rt[3]};

    // 5. 2D mixed-direction unpacked array: src2d [0:1][3:0] <-> dst2d [1:0][0:3]
    // Left-to-right of src2d:
    //   row0 = src2d[0]: [3]=a0, [2]=a1, [1]=a2, [0]=a3
    //   row1 = src2d[1]: [3]=a3^8'hFF, [2]=a2^8'hFF, [1]=a1^8'hFF, [0]=a0^8'hFF
    // Expected in dst2d [1:0][0:3]:
    //   dst2d[1][0..3] = {a0, a1, a2, a3}
    //   dst2d[0][0..3] = {a3^FF, a2^FF, a1^FF, a0^FF}
    logic [7:0] src2d [0:1][3:0];
    assign src2d[0][3] = a0;
    assign src2d[0][2] = a1;
    assign src2d[0][1] = a2;
    assign src2d[0][0] = a3;
    assign src2d[1][3] = a3 ^ 8'hFF;
    assign src2d[1][2] = a2 ^ 8'hFF;
    assign src2d[1][1] = a1 ^ 8'hFF;
    assign src2d[1][0] = a0 ^ 8'hFF;

    logic [7:0] c2d [1:0][0:3];
    assign c2d = src2d;
    assign cont_2d_pack = {
        c2d[1][0], c2d[1][1], c2d[1][2], c2d[1][3],
        c2d[0][0], c2d[0][1], c2d[0][2], c2d[0][3]
    };

    logic [7:0] p2d [1:0][0:3];
    always_comb begin
        p2d = src2d;
    end
    assign proc_2d_pack = {
        p2d[1][0], p2d[1][1], p2d[1][2], p2d[1][3],
        p2d[0][0], p2d[0][1], p2d[0][2], p2d[0][3]
    };

    logic [7:0] port2d_rt [0:1][3:0];
    child_2d u2 (
        .m_in  (src2d),
        .m_out (port2d_rt),
        .m_1_0 (port_2d_m_1_0),
        .m_0_3 (port_2d_m_0_3)
    );
    assign port_2d_rt_pack = {
        port2d_rt[0][3], port2d_rt[0][2], port2d_rt[0][1], port2d_rt[0][0],
        port2d_rt[1][3], port2d_rt[1][2], port2d_rt[1][1], port2d_rt[1][0]
    };
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    let mut s = NetlistSim::new(&nl);
    s.set_u("a0", 0x11);
    s.set_u("a1", 0x22);
    s.set_u("a2", 0x33);
    s.set_u("a3", 0x44);
    s.set_u("sel", 1);

    // 1D: left-to-right elements must be 0x11, 0x22, 0x33, 0x44 across every mechanism!
    assert_eq!(s.out_i("cont_desc_pack"), 0x1122_3344, "continuous [0:3] -> [3:0] must copy left-to-right");
    assert_eq!(s.out_i("cont_rt_pack"), 0x1122_3344, "continuous [3:0] -> [0:3] round-trip must preserve order");
    assert_eq!(s.out_i("proc_desc_pack"), 0x1122_3344, "procedural [0:3] -> [3:0] must copy left-to-right");
    assert_eq!(s.out_i("proc_rt_pack"), 0x1122_3344, "procedural [3:0] -> [0:3] round-trip must preserve order");
    assert_eq!(s.out_i("local_desc_pack"), 0x1122_3344, "local decl init [0:3] -> [3:0] must copy left-to-right");
    assert_eq!(s.out_i("shifted_loc_hi"), 0x11, "shifted local [5:2] element [5] must receive src[0]");
    assert_eq!(s.out_i("shifted_loc_lo"), 0x44, "shifted local [5:2] element [2] must receive src[3]");
    assert_eq!(s.out_i("tern_desc_pack"), 0x1122_3344, "ternary sel=1 must align [0:3] left-to-right");
    assert_eq!(s.out_i("fn_elem3"), 0x11, "function formal [3:0] element [3] must receive caller [0:3] element [0]");

    // Ternary sel=0 selects alt_desc = {0x44, 0x33, 0x22, 0x11}.
    s.set_u("sel", 0);
    assert_eq!(s.out_i("tern_desc_pack"), 0x4433_2211, "ternary sel=0 must keep [3:0] left-to-right");

    // 1D always_ff NBA after clock edge
    s.tick_posedge("clk");
    assert_eq!(s.out_i("ff_desc_pack"), 0x1122_3344, "always_ff NBA [0:3] -> [3:0] must copy left-to-right");

    // 1D child module ports (input, output, inout)
    assert_eq!(s.out_i("port_cin_elem3"), 0x11, "child input [3:0] element [3] must match parent [0:3] element [0]");
    assert_eq!(s.out_i("port_cin_elem0"), 0x44, "child input [3:0] element [0] must match parent [0:3] element [3]");
    assert_eq!(s.out_i("port_rt_pack"), 0x1122_3344, "child output [3:0] -> parent [0:3] must preserve order");
    assert_eq!(
        s.out_i("port_cio_elem3"),
        0x11,
        "child inout [3:0] element [3] must equate to parent [0:3] element [0]"
    );
    assert_eq!(
        s.out_i("port_cio_elem0"),
        0x44,
        "child inout [3:0] element [0] must equate to parent [0:3] element [3]"
    );

    // 2D mixed-direction: [0:1][3:0] <-> [1:0][0:3]
    // row0 = 0x11_22_33_44, row1 = 0xBB_CC_DD_EE (since 0x44^FF=0xBB, 0x33^FF=0xCC, 0x22^FF=0xDD, 0x11^FF=0xEE)
    let expect_2d: i128 = 0x1122_3344_BBCC_DDEE;
    assert_eq!(s.out_i("cont_2d_pack"), expect_2d, "2D continuous [0:1][3:0] -> [1:0][0:3] must copy left-to-right");
    assert_eq!(s.out_i("proc_2d_pack"), expect_2d, "2D procedural [0:1][3:0] -> [1:0][0:3] must copy left-to-right");
    assert_eq!(s.out_i("port_2d_rt_pack"), expect_2d, "2D child port round-trip must preserve left-to-right order");
    assert_eq!(s.out_i("port_2d_m_1_0"), 0x11, "2D child m_in[1][0] must match parent src2d[0][3]");
    assert_eq!(s.out_i("port_2d_m_0_3"), 0xEE, "2D child m_in[0][3] must match parent src2d[1][0]");
}

#[test]
fn for_loop_bit_and_part_select_writes_do_not_infer_false_latches() {
    let src = r#"
module loop_comb_and_latch #(parameter int W = 4) (
    input  logic [W-1:0] g,
    input  logic         en,
    input  logic [W-1:0] d,
    output logic [W-1:0] b_sens,
    output logic [W-1:0] b_star,
    output logic [W-1:0] b_comb,
    output logic [W-1:0] b_part,
    output logic [W-1:0] q_latch
);
    integer i;
    always @(g) begin
        for (i = 0; i < W; i = i + 1)
            b_sens[i] = ^(g >> i);
    end

    integer j;
    always @* begin
        for (j = 0; j < W; j = j + 1)
            b_star[j] = ^(g >> j);
    end

    always_comb begin
        for (int k = 0; k < W; k++)
            b_comb[k] = ^(g >> k);
    end

    integer p;
    always @(g) begin
        for (p = 0; p < 2; p = p + 1)
            b_part[p*2 +: 2] = g[p*2 +: 2];
    end

    // Genuine partial-assignment latch must still synthesize a latch State.
    always @(en or d) begin
        if (en) q_latch = d;
    end
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    let latch_names: Vec<&str> =
        nl.states.iter().filter(|s| s.latch_enable.is_some()).map(|s| s.name.as_str()).collect();
    assert_eq!(
        latch_names,
        vec!["loop_comb_and_latch.q_latch"],
        "only genuine partial latch q_latch should synthesize a latch state: {latch_names:?}"
    );

    let mut sim = NetlistSim::new(&nl);
    for g_val in 0i128..16 {
        let mut expected = 0i128;
        for bit in 0..4 {
            expected |= (((g_val >> bit).count_ones() & 1) as i128) << bit;
        }
        sim.set_u("g", g_val);
        sim.set_u("en", 1);
        sim.set_u("d", g_val ^ 0xF);
        assert_eq!(sim.out_i("b_sens"), expected, "b_sens for g={g_val:#x}");
        assert_eq!(sim.out_i("b_star"), expected, "b_star for g={g_val:#x}");
        assert_eq!(sim.out_i("b_comb"), expected, "b_comb for g={g_val:#x}");
        assert_eq!(sim.out_i("b_part"), g_val, "b_part for g={g_val:#x}");
    }
}

#[test]
fn untyped_patterns_in_compare_case_inside_and_unpacked_eq_simulate_exact() {
    let src = r#"
module pat_ops (
    input  logic [3:0][1:0] sig,
    input  logic [3:0]      a0, a1, b0, b1,
    input  logic            sel,
    output logic            eq_pa,
    output logic            eq_ua_arr,
    output logic            eq_ua_pat,
    output logic            neq_ua_pat,
    output logic            eq_us_pat,
    output logic            in_pa,
    output logic            in_ua,
    output logic [1:0]      case_hit,
    output logic [3:0]      idx_int,
    output logic [3:0]      nest_rep,
    output logic [15:0]     rec_pa3,
    output logic [7:0]      rec_ua2
);
    typedef struct packed { logic [3:0] hi; logic [3:0] lo; } p_pair_t;
    typedef struct { logic [3:0] x; logic [3:0] y; } u_pair_t;

    logic [3:0] arr_a [0:1];
    logic [3:0] arr_b [0:1];
    assign arr_a = '{a0, a1};
    assign arr_b = '{b0, b1};

    u_pair_t us;
    assign us = '{x: a0, y: a1};

    assign eq_pa      = (sig == '{2'd1, 2'd1, 2'd0, 2'd0});
    assign eq_ua_arr  = (arr_a == arr_b);
    assign eq_ua_pat  = (arr_a == '{4'hA, 4'h5});
    assign neq_ua_pat = (arr_a != '{4'hA, 4'h5});
    assign eq_us_pat  = (us == '{x: 4'hA, y: 4'h5});
    assign in_pa      = (sig inside { '{2'd1, 2'd1, 2'd0, 2'd0}, '{2'd3, 2'd2, 2'd1, 2'd0} });
    assign in_ua      = (arr_a inside { '{4'hA, 4'h5}, '{4'h1, 4'h2} });

    p_pair_t ps;
    assign ps = '{hi: a0, lo: a1};
    always_comb begin
        case (ps)
            '{4'hA, 4'h5}: case_hit = 2'd1;
            16'h0012:      case_hit = 2'd2;
            default:       case_hit = 2'd0;
        endcase
    end

    assign idx_int  = '{0: 1'b1, 2: 1'b1, default: 1'b0};
    assign nest_rep = sel ? '{2{2{1'b1}}} : '{2{2{1'b0}}};

    logic [1:0][1:0][3:0] pa3;
    assign pa3 = '{default: 4'h5};
    assign rec_pa3 = pa3;

    logic [3:0] mat [0:1][0:1];
    assign mat = '{default: 4'hC};
    assign rec_ua2 = {mat[0][0], mat[1][1]};
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    let mut sim = NetlistSim::new(&nl);

    // sig = {2'd1, 2'd1, 2'd0, 2'd0} = 8'b01_01_00_00 = 0x50
    sim.set_u("sig", 0x50);
    sim.set_u("a0", 0xA);
    sim.set_u("a1", 0x5);
    sim.set_u("b0", 0xA);
    sim.set_u("b1", 0x5);
    sim.set_u("sel", 1);

    assert_eq!(sim.out_i("eq_pa"), 1);
    assert_eq!(sim.out_i("eq_ua_arr"), 1);
    assert_eq!(sim.out_i("eq_ua_pat"), 1);
    assert_eq!(sim.out_i("neq_ua_pat"), 0);
    assert_eq!(sim.out_i("eq_us_pat"), 1);
    assert_eq!(sim.out_i("in_pa"), 1);
    assert_eq!(sim.out_i("in_ua"), 1);
    assert_eq!(sim.out_i("case_hit"), 1);
    assert_eq!(sim.out_i("idx_int"), 0b0101);
    assert_eq!(sim.out_i("nest_rep"), 0b1111);
    assert_eq!(sim.out_i("rec_pa3"), 0x5555);
    assert_eq!(sim.out_i("rec_ua2"), 0xCC);

    // Change inputs to test mismatches & alternate arms.
    sim.set_u("sig", 0xE4); // {2'd3, 2'd2, 2'd1, 2'd0}
    sim.set_u("a0", 0x1);
    sim.set_u("a1", 0x2);
    sim.set_u("sel", 0);
    assert_eq!(sim.out_i("eq_pa"), 0);
    assert_eq!(sim.out_i("eq_ua_arr"), 0);
    assert_eq!(sim.out_i("eq_ua_pat"), 0);
    assert_eq!(sim.out_i("neq_ua_pat"), 1);
    assert_eq!(sim.out_i("eq_us_pat"), 0);
    assert_eq!(sim.out_i("in_pa"), 1);
    assert_eq!(sim.out_i("in_ua"), 1);
    assert_eq!(sim.out_i("case_hit"), 2);
    assert_eq!(sim.out_i("nest_rep"), 0b0000);
}

#[test]
fn nested_packed_struct_and_array_defaults_and_four_state_cond_simulate_exact() {
    let src = r#"
module nested_def_sim (
    input  logic            cond,
    input  bit [7:0]        a2,
    input  logic [3:0]      s_hi, s_lo,
    input  logic [1:0][3:0] row_2x4,
    output logic [15:0]     big0, big1,
    output logic [15:0]     cube0, cube1,
    output logic [7:0]      cond_out
);
    typedef struct packed { logic [3:0] a; logic [3:0] b; } small_t;
    typedef struct packed { small_t hi; small_t lo; }       big_t;

    small_t small_v;
    assign small_v = '{a: s_hi, b: s_lo};

    big_t big_arr [0:1];
    assign big_arr = '{default: small_v};
    assign big0 = big_arr[0];
    assign big1 = big_arr[1];

    logic [1:0][1:0][3:0] cube [0:1];
    assign cube = '{default: row_2x4};
    assign cube0 = cube[0];
    assign cube1 = cube[1];

    assign cond_out = cond ? a2 : '{default: 1'b0};
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    let mut sim = NetlistSim::new(&nl);
    sim.set_u("cond", 1);
    sim.set_u("a2", 0xAB);
    sim.set_u("s_hi", 0xD);
    sim.set_u("s_lo", 0x4);
    sim.set_u("row_2x4", 0x7E);
    assert_eq!(sim.out_i("big0"), 0xD4D4, "big_t default small_v must populate both hi and lo fields");
    assert_eq!(sim.out_i("big1"), 0xD4D4);
    assert_eq!(sim.out_i("cube0"), 0x7E7E, "cube default row_2x4 must populate both [1:0] rows");
    assert_eq!(sim.out_i("cube1"), 0x7E7E);
    assert_eq!(sim.out_i("cond_out"), 0xAB);

    sim.set_u("cond", 0);
    assert_eq!(sim.out_i("cond_out"), 0x00);
}

#[test]
fn exhaustive_two_state_case_and_casez_dead_default_pruning_and_four_state_preservation() {
    // 1. 32-bit priority casez + 1-bit casez + signed `cw > dom_w` case + `case inside` wide ranges,
    //    all with `default: 'x`: in 2-state mode, ZERO Const nodes may contain X/Z bits!
    let mut arms_32 = String::new();
    for bit in (0..32).rev() {
        let mut pat = String::with_capacity(32);
        for b in (0..32).rev() {
            pat.push(if b > bit {
                '0'
            } else if b == bit {
                '1'
            } else {
                '?'
            });
        }
        arms_32.push_str(&format!("        32'b{pat}: pri32 = 6'd{bit};\n"));
    }
    arms_32.push_str("        32'b00000000000000000000000000000000: pri32 = 6'd32;\n");

    let src = format!(
        r#"
module exh_casez (
    input  logic        s1,
    input  logic [31:0] req32,
    input  logic [15:0] u16,
    input  logic signed [1:0] s2,
    output logic [7:0]  y1,
    output logic [5:0]  pri32,
    output logic [1:0]  rng_y,
    output logic [2:0]  s2_y
);
    always_comb begin
        casez (s1)
            1'd0:    y1 = 8'h12;
            1'd1:    y1 = 8'h34;
            default: y1 = {{8{{1'bx}}}};
        endcase
    end
    always_comb begin
        casez (req32)
{arms_32}        default: pri32 = 6'bxxxxxx;
        endcase
    end
    always_comb begin
        case (u16) inside
            [16'h0000 : 16'h7FFF]: rng_y = 2'd1;
            [16'h8000 : 16'hFFFF]: rng_y = 2'd2;
            default:               rng_y = 2'bxx;
        endcase
    end
    always_comb begin
        case (s2)
            -4'sd2:  s2_y = 3'd1;
            -4'sd1:  s2_y = 3'd2;
            4'sd0:   s2_y = 3'd3;
            4'sd1:   s2_y = 3'd4;
            default: s2_y = 3'bxxx;
        endcase
    end
endmodule
"#
    );
    let nl_2s = expect_lowered(lower_src(&src));
    let has_x_const = |nl: &sv_netlist::Netlist| {
        nl.values.iter().any(|v| matches!(&v.kind, sv_netlist::ValueKind::Const(c) if !c.known()))
    };
    assert!(!has_x_const(&nl_2s), "2-state exhaustive case/casez/case-inside must prune dead default 'x completely");
    let mut sim = NetlistSim::new(&nl_2s);
    sim.set_u("s1", 0);
    sim.set_u("req32", 0);
    sim.set_u("u16", 0x1234);
    sim.set_u("s2", 0b10); // -2
    assert_eq!(sim.out_i("y1"), 0x12);
    assert_eq!(sim.out_i("pri32"), 32);
    assert_eq!(sim.out_i("rng_y"), 1);
    assert_eq!(sim.out_i("s2_y"), 1);

    sim.set_u("s1", 1);
    sim.set_u("req32", 1i128 << 27);
    sim.set_u("u16", 0xABCD);
    sim.set_u("s2", 0b01); // +1
    assert_eq!(sim.out_i("y1"), 0x34);
    assert_eq!(sim.out_i("pri32"), 27);
    assert_eq!(sim.out_i("rng_y"), 2);
    assert_eq!(sim.out_i("s2_y"), 4);

    // 2. With `allow_four_state_ops = true`, `default:` MUST stay live so X/Z selectors hit `default:`!
    let cfg_4s = LowerConfig { allow_four_state_ops: true, ..LowerConfig::default() };
    let nl_4s = expect_lowered(lower_src_cfg(&src, &[], &cfg_4s));
    assert!(
        has_x_const(&nl_4s),
        "4-state mode (allow_four_state_ops=true) must keep default 'x live for X/Z selectors"
    );

    // 3. Non-exhaustive casez (missing one arm) MUST keep `default:` live even in 2-state mode!
    let non_src = r#"
module non_exh_casez (input logic [1:0] s, output logic [3:0] y);
    always_comb begin
        casez (s)
            2'b00:   y = 4'h1;
            2'b01:   y = 4'h2;
            2'b10:   y = 4'h3;
            default: y = 4'hF;
        endcase
    end
endmodule
"#;
    let nl_non = expect_lowered(lower_src(non_src));
    let mut nsim = NetlistSim::new(&nl_non);
    nsim.set_u("s", 0b11);
    assert_eq!(nsim.out_i("y"), 0xF, "non-exhaustive casez must reach default arm");
}

#[test]
fn untyped_assign_pattern_instance_array_port_and_expr_contexts_simulate_exact() {
    let src = r#"
module child_p (input logic [3:0] p, output logic [3:0] q);
    assign q = p ^ 4'h5;
endmodule
module top_pat_arr (
    input  logic       c1, c2,
    input  logic [3:0] a,
    output logic [3:0] q0, q1,
    output logic [3:0] chain_y,
    output logic       cmp_y,
    output logic [3:0] cast_y
);
    logic [3:0] qs [0:1];
    child_p u_arr [0:1] (.p(c1 ? '{default: 1'b0} : '{default: 1'b1}), .q(qs));
    assign q0 = qs[0];
    assign q1 = qs[1];
    assign chain_y = c1 ? (c2 ? a : '{default: 1'b0}) : '{default: 1'b0};
    assign cmp_y   = '{default: 1'b0} == (c1 ? a : '{default: 1'b0});
    assign cast_y  = 4'(c1 ? '{default: 1'b0} : '{default: 1'b1});
endmodule
"#;
    let nl = expect_lowered(lower_src(src));
    let mut sim = NetlistSim::new(&nl);
    sim.set_u("c1", 1);
    sim.set_u("c2", 1);
    sim.set_u("a", 0xA);
    assert_eq!(sim.out_i("q0"), 0x5);
    assert_eq!(sim.out_i("q1"), 0x5);
    assert_eq!(sim.out_i("chain_y"), 0xA);
    assert_eq!(sim.out_i("cmp_y"), 0);
    assert_eq!(sim.out_i("cast_y"), 0x0);

    sim.set_u("c1", 0);
    assert_eq!(sim.out_i("q0"), 0xA);
    assert_eq!(sim.out_i("q1"), 0xA);
    assert_eq!(sim.out_i("chain_y"), 0x0);
    assert_eq!(sim.out_i("cmp_y"), 1);
    assert_eq!(sim.out_i("cast_y"), 0xF);
}
