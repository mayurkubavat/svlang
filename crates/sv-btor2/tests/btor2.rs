//! The Btor2 text: well formed, and the modelling choices in the crate docs
//! show up as the lines they promise.

use std::collections::HashSet;

use sv_btor2::{write, Clock, Fail, Options, Reset};
use sv_netlist::{lower_trees, LowerConfig, Netlist};

fn netlist(src: &str) -> Netlist {
    let tree = sv_syntax::parse_source(src, "t.sv", Default::default());
    lower_trees(&[tree], &[], &[], &LowerConfig::default()).unwrap_netlist()
}

/// Every line is `<id> <op> ...` with ids that go up, every sort or node a line
/// refers to was defined above it, and an `init` value comes before its state.
fn well_formed(btor: &str) {
    let mut seen: HashSet<u64> = HashSet::new();
    let mut last = 0;
    for line in btor.lines().filter(|l| !l.is_empty() && !l.starts_with(';')) {
        let w: Vec<&str> = line.split_whitespace().collect();
        let id: u64 = w[0].parse().unwrap_or_else(|_| panic!("no id: {line}"));
        assert!(id > last, "ids must go up: {line}");
        last = id;
        // Which of the words after the op are references.
        let refs: &[usize] = match w[1] {
            "sort" if w[2] == "array" => &[3, 4],
            "sort" => &[],
            "const" | "constd" | "consth" | "input" | "state" | "zero" | "one" | "ones" => &[2],
            "bad" | "constraint" | "output" | "fair" | "justice" => &[2],
            "slice" | "uext" | "sext" => &[2, 3],
            _ => &[2, 3, 4, 5],
        };
        // The reference parser (btor2tools) wants an initial value defined before its state.
        if w[1] == "init" {
            let (state, value): (u64, u64) = (w[3].parse().unwrap(), w[4].parse().unwrap());
            assert!(value < state, "initial value {value} must be defined before state {state}: {line}");
        }
        for &i in refs {
            let Some(word) = w.get(i) else { continue };
            let Ok(n) = word.trim_start_matches('-').parse::<u64>() else { continue };
            assert!(seen.contains(&n), "{n} used before it is defined: {line}");
        }
        seen.insert(id);
    }
    assert!(last > 0, "empty model");
}

fn ok(src: &str) -> String {
    let m = write(&netlist(src), &Options::default()).unwrap();
    well_formed(&m.btor2);
    m.btor2
}

fn lines<'a>(btor: &'a str, op: &str) -> Vec<&'a str> {
    btor.lines().filter(|l| l.split_whitespace().nth(1) == Some(op)).collect()
}

#[test]
fn counter_with_async_reset_and_labelled_assert() {
    let b = ok("module cnt(input logic clk, rst_n, output logic [3:0] q);\n\
           always_ff @(posedge clk or negedge rst_n) if (!rst_n) q <= 4'd0; else q <= q + 4'd1;\n\
           always @(posedge clk) p_le: assert (q <= 4'd15);\n\
         endmodule\n");
    assert_eq!(lines(&b, "state").len(), 1);
    assert!(lines(&b, "bad").iter().any(|l| l.ends_with(" cnt.p_le")), "{b}");
    // The reset acts synchronously: the next state picks the reset value.
    assert!(!lines(&b, "ite").is_empty());
}

#[test]
fn anyconst_is_held_and_x_is_free() {
    let b = ok("module fr(input logic clk, input logic [1:0] s);\n\
           (* anyconst *) wire [3:0] k;\n\
           logic [3:0] y;\n\
           always_comb case (s) 2'd0: y = k; default: y = 'x; endcase\n\
           always @(posedge clk) assert (y == k);\n\
         endmodule\n");
    // `k` is a state whose next value is itself.
    let st = lines(&b, "state").into_iter().find(|l| l.ends_with(" fr.k")).expect("k state");
    let id = st.split_whitespace().next().unwrap();
    assert!(lines(&b, "next").iter().any(|l| {
        let w: Vec<_> = l.split_whitespace().collect();
        w[3] == id && w[4] == id
    }));
    // The X default is a free input, not 0.
    assert!(lines(&b, "input").iter().any(|l| l.contains("svlang_x_")));
}

#[test]
fn name_prefix_is_used_for_invented_names() {
    let nl = netlist(
        "module fr(input logic clk, input logic s, output logic [3:0] y);\n\
           always_comb if (s) y = 4'd1; else y = 'x;\n\
           always @(posedge clk) assert (y != 4'd2);\n\
         endmodule\n",
    );
    let mut o = Options::default();
    o.name_prefix = "mytool".into();
    let b = write(&nl, &o).unwrap().btor2;
    assert!(lines(&b, "input").iter().any(|l| l.contains("mytool_x_")), "{b}");
}

#[test]
fn x_is_zero_lowers_literal_and_oob_x_to_zero() {
    let nl = netlist(
        "module xz(\n\
           input logic clk, s,\n\
           input logic [1:0] idx,\n\
           input logic [2:0][3:0] tbl,\n\
           output logic [3:0] y,\n\
           output logic [3:0] e\n\
         );\n\
           assign y = s ? 4'b10x1 : 4'b01z0;\n\
           assign e = tbl[idx];\n\
           always @(posedge clk) assert (y != 4'd0 || e != 4'd0);\n\
         endmodule\n",
    );
    // Default keeps X/Z constant bits and out-of-range table reads as free inputs.
    let free = write(&nl, &Options::default()).unwrap().btor2;
    assert!(
        lines(&free, "input").iter().filter(|l| l.contains("svlang_x_")).count() >= 2,
        "expected free X inputs by default:\n{free}"
    );

    // `x_is_zero` turns every X/Z constant bit (literal and out-of-range read) into 0.
    let mut o = Options::default();
    o.x_is_zero = true;
    let zero = write(&nl, &o).unwrap().btor2;
    assert!(
        !lines(&zero, "input").iter().any(|l| l.contains("svlang_x_")),
        "expected no free X inputs when x_is_zero=true:\n{zero}"
    );
    assert!(lines(&zero, "const").iter().any(|l| l.ends_with(" 1001")), "expected 4'b10x1 -> 4'b1001:\n{zero}");
    assert!(lines(&zero, "const").iter().any(|l| l.ends_with(" 0100")), "expected 4'b01z0 -> 4'b0100:\n{zero}");
}

#[test]
fn two_clocks_are_rejected() {
    let e = write(
        &netlist(
            "module two(input logic a, b, d, output logic p, q);\n\
               always_ff @(posedge a) p <= d;\n\
               always_ff @(posedge b) q <= d;\n\
             endmodule\n",
        ),
        &Options::default(),
    )
    .unwrap_err();
    assert!(e.to_string().contains("more than one clock"), "{e}");
}

#[test]
fn concurrent_assertions_are_noted_not_written() {
    let nl = netlist(
        "module ca(input logic clk, a, b);\n\
           assert property (@(posedge clk) a |-> b);\n\
         endmodule\n",
    );
    let m = write(&nl, &Options::default()).unwrap();
    assert!(lines(&m.btor2, "bad").is_empty());
    assert!(m.notes.iter().any(|n| n.contains("concurrent")), "{:?}", m.notes);
}

#[test]
fn trace_section_names_combinational_nets() {
    let nl = netlist(
        "module tr(input logic clk, input logic [3:0] a, output logic [3:0] q);\n\
           logic [3:0] n;\n\
           assign n = a + 4'd1;\n\
           always_ff @(posedge clk) q <= n;\n\
         endmodule\n",
    );
    let mut o = Options::default();
    assert!(!write(&nl, &o).unwrap().btor2.contains("trace-outputs"));
    o.trace_outputs = true;
    let b = write(&nl, &o).unwrap().btor2;
    well_formed(&b);
    let (model, section) = b.split_once("; trace-outputs\n").expect("marker");
    assert!(lines(model, "output").is_empty());
    assert!(section.lines().any(|x| x.ends_with(" tr.n")), "{section}");
}

#[test]
fn concurrent_assumption_is_an_error() {
    let nl = netlist(
        "module cs(input logic clk, a, b);\n\
           assume property (@(posedge clk) a |-> b);\n\
         endmodule\n",
    );
    let e = write(&nl, &Options::default()).unwrap_err();
    assert!(matches!(e, Fail::Unsupported(_)) && e.to_string().contains("assumptions"), "{e}");
}

fn compiled(src: &str, skip_cycles: u32) -> Netlist {
    let mut nl = netlist(src);
    let mut opts = sv_netlist::PropertyOptions::default();
    opts.skip_cycles = skip_cycles;
    for (i, o) in nl.compile_properties(&opts).iter().enumerate() {
        assert!(matches!(o, sv_netlist::PropertyOutcome::Compiled { .. }), "property {i}: {o:?}");
    }
    nl
}

#[test]
fn compiled_properties_are_bad_lines_and_constraints() {
    let nl = compiled(
        "module cp(input logic clk, rst, a, b, c);\n\
           default clocking @(posedge clk); endclocking\n\
           a_next: assert property (disable iff (rst) a |=> b);\n\
           assert property (a ##2 b |-> c);\n\
           m_in: assume property (c |-> a);\n\
           c_seq: cover property (a ##1 b);\n\
         endmodule\n",
        1,
    );
    let m = write(&nl, &Options::default()).unwrap();
    well_formed(&m.btor2);
    let bads = lines(&m.btor2, "bad");
    assert_eq!(bads.len(), 2, "{bads:?}");
    assert!(bads[0].ends_with(" cp.a_next"), "{bads:?}");
    assert!(bads[1].ends_with(" cp._assert_1"), "{bads:?}");
    // The assumption's line carries its name, as a target's does.
    let cons = lines(&m.btor2, "constraint");
    assert_eq!(cons.len(), 1);
    assert!(cons[0].ends_with(" cp.m_in"), "{cons:?}");
    assert!(m.notes.iter().any(|n| n.contains("1 cover(s)")), "{:?}", m.notes);
    assert!(!m.notes.iter().any(|n| n.contains("concurrent")), "{:?}", m.notes);

    let mut with_covers = Options::default();
    with_covers.covers = true;
    let m = write(&nl, &with_covers).unwrap();
    well_formed(&m.btor2);
    let bads = lines(&m.btor2, "bad");
    assert_eq!(bads.len(), 3, "{bads:?}");
    assert!(bads[2].ends_with(" cp.c_seq"), "{bads:?}");
}

