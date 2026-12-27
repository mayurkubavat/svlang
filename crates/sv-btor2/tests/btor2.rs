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

    // Non-coincident single-edge waves (`a` edges at 0,2,4,...; `b` edges at 1,5,9,... -> stride=1)
    // require full half-cycle square-wave stepping with `steps_per_cycle == 2` and 2 clock constraints.
    opts.clocks.push(Clock { input: "b".into(), half_period: 2, phase: 0 });
    let m_half = write(&nl, &opts).unwrap();
    well_formed(&m_half.btor2);
    assert_eq!(m_half.steps_per_cycle, 2);
    assert!(m_half.notes.iter().any(|n| n.contains("2 clocks")), "{:?}", m_half.notes);
    // One tick counter, and each clock input held to its wave.
    assert_eq!(lines(&m_half.btor2, "state").iter().filter(|l| l.ends_with(" svlang_clock_phase")).count(), 1);
    assert_eq!(lines(&m_half.btor2, "constraint").len(), 2, "{}", m_half.btor2);

    // Phase-aligned single-edge waves (`a` edges at 0,2,4,...; `b` edges at 2,6,10,... -> stride=2)
    // compress cleanly to `steps_per_cycle == 1` with 1 phase counter and zero clock-level constraints.
    opts.clocks[1].phase = 1;
    let m = write(&nl, &opts).unwrap();
    well_formed(&m.btor2);
    assert_eq!(m.steps_per_cycle, 1);
    assert!(m.notes.iter().any(|n| n.contains("2 clocks")), "{:?}", m.notes);
    assert_eq!(lines(&m.btor2, "state").iter().filter(|l| l.ends_with(" svlang_clock_phase")).count(), 1);
    assert!(lines(&m.btor2, "constraint").is_empty(), "{}", m.btor2);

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

    fn constraints_ok(&self) -> bool {
        self.lines
            .iter()
            .filter(|(_, op, _)| op == "constraint")
            .all(|(_, _, args)| self.vals[&args[0].parse::<u64>().unwrap()] != 0)
    }

    fn bad_hits(&self) -> Vec<String> {
        self.lines
            .iter()
            .filter(|(_, op, _)| op == "bad")
            .filter_map(|(_, _, args)| {
                let cond = self.vals[&args[0].parse::<u64>().unwrap()];
                (cond != 0).then(|| args.get(1).cloned().unwrap_or_default())
            })
            .collect()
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

#[test]
fn memory_bit_budget_and_exclude_emit_array_sort_while_small_blasts() {
    let src = "\
module mem_btor (
    input  logic          clk,
    input  logic          we,
    input  logic [2:0]    waddr,
    input  logic [2:0]    raddr,
    input  logic [2196:0] w_wide,
    input  logic [31:0]   w_narrow,
    output logic [2196:0] r_wide,
    output logic [31:0]   r_small,
    output logic [31:0]   r_excl
);
    logic [2196:0] wide_mem  [0:7];
    logic [31:0]   small_mem [0:7];
    logic [31:0]   excl_mem  [0:7];

    always_ff @(posedge clk) begin
        if (we) begin
            wide_mem[waddr]  <= w_wide;
            small_mem[waddr] <= w_narrow;
            excl_mem[waddr]  <= w_narrow;
        end
    end
    assign r_wide  = wide_mem[raddr];
    assign r_small = small_mem[raddr];
    assign r_excl  = excl_mem[raddr];
endmodule
";
    let cfg = LowerConfig {
        blast_memories_up_to: Some(4096),
        blast_memories_max_bits: Some(8192),
        blast_memories_exclude: vec!["excl_mem".into()],
        ..Default::default()
    };
    let nl = lower_trees(&[sv_syntax::parse_source(src, "mem_btor.sv", Default::default())], &[], &[], &cfg)
        .unwrap_netlist();
    assert_eq!(nl.memories.len(), 2, "wide_mem and excl_mem must remain arrays");

    let m = write(&nl, &Options::default()).unwrap();
    well_formed(&m.btor2);
    // Both `wide_mem` (2197-bit elements) and `excl_mem` (32-bit elements) emit `sort array` states.
    let array_sorts: Vec<&str> = lines(&m.btor2, "sort").into_iter().filter(|l| l.contains("sort array")).collect();
    assert_eq!(array_sorts.len(), 2, "expected 2 array sorts (2197b + 32b):\n{}", m.btor2);
    assert!(lines(&m.btor2, "sort").iter().any(|l| l.contains("sort bitvec 2197")), "{}", m.btor2);
    let states = lines(&m.btor2, "state");
    assert!(states.iter().any(|l| l.ends_with(" mem_btor.wide_mem")), "{states:?}");
    assert!(states.iter().any(|l| l.ends_with(" mem_btor.excl_mem")), "{states:?}");
    // `small_mem` (8 x 32b = 256b) blasted cleanly into 8 registers.
    for i in 0..8 {
        assert!(states.iter().any(|l| l.ends_with(&format!(" mem_btor.small_mem[{i}]"))), "missing small_mem[{i}]");
    }
    assert!(!states.iter().any(|l| l.ends_with(" mem_btor.small_mem")), "{states:?}");
}

#[test]
fn aligned_multiclock_single_step_fast_path_and_data_read_fallback() {
    let aligned_src = "\
module aligned_mc (
    input  logic       clk_a,
    input  logic       clk_b,
    input  logic [7:0] d,
    output logic [7:0] q_a,
    output logic [7:0] q_b
);
    always_ff @(posedge clk_a) q_a <= d;
    always_ff @(posedge clk_b) q_b <= q_a;
    always @(posedge clk_b) a_pipe: assert (q_b == $past(q_a));
endmodule
";
    let nl = netlist(aligned_src);
    let mut opts = Options::default();
    opts.clocks = vec![
        Clock { input: "clk_a".into(), half_period: 1, phase: 0 },
        Clock { input: "clk_b".into(), half_period: 1, phase: 0 },
    ];
    let m = write(&nl, &opts).unwrap();
    well_formed(&m.btor2);
    assert_eq!(m.steps_per_cycle, 1, "aligned equal-period clocks must use steps_per_cycle=1");
    assert!(
        !lines(&m.btor2, "state").iter().any(|l| l.ends_with(" svlang_clock_phase")),
        "aligned fast path must emit zero phase latch:\n{}",
        m.btor2
    );
    assert!(
        lines(&m.btor2, "constraint").is_empty(),
        "aligned fast path must emit zero clock constraints:\n{}",
        m.btor2
    );
    assert!(lines(&m.btor2, "ite").is_empty(), "aligned fast path must emit zero clock ite muxes:\n{}", m.btor2);

    // Exact cycle-by-cycle simulation at 1 step per edge!
    let mut sim = BtorSim::new(&m.btor2);
    sim.eval(&[("aligned_mc.d", 0x11)]);
    sim.step();
    sim.eval(&[("aligned_mc.d", 0x22)]);
    assert_eq!(sim.out("aligned_mc.q_a"), 0x11);
    assert_eq!(sim.out("aligned_mc.q_b"), 0x00);
    assert!(sim.bad_hits().is_empty());
    sim.step();
    sim.eval(&[("aligned_mc.d", 0x33)]);
    assert_eq!(sim.out("aligned_mc.q_a"), 0x22);
    assert_eq!(sim.out("aligned_mc.q_b"), 0x11);
    assert!(sim.bad_hits().is_empty());

    // Identical non-zero `(half_period, phase)` also takes the aligned single-step fast path!
    opts.clocks = vec![
        Clock { input: "clk_a".into(), half_period: 3, phase: 2 },
        Clock { input: "clk_b".into(), half_period: 3, phase: 2 },
    ];
    let m_same_phase = write(&nl, &opts).unwrap();
    assert_eq!(m_same_phase.steps_per_cycle, 1);
    assert!(!lines(&m_same_phase.btor2, "state").iter().any(|l| l.ends_with(" svlang_clock_phase")));

    // Soundness fallback: reading `clk_a` combinationally as data MUST fall back to half-cycle square wave!
    let data_read_src = "\
module aligned_read_clk (
    input  logic clk_a,
    input  logic clk_b,
    input  logic d,
    output logic q_a,
    output logic q_b,
    output logic y
);
    always_ff @(posedge clk_a) q_a <= d;
    always_ff @(posedge clk_b) q_b <= q_a;
    assign y = clk_a & d;
endmodule
";
    let nl_read = netlist(data_read_src);
    let mut opts_read = Options::default();
    opts_read.clocks = vec![
        Clock { input: "clk_a".into(), half_period: 1, phase: 0 },
        Clock { input: "clk_b".into(), half_period: 1, phase: 0 },
    ];
    let m_read = write(&nl_read, &opts_read).unwrap();
    well_formed(&m_read.btor2);
    assert_eq!(m_read.steps_per_cycle, 2, "clock read as data must fall back to square-wave model");
    assert!(lines(&m_read.btor2, "state").iter().any(|l| l.ends_with(" svlang_clock_phase")));
    assert_eq!(lines(&m_read.btor2, "constraint").len(), 2);

    // Direct output pass-through of a clock also falls back soundly.
    let passthrough_src = "\
module aligned_out_clk (
    input  logic clk_a, clk_b, d,
    output logic q_a, q_b, clk_out
);
    always_ff @(posedge clk_a) q_a <= d;
    always_ff @(posedge clk_b) q_b <= q_a;
    assign clk_out = clk_a;
endmodule
";
    let m_out = write(&netlist(passthrough_src), &opts_read).unwrap();
    assert_eq!(m_out.steps_per_cycle, 2);
}

#[test]
fn integer_ratio_full_period_multiclock_stepping_and_simulation() {
    // Helper: runs a compressed model (`base_src`) alongside the exact same RTL with an extra
    // clock-level observer (`assign clk_obs = clk_fast;`, forcing `HalfCycle`), stepping `HalfCycle`
    // through `r + k * stride` and asserting bit-for-bit identical `(q_fast, q_slow)` at every edge!
    let check_equiv = |base_src: &str,
                       obs_src: &str,
                       clocks: Vec<Clock>,
                       expected_steps_per_cycle: u32,
                       stride: usize,
                       rem: usize,
                       compressed_steps: usize| {
        let mut opts = Options::default();
        opts.trace_outputs = true;
        opts.clocks = clocks;
        let m_comp = write(&netlist(base_src), &opts).unwrap();
        well_formed(&m_comp.btor2);
        assert_eq!(m_comp.steps_per_cycle, expected_steps_per_cycle, "compressed steps_per_cycle mismatch");

        let m_half = write(&netlist(obs_src), &opts).unwrap();
        well_formed(&m_half.btor2);

        let mut sim_c = BtorSim::new(&m_comp.btor2);
        let mut sim_h = BtorSim::new(&m_half.btor2);

        // Advance `HalfCycle` over initial dead ticks `0..rem` (zero active clock edges).
        for _ in 0..rem {
            sim_h.eval(&[("ratio_mc.rst", 0), ("ratio_mc.d", 0xEE)]);
            sim_h.step();
        }
        for k in 0..compressed_steps {
            let rst = u64::from(k == 0);
            let d = (0x10 + k as u64) & 0xFF;
            sim_c.eval(&[("ratio_mc.rst", rst), ("ratio_mc.d", d)]);
            sim_h.eval(&[("ratio_mc.rst", rst), ("ratio_mc.d", d)]);
            assert_eq!(
                sim_c.out("ratio_mc.q_fast"),
                sim_h.out("ratio_mc.q_fast"),
                "step k={k}: q_fast diverged from HalfCycle"
            );
            assert_eq!(
                sim_c.out("ratio_mc.q_slow"),
                sim_h.out("ratio_mc.q_slow"),
                "step k={k}: q_slow diverged from HalfCycle"
            );
            assert_eq!(sim_c.bad_hits(), sim_h.bad_hits(), "step k={k}: bad_hits diverged from HalfCycle");
            sim_c.step();
            sim_h.step();
            // Advance `HalfCycle` across the `stride - 1` dead ticks between `r + k*S` and `r + (k+1)*S`.
            for _ in 1..stride {
                sim_h.eval(&[("ratio_mc.rst", 0), ("ratio_mc.d", 0xDD)]);
                sim_h.step();
            }
        }
        m_comp
    };

    let pos_pos_src = "\
module ratio_mc (
    input  logic       clk_fast,
    input  logic       clk_slow,
    input  logic       rst,
    input  logic [7:0] d,
    output logic [7:0] q_fast,
    output logic [7:0] q_slow
);
    always_ff @(posedge clk_fast) if (rst) q_fast <= 8'd0; else q_fast <= d;
    always_ff @(posedge clk_slow) if (rst) q_slow <= 8'd0; else q_slow <= d;
