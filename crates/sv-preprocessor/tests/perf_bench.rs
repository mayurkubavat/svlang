//! Release micro-benchmarks for `sv-preprocessor` hot paths (`ws` allocation and `-mfcu` scaling).
//!
//! Run with:
//! `cargo test --release -p sv-preprocessor --test perf_bench -- --ignored --nocapture`

use std::hint::black_box;
use std::time::Instant;
use sv_preprocessor::{Options, Preprocessor};

fn generate_rtl_file(num_lines: usize) -> String {
    let mut s = String::with_capacity(num_lines * 80);
    s.push_str("`define WIDTH 32\n");
    s.push_str("`define STR(x) `\"val=x`\"\n");
    s.push_str("module bench_mod (\n");
    s.push_str("    input  logic              clk,\n");
    s.push_str("    input  logic              rst_n,\n");
    s.push_str("    input  logic [`WIDTH-1:0] a,\n");
    s.push_str("    output logic [`WIDTH-1:0] y\n");
    s.push_str(");\n");
    for i in 0..num_lines {
        s.push_str(&format!("    logic [`WIDTH-1:0] sig_{i}; assign sig_{i} = (a + 32'd{i}) ^ 32'hA5A5_5A5A;\n"));
    }
    s.push_str("    assign y = sig_0;\n");
    s.push_str("endmodule\n");
    s
}

#[test]
#[ignore = "manual release benchmark"]
fn bench_preprocess_single_large_file() {
    let src = generate_rtl_file(4_000);
    // Warmup
    let warm = Preprocessor::new(Options::default()).run_source(&src, "bench.sv");
    let tok_count = warm.tokens.len();
    black_box(&warm);

    let iters = 15;
    let mut samples = Vec::with_capacity(iters);
    for _ in 0..iters {
        let t0 = Instant::now();
        let out = Preprocessor::new(Options::default()).run_source(&src, "bench.sv");
        let dt = t0.elapsed();
        black_box(out.tokens.len());
        samples.push(dt.as_secs_f64() * 1000.0);
    }
    samples.sort_by(|a, b| a.total_cmp(b));
    let median = samples[iters / 2];
    let min = samples[0];
    println!(
        "[BENCH sv-preprocessor single_large_file] tokens={tok_count} iters={iters} median={median:.3}ms min={min:.3}ms"
    );
}

#[test]
#[ignore = "manual release benchmark"]
fn bench_preprocess_mfcu_many_files() {
    let n_files = 1_500usize;
    let owned: Vec<(String, String)> = (0..n_files)
        .map(|i| {
            let name = format!("unit_{i:04}.sv");
            let text = format!(
                "module m_{i} (input logic [7:0] a, output logic [7:0] b);\n    assign b = a + 8'd{};\nendmodule\n",
                i & 0xff
            );
            (name, text)
        })
        .collect();
    let inputs: Vec<(&str, &str)> = owned.iter().map(|(n, t)| (n.as_str(), t.as_str())).collect();

    // Warmup
    let warm = Preprocessor::new(Options::default()).run_sources(&inputs);
    let tok_count = warm.tokens.len();
    let file_count = warm.files.len();
    black_box(&warm);

    let iters = 9;
    let mut samples = Vec::with_capacity(iters);
    for _ in 0..iters {
        let t0 = Instant::now();
        let out = Preprocessor::new(Options::default()).run_sources(&inputs);
        let dt = t0.elapsed();
        black_box((out.tokens.len(), out.files.len()));
        samples.push(dt.as_secs_f64() * 1000.0);
    }
    samples.sort_by(|a, b| a.total_cmp(b));
    let median = samples[iters / 2];
    let min = samples[0];
    println!(
        "[BENCH sv-preprocessor mfcu_many_files] files={file_count} tokens={tok_count} iters={iters} median={median:.3}ms min={min:.3}ms"
    );
}