#[test]
fn a_property_outside_the_subset_is_left_out_and_named() {
    let mut nl = netlist(
        "module un(input logic clk, a, b);\n\
           a_unsup: assert property (@(posedge clk) ((a [*1:$]) intersect (b [*1:$])) |-> b);\n\
           a_ok: assert property (@(posedge clk) a |-> b);\n\
           a_win: assert property (@(posedge clk) a |-> ##[1:3] b);\n\
           a_goto: assert property (@(posedge clk) a |-> b [->1] ##1 a);\n\
           a_iff: assert property (@(posedge clk iff a) b);\n\
         endmodule\n",
    );
    let out = nl.compile_properties(&Default::default());
    assert!(matches!(&out[0], sv_netlist::PropertyOutcome::Unsupported(w) if w.contains("intersect")), "{out:?}");
    assert!(matches!(out[1], sv_netlist::PropertyOutcome::Compiled { .. }), "{out:?}");
    assert!(matches!(out[2], sv_netlist::PropertyOutcome::Compiled { .. }), "{out:?}");
    assert!(matches!(out[3], sv_netlist::PropertyOutcome::Compiled { .. }), "{out:?}");
    assert!(matches!(out[4], sv_netlist::PropertyOutcome::Compiled { .. }), "{out:?}");
    let m = write(&nl, &Options::default()).unwrap();
    well_formed(&m.btor2);
    let bads = lines(&m.btor2, "bad");
    assert_eq!(bads.len(), 4, "{bads:?}");
    assert!(
        bads.iter().any(|l| l.ends_with(" un.a_ok"))
            && bads.iter().any(|l| l.ends_with(" un.a_win"))
            && bads.iter().any(|l| l.ends_with(" un.a_goto"))
            && bads.iter().any(|l| l.ends_with(" un.a_iff")),
        "{bads:?}"
    );
    assert!(m.notes.iter().any(|n| n.starts_with("1 concurrent")), "{:?}", m.notes);
}

const BOTH: &str = "module be(input logic clk, rst, d, output logic p, n);\n\
       always_ff @(posedge clk) if (rst) p <= 1'b0; else p <= d;\n\
       always_ff @(negedge clk) n <= p;\n\
       always @(posedge clk) a_pos: assert (rst || p == $past(d));\n\
     endmodule\n";

#[test]
fn both_edges_are_rejected_unless_asked_for() {
    let nl = netlist(BOTH);
    let e = write(&nl, &Options::default()).unwrap_err();
    assert!(e.to_string().contains("different edges"), "{e}");

    let mut opts = Options::default();
    opts.both_edges = true;
    let m = write(&nl, &opts).unwrap();
    well_formed(&m.btor2);
    assert_eq!(m.steps_per_cycle, 2);
    assert!(m.notes.iter().any(|n| n.contains("half a clock cycle")), "{:?}", m.notes);
    // The clock level is a state that starts at 0, and the clock input is held to it.
    let phase = lines(&m.btor2, "state").into_iter().find(|l| l.ends_with(" svlang_clock_phase")).expect("phase state");
    let id = phase.split_whitespace().next().unwrap();
    assert!(lines(&m.btor2, "init").iter().any(|l| l.split_whitespace().nth(3) == Some(id)), "{}", m.btor2);
    assert_eq!(lines(&m.btor2, "constraint").len(), 1, "{}", m.btor2);
}

#[test]
fn one_edge_is_written_the_same_with_both_edges_on() {
    let nl = netlist("module oe(input logic clk, d, output logic q);\n always_ff @(negedge clk) q <= d;\nendmodule\n");
    let mut opts = Options::default();
    let plain = write(&nl, &opts).unwrap();
    opts.both_edges = true;
    let m = write(&nl, &opts).unwrap();
    assert_eq!(m.btor2, plain.btor2);
    assert_eq!(m.steps_per_cycle, 1);
}

#[test]
fn both_edges_need_the_clock_to_be_an_input() {
    let nl = netlist(
        "module gc(input logic clk, en, d, output logic p, n);\n\
           logic g;\n\
           assign g = clk & en;\n\
           always_ff @(posedge g) p <= d;\n\
           always_ff @(negedge g) n <= p;\n\
         endmodule\n",
    );
    let mut opts = Options::default();
    opts.both_edges = true;
    let e = write(&nl, &opts).unwrap_err();
    assert!(e.to_string().contains("not a top-level input"), "{e}");
}

#[test]
fn a_latch_is_its_data_over_a_held_state() {
    let m = write(
        &netlist("module lat(input logic en, d, output logic q);\n always_latch if (en) q <= d;\nendmodule\n"),
        &Options::default(),
    )
    .unwrap();
    well_formed(&m.btor2);
    let held: Vec<&str> = lines(&m.btor2, "state");
    assert_eq!(held.len(), 1, "{}", m.btor2);
    assert!(held[0].ends_with(" lat.q"), "{}", m.btor2);
    // The value is a mux of the data and the held state, and the held state follows it.
    let id = held[0].split_whitespace().next().unwrap();
    let ite = lines(&m.btor2, "ite");
    assert!(ite.iter().any(|l| l.split_whitespace().last() == Some(id)), "{}", m.btor2);
    assert_eq!(lines(&m.btor2, "next").len(), 1);
}

#[test]
fn latch_loops_are_rejected() {
    let own =
        netlist("module l1(input logic en, output logic [3:0] q);\n always_latch if (en) q <= q + 4'd1;\nendmodule\n");
    let e = write(&own, &Options::default()).unwrap_err();
    assert!(e.to_string().contains("depends on itself"), "{e}");
    let pair = netlist(
        "module l2(input logic a, b, d, output logic p, q);\n\
           always_latch if (a) p <= d ^ q;\n\
           always_latch if (b) q <= p;\n\
         endmodule\n",
    );
    let e = write(&pair, &Options::default()).unwrap_err();
    assert!(e.to_string().contains("depends on itself"), "{e}");
    // One latch feeding another is fine.
    let chain = netlist(
        "module l3(input logic a, b, d, output logic p, q);\n\
           always_latch if (a) p <= d;\n\
           always_latch if (b) q <= p;\n\
         endmodule\n",
    );
    well_formed(&write(&chain, &Options::default()).unwrap().btor2);
}

const TWO: &str = "module two(input logic a, b, d, output logic p, q);\n\
       always_ff @(posedge a) p <= d;\n\
       always_ff @(posedge b) q <= p;\n\
     endmodule\n";

#[test]
fn several_clocks_need_a_wave_each() {
    let nl = netlist(TWO);
    let mut opts = Options::default();
    opts.clocks = vec![Clock { input: "a".into(), half_period: 1, phase: 0 }];
    let e = write(&nl, &opts).unwrap_err();
    assert!(e.to_string().contains("b (the clock of two.q) is not a declared clock"), "{e}");

    opts.clocks.push(Clock { input: "b".into(), half_period: 2, phase: 1 });
    let m = write(&nl, &opts).unwrap();
    well_formed(&m.btor2);
    assert_eq!(m.steps_per_cycle, 2);
    assert!(m.notes.iter().any(|n| n.contains("2 clocks")), "{:?}", m.notes);
    // One tick counter, and each clock input held to its wave.
    assert_eq!(lines(&m.btor2, "state").iter().filter(|l| l.ends_with(" svlang_clock_phase")).count(), 1);
    assert_eq!(lines(&m.btor2, "constraint").len(), 2, "{}", m.btor2);

    opts.clocks[1].half_period = 0;
    assert!(write(&nl, &opts).unwrap_err().to_string().contains("half period of 0"));
}

const DIVIDED: &str = "module dv(input logic clk, d, output logic q);\n\
       logic half;\n\
       always_ff @(posedge clk) half <= ~half;\n\
       always_ff @(posedge half) q <= d;\n\
     endmodule\n";

#[test]
fn a_clock_computed_in_the_design_needs_a_declared_clock() {
    let nl = netlist(DIVIDED);
    // With no clock declared there is nothing to derive it from.
    let e = write(&nl, &Options::default()).unwrap_err();
    assert!(e.to_string().contains("more than one clock"), "{e}");

    let mut opts = Options::default();
    opts.clocks = vec![Clock { input: "clk".into(), half_period: 1, phase: 0 }];
    let m = write(&nl, &opts).unwrap();
    well_formed(&m.btor2);
    assert_eq!(m.steps_per_cycle, 2);
    assert!(m.notes.iter().any(|n| n.contains("1 register(s) are on clocks computed in the design")), "{:?}", m.notes);
    // The register's value is a choice between its data and its value of the step before,
    // by whether its clock rose since then: three states, preserving the real RTL name `dv.q`.
    for name in ["dv.q", "svlang_clkdata_0", "svlang_clk_0"] {
        assert!(lines(&m.btor2, "state").iter().any(|l| l.ends_with(&format!(" {name}"))), "{name}");
    }
    assert!(!lines(&m.btor2, "state").iter().any(|l| l.ends_with(" svlang_reg_0")), "{}", m.btor2);
}

#[test]
fn gated_clocks_plain_and_through_a_latch() {
    let mut opts = Options::default();
    opts.clocks = vec![Clock { input: "clk".into(), half_period: 1, phase: 0 }];
    let plain = netlist(
        "module gc(input logic clk, en, d, output logic p, q);\n\
           logic g;\n\
           assign g = clk & en;\n\
           always_ff @(posedge clk) p <= d;\n\
           always_ff @(posedge g) q <= p;\n\
         endmodule\n",
    );
    well_formed(&write(&plain, &opts).unwrap().btor2);
    let cell = netlist(
        "module icg(input logic clk, en, d, output logic p, q);\n\
           logic en_l, g;\n\
           always_latch if (!clk) en_l <= en;\n\
           assign g = clk & en_l;\n\
           always_ff @(posedge clk) p <= d;\n\
           always_ff @(posedge g) q <= p;\n\
         endmodule\n",
    );
    well_formed(&write(&cell, &opts).unwrap().btor2);
}

#[test]
fn computed_clocks_have_limits() {
    let mut opts = Options::default();
    opts.clocks = vec![Clock { input: "clk".into(), half_period: 1, phase: 0 }];
    // A clock that feeds itself.
    let own = netlist(
        "module oc(input logic clk, d, output logic p, q);\n\
           always_ff @(posedge clk) p <= d;\n\
           always_ff @(posedge q) q <= ~q;\n\
         endmodule\n",
    );
    let e = write(&own, &opts).unwrap_err();
    assert!(e.to_string().contains("computed from its own value"), "{e}");
    // A memory written on a computed clock.
    // (Kept as an array: a small memory would become registers.)
    let kept = sv_netlist::LowerConfig { blast_memories_up_to: None, ..Default::default() };
    let tree = sv_syntax::parse_source(
        "module mw(input logic clk, en, input logic [1:0] a, input logic d, output logic q);\n\
           logic g;\n\
           logic mem [0:3];\n\
           assign g = clk & en;\n\
           always_ff @(posedge clk) q <= mem[a];\n\
           always_ff @(posedge g) mem[a] <= d;\n\
         endmodule\n",
        "t.sv",
        Default::default(),
    );
    let nl = lower_trees(&[tree], &[], &[], &kept).unwrap_netlist();
    let e = write(&nl, &opts).unwrap_err();
    assert!(e.to_string().contains("memory writes are not"), "{e}");
}