endmodule
";
    let pos_pos_obs = "\
module ratio_mc (
    input  logic       clk_fast,
    input  logic       clk_slow,
    input  logic       rst,
    input  logic [7:0] d,
    output logic [7:0] q_fast,
    output logic [7:0] q_slow,
    output logic       clk_obs
);
    always_ff @(posedge clk_fast) if (rst) q_fast <= 8'd0; else q_fast <= d;
    always_ff @(posedge clk_slow) if (rst) q_slow <= 8'd0; else q_slow <= d;
    assign clk_obs = clk_fast;
endmodule
";

    // Example 1: c1(1, 0, Pos) + c2(1, 0, Pos) -> S=2, r=0, lcm=1 (`steps_per_cycle == 1`, zero phase latch).
    let m1 = check_equiv(
        pos_pos_src,
        pos_pos_obs,
        vec![
            Clock { input: "clk_fast".into(), half_period: 1, phase: 0 },
            Clock { input: "clk_slow".into(), half_period: 1, phase: 0 },
        ],
        1,
        2,
        0,
        8,
    );
    assert!(!lines(&m1.btor2, "state").iter().any(|l| l.ends_with(" svlang_clock_phase")));

    // Example 2: c1(1, 0, Pos) [off=0] + c2(2, 1, Pos) [off=2] -> S=2, r=0, P1=1/off=0, P2=2/off=1, lcm=2!
    let m2 = check_equiv(
        pos_pos_src,
        pos_pos_obs,
        vec![
            Clock { input: "clk_fast".into(), half_period: 1, phase: 0 },
            Clock { input: "clk_slow".into(), half_period: 2, phase: 1 },
        ],
        1,
        2,
        0,
        10,
    );
    let phase_line = lines(&m2.btor2, "state")
        .into_iter()
        .find(|l| l.ends_with(" svlang_clock_phase"))
        .expect("compressed 1:2 needs 1-bit phase counter");
    let phase_sort_id = phase_line.split_whitespace().nth(2).unwrap();
    let sort_line = lines(&m2.btor2, "sort").into_iter().find(|l| l.starts_with(&format!("{phase_sort_id} "))).unwrap();
    assert!(sort_line.contains("sort bitvec 1"), "expected 1-bit phase counter (lcm=2), got: {sort_line}");
    assert!(lines(&m2.btor2, "constraint").is_empty(), "full-period stepping emits zero clock level constraints");

    // Example 3: c1(1, 0, Pos) [off=0] + c2(2, 0, Pos) [off=1] -> diff=1 -> S=1 -> MUST stay HalfCycle!
    // Preserves non-simultaneity (c1 fires at t=0,2,4,...; c2 fires at t=1,5,9,...).
    let m3 = check_equiv(
        pos_pos_src,
        pos_pos_obs,
        vec![
            Clock { input: "clk_fast".into(), half_period: 1, phase: 0 },
            Clock { input: "clk_slow".into(), half_period: 2, phase: 0 },
        ],
        2,
        1,
        0,
        10,
    );
    assert_eq!(lines(&m3.btor2, "constraint").len(), 2, "S=1 must stay HalfCycle with 2 clock constraints");

    // Example 4: c1(2, 0, Pos) [full=4, off=1] + c2(4, 0, Pos) [full=8, off=3] -> S=2, r=1,
    // P1=2/off=0, P2=4/off=1, lcm=4 (`steps_per_cycle == 2` instead of `4`), preserving alternating edges!
    let m4 = check_equiv(
        pos_pos_src,
        pos_pos_obs,
        vec![
            Clock { input: "clk_fast".into(), half_period: 2, phase: 0 },
            Clock { input: "clk_slow".into(), half_period: 4, phase: 0 },
        ],
        2,
        2,
        1,
        12,
    );
    assert!(lines(&m4.btor2, "constraint").is_empty(), "S=2 compressed model emits zero clock level constraints");

    // Example 5: Mixed single-edge polarities (`posedge clk_fast` + `negedge clk_slow`):
    // - c1(1, 0, Pos) [off=0] + c2(1, 1, Neg) [off=0] -> S=2, r=0, lcm=1 (`steps_per_cycle == 1`)!
    // - c1(2, 0, Pos) [off=1] + c2(2, 0, Neg) [off=3] -> S=2, r=1, P1=2/off=0, P2=2/off=1, lcm=2 (`steps_per_cycle == 2`)!
    let pos_neg_src = "\
module ratio_mc (
    input  logic       clk_fast,
    input  logic       clk_slow,
    input  logic       rst,
    input  logic [7:0] d,
    output logic [7:0] q_fast,
    output logic [7:0] q_slow
);
    always_ff @(posedge clk_fast) if (rst) q_fast <= 8'd0; else q_fast <= d;
    always_ff @(negedge clk_slow) if (rst) q_slow <= 8'd0; else q_slow <= d;
endmodule
";
    let pos_neg_obs = "\
module ratio_mc (
    input  logic       clk_fast,
    input  logic       clk_slow,
    input  logic       rst,
    input  logic [7:0] d,
    output logic [7:0] q_fast,
    output logic [7:0] q_slow,
    output logic       clk_obs
);
    always_ff @(posedge clk_fast) if (rst) q_fast <= 8'd0; else q_fast <= d;
    always_ff @(negedge clk_slow) if (rst) q_slow <= 8'd0; else q_slow <= d;
    assign clk_obs = clk_fast;
endmodule
";
    let m5a = check_equiv(
        pos_neg_src,
        pos_neg_obs,
        vec![
            Clock { input: "clk_fast".into(), half_period: 1, phase: 0 },
            Clock { input: "clk_slow".into(), half_period: 1, phase: 1 },
        ],
        1,
        2,
        0,
        8,
    );
    assert!(!lines(&m5a.btor2, "state").iter().any(|l| l.ends_with(" svlang_clock_phase")));

    let m5b = check_equiv(
        pos_neg_src,
        pos_neg_obs,
        vec![
            Clock { input: "clk_fast".into(), half_period: 2, phase: 0 },
            Clock { input: "clk_slow".into(), half_period: 2, phase: 0 },
        ],
        2,
        2,
        1,
        8,
    );
    assert!(lines(&m5b.btor2, "constraint").is_empty());

    // Inter-edge soundness guards on stride-`S` compression:
    // (a) Compressible multi-clock `(1,0)+(2,1)` with an `always_latch` MUST fall back to `HalfCycle` (`steps_per_cycle == 2`).
    let mut guard_opts = Options::default();
    guard_opts.clocks = vec![
        Clock { input: "clk_fast".into(), half_period: 1, phase: 0 },
        Clock { input: "clk_slow".into(), half_period: 2, phase: 1 },
    ];
    let latch_mc = netlist(
        "module latch_mc(input logic clk_fast, clk_slow, en, d, output logic qf, qs, ql);\n\
           always_ff @(posedge clk_fast) qf <= d;\n\
           always_ff @(posedge clk_slow) qs <= d;\n\
           always_latch if (en) ql <= d;\n\
         endmodule\n",
    );
    let m_latch_mc = write(&latch_mc, &guard_opts).unwrap();
    well_formed(&m_latch_mc.btor2);
    assert_eq!(m_latch_mc.steps_per_cycle, 2, "always_latch must prevent stride-S compression");
    assert_eq!(lines(&m_latch_mc.btor2, "constraint").len(), 2);

    // (b) Compressible multi-clock `(1,0)+(2,1)` with `always_comb assert` + clocked `assume` MUST fall back to `HalfCycle`.
    let unclk_mc = netlist(
        "module unclk_mc(input logic clk_fast, clk_slow, d, output logic qf, qs);\n\
           always_ff @(posedge clk_fast) qf <= d;\n\
           always_ff @(posedge clk_slow) qs <= d;\n\
           always @(posedge clk_fast) m_clk: assume (d);\n\
           always_comb a_comb: assert (qf == qf);\n\
         endmodule\n",
    );
    let m_unclk_mc = write(&unclk_mc, &guard_opts).unwrap();
    well_formed(&m_unclk_mc.btor2);
    assert_eq!(m_unclk_mc.steps_per_cycle, 2, "unclocked check + clocked assume must prevent stride-S compression");
    assert_eq!(
        lines(&m_unclk_mc.btor2, "constraint").iter().filter(|l| l.ends_with(" svlang_clock")).count(),
        2,
        "HalfCycle fallback must emit 2 clock wave constraints"
    );
}

