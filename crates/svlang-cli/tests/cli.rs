//! The `svlang` binary on small designs: output, files written and exit status.

use std::path::PathBuf;
use std::process::{Command, Output};

const COUNTER: &str = "module cnt #(parameter int W = 4) (input logic clk, rst, output logic [W-1:0] q);\n\
       initial q = '0;\n\
       always_ff @(posedge clk) if (rst) q <= '0; else if (q != 9) q <= q + 1'b1;\n\
       always @(posedge clk) in_range: assert (q <= 9);\n\
     endmodule\n";

/// A fresh directory holding `name` with `text`.
fn source(test: &str, name: &str, text: &str) -> (PathBuf, PathBuf) {
    let dir = std::env::temp_dir().join(format!("svlang-cli-{test}-{}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();
    let file = dir.join(name);
    std::fs::write(&file, text).unwrap();
    (dir, file)
}

fn svlang(args: &[&str]) -> Output {
    Command::new(env!("CARGO_BIN_EXE_svlang")).args(args).output().unwrap()
}

fn stdout(o: &Output) -> String {
    String::from_utf8_lossy(&o.stdout).into_owned()
}

fn stderr(o: &Output) -> String {
    String::from_utf8_lossy(&o.stderr).into_owned()
}

#[test]
fn check_clean_design() {
    let (_, f) = source("clean", "cnt.sv", COUNTER);
    let o = svlang(&["check", f.to_str().unwrap()]);
    assert_eq!(o.status.code(), Some(0), "{}", stderr(&o));
    assert_eq!(stdout(&o), "0 error(s), 0 warning(s)\n");
}

#[test]
fn check_reports_errors_as_text_and_json() {
    let (_, f) = source("bad", "bad.sv", "module bad;\n  assign x = ;\nendmodule\n");
    let o = svlang(&["check", f.to_str().unwrap()]);
    assert_eq!(o.status.code(), Some(1));
    let out = stdout(&o);
    assert!(out.contains("bad.sv:2:14: error: expected an expression"), "{out}");
    assert!(out.ends_with("1 error(s), 0 warning(s)\n"), "{out}");

    let o = svlang(&["check", "--json", f.to_str().unwrap()]);
    assert_eq!(o.status.code(), Some(1));
    let out = stdout(&o);
    assert!(out.starts_with("[\n  {\"file\": \"") && out.ends_with("}\n]\n"), "{out}");
    assert!(out.contains("\"line\": 2, \"column\": 14, \"stage\": \"parser\", \"severity\": \"error\""), "{out}");
}

#[test]
fn json_of_a_clean_design_is_an_empty_array() {
    let (_, f) = source("empty", "cnt.sv", COUNTER);
    let o = svlang(&["check", "--json", f.to_str().unwrap()]);
    assert_eq!((o.status.code(), stdout(&o).as_str()), (Some(0), "[]\n"));
}

#[test]
fn hier_applies_parameter_overrides() {
    let (_, f) = source("hier", "cnt.sv", COUNTER);
    let o = svlang(&["hier", f.to_str().unwrap(), "-G", "W=5"]);
    assert_eq!(o.status.code(), Some(0), "{}", stderr(&o));
    assert_eq!(stdout(&o), "$root instance cnt : cnt\ncnt parameter W = 5\n");
}

#[test]
fn cst_and_netlist_print_the_design() {
    let (_, f) = source("dump", "cnt.sv", COUNTER);
    let o = svlang(&["cst", f.to_str().unwrap()]);
    assert!(stdout(&o).starts_with("SourceFile\n  ModuleDecl\n"), "{}", stdout(&o));
    let o = svlang(&["netlist", f.to_str().unwrap()]);
    assert!(stdout(&o).starts_with("netlist cnt\n"), "{}", stdout(&o));
    let o = svlang(&["netlist", f.to_str().unwrap(), "--cut", "cnt.q"]);
    assert!(stdout(&o).contains("(cut)"), "{}", stdout(&o));
}

#[test]
fn btor2_names_the_assertion() {
    let (_, f) = source("btor2", "cnt.sv", COUNTER);
    let o = svlang(&["btor2", f.to_str().unwrap()]);
    assert_eq!(o.status.code(), Some(0), "{}", stderr(&o));
    assert!(stdout(&o).lines().any(|l| l.contains(" bad ") && l.ends_with(" cnt.in_range")), "{}", stdout(&o));
}

#[test]
fn aiger_writes_a_file_or_ascii() {
    let (dir, f) = source("aiger", "cnt.sv", COUNTER);
    let out = dir.join("cnt.aig");
    let o = svlang(&["aiger", f.to_str().unwrap(), "-o", out.to_str().unwrap()]);
    assert_eq!(o.status.code(), Some(0), "{}", stderr(&o));
    assert!(stdout(&o).is_empty());
    let bytes = std::fs::read(&out).unwrap();
    assert!(bytes.starts_with(b"aig "));

    let o = svlang(&["aiger", "--ascii", f.to_str().unwrap()]);
    assert!(stdout(&o).starts_with("aag "), "{}", stdout(&o));
    // Binary AIGER is never printed to the terminal.
    let o = svlang(&["aiger", f.to_str().unwrap()]);
    assert_eq!(o.status.code(), Some(2));
}

#[test]
fn a_design_that_cannot_be_lowered_exits_1() {
    let (_, f) = source(
        "two",
        "two.sv",
        "module two(input logic a, b, d, output logic p, q);\n always_ff @(posedge a) p <= d;\n always_ff @(posedge b) q <= d;\nendmodule\n",
    );
    let o = svlang(&["btor2", f.to_str().unwrap()]);
    assert_eq!(o.status.code(), Some(1));
    assert!(stderr(&o).contains("more than one clock"), "{}", stderr(&o));
    assert!(stdout(&o).is_empty());
}

#[test]
fn stages_says_how_far_a_design_gets() {
    let (_, f) = source("stages", "cnt.sv", COUNTER);
    let o = svlang(&["stages", f.to_str().unwrap()]);
    assert_eq!(o.status.code(), Some(0), "{}", stderr(&o));
    let out = stdout(&o);
    assert!(out.contains("\"blocked_at\": null"), "{out}");
    for key in ["\"parse\": ", "\"elaborate\": ", "\"lower\": ", "\"btor2\": {\"lines\": ", "\"states\": 1"] {
        assert!(out.contains(key), "{key} in {out}");
    }
    assert!(out.contains("\"modules\": [\"cnt\"]"), "{out}");

    let (_, f) = source("stages-inout", "pad.sv", "module pad (inout wire io, input logic a);\nendmodule\n");
    let o = svlang(&["stages", f.to_str().unwrap()]);
    assert_eq!(o.status.code(), Some(0), "{}", stderr(&o));
    assert!(stdout(&o).contains("\"blocked_at\": null"), "{}", stdout(&o));

    let (_, f) =
        source("stages-wand", "wand_net.sv", "module wand_net (input logic a); wand w; assign w = a; endmodule\n");
    let o = svlang(&["stages", f.to_str().unwrap()]);
    assert_eq!(o.status.code(), Some(0), "{}", stderr(&o));

    let (_, f) =
        source("stages-unsup", "unsup_always.sv", "module unsup_always (output reg q); always q = ~q; endmodule\n");
    let o = svlang(&["stages", f.to_str().unwrap()]);
    assert_eq!(o.status.code(), Some(1));
    let out = stdout(&o);
    assert!(out.contains("\"blocked_at\": \"lower\""), "{out}");
    assert!(out.contains("\"stage\": \"lower\", \"kind\": \"unsupported\""), "{out}");

    let (_, f) = source("stages-bad", "bad.sv", "module bad;\n  assign x = ;\nendmodule\n");
    let o = svlang(&["stages", f.to_str().unwrap()]);
    assert_eq!(o.status.code(), Some(1));
    assert!(stdout(&o).contains("\"blocked_at\": \"parse\""), "{}", stdout(&o));
}

#[test]
fn usage_errors_exit_2() {
    for args in [&[][..], &["frob", "x.sv"], &["check"], &["check", "/no/such/file.sv"], &["check", "--wat", "x.sv"]] {
        let o = svlang(args);
        assert_eq!(o.status.code(), Some(2), "{args:?}");
        assert!(stdout(&o).is_empty(), "{args:?}");
    }
    let o = svlang(&["help"]);
    assert_eq!(o.status.code(), Some(0));
    assert!(stdout(&o).contains("usage: svlang <command>"));
    let o = svlang(&["version"]);
    assert_eq!(stdout(&o), format!("svlang {}\n", env!("CARGO_PKG_VERSION")));
}

#[test]
fn properties_option_writes_concurrent_assertions() {
    let (_, f) = source(
        "props",
        "hs.sv",
        "module hs(input logic clk, req, output logic ack);\n\
           always_ff @(posedge clk) ack <= req;\n\
           a_ack: assert property (@(posedge clk) req |=> ack);\n\
         endmodule\n",
    );
    // Without --properties the assertion is left out and noted.
    let o = svlang(&["btor2", f.to_str().unwrap()]);
    assert_eq!(o.status.code(), Some(0), "{}", stderr(&o));
    assert!(!stdout(&o).lines().any(|l| l.contains(" bad ")), "{}", stdout(&o));
    assert!(stderr(&o).contains("note:"), "{}", stderr(&o));
    // With it, it is a bad line under its hierarchical name.
    let o = svlang(&["btor2", "--properties", f.to_str().unwrap()]);
    assert_eq!(o.status.code(), Some(0), "{}", stderr(&o));
    assert!(stdout(&o).lines().any(|l| l.contains(" bad ") && l.ends_with("hs.a_ack")), "{}", stdout(&o));
    assert!(stderr(&o).contains("1 of 1 concurrent properties compiled"), "{}", stderr(&o));
}

#[test]
fn yosys_writes_a_json_netlist() {
    let (_, f) = source("yosys", "cnt.sv", COUNTER);
    let o = svlang(&["yosys", f.to_str().unwrap()]);
    assert_eq!(o.status.code(), Some(0), "{}", stderr(&o));
    let out = stdout(&o);
    assert!(out.starts_with("{\n  \"creator\": \"svlang sv-yosys "), "{out}");
    assert!(out.contains("\"type\": \"$dff\"") && out.contains("\"cnt.in_range\""), "{out}");
}

#[test]
fn preprocess_expands_and_judges_only_the_preprocessor() {
    // The macro expands; the undeclared name it makes is not the preprocessor's business.
    let (_, f) = source(
        "pp",
        "pp.sv",
        "`define append(f) f``_master\n`ifdef NOPE\nhidden\n`endif\nmodule top;\n  initial $display(`append(clock));\nendmodule\n",
    );
    let o = svlang(&["preprocess", f.to_str().unwrap()]);
    assert_eq!(o.status.code(), Some(0), "{}", stderr(&o));
    assert_eq!(stdout(&o), "module top;\ninitial $display(clock_master);\nendmodule\n");
    assert_eq!(svlang(&["check", f.to_str().unwrap()]).status.code(), Some(1));

    let (_, f) = source("pp-bad", "bad.sv", "`include \"no_such_file.svh\"\nmodule top; endmodule\n");
    let o = svlang(&["preprocess", f.to_str().unwrap()]);
    assert_eq!(o.status.code(), Some(1));
    assert!(stderr(&o).contains("bad.sv:1:") && stderr(&o).contains("cannot find include file"), "{}", stderr(&o));
}

#[test]
fn an_unknown_top_is_an_error() {
    let (_, f) = source("notop", "cnt.sv", COUNTER);
    for command in ["check", "hier"] {
        let o = svlang(&[command, f.to_str().unwrap(), "-top", "nope"]);
        assert_eq!(o.status.code(), Some(1), "{command}");
        assert!((stdout(&o) + &stderr(&o)).contains("top module 'nope' is not defined"), "{command}");
    }
    assert_eq!(svlang(&["check", f.to_str().unwrap(), "-top", "cnt"]).status.code(), Some(0));
}

#[test]
fn declared_clocks_let_a_two_clock_design_through() {
    let (_, f) = source(
        "clocks",
        "two.sv",
        "module two(input logic a, b, d, output logic p, q);\n always_ff @(posedge a) p <= d;\n always_ff @(posedge b) q <= p;\nendmodule\n",
    );
    let path = f.to_str().unwrap();
    assert_eq!(svlang(&["btor2", path]).status.code(), Some(1));
    let o = svlang(&["btor2", path, "--clock", "a", "--clock", "b:2:1"]);
    assert_eq!(o.status.code(), Some(0), "{}", stderr(&o));
    assert_eq!(svlang(&["btor2", path, "--clock", "a:0"]).status.code(), Some(2));
    assert_eq!(svlang(&["btor2", path, "--clock", "a:x"]).status.code(), Some(2));
}

#[test]
fn liveness_goes_to_aiger_as_justice() {
    let (_, f) = source(
        "live",
        "live.sv",
        "module live (input logic clk, req, output logic gnt);\n always_ff @(posedge clk) gnt <= req;\n granted: assert property (@(posedge clk) req |-> s_eventually gnt);\nendmodule\n",
    );
    let o = svlang(&["aiger", "--ascii", "--properties", f.to_str().unwrap()]);
    assert_eq!(o.status.code(), Some(0), "{}", stderr(&o));
    let header: Vec<String> = stdout(&o).lines().next().unwrap().split_whitespace().map(str::to_owned).collect();
    assert_eq!(&header[8..], ["1", "0"], "{header:?}");
    assert!(stdout(&o).contains("j0 live.granted"), "{}", stdout(&o));
    // The Yosys writer says that it leaves the obligation out.
    let o = svlang(&["yosys", "--properties", f.to_str().unwrap()]);
    assert!(stderr(&o).contains("1 liveness obligation is not written"), "{}", stderr(&o));
}

#[test]
fn filelist_map_and_oracle_check_subcommands_work() {
    let (dir, f) = source("unified", "cnt.sv", COUNTER);
    let flist = dir.join("top.f");
    std::fs::write(&flist, format!("{}\n", f.display())).unwrap();

    let o = svlang(&["filelist", "--json", "-f", flist.to_str().unwrap()]);
    assert_eq!(o.status.code(), Some(0), "{}", stderr(&o));
    assert!(stdout(&o).contains("\"schema\":\"svlang-filelist/1\""), "{}", stdout(&o));

    let tb = dir.join("tb.sv");
    std::fs::write(
        &tb,
        "class uvm_object; endclass\n\
         class uvm_component extends uvm_object; endclass\n\
         class uvm_env extends uvm_component; endclass\n\
         class uvm_test extends uvm_component; endclass\n\
         class my_env extends uvm_env; endclass\n\
         class my_test extends uvm_test; my_env env; endclass\n",
    )
    .unwrap();
    let o = svlang(&["map", "--json", tb.to_str().unwrap()]);
    assert_eq!(o.status.code(), Some(0), "{}", stderr(&o));
    assert!(stdout(&o).contains("\"schema\":\"svlang-map/1\"") && stdout(&o).contains("\"my_env\""), "{}", stdout(&o));

    let o = svlang(&["check", "--symbols", f.to_str().unwrap()]);
    assert_eq!(o.status.code(), Some(0), "{}", stderr(&o));
    assert!(stdout(&o).contains("cnt parameter W") && stdout(&o).contains("errors 0"), "{}", stdout(&o));

    let o = svlang(&["lsp", "--version"]);
    assert_eq!(o.status.code(), Some(0), "{}", stderr(&o));
    assert!(stdout(&o).starts_with("svlang lsp "), "{}", stdout(&o));
}

#[test]
fn inout_port_net_type_validation() {
    for (tag, src) in [
        ("inout-var", "module bad(inout var logic [3:0] p); endmodule\n"),
        ("inout-reg", "module bad(inout reg [3:0] p); endmodule\n"),
        ("inout-bit", "module bad(inout bit [3:0] p); endmodule\n"),
        ("inout-nonansi-reg", "module bad(p); inout p; reg [3:0] p; endmodule\n"),
    ] {
        let (_, f) = source(tag, "bad.sv", src);
        let o = svlang(&["check", f.to_str().unwrap()]);
        assert_eq!(o.status.code(), Some(1), "{tag}: stdout={} stderr={}", stdout(&o), stderr(&o));
        let combined = stdout(&o) + &stderr(&o);
        assert!(combined.contains("inout port") && combined.contains("must be a net type"), "{tag}: {combined}");
    }

    for (tag, src) in [
        ("inout-wire", "module ok(inout wire [3:0] p); endmodule\n"),
        ("inout-struct", "typedef struct packed { logic a; logic b; } s_t;\nmodule ok(inout s_t p); endmodule\n"),
        ("inout-nonansi-logic", "module ok(p); inout [3:0] p; logic [3:0] p; endmodule\n"),
    ] {
        let (_, f) = source(tag, "ok.sv", src);
        let o = svlang(&["check", f.to_str().unwrap()]);
        assert_eq!(o.status.code(), Some(0), "{tag}: stdout={} stderr={}", stdout(&o), stderr(&o));
    }
}

#[test]
fn case_eq_mode_cli_and_stages_btor2_location() {
    let (_, f) = source(
        "case-eq-cli",
        "ce.sv",
        "module ce(input logic [3:0] a, output logic y);\n  assign y = (a !== 4'bxxxx);\nendmodule\n",
    );
    let path = f.to_str().unwrap();

    // Default reject mode fails in btor2 and reports exact file/line in `stages` JSON.
    let o_def = svlang(&["btor2", "--four-state", path]);
    assert_eq!(o_def.status.code(), Some(1), "stdout={}", stdout(&o_def));
    assert!(stderr(&o_def).contains("ce.sv:2:"), "stderr={}", stderr(&o_def));

    let o_st = svlang(&["stages", "--four-state", path]);
    assert_eq!(o_st.status.code(), Some(1));
    let st_out = stdout(&o_st);
    assert!(st_out.contains("\"blocked_at\": \"btor2\""), "{st_out}");
    assert!(st_out.contains("ce.sv\"") && st_out.contains("\"line\": 2"), "{st_out}");

    // `--case-eq-mode two-state-all` succeeds for both `btor2` and `aiger --ascii`.
    let o_btor = svlang(&["btor2", "--four-state", "--case-eq-mode", "two-state-all", path]);
    assert_eq!(o_btor.status.code(), Some(0), "stderr={}", stderr(&o_btor));
    let o_aig = svlang(&["aiger", "--ascii", "--four-state", "--case-eq-mode", "two-state-all", path]);
    assert_eq!(o_aig.status.code(), Some(0), "stderr={}", stderr(&o_aig));

    // Invalid `--case-eq-mode` exits with usage status 2.
    let o_bad = svlang(&["btor2", "--case-eq-mode", "bogus", path]);
    assert_eq!(o_bad.status.code(), Some(2));
}

#[test]
fn check_json_with_dialect_emits_valid_json() {
    let (_, clean) = source("json-dialect-clean", "cnt.sv", COUNTER);
    let clean_p = clean.to_str().unwrap();

    for args in [
        &["check", "--json", "--dialect", "any", clean_p][..],
        &["check", "--dialect", "vcs", "--json", clean_p][..],
        &["check", "--json", "--dialect", "xcelium", clean_p][..],
    ] {
        let o = svlang(args);
        assert_eq!(o.status.code(), Some(0), "args={args:?} stderr={}", stderr(&o));
        assert_eq!(stdout(&o), "[]\n", "args={args:?}");
    }

    // Without `--json`, oracle mode keeps emitting `errors 0`.
    let o_oracle = svlang(&["check", "--dialect", "any", clean_p]);
    assert_eq!(o_oracle.status.code(), Some(0), "stderr={}", stderr(&o_oracle));
    assert_eq!(stdout(&o_oracle), "errors 0\n");

    // Syntax error with `--json --dialect any` emits a JSON diagnostic array and exits 1.
    let (_, bad) = source("json-dialect-bad", "bad.sv", "module bad;\n  assign x = ;\nendmodule\n");
    let bad_p = bad.to_str().unwrap();
    let o_bad = svlang(&["check", "--json", "--dialect", "any", bad_p]);
    assert_eq!(o_bad.status.code(), Some(1), "stderr={}", stderr(&o_bad));
    let out = stdout(&o_bad);
    assert!(out.starts_with("[\n  {\"file\": \"") && out.ends_with("}\n]\n"), "{out}");
    assert!(out.contains("\"line\": 2, \"column\": 14, \"stage\": \"parser\", \"severity\": \"error\""), "{out}");
    assert!(!out.contains("errors "), "must not emit plain-text oracle footer in --json mode: {out}");
}

#[test]
fn dpi_import_check_accepts_and_netlist_reports_explicit_unsupported() {
    let src = "\
package p;
  import \"DPI-C\" c_impl = function int sv_fn(input int x);
endpackage

module top (input int a, output int y);
  import p::*;
  assign y = sv_fn(a);
endmodule
";
    let (_, f) = source("dpi-cli", "dpi.sv", src);
    let path = f.to_str().unwrap();

    // Non-netlist `svlang check` accepts valid DPI-C SV with 0 errors.
    let o_chk = svlang(&["check", path]);
    assert_eq!(o_chk.status.code(), Some(0), "stdout={} stderr={}", stdout(&o_chk), stderr(&o_chk));
    assert_eq!(stdout(&o_chk), "0 error(s), 0 warning(s)\n");

    // `svlang netlist` fails closed (rc=1) naming DPI-C (never "undeclared function").
    let o_nl = svlang(&["netlist", path]);
    assert_eq!(o_nl.status.code(), Some(1), "stdout={} stderr={}", stdout(&o_nl), stderr(&o_nl));
    let err = stderr(&o_nl);
    assert!(err.contains("DPI-C import function 'sv_fn'"), "stderr={err}");
    assert!(!err.contains("undeclared"), "stderr={err}");

    // `svlang check --netlist` also fails closed (rc=1) with explicit DPI-C diagnostic.
    let o_chk_nl = svlang(&["check", "--netlist", path]);
    assert_eq!(o_chk_nl.status.code(), Some(1), "stdout={} stderr={}", stdout(&o_chk_nl), stderr(&o_chk_nl));
    let out = stdout(&o_chk_nl);
    assert!(out.contains("DPI-C import function 'sv_fn'"), "stdout={out}");
    assert!(!out.contains("undeclared"), "stdout={out}");
}