#[test]
fn declared_clocks_do_not_change_a_one_edge_design() {
    let nl = netlist("module oc(input logic clk, d, output logic q);\n always_ff @(posedge clk) q <= d;\nendmodule\n");
    let mut opts = Options::default();
    let plain = write(&nl, &opts).unwrap();
    opts.clocks = vec![Clock { input: "clk".into(), half_period: 3, phase: 2 }];
    let m = write(&nl, &opts).unwrap();
    assert_eq!(m.btor2, plain.btor2);
    assert_eq!(m.steps_per_cycle, 1);
}

#[test]
fn assertions_and_history_on_a_computed_clock() {
    let mut opts = Options::default();
    opts.clocks = vec![Clock { input: "clk".into(), half_period: 1, phase: 0 }];
    let nl = netlist(
        "module ac(input logic clk, en, d, output logic p, q);\n\
           logic g;\n\
           assign g = clk & en;\n\
           always_ff @(posedge clk) p <= d;\n\
           always_ff @(posedge g) q <= p;\n\
           always @(posedge g) a_g: assert (q == $past(p));\n\
           always @(posedge g) m_g: assume (!$rose(d));\n\
         endmodule\n",
    );
    let m = write(&nl, &opts).unwrap();
    well_formed(&m.btor2);
    assert!(lines(&m.btor2, "bad").iter().any(|l| l.ends_with(" ac.a_g")), "{}", m.btor2);
    // The clock input's wave, and the assumption on the computed clock, each named.
    let cons = lines(&m.btor2, "constraint");
    assert_eq!(cons.len(), 2, "{}", m.btor2);
    assert!(cons.iter().any(|l| l.ends_with(" svlang_clock")), "{cons:?}");
    assert!(cons.iter().any(|l| l.ends_with(" ac.m_g")), "{cons:?}");
    // What the edge sampled is kept from the step before.
    assert!(lines(&m.btor2, "state").iter().any(|l| l.contains(" svlang_was_")), "{}", m.btor2);
}

#[test]
fn unlabelled_multi_instance_and_loop_immediate_checks_have_unique_symbols() {
    let mut nl = netlist(
        "module sub(input logic clk, en, a, b);\n\
           always @(posedge clk) begin\n\
             assert (a || b);\n\
             assume (a);\n\
             if (en) a_chk: assert (b);\n\
           end\n\
         endmodule\n\
         module top(input logic clk, en, input logic [1:0] x);\n\
           sub u0(.clk(clk), .en(en), .a(x[0]), .b(x[1]));\n\
           sub u1(.clk(clk), .en(en), .a(x[1]), .b(x[0]));\n\
           always_comb for (int i = 0; i < 2; i++) a_loop: assert (x[i] == x[i]);\n\
         endmodule\n",
    );
    let mut popts = sv_netlist::PropertyOptions::default();
    popts.precondition_covers = true;
    nl.compile_properties(&popts);

    let mut bopts = Options::default();
    bopts.covers = true;
    let m = write(&nl, &bopts).unwrap();
    well_formed(&m.btor2);

    let bad_syms: Vec<&str> =
        lines(&m.btor2, "bad").into_iter().map(|l| l.split_whitespace().nth(3).expect("named bad")).collect();
    let unique_bads: HashSet<&str> = bad_syms.iter().copied().collect();
    assert_eq!(bad_syms.len(), unique_bads.len(), "duplicate bad symbols: {bad_syms:?}");
    for expected in [
        "top.u0._assert_1",
        "top.u0.a_chk",
        "top.u1._assert_2",
        "top.u1.a_chk",
        "top.a_loop",
        "top.a_loop_2",
        "top.u0.a_chk:precondition",
        "top.u1.a_chk:precondition",
    ] {
        assert!(unique_bads.contains(expected), "missing {expected} in {bad_syms:?}");
    }

    let con_syms: Vec<&str> = lines(&m.btor2, "constraint")
        .into_iter()
        .map(|l| l.split_whitespace().nth(3).expect("named constraint"))
        .collect();
    assert_eq!(con_syms, vec!["top.u0._assume_1", "top.u1._assume_2"]);
}

#[test]
fn a_reset_is_held_for_the_first_steps() {
    let nl = netlist(
        "module rs(input logic clk, rst_n, d, output logic q);\n\
           always_ff @(posedge clk) q <= rst_n ? d : 1'b0;\n\
           logic in_reset;\n\
           assign in_reset = !rst_n;\n\
         endmodule\n",
    );
    let value = nl.traces.iter().find(|t| t.name == "rs.in_reset").expect("the reset condition").value;
    let mut opts = Options::default();
    opts.reset = Some(Reset { value, steps: 3 });
    let m = write(&nl, &opts).unwrap();
    well_formed(&m.btor2);
    // A step counter that stops at 3, and one constraint choosing reset on or off by it.
    assert!(lines(&m.btor2, "state").iter().any(|l| l.ends_with(" svlang_step")), "{}", m.btor2);
    let cons = lines(&m.btor2, "constraint");
    assert_eq!(cons.len(), 1, "{}", m.btor2);
    assert!(cons[0].ends_with(" svlang_reset"), "{cons:?}");
    // No steps: the reset is simply off.
    opts.reset = Some(Reset { value, steps: 0 });
    let m = write(&nl, &opts).unwrap();
    assert_eq!(lines(&m.btor2, "constraint").len(), 1);
    assert!(!lines(&m.btor2, "state").iter().any(|l| l.ends_with(" svlang_step")));
}

#[test]
fn inout_ports_and_tristate_buses_emit_well_formed_btor2() {
    let mut nl = netlist(
        "module io_xcvr(\n\
           input  logic       clk,\n\
           inout  wire  [3:0] pad,\n\
           input  logic       oe,\n\
           input  logic [3:0] tx,\n\
           output logic [3:0] rx,\n\
           input  logic       oe_a,\n\
           input  logic       oe_b,\n\
           input  logic [3:0] da,\n\
           input  logic [3:0] db,\n\
           output logic [3:0] ibus_y\n\
         );\n\
           assign pad = oe ? tx : 4'bz;\n\
           always_ff @(posedge clk) rx <= pad;\n\
           wire [3:0] ibus;\n\
           assign ibus = oe_a ? da : 4'bz;\n\
           assign ibus = oe_b ? db : 4'bz;\n\
           assign ibus_y = ibus;\n\
         endmodule\n",
    );
    nl.add_tristate_checks(true, true, 1);
    let mut opts = Options::default();
    opts.trace_outputs = true;
    let m = write(&nl, &opts).unwrap();
    well_formed(&m.btor2);
    let in_syms: Vec<&str> = lines(&m.btor2, "input").into_iter().filter_map(|l| l.split_whitespace().nth(3)).collect();
    assert!(in_syms.contains(&"io_xcvr.pad$in"), "{in_syms:?}");
    let out_syms: Vec<&str> =
        lines(&m.btor2, "output").into_iter().filter_map(|l| l.split_whitespace().nth(3)).collect();
    assert!(out_syms.contains(&"io_xcvr.pad$oe"), "{out_syms:?}");
    assert!(out_syms.contains(&"io_xcvr.pad$out"), "{out_syms:?}");
    let bad_syms: Vec<&str> = lines(&m.btor2, "bad").into_iter().filter_map(|l| l.split_whitespace().nth(3)).collect();
    assert!(bad_syms.contains(&"io_xcvr.ibus._tri_contention"), "{bad_syms:?}");
    assert!(bad_syms.contains(&"io_xcvr.ibus._tri_floating"), "{bad_syms:?}");
}

/// Minimal 64-bit Btor2 transition-system simulator for semantic test verification.
struct BtorSim {
    lines: Vec<(u64, String, Vec<String>)>,
    sort_w: std::collections::HashMap<u64, u32>,
    state_vals: std::collections::HashMap<u64, u64>,
    state_w: std::collections::HashMap<u64, u32>,
    vals: std::collections::HashMap<u64, u64>,
    outputs: std::collections::HashMap<String, u64>,
    states_by_name: std::collections::HashMap<String, u64>,
    next_map: Vec<(u64, u64)>,
}

impl BtorSim {
    fn new(btor: &str) -> Self {
        let mut lines = Vec::new();
        let mut sort_w = std::collections::HashMap::new();
        let mut state_vals = std::collections::HashMap::new();
        let mut state_w = std::collections::HashMap::new();
        let mut outputs = std::collections::HashMap::new();
        let mut states_by_name = std::collections::HashMap::new();
        let mut next_map = Vec::new();
        let mut consts = std::collections::HashMap::new();
        for raw in btor.lines().filter(|l| !l.is_empty() && !l.starts_with(';')) {
            let w: Vec<String> = raw.split_whitespace().map(str::to_string).collect();
            let id: u64 = w[0].parse().unwrap();
            let op = w[1].clone();
            let args = w[2..].to_vec();
            match op.as_str() {
                "sort" if args[0] == "bitvec" => {
                    sort_w.insert(id, args[1].parse().unwrap());
                }
                "const" => {
                    consts.insert(id, u64::from_str_radix(&args[1], 2).unwrap());
                }
                "state" => {
                    let sw = sort_w[&args[0].parse::<u64>().unwrap()];
                    state_w.insert(id, sw);
                    state_vals.insert(id, 0);
                    if let Some(name) = args.get(1) {
                        states_by_name.insert(name.clone(), id);
                    }
                }
                "init" => {
                    let sid: u64 = args[1].parse().unwrap();
                    let vid: u64 = args[2].parse().unwrap();
                    state_vals.insert(sid, consts[&vid]);
                }
                "next" => {
                    next_map.push((args[1].parse().unwrap(), args[2].parse().unwrap()));
                }
                "output" => {
                    if let Some(name) = args.get(1) {
                        outputs.insert(name.clone(), args[0].parse().unwrap());
                    }
                }
                _ => {}
            }
            lines.push((id, op, args));
        }
        Self { lines, sort_w, state_vals, state_w, vals: Default::default(), outputs, states_by_name, next_map }
    }

    fn mask(w: u32) -> u64 {
        if w >= 64 {
            u64::MAX
        } else {
            (1u64 << w) - 1
        }
    }