#[test]
fn free_async_cdc_mode_interleaving_progress_fairness_and_diagnostics() {
    // 1. Unsynchronized multi-bit counter across two async clock domains:
    //    `FreeAsync` exposes the unsynchronized jump bug in 1-step-per-edge interleaving!
    let buggy_cdc = "\
module cdc_bug (
    input  logic       clk_a,
    input  logic       clk_b,
    input  logic       rst,
    output logic [3:0] cnt_a,
    output logic [3:0] snap_b,
    output logic [3:0] prev_b
);
    always_ff @(posedge clk_a or posedge rst) begin
        if (rst) cnt_a <= 4'd0;
        else     cnt_a <= cnt_a + 4'd1;
    end
    always_ff @(posedge clk_b or posedge rst) begin
        if (rst) begin
            snap_b <= 4'd0;
            prev_b <= 4'd0;
        end else begin
            snap_b <= cnt_a;
            prev_b <= snap_b;
        end
    end
    // Claims snap_b changes by at most 1 per clk_b edge (FALSE when clk_a ticks twice per clk_b!)
    always @(posedge clk_b) a_step1: assert (rst || (snap_b - prev_b) <= 4'd1);
endmodule
";
    let nl_bug = netlist(buggy_cdc);
    let mut opts = Options::default();
    opts.async_clock_groups = vec![vec!["clk_a".into()], vec!["clk_b".into()]];
    let m_bug = write(&nl_bug, &opts).unwrap();
    well_formed(&m_bug.btor2);
    assert_eq!(m_bug.steps_per_cycle, 1);
    let inputs = lines(&m_bug.btor2, "input");
    assert!(inputs.iter().any(|l| l.ends_with(" svlang_tick_clk_a")), "{inputs:?}");
    assert!(inputs.iter().any(|l| l.ends_with(" svlang_tick_clk_b")), "{inputs:?}");
    assert!(
        lines(&m_bug.btor2, "constraint").iter().any(|l| l.ends_with(" svlang_async_progress")),
        "pure FreeAsync must emit progress constraint:\n{}",
        m_bug.btor2
    );
    assert!(!lines(&m_bug.btor2, "state").iter().any(|l| l.ends_with(" svlang_clock_phase")));

    // Simulate: (0,0) violates progress constraint; (1,0), (1,0), (0,1), (0,1) hits the unsynchronized CDC bug!
    let mut sim = BtorSim::new(&m_bug.btor2);
    sim.eval(&[("cdc_bug.rst", 1), ("svlang_tick_clk_a", 0), ("svlang_tick_clk_b", 0)]);
    assert!(!sim.constraints_ok(), "both ticks=0 must violate async_progress constraint");
    // Reset step (both tick or one ticks with async rst=1)
    sim.eval(&[("cdc_bug.rst", 1), ("svlang_tick_clk_a", 1), ("svlang_tick_clk_b", 1)]);
    assert!(sim.constraints_ok());
    sim.step();
    // clk_a ticks twice while clk_b is idle -> cnt_a becomes 2 while snap_b stays 0!
    for _ in 0..2 {
        sim.eval(&[("cdc_bug.rst", 0), ("svlang_tick_clk_a", 1), ("svlang_tick_clk_b", 0)]);
        assert!(sim.constraints_ok() && sim.bad_hits().is_empty());
        sim.step();
    }
    // Now clk_b ticks: cnt_a is 2 while snap_b is 0 -> snap_b captures 2, and next clk_b edge fails `a_step1`!
    sim.eval(&[("cdc_bug.rst", 0), ("svlang_tick_clk_a", 0), ("svlang_tick_clk_b", 1)]);
    assert!(sim.constraints_ok());
    assert_eq!(sim.out("cdc_bug.cnt_a"), 2);
    assert_eq!(sim.out("cdc_bug.snap_b"), 0);
    sim.step();
    sim.eval(&[("cdc_bug.rst", 0), ("svlang_tick_clk_a", 0), ("svlang_tick_clk_b", 1)]);
    assert!(sim.constraints_ok());
    assert!(sim.bad_hits().iter().any(|b| b == "cdc_bug.a_step1"), "expected CDC bug hit, got {:?}", sim.bad_hits());

    // 2. Synchronized 2-FF Gray-code CDC with single-step handshake (req/ack):
    //    `gray_a` changes by at most 1 bit per acknowledged step, so 2-FF `gray_sync2` preserves
    //    `$countones(gray_sync2 ^ prev_gray_b) <= 1` across arbitrary async interleavings!
    let safe_cdc = "\
module cdc_gray (
    input  logic       clk_a,
    input  logic       clk_b,
    input  logic       rst,
    output logic [3:0] gray_a,
    output logic [3:0] gray_sync2
);
    logic [3:0] cnt_a;
    logic [3:0] gray_sync1, prev_gray_b;
    logic       req_a, ack_a1, ack_a2;
    logic       req_b1, req_b2, ack_b;

    always_ff @(posedge clk_a or posedge rst) begin
        if (rst) begin
            cnt_a  <= 4'd0;
            gray_a <= 4'd0;
            req_a  <= 1'b0;
            ack_a1 <= 1'b0;
            ack_a2 <= 1'b0;
        end else begin
            ack_a1 <= ack_b;
            ack_a2 <= ack_a1;
            if (req_a == ack_a2) begin
                cnt_a  <= cnt_a + 4'd1;
                gray_a <= (cnt_a + 4'd1) ^ ((cnt_a + 4'd1) >> 1);
                req_a  <= ~req_a;
            end
        end
    end
    always_ff @(posedge clk_b or posedge rst) begin
        if (rst) begin
            req_b1      <= 1'b0;
            req_b2      <= 1'b0;
            ack_b       <= 1'b0;
            gray_sync1  <= 4'd0;
            gray_sync2  <= 4'd0;
            prev_gray_b <= 4'd0;
        end else begin
            req_b1      <= req_a;
            req_b2      <= req_b1;
            ack_b       <= req_b2;
            gray_sync1  <= gray_a;
            gray_sync2  <= gray_sync1;
            prev_gray_b <= gray_sync2;
        end
    end
    always @(posedge clk_b) a_gray_1bit: assert (rst || $countones(gray_sync2 ^ prev_gray_b) <= 32'd1);
endmodule
";
    let nl_safe = netlist(safe_cdc);
    let m_safe = write(&nl_safe, &opts).unwrap();
    well_formed(&m_safe.btor2);
    let mut sim_safe = BtorSim::new(&m_safe.btor2);
    sim_safe.eval(&[("cdc_gray.rst", 1), ("svlang_tick_clk_a", 1), ("svlang_tick_clk_b", 1)]);
    sim_safe.step();
    let schedule = [(1, 0), (1, 0), (0, 1), (1, 1), (0, 1), (0, 1), (1, 0), (0, 1), (1, 1), (1, 0), (0, 1), (0, 1)];
    for &(ta, tb) in &schedule {
        sim_safe.eval(&[("cdc_gray.rst", 0), ("svlang_tick_clk_a", ta), ("svlang_tick_clk_b", tb)]);
        assert!(sim_safe.constraints_ok());
        assert!(sim_safe.bad_hits().is_empty(), "synchronized Gray CDC invariant failed: {:?}", sim_safe.bad_hits());
        sim_safe.step();
    }

    // 3. Liveness fairness in `FreeAsync`: emits `fair` line for EVERY async domain!
    let mut nl_live = netlist(
        "module cdc_live(input logic clk_a, clk_b, req, gnt);\n\
           p_live: assert property (@(posedge clk_a) req |-> @(posedge clk_b) s_eventually gnt);\n\
         endmodule\n",
    );
    nl_live.compile_properties(&Default::default());
    let m_live = write(&nl_live, &opts).unwrap();
    well_formed(&m_live.btor2);
    let fairs = lines(&m_live.btor2, "fair");
    assert!(fairs.iter().any(|l| l.ends_with(" svlang_async_fair_clk_a")), "{fairs:?}");
    assert!(fairs.iter().any(|l| l.ends_with(" svlang_async_fair_clk_b")), "{fairs:?}");

    // 4. Synchronous sub-group inside `async_clock_groups`: `clk_a` and `clk_a2` share one tick input!
    let grp_nl = netlist(
        "module cdc_grp(input logic clk_a, clk_a2, clk_b, d, output logic q1, q2, qb);\n\
           always_ff @(posedge clk_a)  q1 <= d;\n\
           always_ff @(posedge clk_a2) q2 <= d;\n\
           always_ff @(posedge clk_b)  qb <= q1;\n\
         endmodule\n",
    );
    let mut grp_opts = Options::default();
    grp_opts.async_clock_groups = vec![vec!["clk_a".into(), "clk_a2".into()], vec!["clk_b".into()]];
    let m_grp = write(&grp_nl, &grp_opts).unwrap();
    well_formed(&m_grp.btor2);
    let grp_inputs = lines(&m_grp.btor2, "input");
    assert!(grp_inputs.iter().any(|l| l.ends_with(" svlang_tick_clk_a")), "{grp_inputs:?}");
    assert!(!grp_inputs.iter().any(|l| l.ends_with(" svlang_tick_clk_a2")), "{grp_inputs:?}");
    assert!(grp_inputs.iter().any(|l| l.ends_with(" svlang_tick_clk_b")), "{grp_inputs:?}");

    // 5. `async_progress: false` omits progress constraint; mixed deterministic + FreeAsync
    //    emits `svlang_tick_det` gating the deterministic group AND includes it in `async_progress`
    //    and `fair`, so deterministic stepping never caps `FreeAsync` clock frequencies!
    let mut no_prog = opts.clone();
    no_prog.async_progress = false;
    let m_noprog = write(&nl_bug, &no_prog).unwrap();
    assert!(!lines(&m_noprog.btor2, "constraint").iter().any(|l| l.ends_with(" svlang_async_progress")));

    // Mixed deterministic `clk_a` + `FreeAsync` `clk_b`: counter on `clk_b` sampled into `clk_a`!
    // If `clk_a` stepped unconditionally, `clk_b` could tick at most once per `clk_a` edge and
    // `a_step1` would be FALSELY PROVED. With `svlang_tick_det`, `clk_b` can tick twice while
    // `svlang_tick_det == 0`, exposing the CDC bug!
    let mixed_cdc = "\
module mixed_cdc (
    input  logic       clk_a,
    input  logic       clk_b,
    input  logic       rst,
    output logic [3:0] cnt_b,
    output logic [3:0] snap_a,
    output logic [3:0] prev_a
);
    always_ff @(posedge clk_b or posedge rst) begin
        if (rst) cnt_b <= 4'd0;
        else     cnt_b <= cnt_b + 4'd1;
    end
    always_ff @(posedge clk_a or posedge rst) begin
        if (rst) begin
            snap_a <= 4'd0;
            prev_a <= 4'd0;
        end else begin
            snap_a <= cnt_b;
            prev_a <= snap_a;
        end
    end
    always @(posedge clk_a) a_step1: assert (rst || (snap_a - prev_a) <= 4'd1);
endmodule
";
    let mut mixed_opts = Options::default();
    mixed_opts.clocks = vec![Clock { input: "clk_a".into(), half_period: 1, phase: 0 }];
    mixed_opts.async_clock_groups = vec![vec!["clk_b".into()]];
    let m_mixed = write(&netlist(mixed_cdc), &mixed_opts).unwrap();
    well_formed(&m_mixed.btor2);
    assert_eq!(m_mixed.steps_per_cycle, 1);
    let m_inputs = lines(&m_mixed.btor2, "input");
    assert!(m_inputs.iter().any(|l| l.ends_with(" svlang_tick_det")), "{m_inputs:?}");
    assert!(m_inputs.iter().any(|l| l.ends_with(" svlang_tick_clk_b")), "{m_inputs:?}");
    assert!(
        lines(&m_mixed.btor2, "constraint").iter().any(|l| l.ends_with(" svlang_async_progress")),
        "mixed mode must emit progress constraint covering tick_det | tick_clk_b"
    );
    let mut sim_mix = BtorSim::new(&m_mixed.btor2);
    sim_mix.eval(&[("mixed_cdc.rst", 1), ("svlang_tick_det", 0), ("svlang_tick_clk_b", 0)]);
    assert!(!sim_mix.constraints_ok(), "both tick_det=0 and tick_clk_b=0 must violate async_progress");
    sim_mix.eval(&[("mixed_cdc.rst", 1), ("svlang_tick_det", 1), ("svlang_tick_clk_b", 1)]);
    assert!(sim_mix.constraints_ok());
    sim_mix.step();
    // Tick FreeAsync `clk_b` twice while deterministic `clk_a` (`tick_det`) is stalled!
    for _ in 0..2 {
        sim_mix.eval(&[("mixed_cdc.rst", 0), ("svlang_tick_det", 0), ("svlang_tick_clk_b", 1)]);
        assert!(sim_mix.constraints_ok() && sim_mix.bad_hits().is_empty());
        sim_mix.step();
    }
    sim_mix.eval(&[("mixed_cdc.rst", 0), ("svlang_tick_det", 1), ("svlang_tick_clk_b", 0)]);
    assert_eq!(sim_mix.out("mixed_cdc.cnt_b"), 2);
    assert_eq!(sim_mix.out("mixed_cdc.snap_a"), 0);
    sim_mix.step();
    sim_mix.eval(&[("mixed_cdc.rst", 0), ("svlang_tick_det", 1), ("svlang_tick_clk_b", 0)]);
    assert!(
        sim_mix.bad_hits().iter().any(|b| b == "mixed_cdc.a_step1"),
        "mixed deterministic + FreeAsync must expose CDC bug when async clock overtakes det clock: {:?}",
        sim_mix.bad_hits()
    );

    // Mixed deterministic + FreeAsync liveness emits `fair` for BOTH `det` and `clk_b`!
    let m_mix_live = write(&nl_live, &mixed_opts).unwrap();
    well_formed(&m_mix_live.btor2);
    let mix_fairs = lines(&m_mix_live.btor2, "fair");
    assert!(mix_fairs.iter().any(|l| l.ends_with(" svlang_async_fair_det")), "{mix_fairs:?}");
    assert!(mix_fairs.iter().any(|l| l.ends_with(" svlang_async_fair_clk_b")), "{mix_fairs:?}");

    // Mixed multi-clock deterministic (`clk_a` + `clk_a2` with phase counter) + FreeAsync `clk_b`:
    // `svlang_clock_phase` must hold when `svlang_tick_det == 0` and advance only when `svlang_tick_det == 1`!
    let mut mixed_multi_opts = Options::default();
    mixed_multi_opts.clocks = vec![
        Clock { input: "clk_a".into(), half_period: 1, phase: 0 },
        Clock { input: "clk_a2".into(), half_period: 2, phase: 1 },
    ];
    mixed_multi_opts.async_clock_groups = vec![vec!["clk_b".into()]];
    let m_mix_multi = write(&grp_nl, &mixed_multi_opts).unwrap();
    well_formed(&m_mix_multi.btor2);
    let mut sim_mm = BtorSim::new(&m_mix_multi.btor2);
    sim_mm.eval(&[("cdc_grp.d", 1), ("svlang_tick_det", 0), ("svlang_tick_clk_b", 1)]);
    assert_eq!(sim_mm.out("svlang_clock_phase"), 0);
    sim_mm.step();
    sim_mm.eval(&[("cdc_grp.d", 1), ("svlang_tick_det", 1), ("svlang_tick_clk_b", 0)]);
    assert_eq!(sim_mm.out("svlang_clock_phase"), 0, "phase must hold when tick_det=0");
    sim_mm.step();
    sim_mm.eval(&[("cdc_grp.d", 1), ("svlang_tick_det", 0), ("svlang_tick_clk_b", 1)]);
    assert_eq!(sim_mm.out("svlang_clock_phase"), 1, "phase must advance when tick_det=1");

    // 6. Overlapping `options.clocks` + `options.async_clock_groups` validation:
    // (a) Standard SDC single-clock async groups with differing periods in `options.clocks` -> ALLOWED.
    let mut sdc_opts = Options::default();
    sdc_opts.clocks = vec![
        Clock { input: "clk_a".into(), half_period: 10, phase: 0 },
        Clock { input: "clk_b".into(), half_period: 13, phase: 0 },
    ];
    sdc_opts.async_clock_groups = vec![vec!["clk_a".into()], vec!["clk_b".into()]];
    well_formed(&write(&nl_bug, &sdc_opts).unwrap().btor2);

    // (b) Multi-clock async group with IDENTICAL `(half_period, phase)` in `options.clocks` -> ALLOWED.
    let mut same_sched = Options::default();
    same_sched.clocks = vec![
        Clock { input: "clk_a".into(), half_period: 2, phase: 1 },
        Clock { input: "clk_a2".into(), half_period: 2, phase: 1 },
        Clock { input: "clk_b".into(), half_period: 5, phase: 0 },
    ];
    same_sched.async_clock_groups = vec![vec!["clk_a".into(), "clk_a2".into()], vec!["clk_b".into()]];
    well_formed(&write(&grp_nl, &same_sched).unwrap().btor2);

    // (c) `half_period == 0` in `options.clocks` for an async clock -> `Fail::Rejected`.
    let mut zero_hp = sdc_opts.clone();
    zero_hp.clocks[0].half_period = 0;
    let e_zero = write(&nl_bug, &zero_hp).unwrap_err();
    assert!(matches!(e_zero, Fail::Rejected(_)) && e_zero.message().contains("half period of 0"), "{e_zero:?}");

    // (d) Multi-clock async group with CONFLICTING `(half_period, phase)` -> `Fail::Unsupported`.
    let mut conflict_sched = same_sched.clone();
    conflict_sched.clocks[1].half_period = 4;
    let e_conf = write(&grp_nl, &conflict_sched).unwrap_err();
    assert!(
        matches!(e_conf, Fail::Unsupported(_)) && e_conf.message().contains("different deterministic schedules"),
        "{e_conf:?}"
    );

    // (e) Multi-clock async group where one clock has non-default `(2, 0)` and sibling is undeclared -> `Fail::Unsupported`.
    let mut partial_sched = Options::default();
    partial_sched.clocks = vec![Clock { input: "clk_a".into(), half_period: 2, phase: 0 }];
    partial_sched.async_clock_groups = vec![vec!["clk_a".into(), "clk_a2".into()], vec!["clk_b".into()]];
    let e_part = write(&grp_nl, &partial_sched).unwrap_err();
    assert!(
        matches!(e_part, Fail::Unsupported(_)) && e_part.message().contains("non-default deterministic schedule"),
        "{e_part:?}"
    );

    // 7. Inter-edge `async_progress` auto-disable:
    // (a) Design containing an `always_latch` auto-disables `async_progress` with an explanatory note.
    let latch_cdc = netlist(
        "module latch_cdc(input logic clk_a, clk_b, en, d, output logic qa, qb, ql);\n\
           always_ff @(posedge clk_a) qa <= d;\n\
           always_ff @(posedge clk_b) qb <= qa;\n\
           always_latch if (en) ql <= d;\n\
         endmodule\n",
    );
    let m_latch = write(&latch_cdc, &opts).unwrap();
    well_formed(&m_latch.btor2);
    assert!(!lines(&m_latch.btor2, "constraint").iter().any(|l| l.ends_with(" svlang_async_progress")));
    assert!(m_latch.notes.iter().any(|n| n.contains("async_progress")), "{:?}", m_latch.notes);

    // (b) Design combining an unclocked check with a clocked assumption auto-disables `async_progress`.
    let unclk_cdc = netlist(
        "module unclk_cdc(input logic clk_a, clk_b, d, output logic qa, qb);\n\
           always_ff @(posedge clk_a) qa <= d;\n\
           always_ff @(posedge clk_b) qb <= qa;\n\
           always @(posedge clk_a) m_clk: assume (d);\n\
           always_comb a_comb: assert (qa == qa);\n\
         endmodule\n",
    );
    let m_unclk = write(&unclk_cdc, &opts).unwrap();
    well_formed(&m_unclk.btor2);
    assert!(!lines(&m_unclk.btor2, "constraint").iter().any(|l| l.ends_with(" svlang_async_progress")));
    assert!(m_unclk.notes.iter().any(|n| n.contains("async_progress")), "{:?}", m_unclk.notes);

    // 8. Fail-closed diagnostics for `FreeAsync`:
    // (a) Clock read combinationally as data -> `Fail::Unsupported` with `file:line:col` provenance.
    let bad_data = lower_trees(
        &[sv_syntax::parse_source(
            "module bad_data(input logic clk_a, clk_b, d, output logic q_a, q_b, y);\n\
               always_ff @(posedge clk_a) q_a <= d;\n\
               always_ff @(posedge clk_b) q_b <= q_a;\n\
               assign y = clk_a & d;\n\
             endmodule\n",
            "cdc_data.sv",
            Default::default(),
        )],
        &[],
        &[],
        &LowerConfig::default(),
    )
    .unwrap_netlist();
    let e_data = write(&bad_data, &opts).unwrap_err();
    assert!(matches!(e_data, Fail::Unsupported(_)), "expected Unsupported, got {e_data:?}");
    assert_eq!(e_data.loc().map(|(f, l, _)| (f, l)), Some(("cdc_data.sv", 4)), "{e_data}");
    assert!(e_data.message().contains("read combinationally as data"), "{e_data}");

    // (b) `Edge::AnyEdge` on a FreeAsync clock -> `Fail::Unsupported` with provenance.
    let mut bad_any = lower_trees(
        &[sv_syntax::parse_source(
            "module bad_any(input logic clk_a, clk_b, a, b);\n\
               p: assert property (@(edge clk_a) a |-> @(posedge clk_b) b);\n\
             endmodule\n",
            "cdc_any.sv",
            Default::default(),
        )],
        &[],
        &[],
        &LowerConfig::default(),
    )
    .unwrap_netlist();
    bad_any.compile_properties(&Default::default());
    let e_any = write(&bad_any, &opts).unwrap_err();
    assert!(matches!(e_any, Fail::Unsupported(_)), "expected Unsupported, got {e_any:?}");
    assert!(e_any.message().contains("dual-edge"), "{e_any}");

    // (c) Mixed posedge and negedge on a FreeAsync clock -> `Fail::Unsupported` with provenance.
    let bad_mix = lower_trees(
        &[sv_syntax::parse_source(
            "module bad_mix(input logic clk_a, clk_b, d, output logic p, n, q);\n\
               always_ff @(posedge clk_a) p <= d;\n\
               always_ff @(negedge clk_a) n <= d;\n\
               always_ff @(posedge clk_b) q <= p;\n\
             endmodule\n",
            "cdc_mix.sv",
            Default::default(),
        )],
        &[],
        &[],
        &LowerConfig::default(),
    )
    .unwrap_netlist();
    let e_mix = write(&bad_mix, &opts).unwrap_err();
    assert!(matches!(e_mix, Fail::Unsupported(_)), "expected Unsupported, got {e_mix:?}");
    assert_eq!(e_mix.loc().map(|(f, l, _)| (f, l)), Some(("cdc_mix.sv", 3)), "{e_mix}");
    assert!(e_mix.message().contains("cannot mix posedge and negedge"), "{e_mix}");

    // (d) Duplicate clock across two `async_clock_groups` vs within the same group -> distinct `Fail::Rejected`.
    let mut dup_opts = Options::default();
    dup_opts.async_clock_groups = vec![vec!["clk_a".into()], vec!["clk_a".into(), "clk_b".into()]];
    let e_dup = write(&nl_bug, &dup_opts).unwrap_err();
    assert!(matches!(e_dup, Fail::Rejected(_)), "expected Rejected, got {e_dup:?}");
    assert!(e_dup.message().contains("more than one async_clock_groups"), "{e_dup}");

    let mut dup_same_opts = Options::default();
    dup_same_opts.async_clock_groups = vec![vec!["clk_a".into(), "clk_a".into()], vec!["clk_b".into()]];
    let e_dup_same = write(&nl_bug, &dup_same_opts).unwrap_err();
    assert!(matches!(e_dup_same, Fail::Rejected(_)), "expected Rejected, got {e_dup_same:?}");
    assert!(e_dup_same.message().contains("same async_clock_groups"), "{e_dup_same}");

    // (e) Gated/computed clock `gclk = clk_a & en` derived from a `FreeAsync`-declared input with
    //     overlapping `options.clocks = [clk_a]` MUST fail closed with `Fail::Unsupported`!
    let bad_gated = lower_trees(
        &[sv_syntax::parse_source(
            "module bad_gated(input logic clk_a, clk_b, en, d, output logic q_g, q_b);\n\
               logic gclk;\n\
               assign gclk = clk_a & en;\n\
               always_ff @(posedge gclk)  q_g <= d;\n\
               always_ff @(posedge clk_b) q_b <= q_g;\n\
             endmodule\n",
            "cdc_gated.sv",
            Default::default(),
        )],
        &[],
        &[],
        &LowerConfig::default(),
    )
    .unwrap_netlist();
    let mut gated_opts = Options::default();
    gated_opts.clocks = vec![Clock { input: "clk_a".into(), half_period: 1, phase: 0 }];
    gated_opts.async_clock_groups = vec![vec!["clk_a".into()], vec!["clk_b".into()]];
    let e_gated = write(&bad_gated, &gated_opts).unwrap_err();
    assert!(matches!(e_gated, Fail::Unsupported(_)), "expected Unsupported, got {e_gated:?}");
    assert_eq!(e_gated.loc().map(|(f, l, _)| (f, l)), Some(("cdc_gated.sv", 3)), "{e_gated}");
    assert!(e_gated.message().contains("read combinationally as data"), "{e_gated}");
}

