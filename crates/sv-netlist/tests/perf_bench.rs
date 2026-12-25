//! Release micro-benchmarks for `sv-netlist` procedural execution hot paths
//! (`ProcCtx::clone`, `merge_branch_ctxs`, `SlotWriteState` bitsets and CoW).
//!
//! Run with:
//! `cargo test --release -p sv-netlist --test perf_bench -- --ignored --nocapture`

use std::hint::black_box;
use std::time::Instant;
use sv_netlist::{lower_design, LowerConfig};
use sv_semantic::semantic_diags_with_options;
use sv_syntax::{parse_source, Options};

fn generate_heavy_proc_rtl(num_regs: usize, num_case_arms: usize, width: usize) -> String {
    let mut s = String::new();
    s.push_str("module heavy_proc (\n");
    s.push_str("    input  logic clk,\n");
    s.push_str("    input  logic rst_n,\n");
    s.push_str("    input  logic [7:0] sel,\n");
    s.push_str("    input  logic [3:0] mode,\n");
    s.push_str(&format!("    input  logic [{}:0] din,\n", width - 1));
    for r in 0..num_regs {
        s.push_str(&format!("    output logic [{}:0] q_{r},\n", width - 1));
    }
    s.push_str(&format!("    output logic [{}:0] comb_out\n", width - 1));
    s.push_str(");\n");

    // Large clocked FSM / register-file with sparse slot updates across many case arms & nested ifs.
    s.push_str("    always_ff @(posedge clk or negedge rst_n) begin\n");
    s.push_str("        if (!rst_n) begin\n");
    for r in 0..num_regs {
        s.push_str(&format!("            q_{r} <= '0;\n"));
    }
    s.push_str("        end else begin\n");
    s.push_str("            case (sel)\n");
    for arm in 0..num_case_arms {
        let r0 = arm % num_regs;
        let r1 = (arm + 1) % num_regs;
        s.push_str(&format!("                8'd{arm}: begin\n"));
        s.push_str(&format!("                    q_{r0} <= din ^ {width}'d{arm};\n"));
        s.push_str("                    if (mode[0]) begin\n");
        s.push_str(&format!("                        q_{r1} <= q_{r0} + {width}'d1;\n"));
        s.push_str("                    end else if (mode[1]) begin\n");
        s.push_str(&format!("                        q_{r1} <= q_{r0} - {width}'d1;\n"));
        s.push_str("                    end\n");
        s.push_str("                end\n");
    }
    s.push_str("                default: begin\n");
    s.push_str("                    q_0 <= din;\n");
    s.push_str("                end\n");
    s.push_str("            endcase\n");
    s.push_str("        end\n");
    s.push_str("    end\n");

    // Heavy combinational block with many wide slots and nested if/else chains.
    s.push_str("    always_comb begin\n");
    s.push_str("        comb_out = '0;\n");
    for arm in 0..32 {
        let r = arm % num_regs;
        if arm == 0 {
            s.push_str(&format!("        if (sel == 8'd{arm}) begin\n"));
        } else {
            s.push_str(&format!("        end else if (sel == 8'd{arm}) begin\n"));
        }
        s.push_str(&format!("            comb_out = q_{r} ^ din;\n"));
        s.push_str("            if (mode[2]) comb_out[31:0] = din[31:0];\n");
        s.push_str("            if (mode[3]) comb_out[63:32] = q_0[63:32];\n");
    }
    s.push_str("        end else begin\n");
    s.push_str("            comb_out = q_0;\n");
    s.push_str("        end\n");
    s.push_str("    end\n");
    s.push_str("endmodule\n");
    s
}