    fn eval(&mut self, inputs: &[(&str, u64)]) {
        self.vals.clear();
        let in_map: std::collections::HashMap<&str, u64> = inputs.iter().copied().collect();
        for (id, op, args) in &self.lines {
            let sid_w = |idx: usize| self.sort_w[&args[idx].parse::<u64>().unwrap()];
            let v = |idx: usize, vals: &std::collections::HashMap<u64, u64>| vals[&args[idx].parse::<u64>().unwrap()];
            let out = match op.as_str() {
                "sort" | "init" | "next" | "bad" | "constraint" | "output" => continue,
                "const" => u64::from_str_radix(&args[1], 2).unwrap(),
                "input" => {
                    let w = sid_w(0);
                    let name = args.get(1).map(String::as_str).unwrap_or("");
                    in_map.get(name).copied().unwrap_or(0) & Self::mask(w)
                }
                "state" => self.state_vals[id],
                "not" => (!v(1, &self.vals)) & Self::mask(sid_w(0)),
                "and" => (v(1, &self.vals) & v(2, &self.vals)) & Self::mask(sid_w(0)),
                "or" => (v(1, &self.vals) | v(2, &self.vals)) & Self::mask(sid_w(0)),
                "xor" => (v(1, &self.vals) ^ v(2, &self.vals)) & Self::mask(sid_w(0)),
                "add" => v(1, &self.vals).wrapping_add(v(2, &self.vals)) & Self::mask(sid_w(0)),
                "sub" => v(1, &self.vals).wrapping_sub(v(2, &self.vals)) & Self::mask(sid_w(0)),
                "urem" => v(1, &self.vals) % v(2, &self.vals),
                "eq" => u64::from(v(1, &self.vals) == v(2, &self.vals)),
                "neq" => u64::from(v(1, &self.vals) != v(2, &self.vals)),
                "ugte" => u64::from(v(1, &self.vals) >= v(2, &self.vals)),
                "ugt" => u64::from(v(1, &self.vals) > v(2, &self.vals)),
                "ulte" => u64::from(v(1, &self.vals) <= v(2, &self.vals)),
                "ult" => u64::from(v(1, &self.vals) < v(2, &self.vals)),
                "uext" => v(1, &self.vals) & Self::mask(sid_w(0)),
                "slice" => {
                    let hi: u32 = args[2].parse().unwrap();
                    let lo: u32 = args[3].parse().unwrap();
                    (v(1, &self.vals) >> lo) & Self::mask(hi - lo + 1)
                }
                "ite" => {
                    if v(1, &self.vals) != 0 {
                        v(2, &self.vals)
                    } else {
                        v(3, &self.vals)
                    }
                }
                "redor" => u64::from(v(1, &self.vals) != 0),
                "redxor" => u64::from(v(1, &self.vals).count_ones() & 1),
                "srl" => {
                    let sh = v(2, &self.vals) as u32;
                    let w = sid_w(0);
                    if sh >= w {
                        0
                    } else {
                        (v(1, &self.vals) >> sh) & Self::mask(w)
                    }
                }
                "sll" => {
                    let sh = v(2, &self.vals) as u32;
                    let w = sid_w(0);
                    if sh >= w {
                        0
                    } else {
                        (v(1, &self.vals) << sh) & Self::mask(w)
                    }
                }
                "concat" => {
                    let hi = v(1, &self.vals);
                    let lo = v(2, &self.vals);
                    let lo_id: u64 = args[2].parse().unwrap();
                    let lo_w = self
                        .lines
                        .iter()
                        .find(|(i, _, _)| *i == lo_id)
                        .map(|(_, _, a)| self.sort_w[&a[0].parse().unwrap()])
                        .unwrap();
                    ((hi << lo_w) | lo) & Self::mask(sid_w(0))
                }
                other => panic!("unsupported Btor2 op in test simulator: {other}"),
            };
            self.vals.insert(*id, out);
        }
    }

    fn step(&mut self) {
        let updates: Vec<(u64, u64)> =
            self.next_map.iter().map(|&(st, nxt)| (st, self.vals[&nxt] & Self::mask(self.state_w[&st]))).collect();
        for (st, val) in updates {
            self.state_vals.insert(st, val);
        }
    }

    fn out(&self, name: &str) -> u64 {
        if let Some(&id) = self.outputs.get(name) {
            return self.vals[&id];
        }
        if let Some(&id) = self.states_by_name.get(name) {
            return self.vals[&id];
        }
        panic!("unknown output or state '{name}' in BtorSim");
    }
}

#[test]
fn countbits_lowers_to_well_formed_and_exact_btor2() {
    let nl = netlist(
        "module cb(\n\
           input  logic [7:0] x,\n\
           input  logic       c1,\n\
           input  logic       c2,\n\
           output int         n1,\n\
           output int         n0,\n\
           output int         n01,\n\
           output int         ndyn\n\
         );\n\
           assign n1   = $countbits(x, 1'b1, 1'b1);\n\
           assign n0   = $countbits(x, 1'b0);\n\
           assign n01  = $countbits(x, 1'b0, 1'b1);\n\
           assign ndyn = $countbits(x, c1, c2);\n\
         endmodule\n",
    );
    let mut opts = Options::default();
    opts.trace_outputs = true;
    let m = write(&nl, &opts).unwrap();
    well_formed(&m.btor2);

    let mut sim = BtorSim::new(&m.btor2);
    for (xv, ones) in [(0b1010_0011u64, 4u64), (0x00, 0), (0xff, 8), (0b0110_1000, 3)] {
        for (c1, c2) in [(0u64, 0u64), (1, 1), (0, 1), (1, 0)] {
            sim.eval(&[("cb.x", xv), ("cb.c1", c1), ("cb.c2", c2)]);
            assert_eq!(sim.out("cb.n1"), ones);
            assert_eq!(sim.out("cb.n0"), 8 - ones);
            assert_eq!(sim.out("cb.n01"), 8);
            let want = match (c1, c2) {
                (0, 0) => 8 - ones,
                (1, 1) => ones,
                _ => 8,
            };
            assert_eq!(sim.out("cb.ndyn"), want);
        }
    }
}

#[test]
fn static_local_in_always_ff_emits_initialized_btor2_state() {
    let nl = netlist(
        "module sl(\n\
           input  logic       clk,\n\
           input  logic       rst,\n\
           input  logic [7:0] d,\n\
           output logic [7:0] q\n\
         );\n\
           always_ff @(posedge clk) begin\n\
             static logic [7:0] acc = 8'd0;\n\
             if (rst) acc <= 8'd0;\n\
             else     acc <= acc + d;\n\
             q <= acc;\n\
           end\n\
         endmodule\n",
    );
    let mut opts = Options::default();
    opts.zero_init = true;
    opts.trace_outputs = true;
    let m = write(&nl, &opts).unwrap();
    well_formed(&m.btor2);

    let acc_state = lines(&m.btor2, "state")
        .into_iter()
        .find(|l| l.contains("$static_") && l.ends_with("_acc"))
        .unwrap_or_else(|| panic!("expected persistent static state for acc:\n{}", m.btor2));
    let acc_id = acc_state.split_whitespace().next().unwrap();
    assert!(
        lines(&m.btor2, "init").iter().any(|l| l.split_whitespace().nth(3) == Some(acc_id)),
        "expected init line for static acc state:\n{}",
        m.btor2
    );

    let mut sim = BtorSim::new(&m.btor2);
    let expected_q = [0u64, 0, 3, 8, 15];
    let ds = [3u64, 5, 7, 1, 0];
    for (step, (&want_q, &dv)) in expected_q.iter().zip(ds.iter()).enumerate() {
        sim.eval(&[("sl.rst", 0), ("sl.d", dv)]);
        assert_eq!(sim.out("sl.q"), want_q, "step {step}");
        sim.step();
    }
}