#[test]
fn transparent_async_reset_same_step_sync_chain_free_async_computed_and_loop_rejection() {
    // 1. Standard register + 2-FF async reset synchronizer + cascaded async reset + $past:
    let nl = netlist(
        "module arst_tr (\n\
           input  logic       clk,\n\
           input  logic       arst,\n\
           input  logic [7:0] d,\n\
           output logic [7:0] q,\n\
           output logic       sync_q1,\n\
           output logic       sync_q2,\n\
           output logic [7:0] q_casc\n\
         );\n\
           always_ff @(posedge clk or posedge arst)\n\
             if (arst) q <= 8'h5A;\n\
             else      q <= d;\n\
           always_ff @(posedge clk or posedge arst)\n\
             if (arst) begin\n\
               sync_q1 <= 1'b1;\n\
               sync_q2 <= 1'b1;\n\
             end else begin\n\
               sync_q1 <= 1'b0;\n\
               sync_q2 <= sync_q1;\n\
             end\n\
           always_ff @(posedge clk or posedge sync_q1)\n\
             if (sync_q1) q_casc <= 8'h33;\n\
             else         q_casc <= d;\n\
         endmodule\n",
    );
    let mut opts = Options::default();
    opts.transparent_async_reset = true;
    opts.trace_outputs = true;
    opts.zero_init = true;
    let m = write(&nl, &opts).unwrap();
    well_formed(&m.btor2);
    // Backing states carry `$arst` suffix; trace outputs carry exact RTL names.
    assert!(m.btor2.lines().any(|l| l.contains(" state ") && l.ends_with(" arst_tr.q$arst")), "{}", m.btor2);
    assert!(
        m.btor2.lines().any(|l| l.starts_with("") && l.contains(" output ") && l.ends_with(" arst_tr.q")),
        "{}",
        m.btor2
    );

    let mut sim = BtorSim::new(&m.btor2);
    // Step 0: arst=0, d=0x11 -> q=0 (init), sync_q1=0, sync_q2=0, q_casc=0
    sim.eval(&[("arst_tr.arst", 0), ("arst_tr.d", 0x11)]);
    assert_eq!(sim.out("arst_tr.q"), 0x00);
    assert_eq!(sim.out("arst_tr.sync_q1"), 0);
    assert_eq!(sim.out("arst_tr.sync_q2"), 0);
    assert_eq!(sim.out("arst_tr.q_casc"), 0x00);
    sim.step();

    // Step 1: arst=0, d=0x22 -> q=0x11 (clocked from step 0)
    sim.eval(&[("arst_tr.arst", 0), ("arst_tr.d", 0x22)]);
    assert_eq!(sim.out("arst_tr.q"), 0x11);
    assert_eq!(sim.out("arst_tr.q_casc"), 0x11);
    sim.step();

    // Step 2: arst=1 -> IMMEDIATELY on step 2 (zero delay!), q=0x5A, sync_q1=1, sync_q2=1, AND cascaded q_casc=0x33!
    sim.eval(&[("arst_tr.arst", 1), ("arst_tr.d", 0x99)]);
    assert_eq!(sim.out("arst_tr.q"), 0x5A, "q must assert reset immediately in same step");
    assert_eq!(sim.out("arst_tr.sync_q1"), 1, "sync_q1 must assert reset immediately");
    assert_eq!(sim.out("arst_tr.sync_q2"), 1, "sync_q2 must assert reset immediately");
    assert_eq!(sim.out("arst_tr.q_casc"), 0x33, "cascaded q_casc must assert reset in same step");
    sim.step();

    // Step 3: arst=0 -> backing state captured reset value on step 2, so q stays 0x5A, sync_q1=1, sync_q2=1!
    sim.eval(&[("arst_tr.arst", 0), ("arst_tr.d", 0x77)]);
    assert_eq!(sim.out("arst_tr.q"), 0x5A, "q must hold reset value at t+1 after arst deasserts");
    assert_eq!(sim.out("arst_tr.sync_q1"), 1);
    assert_eq!(sim.out("arst_tr.sync_q2"), 1);
    assert_eq!(sim.out("arst_tr.q_casc"), 0x33);
    sim.step();

    // Step 4: arst=0 -> clocked update from step 3 takes effect (q=0x77, sync_q1=0, sync_q2=1)
    sim.eval(&[("arst_tr.arst", 0), ("arst_tr.d", 0x88)]);
    assert_eq!(sim.out("arst_tr.q"), 0x77);
    assert_eq!(sim.out("arst_tr.sync_q1"), 0);
    assert_eq!(sim.out("arst_tr.sync_q2"), 1);

    // 2. FreeAsync clock + transparent_async_reset: arst asserts q immediately even when tick == 0!
    let nl_fa = netlist(
        "module fa_arst (\n\
           input  logic       clk_a,\n\
           input  logic       clk_b,\n\
           input  logic       arst,\n\
           input  logic [7:0] d,\n\
           output logic [7:0] qa,\n\
           output logic [7:0] qb\n\
         );\n\
           always_ff @(posedge clk_a or posedge arst)\n\
             if (arst) qa <= 8'hA5;\n\
             else      qa <= d;\n\
           always_ff @(posedge clk_b or posedge arst)\n\
             if (arst) qb <= 8'h0F;\n\
             else      qb <= qa;\n\
         endmodule\n",
    );
    let mut fa_opts = Options::default();
    fa_opts.async_clock_groups = vec![vec!["clk_a".into()], vec!["clk_b".into()]];
    fa_opts.transparent_async_reset = true;
    fa_opts.trace_outputs = true;
    fa_opts.zero_init = true;
    let m_fa = write(&nl_fa, &fa_opts).unwrap();
    well_formed(&m_fa.btor2);
    let mut sim_fa = BtorSim::new(&m_fa.btor2);
    // Tick clk_a once with arst=0, d=0x42
    sim_fa.eval(&[("svlang_tick_clk_a", 1), ("svlang_tick_clk_b", 0), ("fa_arst.arst", 0), ("fa_arst.d", 0x42)]);
    sim_fa.step();
    sim_fa.eval(&[("svlang_tick_clk_a", 0), ("svlang_tick_clk_b", 0), ("fa_arst.arst", 0), ("fa_arst.d", 0x99)]);
    assert_eq!(sim_fa.out("fa_arst.qa"), 0x42);
    // Now assert arst=1 with BOTH tick_clk_a=0 and tick_clk_b=0 -> immediate reset!
    sim_fa.eval(&[("svlang_tick_clk_a", 0), ("svlang_tick_clk_b", 0), ("fa_arst.arst", 1), ("fa_arst.d", 0x99)]);
    assert_eq!(sim_fa.out("fa_arst.qa"), 0xA5, "FreeAsync qa must reset immediately even with tick=0");
    assert_eq!(sim_fa.out("fa_arst.qb"), 0x0F, "FreeAsync qb must reset immediately even with tick=0");
    sim_fa.step();
    // Next step: arst=0, tick=0 -> still holds reset value!
    sim_fa.eval(&[("svlang_tick_clk_a", 0), ("svlang_tick_clk_b", 0), ("fa_arst.arst", 0), ("fa_arst.d", 0x99)]);
    assert_eq!(sim_fa.out("fa_arst.qa"), 0xA5);
    assert_eq!(sim_fa.out("fa_arst.qb"), 0x0F);

    // 3. Computed clock register + transparent_async_reset:
    let nl_cg = netlist(
        "module cg_arst (\n\
           input  logic       clk,\n\
           input  logic       en,\n\
           input  logic       arst,\n\
           input  logic [7:0] d,\n\
           output logic [7:0] q_ref,\n\
           output logic [7:0] q_g\n\
         );\n\
           logic gclk;\n\
           assign gclk = clk & en;\n\
           always_ff @(posedge clk or posedge arst)\n\
             if (arst) q_ref <= 8'hC3;\n\
             else      q_ref <= d;\n\
           always_ff @(posedge gclk or posedge arst)\n\
             if (arst) q_g <= 8'hC3;\n\
             else      q_g <= d;\n\
         endmodule\n",
    );
    let mut cg_opts = Options::default();
    cg_opts.clocks = vec![Clock { input: "clk".into(), half_period: 1, phase: 0 }];
    cg_opts.transparent_async_reset = true;
    cg_opts.trace_outputs = true;
    cg_opts.zero_init = true;
    let m_cg = write(&nl_cg, &cg_opts).unwrap();
    well_formed(&m_cg.btor2);
    let mut sim_cg = BtorSim::new(&m_cg.btor2);
    // Tick 0 (clk=0, en=1, arst=0, d=0x12) -> gclk=0
    sim_cg.eval(&[("cg_arst.clk", 0), ("cg_arst.en", 1), ("cg_arst.arst", 0), ("cg_arst.d", 0x12)]);
    sim_cg.step();
    // Tick 1 (clk=1, en=1, arst=0, d=0x12) -> posedge gclk fires -> q_g=0x12
    sim_cg.eval(&[("cg_arst.clk", 1), ("cg_arst.en", 1), ("cg_arst.arst", 0), ("cg_arst.d", 0x12)]);
    assert_eq!(sim_cg.out("cg_arst.q_g"), 0x12);
    sim_cg.step();
    // Tick 2 (clk=0, en=0, arst=1, d=0x99) -> gclk completely idle, arst=1 -> q_g immediately 0xC3!
    sim_cg.eval(&[("cg_arst.clk", 0), ("cg_arst.en", 0), ("cg_arst.arst", 1), ("cg_arst.d", 0x99)]);
    assert_eq!(sim_cg.out("cg_arst.q_g"), 0xC3, "computed-clock register must assert transparent arst immediately");
    sim_cg.step();
    // Tick 3 (clk=1, en=0, arst=0) -> holds 0xC3
    sim_cg.eval(&[("cg_arst.clk", 1), ("cg_arst.en", 0), ("cg_arst.arst", 0), ("cg_arst.d", 0x99)]);
    assert_eq!(sim_cg.out("cg_arst.q_g"), 0xC3, "computed-clock register must hold reset value after arst deasserts");

    // 4. Combinational loop through async reset (`arst = q`) must fail closed with `Fail::Rejected`!
    let nl_loop = netlist(
        "module arst_loop (input logic clk, d, output logic q);\n\
           always_ff @(posedge clk or posedge q)\n\
             if (q) q <= 1'b0;\n\
             else   q <= d;\n\
         endmodule\n",
    );
    let mut loop_opts = Options::default();
    loop_opts.transparent_async_reset = true;
    let err = write(&nl_loop, &loop_opts).unwrap_err();
    assert!(matches!(err, Fail::Rejected(_)), "expected Rejected for async-reset self-loop, got {err:?}");
    assert!(err.message().contains("asynchronous reset depends on its own value"), "{err}");
}