#[test]
#[ignore = "manual release benchmark"]
fn bench_netlist_heavy_proc_lowering() {
    let src = generate_heavy_proc_rtl(48, 96, 128);
    let tree = parse_source(&src, "heavy_proc.sv", Options::default());
    assert!(tree.errors.is_empty(), "parse errors: {:?}", tree.errors);
    let trees = [tree];
    let (sema, elab) = semantic_diags_with_options(&trees, &[], &[], &[]);
    assert!(sema.is_empty(), "sema errors: {:?}", sema);

    // Warmup
    let warm = lower_design(&trees, &elab.design, &LowerConfig::default()).unwrap_netlist();
    let states = warm.states.len();
    let vals = warm.values.len();
    black_box(&warm);

    let iters = 9;
    let mut samples = Vec::with_capacity(iters);
    for _ in 0..iters {
        let t0 = Instant::now();
        let nl = lower_design(&trees, &elab.design, &LowerConfig::default()).unwrap_netlist();
        let dt = t0.elapsed();
        black_box(nl.values.len());
        samples.push(dt.as_secs_f64() * 1000.0);
    }
    samples.sort_by(|a, b| a.total_cmp(b));
    let median = samples[iters / 2];
    let min = samples[0];
    println!(
        "[BENCH sv-netlist heavy_proc_lowering] states={states} values={vals} iters={iters} median={median:.3}ms min={min:.3}ms"
    );
}

fn generate_wide_sparse_if_rtl(num_regs: usize, width: usize) -> String {
    let mut s = String::new();
    s.push_str("module wide_sparse_if (\n");
    s.push_str("    input  logic clk,\n");
    s.push_str("    input  logic rst_n,\n");
    s.push_str(&format!("    input  logic [{}:0] en,\n", num_regs - 1));
    s.push_str(&format!("    input  logic [{}:0] din,\n", width - 1));
    for r in 0..num_regs {
        let comma = if r + 1 < num_regs { "," } else { "" };
        s.push_str(&format!("    output logic [{}:0] q_{r}{comma}\n", width - 1));
    }
    s.push_str(");\n");
    s.push_str("    always_ff @(posedge clk) begin\n");
    s.push_str("        if (!rst_n) begin\n");
    for r in 0..num_regs {
        s.push_str(&format!("            q_{r} <= '0;\n"));
    }
    s.push_str("        end else begin\n");
    // Pre-write all registers unconditionally, then conditionally override 1 per `if`
    // so `slot_writes` is full (N slots) during every branch clone & merge!
    for r in 0..num_regs {
        s.push_str(&format!("            q_{r} <= q_{r};\n"));
    }
    for r in 0..num_regs {
        s.push_str(&format!("            if (en[{r}]) q_{r} <= din ^ {width}'d{r};\n"));
    }
    s.push_str("        end\n");
    s.push_str("    end\n");
    s.push_str("endmodule\n");
    s
}

#[test]
#[ignore = "manual release benchmark"]
fn bench_netlist_wide_sparse_if_lowering() {
    let src = generate_wide_sparse_if_rtl(64, 256);
    let tree = parse_source(&src, "wide_sparse_if.sv", Options::default());
    assert!(tree.errors.is_empty(), "parse errors: {:?}", tree.errors);
    let trees = [tree];
    let (sema, elab) = semantic_diags_with_options(&trees, &[], &[], &[]);
    assert!(sema.is_empty(), "sema errors: {:?}", sema);

    let warm = lower_design(&trees, &elab.design, &LowerConfig::default()).unwrap_netlist();
    let states = warm.states.len();
    let vals = warm.values.len();
    black_box(&warm);

    let iters = 9;
    let mut samples = Vec::with_capacity(iters);
    for _ in 0..iters {
        let t0 = Instant::now();
        let nl = lower_design(&trees, &elab.design, &LowerConfig::default()).unwrap_netlist();
        let dt = t0.elapsed();
        black_box(nl.values.len());
        samples.push(dt.as_secs_f64() * 1000.0);
    }
    samples.sort_by(|a, b| a.total_cmp(b));
    let median = samples[iters / 2];
    let min = samples[0];
    println!(
        "[BENCH sv-netlist wide_sparse_if_lowering] states={states} values={vals} iters={iters} median={median:.3}ms min={min:.3}ms"
    );
}
