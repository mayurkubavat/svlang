//! Integration tests for bit-budgeted memory blasting (`blast_memories_max_bits`),
//! named memory blasting exclusions (`blast_memories_exclude`), and bit-budgeted
//! array black-boxing (`bbox_array_bits`).

use sv_netlist::{
    lower_trees, AbstractionKind, FreeKind, LowerConfig, LowerOutcome, MemoryAbstractMode, Netlist, ValueKind,
};

fn lower_with(src: &str, cfg: &LowerConfig) -> Netlist {
    let tree = sv_syntax::parse_source(src, "mem_budget.sv", Default::default());
    match lower_trees(&[tree], &[], &[], cfg) {
        LowerOutcome::Lowered(nl) => nl,
        other => panic!("unexpected lowering outcome: {other:?}"),
    }
}

const MULTI_MEM_RTL: &str = "\
module fifo_sub (
    input  logic        clk,
    input  logic        we,
    input  logic [2:0]  waddr,
    input  logic [2:0]  raddr,
    input  logic [31:0] wdata,
    output logic [31:0] rdata
);
    logic [31:0] mem [0:7];
    always_ff @(posedge clk) if (we) mem[waddr] <= wdata;
    assign rdata = mem[raddr];
endmodule

module top (
    input  logic          clk,
    input  logic          we,
    input  logic [2:0]    waddr,
    input  logic [2:0]    raddr,
    input  logic [2196:0] wide_wdata,
    input  logic [31:0]   narrow_wdata,
    output logic [2196:0] wide_rdata,
    output logic [31:0]   small_rdata,
    output logic [31:0]   fifo_rdata,
    output logic [31:0]   other_rdata
);
    // 8 x 2197b = 17,576 bits (> 8192)
    logic [2196:0] wide_mem [0:7];
    // 8 x 32b = 256 bits (<= 8192)
    logic [31:0] small_mem [0:7];

    always_ff @(posedge clk) begin
        if (we) begin
            wide_mem[waddr]  <= wide_wdata;
            small_mem[waddr] <= narrow_wdata;
        end
    end
    assign wide_rdata  = wide_mem[raddr];
    assign small_rdata = small_mem[raddr];

    fifo_sub u_fifo (
        .clk(clk), .we(we), .waddr(waddr), .raddr(raddr),
        .wdata(narrow_wdata), .rdata(fifo_rdata)
    );
    fifo_sub other_u_fifo (
        .clk(clk), .we(we), .waddr(waddr), .raddr(raddr),
        .wdata(narrow_wdata), .rdata(other_rdata)
    );
endmodule
";

#[test]
fn blast_memories_max_bits_keeps_wide_memory_unblasted_while_blasting_small() {
    // Default (`blast_memories_max_bits: None`): all four 8-word memories blast.
    let cfg_default = LowerConfig { top: Some("top".into()), blast_memories_up_to: Some(4096), ..Default::default() };
    let nl_default = lower_with(MULTI_MEM_RTL, &cfg_default);
    assert!(nl_default.memories.is_empty(), "without bit cap all 8-word memories should blast");

    // Bit cap 8192: `wide_mem` (8 * 2197 = 17,576 > 8192) stays unblasted; the 3x 256-bit memories blast!
    let cfg_budget = LowerConfig {
        top: Some("top".into()),
        blast_memories_up_to: Some(4096),
        blast_memories_max_bits: Some(8192),
        ..Default::default()
    };
    let nl_budget = lower_with(MULTI_MEM_RTL, &cfg_budget);
    assert_eq!(nl_budget.memories.len(), 1, "only wide_mem should remain unblasted: {:?}", nl_budget.memories);
    assert_eq!(nl_budget.memories[0].name, "top.wide_mem");
    assert_eq!(nl_budget.memories[0].depth, 8);
    assert_eq!(nl_budget.memories[0].width, 2197);
    assert!(
        nl_budget.values.iter().any(|v| matches!(v.kind, ValueKind::MemRead { .. })),
        "unblasted wide_mem must retain its MemRead node"
    );
    assert!(
        nl_budget.states.iter().any(|s| s.name == "top.small_mem[0]"),
        "small_mem (256 bits <= 8192) must blast into registers"
    );
    assert!(
        nl_budget.states.iter().any(|s| s.name == "top.u_fifo.mem[0]"),
        "u_fifo.mem (256 bits <= 8192) must blast into registers"
    );

    // Exact boundary: `8 * 2197 = 17576` blasts at `Some(17576)` and stays unblasted at `Some(17575)`.
    let nl_exact = lower_with(
        MULTI_MEM_RTL,
        &LowerConfig {
            top: Some("top".into()),
            blast_memories_up_to: Some(4096),
            blast_memories_max_bits: Some(17_576),
            ..Default::default()
        },
    );
    assert!(nl_exact.memories.is_empty(), "depth * width == max_bits must still blast");

    let nl_under = lower_with(
        MULTI_MEM_RTL,
        &LowerConfig {
            top: Some("top".into()),
            blast_memories_up_to: Some(4096),
            blast_memories_max_bits: Some(17_575),
            ..Default::default()
        },
    );
    assert_eq!(nl_under.memories.len(), 1);
    assert_eq!(nl_under.memories[0].name, "top.wide_mem");
}