#[test]
fn exhaustive_two_state_casez_dead_default_pruning_btor2() {
    // 1. 1-bit casez + 16-bit priority casez with `default: 'x` must emit ZERO x_const_inputs!
    let nl_exh = netlist(
        "module arb_exh (\n\
           input  logic        sel1,\n\
           input  logic [15:0] req,\n\
           output logic [7:0]  y1,\n\
           output logic [3:0]  idx\n\
         );\n\
           always_comb begin\n\
             casez (sel1)\n\
               1'd0:    y1 = 8'hAA;\n\
               1'd1:    y1 = 8'h55;\n\
               default: y1 = {8{1'bx}};\n\
             endcase\n\
           end\n\
           always_comb begin\n\
             casez (req)\n\
               16'b1???????????????: idx = 4'd15;\n\
               16'b01??????????????: idx = 4'd14;\n\
               16'b001?????????????: idx = 4'd13;\n\
               16'b0001????????????: idx = 4'd12;\n\
               16'b00001???????????: idx = 4'd11;\n\
               16'b000001??????????: idx = 4'd10;\n\
               16'b0000001?????????: idx = 4'd9;\n\
               16'b00000001????????: idx = 4'd8;\n\
               16'b000000001???????: idx = 4'd7;\n\
               16'b0000000001??????: idx = 4'd6;\n\
               16'b00000000001?????: idx = 4'd5;\n\
               16'b000000000001????: idx = 4'd4;\n\
               16'b0000000000001???: idx = 4'd3;\n\
               16'b00000000000001??: idx = 4'd2;\n\
               16'b000000000000001?: idx = 4'd1;\n\
               16'b0000000000000001: idx = 4'd0;\n\
               16'b0000000000000000: idx = 4'd0;\n\
               default:              idx = 4'bxxxx;\n\
             endcase\n\
           end\n\
         endmodule\n",
    );
    let mut opts = Options::default();
    opts.trace_outputs = true;
    let m = write(&nl_exh, &opts).unwrap();
    well_formed(&m.btor2);
    assert!(
        m.x_sources.x_const_inputs.is_empty(),
        "exhaustive 2-state casez must prune dead default 'x without allocating svlang_x_* inputs: {:?}",
        m.x_sources.x_const_inputs
    );
    let mut sim = BtorSim::new(&m.btor2);
    sim.eval(&[("arb_exh.sel1", 0), ("arb_exh.req", 0x0000)]);
    assert_eq!(sim.out("arb_exh.y1"), 0xAA);
    assert_eq!(sim.out("arb_exh.idx"), 0);
    sim.eval(&[("arb_exh.sel1", 1), ("arb_exh.req", 0x0085)]);
    assert_eq!(sim.out("arb_exh.y1"), 0x55);
    assert_eq!(sim.out("arb_exh.idx"), 7);
    sim.eval(&[("arb_exh.sel1", 1), ("arb_exh.req", 0x8000)]);
    assert_eq!(sim.out("arb_exh.idx"), 15);

    // 2. Non-exhaustive casez (missing 16'b0000...0000) MUST keep `default: 4'bxxxx` live!
    let nl_non = netlist(
        "module arb_non (input logic [3:0] req, output logic [1:0] idx);\n\
           always_comb begin\n\
             casez (req)\n\
               4'b1???: idx = 2'd3;\n\
               4'b01??: idx = 2'd2;\n\
               4'b001?: idx = 2'd1;\n\
               4'b0001: idx = 2'd0;\n\
               default: idx = 2'bxx;\n\
             endcase\n\
           end\n\
         endmodule\n",
    );
    let m_non = write(&nl_non, &opts).unwrap();
    well_formed(&m_non.btor2);
    assert!(!m_non.x_sources.x_const_inputs.is_empty(), "non-exhaustive casez must keep default 'x live");
}

#[test]
fn untyped_assign_patterns_chained_ternary_compare_cast_and_inst_array_btor2() {
    let nl = netlist(
        "module leaf_p (input logic [7:0] p, output logic [7:0] q);\n\
           assign q = p;\n\
         endmodule\n\
         module pat_expr_btor (\n\
           input  logic       c1, c2,\n\
           input  logic [7:0] a,\n\
           output logic [7:0] y_chain,\n\
           output logic       y_eq_l, y_eq_r,\n\
           output logic [7:0] y_cast,\n\
           output logic signed [7:0] y_scast,\n\
           output logic [7:0] y_arr0, y_arr1\n\
         );\n\
           assign y_chain = c1 ? (c2 ? a : '{default: 1'b0}) : '{default: 1'b0};\n\
           assign y_eq_l  = (c1 ? a : '{default: 1'b0}) == '{default: 1'b0};\n\
           assign y_eq_r  = '{default: 1'b0} == (c1 ? a : '{default: 1'b0});\n\
           assign y_cast  = 8'(c1 ? '{default: 1'b0} : '{default: 1'b1});\n\
           assign y_scast = signed'('{default: 1'b1});\n\
           logic [7:0] arr_q [0:1];\n\
           leaf_p u_leaf [0:1] (.p(c1 ? '{default: 1'b0} : '{default: 1'b1}), .q(arr_q));\n\
           assign y_arr0 = arr_q[0];\n\
           assign y_arr1 = arr_q[1];\n\
         endmodule\n",
    );
    let mut opts = Options::default();
    opts.trace_outputs = true;
    let m = write(&nl, &opts).unwrap();
    well_formed(&m.btor2);
    let mut sim = BtorSim::new(&m.btor2);
    sim.eval(&[("pat_expr_btor.c1", 1), ("pat_expr_btor.c2", 1), ("pat_expr_btor.a", 0x42)]);
    assert_eq!(sim.out("pat_expr_btor.y_chain"), 0x42);
    assert_eq!(sim.out("pat_expr_btor.y_eq_l"), 0);
    assert_eq!(sim.out("pat_expr_btor.y_eq_r"), 0);
    assert_eq!(sim.out("pat_expr_btor.y_cast"), 0x00);
    assert_eq!(sim.out("pat_expr_btor.y_scast"), 0xFF);
    assert_eq!(sim.out("pat_expr_btor.y_arr0"), 0x00);
    assert_eq!(sim.out("pat_expr_btor.y_arr1"), 0x00);

    sim.eval(&[("pat_expr_btor.c1", 0), ("pat_expr_btor.c2", 1), ("pat_expr_btor.a", 0x42)]);
    assert_eq!(sim.out("pat_expr_btor.y_chain"), 0x00);
    assert_eq!(sim.out("pat_expr_btor.y_eq_l"), 1);
    assert_eq!(sim.out("pat_expr_btor.y_eq_r"), 1);
    assert_eq!(sim.out("pat_expr_btor.y_cast"), 0xFF);
    assert_eq!(sim.out("pat_expr_btor.y_arr0"), 0xFF);
    assert_eq!(sim.out("pat_expr_btor.y_arr1"), 0xFF);
}