#[test]
fn computed_clock_and_multiclock_async_reset_semantics() {
    let nl = netlist(
        "module cg_cell (input logic clk_i, input logic en_i, output logic clk_o);\n\
           logic clk_en;\n\
           always_latch if (!clk_i) clk_en <= en_i;\n\
           assign clk_o = clk_i & clk_en;\n\
         endmodule\n\
         module arst_cmp (\n\
           input  logic       clk,\n\
           input  logic       rst_l,\n\
           input  logic       en,\n\
           input  logic [7:0] d,\n\
           input  logic [3:0] seed,\n\
           output logic [7:0] q_icg,\n\
           output logic [7:0] q_ref,\n\
           output logic [7:0] q_inv,\n\
           output logic [7:0] q_neg,\n\
           output logic [3:0] slow_cnt\n\
         );\n\
           logic gclk, clk_n, div;\n\
           cg_cell u_cg (.clk_i(clk), .en_i(en), .clk_o(gclk));\n\
           assign clk_n = ~clk;\n\
           always_ff @(posedge gclk or negedge rst_l)\n\
             if (!rst_l) q_icg <= 8'h00;\n\
             else        q_icg <= q_icg + d;\n\
           always_ff @(posedge clk or negedge rst_l)\n\
             if (!rst_l) q_ref <= 8'h00;\n\
             else if (en) q_ref <= q_ref + d;\n\
           always_ff @(posedge clk_n or negedge rst_l)\n\
             if (!rst_l) q_inv <= 8'h00;\n\
             else        q_inv <= q_inv + d;\n\
           always_ff @(negedge clk or negedge rst_l)\n\
             if (!rst_l) q_neg <= 8'h00;\n\
             else        q_neg <= q_neg + d;\n\
           always_ff @(posedge clk or negedge rst_l)\n\
             if (!rst_l) div <= 1'b0;\n\
             else        div <= ~div;\n\
           always_ff @(posedge div or negedge rst_l)\n\
             if (!rst_l) slow_cnt <= seed;\n\
             else        slow_cnt <= slow_cnt + 4'd1;\n\
         endmodule\n",
    );
    let mut opts = Options::default();
    opts.clocks = vec![Clock { input: "clk".into(), half_period: 1, phase: 0 }];
    opts.zero_init = true;
    opts.trace_outputs = true;
    let m = write(&nl, &opts).unwrap();
    well_formed(&m.btor2);

    // Trace 16 half-cycle ticks: clk alternates 0, 1, 0, 1, ...
    // Covers:
    //  - tick 0..1: async reset while en=0 (gclk completely idle) and non-zero seed=5 -> 9
    //  - tick 2..5: counting with en=1, then en=0
    //  - tick 6:    mid-run async reset while clk=0 & en=0 (gclk idle, div idle) with seed=3
    //  - tick 7..10: counting again (div rises and increments slow_cnt)
    //  - tick 11:   mid-run async reset while clk=1 & en=0 (posedge clk NOT firing, div falling!) with seed=12
    //  - tick 12:   async reset while clk=0 & en=1 (gclk would rise!) with seed=7
    //  - tick 13..15: resume normal operation
    let trace: &[(u64, u64, u64, u64)] = &[
        // (rst_l, en, d, seed)
        (0, 0, 10, 5),  // tick 0 (clk=0, rise=1): reset with gclk idle
        (0, 0, 10, 9),  // tick 1 (clk=1, fall=1): reset with clk=1
        (1, 1, 3, 9),   // tick 2 (clk=0, rise=1): en=1 -> q_icg/q_ref += 3, div: 0->1 -> slow_cnt: 9->10
        (1, 1, 4, 9),   // tick 3 (clk=1, fall=1): q_inv/q_neg += 4
        (1, 0, 7, 9),   // tick 4 (clk=0, rise=1): en=0 -> q_icg/q_ref hold 3, div: 1->0
        (1, 1, 5, 9),   // tick 5 (clk=1, fall=1): q_inv/q_neg += 5
        (0, 0, 99, 3),  // tick 6 (clk=0, rise=1): mid-run async reset with en=0 (gclk idle!)
        (1, 1, 2, 3),   // tick 7 (clk=1, fall=1): after reset -> all reset! q_inv/q_neg += 2
        (1, 1, 6, 3),   // tick 8 (clk=0, rise=1): q_icg/q_ref += 6, div: 0->1 -> slow_cnt: 3->4
        (1, 1, 1, 3),   // tick 9 (clk=1, fall=1): q_inv/q_neg += 1
        (1, 1, 8, 3),   // tick 10 (clk=0, rise=1): q_icg/q_ref += 8, div: 1->0
        (0, 0, 77, 12), // tick 11 (clk=1, fall=1): async reset on clk=1 with en=0 (NO posedge clk, NO posedge gclk!)
        (0, 1, 55, 7),  // tick 12 (clk=0, rise=1): async reset with en=1 (active edge concurrent with reset!)
        (1, 1, 11, 7),  // tick 13 (clk=1, fall=1): after reset -> q_icg=q_ref=0, q_inv=q_neg=0, slow_cnt=7
        (1, 1, 13, 7),  // tick 14 (clk=0, rise=1): q_icg/q_ref += 13, div: 0->1 -> slow_cnt: 7->8
        (1, 0, 2, 7),   // tick 15 (clk=1, fall=1): verify post-reset count
    ];
    let mut sim = BtorSim::new(&m.btor2);
    let mut prev_rst_l = 1u64;
    let mut prev_seed = 0u64;
    for (tick, &(rst_l, en, d, seed)) in trace.iter().enumerate() {
        let clk = (tick as u64) & 1;
        sim.eval(&[
            ("arst_cmp.clk", clk),
            ("arst_cmp.rst_l", rst_l),
            ("arst_cmp.en", en),
            ("arst_cmp.d", d),
            ("arst_cmp.seed", seed),
        ]);
        let q_icg = sim.out("arst_cmp.q_icg");
        let q_ref = sim.out("arst_cmp.q_ref");
        let q_inv = sim.out("arst_cmp.q_inv");
        let q_neg = sim.out("arst_cmp.q_neg");
        let slow_cnt = sim.out("arst_cmp.slow_cnt");

        assert_eq!(q_icg, q_ref, "tick {tick}: ICG computed clock diverged from direct clock");
        assert_eq!(q_inv, q_neg, "tick {tick}: inverted computed clock diverged from direct negedge");
        if prev_rst_l == 0 {
            assert_eq!(q_icg, 0, "tick {tick}: q_icg failed to reset after rst_l=0");
            assert_eq!(q_inv, 0, "tick {tick}: q_inv failed to reset after rst_l=0");
            assert_eq!(slow_cnt, prev_seed, "tick {tick}: slow_cnt failed to reset to seed after rst_l=0");
        }
        // Spot-check expected non-reset counting milestones.
        match tick {
            3 => {
                assert_eq!(q_icg, 3);
                assert_eq!(slow_cnt, 10);
            }
            4 => assert_eq!(q_inv, 4),
            5 => assert_eq!(q_icg, 3),
            6 => assert_eq!(q_inv, 9),
            9 => {
                assert_eq!(q_icg, 6);
                assert_eq!(slow_cnt, 4);
            }
            11 => assert_eq!(q_icg, 14),
            12 => {
                // Immediately after tick 11's clk=1 async reset (with en=0 and no rising edge)!
                assert_eq!(q_icg, 0);
                assert_eq!(q_ref, 0);
                assert_eq!(slow_cnt, 12);
            }
            13 => {
                // Immediately after tick 12's async reset with en=1!
                assert_eq!(q_icg, 0);
                assert_eq!(q_inv, 0);
                assert_eq!(slow_cnt, 7);
            }
            15 => {
                assert_eq!(q_icg, 13);
                assert_eq!(q_inv, 11);
                assert_eq!(slow_cnt, 8);
            }
            _ => {}
        }
        prev_rst_l = rst_l;
        prev_seed = seed;
        sim.step();
    }
}

#[test]
fn dual_rail_four_state_design_emits_valid_btor2_and_simulates_exact() {
    let src = "\
module dr_btor(
    input  logic       clk,
    input  logic       rst,
    input  logic       cond,
    input  logic [3:0] a, b,
    output logic [3:0] y_tern,
    output logic [3:0] y_if,
    output logic [3:0] q,
    output bit         is_x,
    output bit         ceq_x
);
    assign y_tern = cond ? a : b;
    always_comb begin
        if (cond) y_if = a;
        else      y_if = b;
    end
    always_ff @(posedge clk) begin
        if (rst) q <= 4'd0;
        else     q <= y_if;
    end
    assign is_x  = $isunknown(q);
    assign ceq_x = (q === 4'bxxxx);
    always @(posedge clk) chk_no_x: assert (rst || !$isunknown(q));
endmodule
";
    let tree = sv_syntax::parse_source(src, "dr_btor.sv", Default::default());
    let nl = sv_netlist::lower_trees(
        &[tree],
        &[],
        &[],
        &sv_netlist::LowerConfig { allow_four_state_ops: true, ..Default::default() },
    )
    .unwrap_netlist();

    // Direct 2-state write rejects `$isunknown`.
    assert!(write(&nl, &Options::default()).is_err());

    // Dual-rail lowering turns the 4-state netlist into pure 2-state Btor2 across all 3 branch modes.
    for mode in
        [sv_netlist::BranchXMode::IeeeOptimistic, sv_netlist::BranchXMode::TMerge, sv_netlist::BranchXMode::XMerge]
    {
        let dr = sv_netlist::lower_dual_rail(
            &nl,
            &sv_netlist::DualRailConfig { branch_mode: mode, preserve_two_state: true },
        );
        let mut opts = Options::default();
        opts.trace_outputs = true;
        let m = write(&dr, &opts).unwrap();
        well_formed(&m.btor2);
        assert!(m.btor2.lines().any(|l| l.ends_with(" dr_btor.chk_no_x")));

        let mut sim = BtorSim::new(&m.btor2);
        // Step 0: uninitialized 4-state FF `q` starts at X (q$v=0, q$u=0xF) -> `is_x==1, ceq_x==1`.
        // cond = X (0,1), a = 4'b1010, b = 4'b1100.
        sim.eval(&[
            ("dr_btor.clk$v", 0),
            ("dr_btor.clk$u", 0),
            ("dr_btor.rst$v", 0),
            ("dr_btor.rst$u", 0),
            ("dr_btor.cond$v", 0),
            ("dr_btor.cond$u", 1),
            ("dr_btor.a$v", 0b1010),
            ("dr_btor.a$u", 0),
            ("dr_btor.b$v", 0b1100),
            ("dr_btor.b$u", 0),
        ]);
        assert_eq!(sim.out("dr_btor.is_x"), 1);
        assert_eq!(sim.out("dr_btor.ceq_x"), 1);
        match mode {
            sv_netlist::BranchXMode::IeeeOptimistic => {
                assert_eq!((sim.out("dr_btor.y_tern$v"), sim.out("dr_btor.y_tern$u")), (0b1000, 0b0110));
                assert_eq!((sim.out("dr_btor.y_if$v"), sim.out("dr_btor.y_if$u")), (0b1100, 0b0000));
            }
            sv_netlist::BranchXMode::TMerge => {
                assert_eq!((sim.out("dr_btor.y_tern$v"), sim.out("dr_btor.y_tern$u")), (0b1000, 0b0110));
                assert_eq!((sim.out("dr_btor.y_if$v"), sim.out("dr_btor.y_if$u")), (0b1000, 0b0110));
            }
            sv_netlist::BranchXMode::XMerge => {
                assert_eq!((sim.out("dr_btor.y_tern$v"), sim.out("dr_btor.y_tern$u")), (0b0000, 0b1111));
                assert_eq!((sim.out("dr_btor.y_if$v"), sim.out("dr_btor.y_if$u")), (0b0000, 0b1111));
            }
        }
    }
}

#[test]
fn btor2_x_source_manifest_lists_uninit_states_x_consts_and_undriven() {
    let nl = netlist(
        "module xm(\n\
           input  logic       clk,\n\
           input  logic [3:0] d,\n\
           output logic [3:0] q_uninit,\n\
           output logic [3:0] q_init,\n\
           output logic [3:0] y_c,\n\
           output logic [3:0] y_u\n\
         );\n\
           logic [3:0] r_uninit;\n\
           logic [3:0] r_init = 4'd3;\n\
           logic [3:0] w_undrv;\n\
           always_ff @(posedge clk) begin\n\
             r_uninit <= d;\n\
             r_init   <= d;\n\
           end\n\
           assign q_uninit = r_uninit;\n\
           assign q_init   = r_init;\n\
           assign y_c      = d | 4'b01xx;\n\
           assign y_u      = w_undrv;\n\
         endmodule\n",
    );
    let mut opts = Options::default();
    opts.name_prefix = "custom".into();
    let m = write(&nl, &opts).unwrap();
    well_formed(&m.btor2);

    let xs = m.x_source_manifest();
    assert!(!xs.is_empty());
    assert_eq!(xs.uninit_states.len(), 1);
    assert_eq!(xs.uninit_states[0].symbol, "xm.r_uninit");
    assert_eq!(xs.uninit_states[0].width, 4);
    assert!(m.btor2.lines().any(|l| {
        let p: Vec<&str> = l.split_whitespace().collect();
        p.len() >= 4 && p[0] == xs.uninit_states[0].node.to_string() && p[1] == "state" && p[3] == "xm.r_uninit"
    }));

    assert_eq!(xs.x_const_inputs.len(), 1);
    assert_eq!(xs.x_const_inputs[0].symbol, "custom_x_0");
    assert_eq!(xs.x_const_inputs[0].width, 4);
    assert!(m.btor2.lines().any(|l| {
        let p: Vec<&str> = l.split_whitespace().collect();
        p.len() >= 4 && p[0] == xs.x_const_inputs[0].node.to_string() && p[1] == "input" && p[3] == "custom_x_0"
    }));

    assert_eq!(xs.undriven_inputs.len(), 1);
    assert_eq!(xs.undriven_inputs[0].symbol, "xm.w_undrv_undriven");
    assert_eq!(xs.undriven_inputs[0].width, 4);

    // With `zero_init` and `x_is_zero`, uninit states and x-const inputs disappear from manifest.
    let mut zopts = Options::default();
    zopts.zero_init = true;
    zopts.x_is_zero = true;
    let zm = write(&nl, &zopts).unwrap();
    assert!(zm.x_sources.uninit_states.is_empty());
    assert!(zm.x_sources.x_const_inputs.is_empty());
    assert_eq!(zm.x_sources.undriven_inputs.len(), 1);
}