#[test]
fn blast_memories_exclude_supports_exact_dot_suffix_glob_and_enables_abstract_memory() {
    // 1. Exact path match.
    let nl_exact = lower_with(
        MULTI_MEM_RTL,
        &LowerConfig {
            top: Some("top".into()),
            blast_memories_up_to: Some(4096),
            blast_memories_exclude: vec!["top.u_fifo.mem".into()],
            ..Default::default()
        },
    );
    assert_eq!(
        nl_exact.memories.iter().map(|m| m.name.as_str()).collect::<Vec<_>>(),
        vec!["top.u_fifo.mem"],
        "exact match must exclude only top.u_fifo.mem"
    );

    // 2. Leading-dot suffix `".u_fifo.mem"` must exclude `top.u_fifo.mem` but NOT `top.other_u_fifo.mem`.
    let nl_dot = lower_with(
        MULTI_MEM_RTL,
        &LowerConfig {
            top: Some("top".into()),
            blast_memories_up_to: Some(4096),
            blast_memories_exclude: vec![".u_fifo.mem".into()],
            ..Default::default()
        },
    );
    assert_eq!(
        nl_dot.memories.iter().map(|m| m.name.as_str()).collect::<Vec<_>>(),
        vec!["top.u_fifo.mem"],
        "dot-suffix must respect dot boundaries and not match top.other_u_fifo.mem"
    );

    // 3. Top-relative dot-boundary suffix `"u_fifo.mem"` (no leading dot) must also exclude only `top.u_fifo.mem`.
    let mut nl_rel = lower_with(
        MULTI_MEM_RTL,
        &LowerConfig {
            top: Some("top".into()),
            blast_memories_up_to: Some(4096),
            blast_memories_exclude: vec!["u_fifo.mem".into()],
            ..Default::default()
        },
    );
    assert_eq!(nl_rel.memories.iter().map(|m| m.name.as_str()).collect::<Vec<_>>(), vec!["top.u_fifo.mem"]);

    // Because `top.u_fifo.mem` was preserved unblasted, `abstract_memory` succeeds even on an 8-word FIFO!
    let abs = nl_rel
        .abstract_memory("u_fifo.mem", MemoryAbstractMode::ConsistentReadWrite { tracked_slots: 2 })
        .expect("abstract_memory must find excluded small memory");
    assert_eq!(abs.target, "top.u_fifo.mem");
    assert!(nl_rel.memories.is_empty());
    nl_rel.verify_abstraction_soundness().expect("abstraction soundness");

    // 4. Glob patterns: `"*fifo*"` matches both `u_fifo.mem` and `other_u_fifo.mem`; `"u_fifo.*"` matches only `u_fifo.mem`.
    let nl_glob_both = lower_with(
        MULTI_MEM_RTL,
        &LowerConfig {
            top: Some("top".into()),
            blast_memories_up_to: Some(4096),
            blast_memories_exclude: vec!["*fifo*".into()],
            ..Default::default()
        },
    );
    let mut names_both: Vec<&str> = nl_glob_both.memories.iter().map(|m| m.name.as_str()).collect();
    names_both.sort_unstable();
    assert_eq!(names_both, vec!["top.other_u_fifo.mem", "top.u_fifo.mem"]);

    let nl_glob_one = lower_with(
        MULTI_MEM_RTL,
        &LowerConfig {
            top: Some("top".into()),
            blast_memories_up_to: Some(4096),
            blast_memories_exclude: vec!["u_fifo.*".into()],
            ..Default::default()
        },
    );
    assert_eq!(nl_glob_one.memories.iter().map(|m| m.name.as_str()).collect::<Vec<_>>(), vec!["top.u_fifo.mem"]);
}

#[test]
fn bbox_array_bits_blackboxes_wide_memories_parallel_to_bbox_array_words() {
    // `bbox_array_bits: Some(8192)` boxes `wide_mem` (17,576 >= 8192) and leaves the three 256-bit memories intact.
    let nl = lower_with(
        MULTI_MEM_RTL,
        &LowerConfig { top: Some("top".into()), bbox_array_bits: Some(8192), ..Default::default() },
    );
    assert_eq!(nl.memories.len(), 3, "only wide_mem should be black-boxed: {:?}", nl.memories);
    assert!(nl.memories.iter().all(|m| m.name != "top.wide_mem"));
    assert!(
        nl.undriven.iter().any(|u| u.free == FreeKind::Cut && u.signal.starts_with("top.wide_mem")),
        "black-boxed wide_mem read must become FreeKind::Cut"
    );
    assert!(
        nl.abstractions.entries.iter().any(|e| e.target == "top.wide_mem"
            && e.kind == AbstractionKind::MemoryAbstract(MemoryAbstractMode::UnconstrainedRead)),
        "black-boxed wide_mem must be recorded in AbstractionManifest"
    );
    nl.verify_abstraction_soundness().expect("bbox_array_bits abstraction soundness");

    // Exact boundary: `17,576 >= 17,576` boxes; `17,576 < 17,577` does not box.
    let nl_eq = lower_with(
        MULTI_MEM_RTL,
        &LowerConfig { top: Some("top".into()), bbox_array_bits: Some(17_576), ..Default::default() },
    );
    assert_eq!(nl_eq.memories.len(), 3);

    let nl_above = lower_with(
        MULTI_MEM_RTL,
        &LowerConfig { top: Some("top".into()), bbox_array_bits: Some(17_577), ..Default::default() },
    );
    assert_eq!(nl_above.memories.len(), 4);

    // Combined `bbox_array_bits` + `blast_memories_up_to`: `wide_mem` is black-boxed first,
    // remaining 3 small memories are blasted into flip-flops!
    let nl_combo = lower_with(
        MULTI_MEM_RTL,
        &LowerConfig {
            top: Some("top".into()),
            bbox_array_bits: Some(8192),
            blast_memories_up_to: Some(4096),
            ..Default::default()
        },
    );
    assert!(nl_combo.memories.is_empty());
    assert!(nl_combo.undriven.iter().any(|u| u.free == FreeKind::Cut && u.signal.starts_with("top.wide_mem")));
    assert!(nl_combo.states.iter().any(|s| s.name == "top.small_mem[0]"));
}