#[test]
fn stateful_sva_counter_and_multiclock_unbounded_liveness_emit_btor2() {
    // 1. 64-bit `longint` stateful SVA counter in single-clock design -> well-formed Btor2 with bad line:
    let mut nl_cnt = netlist(
        "module sva_cnt_btor (\n\
           input logic clk, rst_n, start, inc, done,\n\
           input logic [63:0] expected\n\
         );\n\
           property p_cnt;\n\
             longint cnt = 0;\n\
             @(posedge clk) disable iff (!rst_n)\n\
             (start, cnt = 0) |-> ((inc, cnt = cnt + 1) or (!inc))[*0:$] ##1 (done && cnt == expected);\n\
           endproperty\n\
           a_cnt: assert property (p_cnt);\n\
         endmodule\n",
    );
    let out = nl_cnt.compile_properties(&Default::default());
    assert!(matches!(out[0], sv_netlist::PropertyOutcome::Compiled { .. }), "{out:?}");
    let m_cnt = write(&nl_cnt, &Options::default()).unwrap();
    well_formed(&m_cnt.btor2);
    assert!(m_cnt.btor2.lines().any(|l| l.contains(" bad ") && l.ends_with(" sva_cnt_btor.a_cnt")), "{}", m_cnt.btor2);

    // 2. Cross-clock `##[1:$]` + `s_eventually` over single-clock NFA -> well-formed Btor2 with justice line:
    let mut nl_mc = netlist(
        "module sva_mc_btor (input logic clk_a, clk_b, req, a, b, ack);\n\
           p_ev_seq: assert property (@(posedge clk_a) req |-> s_eventually (@(posedge clk_b) (a ##1 b)));\n\
           p_unb_del: assert property (@(posedge clk_a) req |-> strong(##[1:$] @(posedge clk_b) ack));\n\
         endmodule\n",
    );
    let out_mc = nl_mc.compile_properties(&Default::default());
    assert!(
        matches!(
            out_mc[0],
            sv_netlist::PropertyOutcome::Liveness { .. }
                | sv_netlist::PropertyOutcome::Compiled { liveness: Some(_), .. }
        ),
        "{out_mc:?}"
    );
    assert!(
        matches!(
            out_mc[1],
            sv_netlist::PropertyOutcome::Liveness { .. }
                | sv_netlist::PropertyOutcome::Compiled { liveness: Some(_), .. }
        ),
        "{out_mc:?}"
    );
    let mut mc_opts = Options::default();
    mc_opts.async_clock_groups = vec![vec!["clk_a".into()], vec!["clk_b".into()]];
    let m_mc = write(&nl_mc, &mc_opts).unwrap();
    well_formed(&m_mc.btor2);
    assert!(
        m_mc.btor2.lines().any(|l| l.contains(" justice 1 ") && l.ends_with(" sva_mc_btor.p_ev_seq")),
        "{}",
        m_mc.btor2
    );
    assert!(
        m_mc.btor2.lines().any(|l| l.contains(" justice 1 ") && l.ends_with(" sva_mc_btor.p_unb_del")),
        "{}",
        m_mc.btor2
    );
}