#[test]
fn memory_mismatched_read_write_address_widths_match_array_sort() {
    let nl = netlist(
        "module m(\n\
           input  logic       clk,\n\
           input  logic       we,\n\
           input  logic [1:0] ra_narrow,\n\
           input  logic [3:0] wa_wide,\n\
           input  logic [2:0] rb_mid,\n\
           input  logic [7:0] d,\n\
           output logic [7:0] q1,\n\
           output logic [7:0] q2\n\
         );\n\
           logic [7:0] mem [0:7];\n\
           always_ff @(posedge clk) if (we) mem[wa_wide] <= d;\n\
           assign q1 = mem[ra_narrow];\n\
           assign q2 = mem[rb_mid];\n\
         endmodule\n",
    );
    let m = write(&nl, &Options::default()).unwrap();
    well_formed(&m.btor2);
    // Verify every `read` and `write` index operand has the exact sort of the array's index sort.
    let mut sort_of_node: std::collections::HashMap<u64, u64> = std::collections::HashMap::new();
    let mut array_index_sort: std::collections::HashMap<u64, u64> = std::collections::HashMap::new();
    for line in m.btor2.lines().filter(|l| !l.is_empty() && !l.starts_with(';')) {
        let w: Vec<&str> = line.split_whitespace().collect();
        let id: u64 = w[0].parse().unwrap();
        match w[1] {
            "sort" if w[2] == "array" => {
                array_index_sort.insert(id, w[3].parse().unwrap());
            }
            "sort" => {}
            "read" => {
                let arr_id: u64 = w[3].parse().unwrap();
                let idx_id: u64 = w[4].parse().unwrap();
                let arr_sort = sort_of_node[&arr_id];
                assert_eq!(
                    sort_of_node[&idx_id], array_index_sort[&arr_sort],
                    "read index sort mismatch on line: {line}\n{}",
                    m.btor2
                );
                sort_of_node.insert(id, w[2].parse().unwrap());
            }
            "write" => {
                let arr_id: u64 = w[3].parse().unwrap();
                let idx_id: u64 = w[4].parse().unwrap();
                let arr_sort = sort_of_node[&arr_id];
                assert_eq!(
                    sort_of_node[&idx_id], array_index_sort[&arr_sort],
                    "write index sort mismatch on line: {line}\n{}",
                    m.btor2
                );
                sort_of_node.insert(id, w[2].parse().unwrap());
            }
            "bad" | "constraint" | "output" | "fair" | "justice" | "init" | "next" => {}
            _ => {
                sort_of_node.insert(id, w[2].parse().unwrap());
            }
        }
    }
    assert_eq!(lines(&m.btor2, "read").len(), 2);
    assert_eq!(lines(&m.btor2, "write").len(), 1);
}

#[test]
fn case_eq_rejects_four_state_and_accepts_two_state() {
    let four_eq = netlist(
        "module ce(input logic [3:0] a, b, output logic y);\n\
           assign y = (a === b);\n\
         endmodule\n",
    );
    let err = write(&four_eq, &Options::default()).unwrap_err();
    assert!(matches!(err, Fail::Rejected(ref msg) if msg.contains("===")), "{err}");

    let four_neq = netlist(
        "module cn(input logic [3:0] a, output logic y);\n\
           assign y = (a !== 4'bxxxx);\n\
         endmodule\n",
    );
    let err = write(&four_neq, &Options::default()).unwrap_err();
    assert!(matches!(err, Fail::Rejected(ref msg) if msg.contains("===")), "{err}");

    let two_eq = netlist(
        "module ce2(input bit [3:0] a, b, output bit y);\n\
           assign y = (a === b);\n\
         endmodule\n",
    );
    let m = write(&two_eq, &Options::default()).unwrap();
    well_formed(&m.btor2);
}

#[test]
fn latch_with_async_reset_overrides_enable_and_hold() {
    let nl = netlist(
        "module lrst(\n\
           input  logic       rst,\n\
           input  logic       en,\n\
           input  logic [3:0] d,\n\
           output logic [3:0] q\n\
         );\n\
           always_latch begin\n\
             if (rst) q = 4'hA;\n\
             else if (en) q = d;\n\
           end\n\
         endmodule\n",
    );
    let mut opts = Options::default();
    opts.trace_outputs = true;
    opts.zero_init = true;
    let m = write(&nl, &opts).unwrap();
    well_formed(&m.btor2);

    let mut sim = BtorSim::new(&m.btor2);
    // Step 0: latch disabled, rst=0 -> holds zero_init (0).
    sim.eval(&[("lrst.rst", 0), ("lrst.en", 0), ("lrst.d", 0x5)]);
    assert_eq!(sim.out("lrst.q"), 0x0);
    sim.step();
    // Step 1: rst=1 with en=0 -> async reset overrides hold, outputs 0xA immediately.
    sim.eval(&[("lrst.rst", 1), ("lrst.en", 0), ("lrst.d", 0x5)]);
    assert_eq!(sim.out("lrst.q"), 0xA);
    sim.step();
    // Step 2: rst=0, en=0 -> held state retains 0xA from the async reset step.
    sim.eval(&[("lrst.rst", 0), ("lrst.en", 0), ("lrst.d", 0x3)]);
    assert_eq!(sim.out("lrst.q"), 0xA);
    sim.step();
    // Step 3: rst=0, en=1 -> transparent, outputs d = 0x3.
    sim.eval(&[("lrst.rst", 0), ("lrst.en", 1), ("lrst.d", 0x3)]);
    assert_eq!(sim.out("lrst.q"), 0x3);
    sim.step();
    // Step 4: rst=1, en=1 -> async reset dominates enable too, outputs 0xA.
    sim.eval(&[("lrst.rst", 1), ("lrst.en", 1), ("lrst.d", 0x7)]);
    assert_eq!(sim.out("lrst.q"), 0xA);
}

#[test]
fn value_before_does_not_alias_zero_init_and_uninit_states() {
    let nl = netlist(
        "module vb(input logic clk, en, flag, output logic p, q);\n\
           logic g;\n\
           assign g = clk & en;\n\
           always_ff @(posedge clk) p <= flag;\n\
           always_ff @(posedge g) q <= $past(flag);\n\
           always @(posedge g) cov_flag: cover (flag);\n\
         endmodule\n",
    );
    let mut opts = Options::default();
    opts.covers = true;
    opts.clocks = vec![Clock { input: "clk".into(), half_period: 1, phase: 0 }];
    let m = write(&nl, &opts).unwrap();
    well_formed(&m.btor2);
    // `past_computed` needs an uninitialized `value_before(flag, false)` while the
    // computed-clock cover check needs a zero-initialized `value_before(flag, true)`.
    let was_states: Vec<&str> = lines(&m.btor2, "state").into_iter().filter(|l| l.contains("svlang_was_")).collect();
    assert_eq!(was_states.len(), 2, "expected distinct init and uninit _was_ states:\n{}", m.btor2);
    let init_targets: HashSet<&str> =
        lines(&m.btor2, "init").into_iter().filter_map(|l| l.split_whitespace().nth(3)).collect();
    let inited_was = was_states.iter().filter(|l| init_targets.contains(l.split_whitespace().next().unwrap())).count();
    assert_eq!(inited_was, 1, "exactly one of the two _was_ states should be zero-initialized:\n{}", m.btor2);
}

#[test]
fn partial_undriven_slice_keeps_range_suffix_and_trace() {
    let nl = netlist(
        "module u(input logic [3:0] hi, output logic [7:0] out);\n\
           logic [7:0] foo;\n\
           assign foo[7:4] = hi;\n\
           assign out = foo;\n\
         endmodule\n",
    );
    let mut opts = Options::default();
    opts.trace_outputs = true;
    let m = write(&nl, &opts).unwrap();
    well_formed(&m.btor2);
    assert!(
        m.x_sources.undriven_inputs.iter().any(|u| u.symbol == "u.foo[3:0]_undriven"),
        "expected u.foo[3:0]_undriven, got {:?}",
        m.x_sources.undriven_inputs
    );
    let (_, section) = m.btor2.split_once("; trace-outputs\n").expect("trace section");
    assert!(section.lines().any(|l| l.ends_with(" u.foo")), "missing full trace u.foo:\n{section}");
}

#[test]
fn wide_pow_exponent_above_128_bits_is_rejected() {
    let nl = netlist(
        "module p(input logic [7:0] a, output logic [7:0] y);\n\
           localparam logic [135:0] HUGE = (136'd1 << 128) | 136'd2;\n\
           assign y = a ** HUGE;\n\
         endmodule\n",
    );
    let err = write(&nl, &Options::default()).unwrap_err();
    assert!(matches!(err, Fail::Unsupported(ref msg) if msg.contains("exponent")), "{err}");
}

#[test]
fn case_eq_modes_handle_known_operands_and_xz_literals_soundly() {
    // 1. Standard SVA reset guard `disable iff (creset !== 1'b0)` + RTL `===` on known 4-state signals.
    let mut known_nl = netlist(
        "module k(input logic clk, creset, input logic [3:0] a, b, output logic eq_ab, neq_rst);\n\
           assign eq_ab = (a === b);\n\
           assign neq_rst = (creset !== 1'b0);\n\
           p_rst: assert property (@(posedge clk) disable iff (creset !== 1'b0) (a === b) |-> (a == b));\n\
         endmodule\n",
    );
    let _ = known_nl.compile_properties(&sv_netlist::PropertyOptions::default());

    // Default `CaseEqMode::Reject` rejects 4-state `===`/`!==`.
    assert!(matches!(write(&known_nl, &Options::default()), Err(Fail::Rejected(_))));

    // `CaseEqMode::TwoStateKnown` accepts and simulates identically to 2-state eq/neq.
    let mut known_opts = Options::default();
    known_opts.case_eq_mode = sv_btor2::CaseEqMode::TwoStateKnown;
    known_opts.trace_outputs = true;
    let m = write(&known_nl, &known_opts).unwrap();
    well_formed(&m.btor2);
    let mut sim = BtorSim::new(&m.btor2);
    sim.eval(&[("k.clk", 0), ("k.creset", 0), ("k.a", 5), ("k.b", 5)]);
    assert_eq!(sim.out("k.eq_ab"), 1);
    assert_eq!(sim.out("k.neq_rst"), 0);
    sim.eval(&[("k.clk", 0), ("k.creset", 1), ("k.a", 5), ("k.b", 6)]);
    assert_eq!(sim.out("k.eq_ab"), 0);
    assert_eq!(sim.out("k.neq_rst"), 1);

    // 2. Explicit X/Z literal comparison (`a === 4'bxxxx`, `a !== 1'bx`, `{b, 2'bxx}`).
    let xz_nl = netlist(
        "module xz(input logic [3:0] a, input logic [1:0] b, output logic is_x, not_x, is_cat_x);\n\
           assign is_x = (a === 4'bxxxx);\n\
           assign not_x = (a !== 4'b10xz);\n\
           assign is_cat_x = (a === {b, 2'bxx});\n\
         endmodule\n",
    );
    // `TwoStateKnown` still rejects X/Z literal comparisons.
    let err = write(&xz_nl, &known_opts).unwrap_err();
    assert!(matches!(err, Fail::Rejected(ref msg) if msg.contains("X/Z literal")), "{err}");

    // `TwoStateAll` folds `=== <xz>` -> 0 and `!== <xz>` -> 1 with zero free `svlang_x_*` inputs.
    let mut all_opts = Options::default();
    all_opts.case_eq_mode = sv_btor2::CaseEqMode::TwoStateAll;
    all_opts.trace_outputs = true;
    let m_xz = write(&xz_nl, &all_opts).unwrap();
    well_formed(&m_xz.btor2);
    assert!(
        m_xz.x_sources.x_const_inputs.is_empty(),
        "TwoStateAll must not emit free X inputs: {:?}",
        m_xz.x_sources.x_const_inputs
    );
    assert!(
        !lines(&m_xz.btor2, "input").iter().any(|l| l.contains("svlang_x_")),
        "unexpected svlang_x_ input:\n{}",
        m_xz.btor2
    );
    let mut sim_xz = BtorSim::new(&m_xz.btor2);
    sim_xz.eval(&[("xz.a", 0), ("xz.b", 0)]);
    assert_eq!(sim_xz.out("xz.is_x"), 0);
    assert_eq!(sim_xz.out("xz.not_x"), 1);
    assert_eq!(sim_xz.out("xz.is_cat_x"), 0);

    // 3. Both operands statically containing X/Z bits stay fail-closed even under `TwoStateAll`.
    let both_xz_nl = netlist(
        "module bxz(input logic [1:0] a, b, output logic eq);\n\
           assign eq = ({a, 2'bxx} === {b, 2'bxx});\n\
         endmodule\n",
    );
    let err_both = write(&both_xz_nl, &all_opts).unwrap_err();
    assert!(matches!(err_both, Fail::Rejected(ref msg) if msg.contains("ambiguous X/Z")), "{err_both}");

    // 4. Conditional/computed X/Z cones MUST fail closed under strict `TwoStateKnown`, while
    //    `TwoStateAll` folds `(Definite, Maybe)` and lowers `(None, Maybe)` to 2-state `eq`/`neq`.
    let cond_xz_nl = netlist(
        "module cxz(input logic sel, input logic [3:0] a, output logic p1, p2);\n\
           logic [3:0] rhs;\n\
           assign rhs = sel ? 4'bxxxx : 4'b0000;\n\
           assign p1 = (4'bxxxx !== rhs);\n\
           assign p2 = (a === rhs);\n\
         endmodule\n",
    );
    let err_known = write(&cond_xz_nl, &known_opts).unwrap_err();
    assert!(matches!(err_known, Fail::Rejected(ref msg) if msg.contains("ambiguous X/Z")), "{err_known}");

    let m_cxz = write(&cond_xz_nl, &all_opts).unwrap();
    well_formed(&m_cxz.btor2);
    let mut sim_cxz = BtorSim::new(&m_cxz.btor2);
    sim_cxz.eval(&[("cxz.sel", 0), ("cxz.a", 0)]);
    assert_eq!(sim_cxz.out("cxz.p1"), 1);
    assert_eq!(sim_cxz.out("cxz.p2"), 1);
    sim_cxz.eval(&[("cxz.sel", 0), ("cxz.a", 5)]);
    assert_eq!(sim_cxz.out("cxz.p1"), 1);
    assert_eq!(sim_cxz.out("cxz.p2"), 0);

    // 5. Diamond of 30 concats/slices must not blow up exponentially.
    let mut diamond_src =
        String::from("module dia(input logic [1:0] a, output logic eq);\n  logic [1:0] s0;\n  assign s0 = a;\n");
    for i in 1..=30 {
        diamond_src.push_str(&format!("  logic [1:0] s{i};\n  assign s{i} = {{s{}[0], s{}[0]}};\n", i - 1, i - 1));
    }
    diamond_src.push_str("  assign eq = (s30 === 2'b00);\nendmodule\n");
    let dia_nl = netlist(&diamond_src);
    let m_dia = write(&dia_nl, &known_opts).unwrap();
    well_formed(&m_dia.btor2);

    // 6. Latch cone containing folded `CaseNeq` must not leak spurious `svlang_x_*` inputs via `cone()`.
    let latch_xz_nl = netlist(
        "module lxz(input logic en, input logic [3:0] a, output logic q);\n\
           always_latch if (en) q = (a !== 4'bxxxx);\n\
         endmodule\n",
    );
    let m_lxz = write(&latch_xz_nl, &all_opts).unwrap();
    well_formed(&m_lxz.btor2);
    assert!(
        m_lxz.x_sources.x_const_inputs.is_empty(),
        "latch cone must not leak free X inputs: {:?}",
        m_lxz.x_sources.x_const_inputs
    );

    // 7. Dead/unobserved `$isunknown` is pruned when not observed (`trace_outputs = false`),
    //    while an observed `$isunknown` (via `trace_outputs = true` or output) is still rejected.
    let dead_err_nl = sv_netlist::lower_trees(
        &[sv_syntax::parse_source(
            "module derr(input logic [3:0] a, output logic ok);\n\
               logic dead_u;\n\
               assign dead_u = $isunknown(a);\n\
               assign ok = (a !== 4'bxxxx);\n\
             endmodule\n",
            "derr.sv",
            Default::default(),
        )],
        &[],
        &[],
        &LowerConfig { allow_four_state_ops: true, ..LowerConfig::default() },
    )
    .unwrap_netlist();
    let mut all_notrace = Options::default();
    all_notrace.case_eq_mode = sv_btor2::CaseEqMode::TwoStateAll;
    let m_pruned = write(&dead_err_nl, &all_notrace).unwrap();
    well_formed(&m_pruned.btor2);

    let err_observed = write(&dead_err_nl, &all_opts).unwrap_err();
    assert!(matches!(err_observed, Fail::Rejected(ref msg) if msg.contains("$isunknown")), "{err_observed}");
}

#[test]
fn external_property_honors_isunknown_is_false() {
    let src = "module ext(input logic clk, input logic [3:0] a);\n\
                 logic [3:0] r;\n\
                 always_ff @(posedge clk) r <= a;\n\
               endmodule\n";
    let trees = vec![sv_syntax::parse_source(src, "ext.sv", Default::default())];
    let elab = sv_semantic::elaborate_with_options(&trees, &["ext".to_string()], &[], &[]);
    assert!(elab.diags.is_empty(), "{:?}", elab.diags);
    let mut nl = sv_netlist::lower_design(&trees, &elab.design, &LowerConfig::default()).unwrap_netlist();

    let ext_tree = sv_syntax::parse_source(
        "module __ext; assert property (@(posedge clk) !$isunknown(r)); endmodule",
        "<ext>",
        Default::default(),
    );
    let ca_node =
        ext_tree.preorder().into_iter().find(|&n| ext_tree.kind(n) == sv_syntax::SyntaxKind::ConcurrentAssert).unwrap();
    let mut arena = sv_semantic::ExprArena::new();
    let mut binder = sv_semantic::SvaBinder::new(&trees, &elab.design, &mut arena).with_extra_tree(&ext_tree);
    let top_id = elab.design.tops[0];
    let prop = binder.bind_concurrent_assert(trees.len(), ca_node, top_id, "", &[], None).unwrap();
    assert!(binder.diags.is_empty(), "{:?}", binder.diags);
    let ext = [sv_netlist::ExternalProperty { arena: &arena, property: &prop, name: "ext.p_no_x".into() }];

    // Default `isunknown_is_false = false` rejects `$isunknown` in external properties.
    let res_default =
        nl.compile_external_properties_with_trees(&trees, &elab.design, &ext, &sv_netlist::PropertyOptions::default());
    assert!(res_default[0].is_err(), "expected $isunknown rejection by default");

    // With `isunknown_is_false = true`, external property compiles cleanly.
    let mut popts = sv_netlist::PropertyOptions::default();
    popts.isunknown_is_false = true;
    let res_ok = nl.compile_external_properties_with_trees(&trees, &elab.design, &ext, &popts);
    assert!(res_ok[0].is_ok(), "expected $isunknown to compile: {:?}", res_ok[0]);
    let m = write(&nl, &Options::default()).unwrap();
    well_formed(&m.btor2);
    assert!(lines(&m.btor2, "bad").iter().any(|l| l.ends_with(" ext.p_no_x")));
}

#[test]
fn gray_to_binary_for_loop_bit_writes_emit_btor2_without_false_latch_loop() {
    let nl = netlist(
        "module g2b #(parameter int W = 4) (\n\
           input  logic [W-1:0] g,\n\
           input  logic         en,\n\
           input  logic [W-1:0] d,\n\
           output logic [W-1:0] b_mod_i,\n\
           output logic [W-1:0] b_loc_i,\n\
           output logic [W-1:0] q_latch\n\
         );\n\
           integer i;\n\
           always @(g) begin\n\
             for (i = 0; i < W; i = i + 1)\n\
               b_mod_i[i] = ^(g >> i);\n\
           end\n\
           always_comb begin\n\
             for (int k = 0; k < W; k++)\n\
               b_loc_i[k] = ^(g >> k);\n\
           end\n\
           always @(en or d) if (en) q_latch = d;\n\
         endmodule\n",
    );
    let mut opts = Options::default();
    opts.trace_outputs = true;
    opts.zero_init = true;
    let m = write(&nl, &opts).unwrap();
    well_formed(&m.btor2);

    let mut sim = BtorSim::new(&m.btor2);
    sim.eval(&[("g2b.g", 0b1101), ("g2b.en", 1), ("g2b.d", 0xA)]);
    assert_eq!(sim.out("g2b.b_mod_i"), 0b1001);
    assert_eq!(sim.out("g2b.b_loc_i"), 0b1001);
    assert_eq!(sim.out("g2b.q_latch"), 0xA);
    sim.step();
    sim.eval(&[("g2b.g", 0b0110), ("g2b.en", 0), ("g2b.d", 0x3)]);
    assert_eq!(sim.out("g2b.b_mod_i"), 0b0100);
    assert_eq!(sim.out("g2b.b_loc_i"), 0b0100);
    assert_eq!(sim.out("g2b.q_latch"), 0xA);
}