#[test]
fn past_and_sampled_values_latch_reset_cycle_across_clock_modes() {
    // Helper: exhaustively verify that for any initial value of uninitialized (`Free`) states,
    // `bad_hits()` stays empty across the simulated trace and constraints hold.
    let init_free_states = |btor: &str, sim: &mut BtorSim, fill: u64| {
        let inited: HashSet<u64> = btor
            .lines()
            .filter_map(|l| {
                let w: Vec<&str> = l.split_whitespace().collect();
                if w.get(1).copied() == Some("init") {
                    w.get(3).and_then(|s| s.parse().ok())
                } else {
                    None
                }
            })
            .collect();
        for (&sid, val) in sim.state_vals.iter_mut() {
            if !inited.contains(&sid) {
                *val = fill & BtorSim::mask(sim.state_w[&sid]);
            }
        }
    };

    // 1. Single-clock `!$past(rst) |-> $stable(cfg)` + `$fell(rst)` with `Options::reset` (`steps = 1`),
    //    checked under both `NonResettableInit::Free` and `NonResettableInit::Zero`.
    let mut sc_nl = netlist(
        "module sc_rst(input logic clk, rst, output logic [3:0] cfg);\n\
           always_ff @(posedge clk) if (rst) cfg <= 4'hA; else cfg <= 4'hA;\n\
           p_stable: assert property (@(posedge clk) disable iff (rst) !$past(rst) |-> $stable(cfg));\n\
           p_fell:   assert property (@(posedge clk) disable iff (rst) $past(rst) |-> $fell(rst));\n\
         endmodule\n",
    );
    let _ = sc_nl.compile_properties(&sv_netlist::PropertyOptions::default());
    let rst_val = sc_nl.inputs.iter().find(|p| p.name == "rst").unwrap().value;
    for nr_init in [sv_btor2::NonResettableInit::Free, sv_btor2::NonResettableInit::Zero] {
        let mut opts = Options::default();
        opts.reset = Some(Reset { value: rst_val, steps: 1 });
        opts.non_resettable_init = nr_init;
        opts.trace_outputs = true;
        let m = write(&sc_nl, &opts).unwrap();
        well_formed(&m.btor2);
        assert_eq!(
            lines(&m.btor2, "state").iter().filter(|l| l.ends_with(" svlang_step")).count(),
            1,
            "must emit exactly one shared svlang_step state:\n{}",
            m.btor2
        );
        for fill in [0u64, u64::MAX] {
            let mut sim = BtorSim::new(&m.btor2);
            init_free_states(&m.btor2, &mut sim, fill);
            // t = 0 (reset step): rst = 1
            sim.eval(&[("sc_rst.clk", 0), ("sc_rst.rst", 1)]);
            assert!(sim.constraints_ok());
            assert!(sim.bad_hits().is_empty(), "t=0 bad: {:?}", sim.bad_hits());
            sim.step();
            // t = 1 (first post-reset cycle): rst = 0, $past(rst) MUST be 1, $fell(rst) == 1
            sim.eval(&[("sc_rst.clk", 0), ("sc_rst.rst", 0)]);
            assert!(sim.constraints_ok());
            assert!(sim.bad_hits().is_empty(), "t=1 false CEX (nr={nr_init:?}, fill={fill}): {:?}", sim.bad_hits());
            sim.step();
            // t = 2: rst = 0, $past(rst) == 0, cfg == 4'hA == $past(cfg)
            sim.eval(&[("sc_rst.clk", 0), ("sc_rst.rst", 0)]);
            assert!(sim.constraints_ok());
            assert!(sim.bad_hits().is_empty(), "t=2 bad: {:?}", sim.bad_hits());
        }
    }

    // 2. Dual-edge / half-cycle (`both_edges = true`): `negedge clk` does NOT fire at t = 0
    //    (half_period = 1, phase = 0 -> rise at t = 0, fall at t = 1). Immediate assertions
    //    on `negedge clk` MUST observe `$past(rst) == 1` and `$fell(rst) == 1` at depth 1 (t = 1),
    //    preventing false depth-1 CEX on `!$past(rst) -> $stable(cfg)` for both `Free` and `Zero`.
    let dual_nl = netlist(
        "module dual_rst(input logic clk, rst, output logic [3:0] cfg, output logic p_rst_neg);\n\
           always_ff @(posedge clk or posedge rst) if (rst) cfg <= 4'h5; else cfg <= 4'h5;\n\
           always_ff @(negedge clk) p_rst_neg <= $past(rst);\n\
           always @(negedge clk) if (!rst && !$past(rst)) a_neg_stab: assert ($stable(cfg));\n\
           always @(negedge clk) if (!rst && $past(rst))  a_neg_fell: assert ($fell(rst));\n\
         endmodule\n",
    );
    let dual_rst = dual_nl.inputs.iter().find(|p| p.name == "rst").unwrap().value;
    for nr_init in [sv_btor2::NonResettableInit::Free, sv_btor2::NonResettableInit::Zero] {
        let mut opts = Options::default();
        opts.both_edges = true;
        opts.reset = Some(Reset { value: dual_rst, steps: 1 });
        opts.non_resettable_init = nr_init;
        opts.trace_outputs = true;
        let m = write(&dual_nl, &opts).unwrap();
        well_formed(&m.btor2);
        assert_eq!(
            lines(&m.btor2, "state").iter().filter(|l| l.ends_with(" svlang_step")).count(),
            1,
            "duplicate svlang_step in half-cycle model:\n{}",
            m.btor2
        );
        // Deduplication check: all three `$past(rst)` / `$fell(rst)` on `negedge clk` share one past register.
        let past_states: Vec<&str> = lines(&m.btor2, "state").into_iter().filter(|l| l.contains("_past_")).collect();
        assert_eq!(past_states.len(), 2, "expected 1 past(rst) + 1 past(cfg):\n{}", m.btor2);

        for fill in [0u64, u64::MAX] {
            let mut sim = BtorSim::new(&m.btor2);
            init_free_states(&m.btor2, &mut sim, fill);
            // t = 0: clk = 0 (rise fires, fall = 0), rst = 1 (early = 1 -> negedge past captures rst = 1)
            sim.eval(&[("dual_rst.clk", 0), ("dual_rst.rst", 1)]);
            assert!(sim.constraints_ok());
            assert!(sim.bad_hits().is_empty());
            sim.step();
            // t = 1: clk = 1 (fall fires!), rst = 0 -> $past(rst) MUST be 1, so p_rst_neg captures 1 and no bad fires
            sim.eval(&[("dual_rst.clk", 1), ("dual_rst.rst", 0)]);
            assert!(sim.constraints_ok());
            assert!(sim.bad_hits().is_empty(), "depth-1 false CEX on negedge (nr={nr_init:?}): {:?}", sim.bad_hits());
            sim.step();
            // t = 2: clk = 0 (rise), rst = 0 -> p_rst_neg now holds the value captured at t = 1 (`1`)
            sim.eval(&[("dual_rst.clk", 0), ("dual_rst.rst", 0)]);
            assert!(sim.constraints_ok());
            assert_eq!(sim.out("dual_rst.p_rst_neg"), 1, "$past(rst) at depth 1 must be 1");
            sim.step();
            // t = 3: clk = 1 (2nd negedge), rst = 0 -> $past(rst) == 0, cfg == 5 == $past(cfg)
            sim.eval(&[("dual_rst.clk", 1), ("dual_rst.rst", 0)]);
            assert!(sim.constraints_ok());
            assert!(sim.bad_hits().is_empty(), "t=3 bad: {:?}", sim.bad_hits());
            sim.step();
            // t = 4: observe p_rst_neg captured at t = 3 (`0`)
            sim.eval(&[("dual_rst.clk", 0), ("dual_rst.rst", 0)]);
            assert_eq!(sim.out("dual_rst.p_rst_neg"), 0, "$past(rst) on 2nd post-reset negedge must be 0");
        }
    }

    // 3. Multi-clock (`clk_fast` half_period=1, `clk_slow` half_period=2, phase=0 -> HalfCycle where
    //    `clk_slow` rises at t = 1, not t = 0; and phase=1 -> FullPeriod period=2, offset=1):
    //    with `r.steps = 1`, `$past(rst)` and `$rose(en)` on `clk_slow` capture cycle-0 reset values
    //    so depth 1 (t = 1, first `clk_slow` edge) has `$past(rst) == 1`.
    let mc_nl = netlist(
        "module mc_rst(input logic clk_fast, clk_slow, rst, en, output logic [3:0] cfg_s, output logic saw_rst, saw_rose);\n\
           logic q_f;\n\
           always_ff @(posedge clk_fast) q_f <= rst;\n\
           always_ff @(posedge clk_slow or posedge rst) if (rst) cfg_s <= 4'hC; else cfg_s <= 4'hC;\n\
           always_ff @(posedge clk_slow) begin\n\
             saw_rst  <= $past(rst);\n\
             saw_rose <= $rose(en);\n\
           end\n\
           always @(posedge clk_slow) if (!rst && !$past(rst)) a_slow_stab: assert ($stable(cfg_s));\n\
         endmodule\n",
    );
    let mc_rst = mc_nl.inputs.iter().find(|p| p.name == "rst").unwrap().value;
    for phase_slow in [0u32, 1u32] {
        let mut mc_opts = Options::default();
        mc_opts.clocks = vec![
            Clock { input: "clk_fast".into(), half_period: 1, phase: 0 },
            Clock { input: "clk_slow".into(), half_period: 2, phase: phase_slow },
        ];
        mc_opts.reset = Some(Reset { value: mc_rst, steps: 1 });
        mc_opts.non_resettable_init = sv_btor2::NonResettableInit::Free;
        let m_mc = write(&mc_nl, &mc_opts).unwrap();
        well_formed(&m_mc.btor2);
        assert_eq!(lines(&m_mc.btor2, "state").iter().filter(|l| l.ends_with(" svlang_step")).count(), 1);
        for fill in [0u64, u64::MAX] {
            let mut sim = BtorSim::new(&m_mc.btor2);
            init_free_states(&m_mc.btor2, &mut sim, fill);
            // t = 0: rst = 1, en = 0 (clk_slow does not fire, but early = 1 shifts rst=1 and en=0)
            sim.eval(&[("mc_rst.clk_fast", 0), ("mc_rst.clk_slow", 0), ("mc_rst.rst", 1), ("mc_rst.en", 0)]);
            assert!(sim.constraints_ok(), "phase={phase_slow} t=0 constraint failed");
            assert!(sim.bad_hits().is_empty());
            sim.step();
            // t = 1: clk_slow fires, rst = 0, en = 1 -> $past(rst) == 1, $rose(en) == 1
            sim.eval(&[("mc_rst.clk_fast", 1), ("mc_rst.clk_slow", 0), ("mc_rst.rst", 0), ("mc_rst.en", 1)]);
            assert!(sim.constraints_ok(), "phase={phase_slow} t=1 constraint failed");
            assert!(
                sim.bad_hits().is_empty(),
                "multi-clock depth-1 false CEX (phase={phase_slow}): {:?}",
                sim.bad_hits()
            );
            sim.step();
            sim.eval(&[("mc_rst.clk_fast", 0), ("mc_rst.clk_slow", 1), ("mc_rst.rst", 0), ("mc_rst.en", 1)]);
            assert_eq!(sim.out("mc_rst.saw_rst"), 1);
            assert_eq!(sim.out("mc_rst.saw_rose"), 1);
        }
    }

    // 4. `FreeAsync` clock domain where `tick_clk_b == 0` on reset step t = 0 and `tick_clk_b == 1` at t = 1.
    let fa_nl = netlist(
        "module fa_rst(input logic clk_a, clk_b, rst, output logic [3:0] cfg_b, output logic past_r);\n\
           logic qa;\n\
           always_ff @(posedge clk_a) qa <= rst;\n\
           always_ff @(posedge clk_b or posedge rst) if (rst) cfg_b <= 4'h7; else cfg_b <= 4'h7;\n\
           always_ff @(posedge clk_b) past_r <= $past(rst);\n\
           always @(posedge clk_b) if (!rst && !$past(rst)) a_fb: assert ($stable(cfg_b));\n\
         endmodule\n",
    );
    let fa_rst = fa_nl.inputs.iter().find(|p| p.name == "rst").unwrap().value;
    let mut fa_opts = Options::default();
    fa_opts.async_clock_groups = vec![vec!["clk_a".into()], vec!["clk_b".into()]];
    fa_opts.reset = Some(Reset { value: fa_rst, steps: 1 });
    fa_opts.non_resettable_init = sv_btor2::NonResettableInit::Free;
    let m_fa = write(&fa_nl, &fa_opts).unwrap();
    well_formed(&m_fa.btor2);
    for fill in [0u64, u64::MAX] {
        let mut sim = BtorSim::new(&m_fa.btor2);
        init_free_states(&m_fa.btor2, &mut sim, fill);
        // t = 0: only clk_a ticks; clk_b does NOT tick, yet early = 1 latches rst = 1 for clk_b!
        sim.eval(&[("fa_rst.rst", 1), ("svlang_tick_clk_a", 1), ("svlang_tick_clk_b", 0)]);
        assert!(sim.constraints_ok());
        sim.step();
        // t = 1: clk_b ticks for the first time with rst = 0 -> $past(rst) MUST be 1
        sim.eval(&[("fa_rst.rst", 0), ("svlang_tick_clk_a", 0), ("svlang_tick_clk_b", 1)]);
        assert!(sim.constraints_ok());
        assert!(sim.bad_hits().is_empty(), "FreeAsync depth-1 false CEX: {:?}", sim.bad_hits());
        sim.step();
        sim.eval(&[("fa_rst.rst", 0), ("svlang_tick_clk_a", 1), ("svlang_tick_clk_b", 0)]);
        assert_eq!(sim.out("fa_rst.past_r"), 1);
    }

    // 5. Gated / computed clock (`g = clk & en`) with `Options::reset` (`steps = 2`):
    //    `past_computed` MUST advance strictly on `edge` (matching `always_ff @(posedge g)`)
    //    and NOT force-shift when `edge == 0` during reset, keeping `$past(p)` synchronized with `r`.
    let mut cc_nl = netlist(
        "module gclk_sync(input logic clk, en, rst, input logic [3:0] p, output logic [3:0] r);\n\
           wire g = clk & en;\n\
           always_ff @(posedge g) r <= p;\n\
           p_sync: assert property (@(posedge g) disable iff (rst) r == $past(p));\n\
         endmodule\n",
    );
    let _ = cc_nl.compile_properties(&sv_netlist::PropertyOptions::default());
    let cc_rst = cc_nl.inputs.iter().find(|p| p.name == "rst").unwrap().value;
    let mut cc_opts = Options::default();
    cc_opts.clocks = vec![Clock { input: "clk".into(), half_period: 1, phase: 0 }];
    cc_opts.reset = Some(Reset { value: cc_rst, steps: 2 });
    cc_opts.non_resettable_init = sv_btor2::NonResettableInit::Free;
    cc_opts.trace_outputs = true;
    let m_cc = write(&cc_nl, &cc_opts).unwrap();
    well_formed(&m_cc.btor2);
    assert_eq!(lines(&m_cc.btor2, "state").iter().filter(|l| l.ends_with(" svlang_step")).count(), 1);
    for fill in [0u64, u64::MAX] {
        let mut sim = BtorSim::new(&m_cc.btor2);
        init_free_states(&m_cc.btor2, &mut sim, fill);
        let trace = [
            // (clk, en, rst, p)
            (0, 1, 1, 0xA), // t=0 (early=1): g=0, edge=0
            (1, 1, 1, 0x0), // t=1 (early=1): g=1, edge=1 -> r & $past(p) both latch 0xA
            (0, 0, 0, 0x3), // t=2 (early=0): g=0, edge=0 -> both r & $past(p) MUST hold 0xA (no force-shift to 0x0!)
            (1, 0, 0, 0x7), // t=3 (early=0): g=0, edge=0 (gated off)
            (0, 1, 0, 0xB), // t=4 (early=0): g=0, edge=0 -> r == $past(p) == 0xA
            (1, 1, 0, 0xC), // t=5 (early=0): g=1, edge=1 -> checks t=4 (0xA == 0xA), latches 0xB
            (0, 1, 0, 0xD), // t=6: g=0, edge=0 -> r == $past(p) == 0xB
            (1, 1, 0, 0xE), // t=7: g=1, edge=1 -> checks t=6 (0xB == 0xB), latches 0xD
        ];
        for (step_idx, &(clk, en, rst, p)) in trace.iter().enumerate() {
            sim.eval(&[("gclk_sync.clk", clk), ("gclk_sync.en", en), ("gclk_sync.rst", rst), ("gclk_sync.p", p)]);
            assert!(sim.constraints_ok(), "step {step_idx} constraint failed");
            assert!(
                sim.bad_hits().is_empty(),
                "gated-clock r == $past(p) desynchronized at step {step_idx} (fill={fill}): {:?}",
                sim.bad_hits()
            );
            sim.step();
        }
    }

    // 6. Depth > 1 (`$past(rst, 2)`) across `r.steps = 2` AND explicit user gate `$past(d, 1, en)`:
    //    `en == 0` during reset must NOT clobber gated history, while `en == 1` captures cycle 0.
    let d2_nl = netlist(
        "module d2_rst(input logic clk, rst, en, input logic [3:0] d, output logic p2_rst, output logic [3:0] pg_d);\n\
           logic q_pos;\n\
           always_ff @(posedge clk) q_pos <= rst;\n\
           always_ff @(negedge clk) begin\n\
             p2_rst <= $past(rst, 2);\n\
             pg_d   <= $past(d, 1, en);\n\
           end\n\
         endmodule\n",
    );
    let d2_rst = d2_nl.inputs.iter().find(|p| p.name == "rst").unwrap().value;
    let mut d2_opts = Options::default();
    d2_opts.both_edges = true;
    d2_opts.reset = Some(Reset { value: d2_rst, steps: 2 });
    d2_opts.non_resettable_init = sv_btor2::NonResettableInit::Zero;
    let m_d2 = write(&d2_nl, &d2_opts).unwrap();
    well_formed(&m_d2.btor2);
    let mut sim = BtorSim::new(&m_d2.btor2);
    // t = 0 (early=1): rst=1, en=0, d=4'hE -> p2 stage1 captures rst(0)=1; gated past ignores d because en=0
    sim.eval(&[("d2_rst.clk", 0), ("d2_rst.rst", 1), ("d2_rst.en", 0), ("d2_rst.d", 0xE)]);
    assert!(sim.constraints_ok());
    sim.step();
    // t = 1 (early=1, negedge fires): rst=1, en=0, d=4'hF -> p2 stage2 captures stage1=1; gated past still 0
    sim.eval(&[("d2_rst.clk", 1), ("d2_rst.rst", 1), ("d2_rst.en", 0), ("d2_rst.d", 0xF)]);
    assert!(sim.constraints_ok());
    sim.step();
    // t = 2 (early=0, posedge): rst=0, en=1, d=4'h7 (negedge=0 -> holds)
    sim.eval(&[("d2_rst.clk", 0), ("d2_rst.rst", 0), ("d2_rst.en", 1), ("d2_rst.d", 0x7)]);
    assert!(sim.constraints_ok());
    sim.step();
    // t = 3 (early=0, negedge): rst=0 -> $past(rst, 2) MUST be 1 (from t=0), gated $past(d, 1, en) still 0!
    sim.eval(&[("d2_rst.clk", 1), ("d2_rst.rst", 0), ("d2_rst.en", 1), ("d2_rst.d", 0x3)]);
    assert!(sim.constraints_ok());
    sim.step();
    sim.eval(&[("d2_rst.clk", 0), ("d2_rst.rst", 0), ("d2_rst.en", 0), ("d2_rst.d", 0x0)]);
    assert_eq!(sim.out("d2_rst.p2_rst"), 1, "$past(rst, 2) must carry reset value across r.steps=2");
    assert_eq!(sim.out("d2_rst.pg_d"), 0, "explicit $past(d, 1, en) with en=0 during reset must not capture d");

    // Verify r.steps == 0 still emits no svlang_step state.
    let mut z_opts = Options::default();
    z_opts.both_edges = true;
    z_opts.reset = Some(Reset { value: dual_rst, steps: 0 });
    let m_z = write(&dual_nl, &z_opts).unwrap();
    well_formed(&m_z.btor2);
    assert!(!lines(&m_z.btor2, "state").iter().any(|l| l.ends_with(" svlang_step")));
}