#[test]
fn two_state_all_casez_conditional_x_mux_and_stable_emit_and_simulate() {
    let mut nl = sv_netlist::lower_trees(
        &[sv_syntax::parse_source(
            "module ts_hard (\n\
               input  logic       clk,\n\
               input  logic       rst,\n\
               input  logic [1:0] sel,\n\
               input  logic [3:0] din,\n\
               input  logic [3:0] dyn_pat,\n\
               output logic [3:0] mux_x,\n\
               output logic       neq_zero,\n\
               output logic       wild_hit,\n\
               output logic       dyn_hit,\n\
               output logic       is_stable\n\
             );\n\
               always_comb begin\n\
                 case (sel)\n\
                   2'd0:    mux_x = 4'h0;\n\
                   2'd1:    mux_x = din;\n\
                   default: mux_x = 'x;\n\
                 endcase\n\
               end\n\
               assign neq_zero = (mux_x !== 4'h0);\n\
               always_comb begin\n\
                 casez (din)\n\
                   4'b1??0: wild_hit = 1'b1;\n\
                   default: wild_hit = 1'b0;\n\
                 endcase\n\
               end\n\
               always_comb begin\n\
                 casez (din)\n\
                   dyn_pat: dyn_hit = 1'b1;\n\
                   default: dyn_hit = 1'b0;\n\
                 endcase\n\
               end\n\
               logic [3:0] reg_d;\n\
               always_ff @(posedge clk) if (rst) reg_d <= 4'h0; else reg_d <= din;\n\
               always_ff @(posedge clk) is_stable <= $stable(reg_d);\n\
               p_rst_stable: assert property (@(posedge clk) disable iff (rst !== 1'b0) (reg_d == 4'h0) |-> (din === din));\n\
             endmodule\n",
            "ts_hard.sv",
            Default::default(),
        )],
        &[],
        &[],
        &LowerConfig { allow_four_state_ops: true, ..LowerConfig::default() },
    )
    .unwrap_netlist();
    let _ = nl.compile_properties(&sv_netlist::PropertyOptions::default());

    let mut opts = Options::default();
    opts.case_eq_mode = sv_btor2::CaseEqMode::TwoStateAll;
    opts.trace_outputs = true;
    opts.zero_init = true;
    let m = write(&nl, &opts).unwrap();
    well_formed(&m.btor2);

    let mut sim = BtorSim::new(&m.btor2);
    sim.eval(&[
        ("ts_hard.clk", 0),
        ("ts_hard.rst", 0),
        ("ts_hard.sel", 0),
        ("ts_hard.din", 0b1010),
        ("ts_hard.dyn_pat", 0b1010),
    ]);
    assert_eq!(sim.out("ts_hard.neq_zero"), 0);
    assert_eq!(sim.out("ts_hard.wild_hit"), 1);
    assert_eq!(sim.out("ts_hard.dyn_hit"), 1);
    sim.step();
    sim.eval(&[
        ("ts_hard.clk", 0),
        ("ts_hard.rst", 0),
        ("ts_hard.sel", 1),
        ("ts_hard.din", 0b1010),
        ("ts_hard.dyn_pat", 0b0001),
    ]);
    assert_eq!(sim.out("ts_hard.neq_zero"), 1);
    assert_eq!(sim.out("ts_hard.wild_hit"), 1);
    assert_eq!(sim.out("ts_hard.dyn_hit"), 0);
}

#[test]
fn btor2_fail_reports_source_location_and_hierarchical_instance_path() {
    // 1. CaseEq inside a sub-instance.
    let ce_nl = sv_netlist::lower_trees(
        &[sv_syntax::parse_source(
            "module leaf_ce(input logic [3:0] a, b, output logic y);\n\
               assign y = (a === b);\n\
             endmodule\n\
             module top_ce(input logic [3:0] a, b, output logic y);\n\
               leaf_ce u_sub(.a(a), .b(b), .y(y));\n\
             endmodule\n",
            "hier_ce.sv",
            Default::default(),
        )],
        &["top_ce".into()],
        &[],
        &LowerConfig { allow_four_state_ops: true, ..LowerConfig::default() },
    )
    .unwrap_netlist();
    let err_ce = write(&ce_nl, &Options::default()).unwrap_err();
    assert_eq!(err_ce.loc().map(|(f, l, _)| (f, l)), Some(("hier_ce.sv", 2)), "{err_ce}");
    assert!(
        err_ce.hier_path().is_some_and(|h| h.contains("top_ce.u_sub")),
        "expected sub-instance hier path, got {:?} ({err_ce})",
        err_ce.hier_path()
    );
    let rendered = err_ce.to_string();
    assert!(rendered.contains("hier_ce.sv:2:") && rendered.contains("not modelled:"), "{rendered}");

    // 2. $isunknown inside a sub-instance.
    let unk_nl = sv_netlist::lower_trees(
        &[sv_syntax::parse_source(
            "module leaf_unk(input logic [3:0] a, output logic u);\n\
               assign u = $isunknown(a);\n\
             endmodule\n\
             module top_unk(input logic [3:0] a, output logic u);\n\
               leaf_unk u_chk(.a(a), .u(u));\n\
             endmodule\n",
            "hier_unk.sv",
            Default::default(),
        )],
        &["top_unk".into()],
        &[],
        &LowerConfig { allow_four_state_ops: true, ..LowerConfig::default() },
    )
    .unwrap_netlist();
    let err_unk = write(&unk_nl, &Options::default()).unwrap_err();
    assert_eq!(err_unk.loc().map(|(f, l, _)| (f, l)), Some(("hier_unk.sv", 2)), "{err_unk}");
    assert!(
        err_unk.hier_path().is_some_and(|h| h.contains("top_unk.u_chk")),
        "expected sub-instance hier path, got {:?} ({err_unk})",
        err_unk.hier_path()
    );

    // 3. Latch loop inside a sub-instance.
    let latch_nl = sv_netlist::lower_trees(
        &[sv_syntax::parse_source(
            "module leaf_lat(input logic en, output logic q);\n\
               always_latch if (en) q = ~q;\n\
             endmodule\n\
             module top_lat(input logic en, output logic q);\n\
               leaf_lat u_lat(.en(en), .q(q));\n\
             endmodule\n",
            "hier_lat.sv",
            Default::default(),
        )],
        &["top_lat".into()],
        &[],
        &LowerConfig::default(),
    )
    .unwrap_netlist();
    let err_lat = write(&latch_nl, &Options::default()).unwrap_err();
    assert_eq!(err_lat.loc().map(|(f, l, _)| (f, l)), Some(("hier_lat.sv", 2)), "{err_lat}");
    assert_eq!(err_lat.hier_path(), Some("top_lat.u_lat.q"), "{err_lat}");
    assert!(err_lat.to_string().contains("latch top_lat.u_lat.q: its value depends on itself"), "{err_lat}");

    // 4. Unclocked $past in a both-edges design.
    let samp_nl = sv_netlist::lower_trees(
        &[sv_syntax::parse_source(
            "module top_samp(input logic clk, a, output logic p, n, y);\n\
               always_ff @(posedge clk) p <= a;\n\
               always_ff @(negedge clk) n <= a;\n\
               assign y = $past(a);\n\
             endmodule\n",
            "hier_samp.sv",
            Default::default(),
        )],
        &["top_samp".into()],
        &[],
        &LowerConfig::default(),
    )
    .unwrap_netlist();
    let mut both = Options::default();
    both.both_edges = true;
    let err_samp = write(&samp_nl, &both).unwrap_err();
    assert_eq!(err_samp.loc().map(|(f, l, _)| (f, l)), Some(("hier_samp.sv", 4)), "{err_samp}");
    assert!(
        err_samp.hier_path().is_some_and(|h| h.contains("top_samp.y")),
        "expected hier path for unclocked $past, got {:?} ({err_samp})",
        err_samp.hier_path()
    );
    assert!(err_samp.to_string().contains("not supported yet:"), "{err_samp}");
}

#[test]
fn untyped_assign_patterns_and_unpacked_eq_emit_and_simulate_in_btor2() {
    let nl = netlist(
        "module pat_btor (\n\
           input  logic [3:0][1:0] sig,\n\
           input  logic [3:0]      x0, x1,\n\
           output logic            ok_pa,\n\
           output logic            ok_ua,\n\
           output logic            ok_in,\n\
           output logic [3:0]      out_idx,\n\
           output logic [3:0]      out_rep\n\
         );\n\
           logic [3:0] arr [0:1];\n\
           assign arr     = '{x0, x1};\n\
           assign ok_pa   = (sig == '{2'd1, 2'd1, 2'd0, 2'd0});\n\
           assign ok_ua   = (arr == '{4'hA, 4'h5});\n\
           assign ok_in   = (sig inside { '{2'd1, 2'd1, 2'd0, 2'd0}, '{default: 2'd0} });\n\
           assign out_idx = '{0: 1'b1, 2: 1'b1, default: 1'b0};\n\
           assign out_rep = '{2{2{1'b1}}};\n\
         endmodule\n",
    );
    let mut opts = Options::default();
    opts.trace_outputs = true;
    let m = write(&nl, &opts).unwrap();
    well_formed(&m.btor2);

    let mut sim = BtorSim::new(&m.btor2);
    sim.eval(&[("pat_btor.sig", 0x50), ("pat_btor.x0", 0xA), ("pat_btor.x1", 0x5)]);
    assert_eq!(sim.out("pat_btor.ok_pa"), 1);
    assert_eq!(sim.out("pat_btor.ok_ua"), 1);
    assert_eq!(sim.out("pat_btor.ok_in"), 1);
    assert_eq!(sim.out("pat_btor.out_idx"), 0b0101);
    assert_eq!(sim.out("pat_btor.out_rep"), 0b1111);
}