#[test]
fn isunknown_mode_tristate_sva_only_rtl_rejection_and_external_properties() {
    let lower_4s = |src: &str| {
        let tree = sv_syntax::parse_source(src, "unk.sv", Default::default());
        let mut nl =
            lower_trees(&[tree], &[], &[], &LowerConfig { allow_four_state_ops: true, ..LowerConfig::default() })
                .unwrap_netlist();
        let _ = nl.compile_properties(&sv_netlist::PropertyOptions::default());
        nl
    };

    // 1. SVA-only `$isunknown()` across assert/assume/cover/immediate/wire-helper/until properties.
    let sva_src = "module unk_sva(input logic clk, rst, sel, input logic [3:0] sig, output logic q);\n\
                     always_ff @(posedge clk) if (rst) q <= 1'b0; else q <= sig[0];\n\
                     wire is_x = $isunknown(sig);\n\
                     a_prop:   assert property (@(posedge clk) disable iff (rst) !is_x);\n\
                     m_prop:   assume property (@(posedge clk) !$isunknown(sig));\n\
                     c_prop:   cover  property (@(posedge clk) !$isunknown(sel ? 4'bxxxx : sig));\n\
                     u_prop:   assert property (@(posedge clk) disable iff (rst) (!$isunknown(q)) |-> (q == q) until rst);\n\
                     always @(posedge clk) if (!rst) a_imm: assert (!$isunknown(q));\n\
                   endmodule\n";
    let nl_sva = lower_4s(sva_src);

    // Default `IsUnknownMode::Reject` fails closed.
    let err_rej = write(&nl_sva, &Options::default()).unwrap_err();
    assert!(matches!(err_rej, Fail::Rejected(ref s) if s.contains("$isunknown")), "{err_rej}");

    // `IsUnknownMode::SvaTwoStateKnown` lowers all SVA-only `$isunknown()` calls to 1'b0,
    // emits the diagnostic note, works even with `trace_outputs = true`, and emits zero free X inputs.
    let mut sva_opts = Options::default();
    sva_opts.isunknown_mode = sv_btor2::IsUnknownMode::SvaTwoStateKnown;
    sva_opts.covers = true;
    sva_opts.trace_outputs = true;
    let m_sva = write(&nl_sva, &sva_opts).unwrap();
    well_formed(&m_sva.btor2);
    assert!(
        m_sva
            .notes
            .iter()
            .any(|n| n.contains("$isunknown() call(s) in SVA properties lowered as 1'b0 in 2-state mode")),
        "missing SvaTwoStateKnown note: {:?}",
        m_sva.notes
    );
    assert!(
        m_sva.x_sources.x_const_inputs.is_empty(),
        "folded SVA $isunknown(sel ? 4'bxxxx : sig) must not leak free X inputs: {:?}",
        m_sva.x_sources.x_const_inputs
    );
    let mut sim = BtorSim::new(&m_sva.btor2);
    sim.eval(&[("unk_sva.clk", 0), ("unk_sva.rst", 0), ("unk_sva.sel", 1), ("unk_sva.sig", 0xA)]);
    assert!(sim.constraints_ok(), "assume property (!$isunknown(sig)) must evaluate to true");
    assert_eq!(sim.out("unk_sva.is_x"), 0, "wire helper is_x must lower to 1'b0");
    // Only the cover (`c_prop`, lowered as `bad` when `covers = true`) is hit; no assertion fails.
    assert_eq!(sim.bad_hits(), vec!["unk_sva.c_prop".to_string()]);

    // Also works when `sv-netlist` itself is lowered with `allow_four_state_ops = false`
    // and `LowerConfig::isunknown_mode = IsUnknownMode::SvaTwoStateKnown`.
    let tree_2s = sv_syntax::parse_source(sva_src, "unk2s.sv", Default::default());
    let mut nl_2s = lower_trees(
        &[tree_2s],
        &[],
        &[],
        &LowerConfig { isunknown_mode: sv_netlist::IsUnknownMode::SvaTwoStateKnown, ..LowerConfig::default() },
    )
    .unwrap_netlist();
    let _ = nl_2s.compile_properties(&sv_netlist::PropertyOptions::default());
    let m_2s = write(&nl_2s, &sva_opts).unwrap();
    well_formed(&m_2s.btor2);
    assert!(
        m_2s.notes.iter().any(|n| n.contains("$isunknown() call(s) in SVA properties lowered as 1'b0 in 2-state mode")),
        "{:?}",
        m_2s.notes
    );

    // 2. RTL datapath `$isunknown()` STILL rejects under `SvaTwoStateKnown`:
    //    (a) combinational output, (b) sequential register, (c) shared wire feeding both output and SVA.
    let rtl_out_nl = lower_4s(
        "module unk_out(input logic [3:0] a, output logic out);\n\
           assign out = $isunknown(a);\n\
         endmodule\n",
    );
    let err_out = write(&rtl_out_nl, &sva_opts).unwrap_err();
    assert!(matches!(err_out, Fail::Rejected(ref s) if s.contains("RTL datapath")), "{err_out}");

    let rtl_ff_nl = lower_4s(
        "module unk_ff(input logic clk, input logic [3:0] d);\n\
           logic q;\n\
           always_ff @(posedge clk) q <= $isunknown(d);\n\
         endmodule\n",
    );
    let err_ff = write(&rtl_ff_nl, &sva_opts).unwrap_err();
    assert!(matches!(err_ff, Fail::Rejected(ref s) if s.contains("RTL datapath")), "{err_ff}");

    let shared_nl = lower_4s(
        "module unk_shared(input logic clk, input logic [3:0] a, output logic out);\n\
           wire u = $isunknown(a);\n\
           assign out = u;\n\
           p_sh: assert property (@(posedge clk) !u);\n\
         endmodule\n",
    );
    let err_sh = write(&shared_nl, &sva_opts).unwrap_err();
    assert!(matches!(err_sh, Fail::Rejected(ref s) if s.contains("RTL datapath")), "{err_sh}");

    // Dead non-SVA wire observed via `trace_outputs = true` is NOT SVA-only, so it still rejects.
    let trace_only_nl = lower_4s(
        "module unk_tr(input logic [3:0] a, output logic y);\n\
           logic dead_u;\n\
           assign dead_u = $isunknown(a);\n\
           assign y = a[0];\n\
         endmodule\n",
    );
    let err_tr = write(&trace_only_nl, &sva_opts).unwrap_err();
    assert!(matches!(err_tr, Fail::Rejected(ref s) if s.contains("RTL datapath")), "{err_tr}");

    // 3. `AlwaysFalse` and legacy `isunknown_is_false = true` lower `$isunknown()` everywhere to 1'b0.
    let mut always_opts = Options::default();
    always_opts.isunknown_mode = sv_btor2::IsUnknownMode::AlwaysFalse;
    always_opts.trace_outputs = true;
    let m_af = write(&rtl_out_nl, &always_opts).unwrap();
    well_formed(&m_af.btor2);
    let mut sim_af = BtorSim::new(&m_af.btor2);
    sim_af.eval(&[("unk_out.a", 0xF)]);
    assert_eq!(sim_af.out("unk_out.out"), 0);

    let mut legacy_opts = Options::default();
    legacy_opts.isunknown_is_false = true;
    legacy_opts.trace_outputs = true;
    let m_leg = write(&rtl_out_nl, &legacy_opts).unwrap();
    well_formed(&m_leg.btor2);
    let mut sim_leg = BtorSim::new(&m_leg.btor2);
    sim_leg.eval(&[("unk_out.a", 0xF)]);
    assert_eq!(sim_leg.out("unk_out.out"), 0);

    // 4. External properties honor `PropertyOptions::isunknown_mode` (`Reject`, `SvaTwoStateKnown`, `AlwaysFalse`).
    let ext_rtl = "module ext_m(input logic clk, input logic [3:0] a);\n\
                     logic [3:0] r;\n\
                     always_ff @(posedge clk) r <= a;\n\
                   endmodule\n";
    let trees = vec![sv_syntax::parse_source(ext_rtl, "ext_m.sv", Default::default())];
    let elab = sv_semantic::elaborate_with_options(&trees, &["ext_m".to_string()], &[], &[]);
    assert!(elab.diags.is_empty(), "{:?}", elab.diags);
    let ext_tree = sv_syntax::parse_source(
        "module __ext; assert property (@(posedge clk) !$isunknown(r)); endmodule",
        "<ext>",
        Default::default(),
    );
    let ca_node =
        ext_tree.preorder().into_iter().find(|&n| ext_tree.kind(n) == sv_syntax::SyntaxKind::ConcurrentAssert).unwrap();
    let mut arena = sv_semantic::ExprArena::new();
    let mut binder = sv_semantic::SvaBinder::new(&trees, &elab.design, &mut arena).with_extra_tree(&ext_tree);
    let prop = binder.bind_concurrent_assert(trees.len(), ca_node, elab.design.tops[0], "", &[], None).unwrap();
    let ext = [sv_netlist::ExternalProperty { arena: &arena, property: &prop, name: "ext_m.p_ext_unk".into() }];

    let mut nl_ext = sv_netlist::lower_design(&trees, &elab.design, &LowerConfig::default()).unwrap_netlist();
    let mut popts = sv_netlist::PropertyOptions::default();
    popts.isunknown_mode = sv_netlist::IsUnknownMode::SvaTwoStateKnown;
    let res = nl_ext.compile_external_properties_with_trees(&trees, &elab.design, &ext, &popts);
    assert!(res[0].is_ok(), "SvaTwoStateKnown external property failed: {:?}", res[0]);
    // Rejected under default `Options::default()` (`Reject`), accepted with note under `SvaTwoStateKnown`.
    assert!(matches!(write(&nl_ext, &Options::default()), Err(Fail::Rejected(_))));
    let m_ext = write(&nl_ext, &sva_opts).unwrap();
    well_formed(&m_ext.btor2);
    assert!(lines(&m_ext.btor2, "bad").iter().any(|l| l.ends_with(" ext_m.p_ext_unk")));
    assert!(
        m_ext
            .notes
            .iter()
            .any(|n| n.contains("1 $isunknown() call(s) in SVA properties lowered as 1'b0 in 2-state mode")),
        "{:?}",
        m_ext.notes
    );

    // 5. Regression: internal wire helper feeding a `cover property` must NOT falsely reject
    //    under `SvaTwoStateKnown` when `covers = false && trace_outputs = true`.
    let cov_helper_nl = lower_4s(
        "module unk_cov_helper(input logic clk, input logic [3:0] sig);\n\
           wire is_x = $isunknown(sig);\n\
           c_only: cover property (@(posedge clk) !is_x);\n\
         endmodule\n",
    );
    let mut sva_nocov_trace = Options::default();
    sva_nocov_trace.isunknown_mode = sv_btor2::IsUnknownMode::SvaTwoStateKnown;
    sva_nocov_trace.covers = false;
    sva_nocov_trace.trace_outputs = true;
    let m_ch = write(&cov_helper_nl, &sva_nocov_trace).unwrap();
    well_formed(&m_ch.btor2);
    assert!(lines(&m_ch.btor2, "bad").is_empty(), "cover should stay omitted when covers=false");
    let mut sim_ch = BtorSim::new(&m_ch.btor2);
    sim_ch.eval(&[("unk_cov_helper.clk", 0), ("unk_cov_helper.sig", 0x5)]);
    assert_eq!(sim_ch.out("unk_cov_helper.is_x"), 0);

    // 6. Regression: constant-X `$isunknown(4'b10x0)` must not bypass 2-state modes via `expr.cval`:
    //    (a) `SvaTwoStateKnown` + `allow_four_state_ops = false` rejects RTL `assign y = $isunknown(4'b10x0);`,
    //    (b) `AlwaysFalse` lowers RTL `assign y = $isunknown(4'b10x0);` to `1'b0`,
    //    (c) `SvaTwoStateKnown` lowers SVA `assert property (@(posedge clk) !$isunknown(4'b10x0));` cleanly to `1'b0`.
    let const_rtl_src = "module unk_const_rtl(output logic y);\n\
                           assign y = $isunknown(4'b10x0);\n\
                         endmodule\n";
    let nl_const_sva_mode = lower_trees(
        &[sv_syntax::parse_source(const_rtl_src, "ucr.sv", Default::default())],
        &[],
        &[],
        &LowerConfig { isunknown_mode: sv_netlist::IsUnknownMode::SvaTwoStateKnown, ..LowerConfig::default() },
    )
    .unwrap_netlist();
    let err_cr = write(&nl_const_sva_mode, &sva_opts).unwrap_err();
    assert!(matches!(err_cr, Fail::Rejected(ref s) if s.contains("RTL datapath")), "{err_cr}");

    let nl_const_af = lower_trees(
        &[sv_syntax::parse_source(const_rtl_src, "ucaf.sv", Default::default())],
        &[],
        &[],
        &LowerConfig { isunknown_mode: sv_netlist::IsUnknownMode::AlwaysFalse, ..LowerConfig::default() },
    )
    .unwrap_netlist();
    let mut trace_only_opts = Options::default();
    trace_only_opts.trace_outputs = true;
    let m_caf = write(&nl_const_af, &trace_only_opts).unwrap();
    well_formed(&m_caf.btor2);
    let mut sim_caf = BtorSim::new(&m_caf.btor2);
    sim_caf.eval(&[]);
    assert_eq!(sim_caf.out("unk_const_rtl.y"), 0, "AlwaysFalse must lower $isunknown(4'b10x0) to 1'b0");

    let const_sva_src = "module unk_const_sva(input logic clk);\n\
                           p_const_x: assert property (@(posedge clk) !$isunknown(4'b10x0));\n\
                         endmodule\n";
    let mut nl_const_sva = lower_trees(
        &[sv_syntax::parse_source(const_sva_src, "ucs.sv", Default::default())],
        &[],
        &[],
        &LowerConfig { isunknown_mode: sv_netlist::IsUnknownMode::SvaTwoStateKnown, ..LowerConfig::default() },
    )
    .unwrap_netlist();
    let _ = nl_const_sva.compile_properties(&sv_netlist::PropertyOptions::default());
    let m_cs = write(&nl_const_sva, &sva_opts).unwrap();
    well_formed(&m_cs.btor2);
    assert!(
        m_cs.x_sources.x_const_inputs.is_empty(),
        "folded SVA $isunknown(4'b10x0) must not emit free X inputs: {:?}",
        m_cs.x_sources.x_const_inputs
    );
    assert!(
        m_cs.notes
            .iter()
            .any(|n| n.contains("1 $isunknown() call(s) in SVA properties lowered as 1'b0 in 2-state mode")),
        "{:?}",
        m_cs.notes
    );
    let mut sim_cs = BtorSim::new(&m_cs.btor2);
    sim_cs.eval(&[("unk_const_sva.clk", 0)]);
    assert!(sim_cs.bad_hits().is_empty(), "assert (!$isunknown(4'b10x0)) must hold under SvaTwoStateKnown");
}
