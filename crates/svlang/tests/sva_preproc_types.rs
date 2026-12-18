//! Integration tests covering IEEE 1800-2023 SVA aborts/disable iff, mixed
//! timescales, `-mfcu` vs `-sfcu` compilation-unit isolation & `` `resetall ``,
//! preprocessor macro pasting/stringification/defaults/`` `line ``, user-defined
//! `nettype` resolution functions, parameterized class static specializations &
//! forward `typedef class`, abstract/instance-`const`/`extern` class semantics,
//! and `tagged union` / `matches` pattern expressions.

use svlang::netlist::{LowerConfig, LowerOutcome, PropertyOptions, PropertyOutcome};
use svlang::preprocessor::{Options as PpOptions, Preprocessor};
use svlang::semantic::elab_ir::{ElabItemKind, RtlType, Timescale};
use svlang::semantic::expr::{ExprArena, ExprBinder, ExprKind};
use svlang::semantic::sva_ir::{PropExpr, PropKind, SvaBinder};
use svlang::semantic::{elaborate_full, semantic_diags, spec_symbol_lines};
use svlang::source::{CompilationUnitMode, Dialect, FileList, ProcessEnv};
use svlang::syntax::{parse_source, SyntaxKind};
use svlang::Driver;

fn all_diags(src: &str) -> Vec<String> {
    let comp = Driver::new().add_source("t.sv", src).compile().unwrap();
    let (d, _elab) = semantic_diags(comp.trees(), &[]);
    d.into_iter().map(|x| x.message).collect()
}

#[test]
fn sva_abort_sync_async_and_disable_iff() {
    let src = r#"
module top(
    input logic clk,
    input logic rst,
    input logic abort_s,
    input logic abort_a,
    input logic req,
    input logic gnt
);
    default disable iff (rst);

    property p_sync_acc;
        @(posedge clk) sync_accept_on(abort_s) (req |-> ##1 gnt);
    endproperty
    property p_sync_rej;
        @(posedge clk) sync_reject_on(abort_s) (req |-> ##1 gnt);
    endproperty
    property p_async_acc;
        @(posedge clk) disable iff (rst) accept_on(abort_a) (req |-> ##1 gnt);
    endproperty
    property p_async_rej;
        @(posedge clk) disable iff (rst) reject_on(abort_a) (req |-> ##1 gnt);
    endproperty

    a_sync_acc:  assert property (p_sync_acc);
    a_sync_rej:  assert property (p_sync_rej);
    a_async_acc: assert property (p_async_acc);
    a_async_rej: assert property (p_async_rej);
endmodule
"#;

    let comp = Driver::new().add_source("sva_aborts.sv", src).top("top").compile().unwrap();
    assert!(comp.trees()[0].errors.is_empty(), "parse errors: {:?}", comp.trees()[0].errors);
    assert!(comp.trees()[0].pp_diagnostics.is_empty(), "pp diags: {:?}", comp.trees()[0].pp_diagnostics);

    let elab = comp.elaborate();
    assert!(elab.diags.is_empty(), "elab diags: {:?}", elab.diags);

    let top_id = elab.design.instance_by_path("top").unwrap();
    let mut arena = ExprArena::default();
    let mut binder = SvaBinder::new(comp.trees(), &elab.design, &mut arena);
    let props = binder.bind_instance_properties(top_id);
    assert!(binder.diags.is_empty(), "SVA binder diags: {:?}", binder.diags);
    assert_eq!(props.len(), 4);

    let check_abort = |label: &str, want_sync: bool, want_reject: bool| {
        let bp = props.iter().find(|p| p.label.as_deref() == Some(label)).expect(label);
        assert_eq!(bp.kind, PropKind::Assert);
        assert!(bp.disable_iff.is_some(), "{label} must preserve effective disable iff");
        match &bp.expr {
            PropExpr::AcceptOn { sync, reject, .. } => {
                assert_eq!(*sync, want_sync, "{label} sync flag");
                assert_eq!(*reject, want_reject, "{label} reject flag");
            }
            other => panic!("{label}: expected PropExpr::AcceptOn, got {other:?}"),
        }
    };
    check_abort("a_sync_acc", true, false);
    check_abort("a_sync_rej", true, true);
    check_abort("a_async_acc", false, false);
    check_abort("a_async_rej", false, true);

    let mut nl = match comp.lower_netlist(&LowerConfig::default()) {
        LowerOutcome::Lowered(nl) => nl,
        other => panic!("expected lowered netlist, got {other:?}"),
    };
    assert_eq!(nl.properties.len(), 4, "all 4 abort properties must be preserved in netlist");
    let compiled = nl.compile_properties(&PropertyOptions::default());
    assert_eq!(compiled.len(), 4);
    assert!(
        compiled.iter().all(|o| matches!(o, PropertyOutcome::Compiled { .. })),
        "all 4 abort properties must compile cleanly: {compiled:?}",
    );

    // Nested `disable iff` inside a property must be rejected by SvaBinder.
    let bad_src = r#"
module bad_dis(input logic clk, input logic r1, input logic r2, input logic a);
    property p_inner;
        disable iff (r2) a;
    endproperty
    a_bad: assert property (@(posedge clk) disable iff (r1) p_inner);
endmodule
"#;
    let bad_trees = vec![parse_source(bad_src, "bad_dis.sv", PpOptions::default())];
    let bad_elab = elaborate_full(&bad_trees, &["bad_dis".to_string()]);
    let bad_top = bad_elab.design.instance_by_path("bad_dis").unwrap();
    let mut bad_arena = ExprArena::default();
    let mut bad_binder = SvaBinder::new(&bad_trees, &bad_elab.design, &mut bad_arena);
    let _ = bad_binder.bind_instance_properties(bad_top);
    assert!(
        bad_binder.diags.iter().any(|d| d.message.contains("disable iff")),
        "nested disable iff must be diagnosed, got: {:?}",
        bad_binder.diags
    );
}

#[test]
fn mixed_timescale_timeunit_and_global_precision() {
    let f1 = r#"
`timescale 1ns / 1ps
module ip_fast(input logic a, output logic y);
    assign y = a;
endmodule
"#;
    let f2 = r#"
`timescale 1us / 1ns
module ip_precise(input logic a, output logic y);
    timeunit 10ns;
    timeprecision 100fs;
    assign y = a;
endmodule

module ip_combined(input logic a, output logic y);
    timeunit 100ps / 10ps;
    assign y = a;
endmodule
"#;
    let f3 = r#"
`timescale 10ns / 1ns
module top(input logic a, output logic y1, output logic y2, output logic y3);
    ip_fast     u_fast(.a(a), .y(y1));
    ip_precise  u_prec(.a(a), .y(y2));
    ip_combined u_comb(.a(a), .y(y3));
endmodule
"#;

    let comp = Driver::new()
        .sfcu()
        .add_source("ip_fast.sv", f1)
        .add_source("ip_precise.sv", f2)
        .add_source("top.sv", f3)
        .top("top")
        .compile()
        .unwrap();
    let elab = comp.elaborate();
    assert!(elab.diags.is_empty(), "elab diags: {:?}", elab.diags);

    let inst_ts = |path: &str| -> Timescale {
        let id = elab.design.instance_by_path(path).unwrap_or_else(|| panic!("missing instance {path}"));
        elab.design.instance(id).timescale.unwrap_or_else(|| panic!("missing timescale on {path}"))
    };

    // Power-of-10 femtoseconds: 1fs=0, 100fs=2, 1ps=3, 10ps=4, 100ps=5, 1ns=6, 10ns=7.
    let ts_top = inst_ts("top");
    assert_eq!(ts_top, Timescale { unit: 7, precision: 6 });
    assert_eq!((ts_top.unit_exp_s(), ts_top.precision_exp_s()), (-8, -9));

    let ts_fast = inst_ts("top.u_fast");
    assert_eq!(ts_fast, Timescale { unit: 6, precision: 3 });

    // Local `timeunit 10ns; timeprecision 100fs;` overrides enclosing `` `timescale 1us / 1ns ``.
    let ts_prec = inst_ts("top.u_prec");
    assert_eq!(ts_prec, Timescale { unit: 7, precision: 2 });

    // Combined `timeunit 100ps / 10ps;` overrides enclosing `` `timescale ``.
    let ts_comb = inst_ts("top.u_comb");
    assert_eq!(ts_comb, Timescale { unit: 5, precision: 4 });

    // Global minimum precision across all elaborated design elements is 100fs (= 2).
    assert_eq!(elab.design.global_time_precision, Some(2));
}

#[test]
fn mfcu_vs_sfcu_compilation_unit_and_resetall() {
    // 1. CLI filelist parsing of `-mfcu` and `-sfcu`.
    let cwd = std::env::current_dir().unwrap();
    let fl_mfcu = FileList::read_args(["-mfcu"], &cwd, Dialect::Any, &ProcessEnv);
    assert_eq!(fl_mfcu.compilation_unit, Some(CompilationUnitMode::MultiFile));
    let fl_sfcu = FileList::read_args(["-sfcu"], &cwd, Dialect::Any, &ProcessEnv);
    assert_eq!(fl_sfcu.compilation_unit, Some(CompilationUnitMode::SingleFile));

    // 2. `-mfcu`: macros AND `$unit` parameters/typedefs are shared across files.
    let mfcu_a = r#"
`define SHARED_W 12
localparam int UNIT_OFFSET = 5;
typedef logic [`SHARED_W-1:0] shared_word_t;
"#;
    let mfcu_b = r#"
module top(input shared_word_t a, output logic [`SHARED_W-1:0] y);
    localparam int TOTAL = `SHARED_W + UNIT_OFFSET;
    assign y = a + TOTAL;
endmodule
"#;
    let comp_mfcu =
        Driver::new().mfcu().add_source("a.sv", mfcu_a).add_source("b.sv", mfcu_b).top("top").compile().unwrap();
    assert!(comp_mfcu.trees().iter().all(|t| t.errors.is_empty() && t.pp_diagnostics.is_empty()));
    let elab_mfcu = comp_mfcu.elaborate();
    assert!(elab_mfcu.diags.is_empty(), "mfcu elab diags: {:?}", elab_mfcu.diags);
    let top_id = elab_mfcu.design.instance_by_path("top").unwrap();
    let total_val = elab_mfcu
        .design
        .instance(top_id)
        .params
        .iter()
        .find(|(n, _)| n == "TOTAL")
        .and_then(|(_, v)| v.as_ref())
        .and_then(|cv| cv.v.to_i128());
    assert_eq!(total_val, Some(17));

    // 3. `-sfcu`: per-file isolated `$unit` scopes allow identical names with distinct values
    // and prevent cross-file `$unit` leakage.
    let sfcu_a = r#"
localparam int UNIT_K = 10;
module mod_a(output logic [7:0] y);
    localparam int OUT_A = UNIT_K;
    assign y = OUT_A[7:0];
endmodule
"#;
    let sfcu_b = r#"
localparam int UNIT_K = 25;
module top(output logic [7:0] ya, output logic [7:0] yb);
    localparam int OUT_B = UNIT_K;
    mod_a u_a(.y(ya));
    assign yb = OUT_B[7:0];
endmodule
"#;
    let comp_sfcu =
        Driver::new().sfcu().add_source("a.sv", sfcu_a).add_source("b.sv", sfcu_b).top("top").compile().unwrap();
    let elab_sfcu = comp_sfcu.elaborate();
    assert!(elab_sfcu.diags.is_empty(), "sfcu elab diags: {:?}", elab_sfcu.diags);
    let ua = elab_sfcu.design.instance_by_path("top.u_a").unwrap();
    let top = elab_sfcu.design.instance_by_path("top").unwrap();
    let out_a = elab_sfcu
        .design
        .instance(ua)
        .params
        .iter()
        .find(|(n, _)| n == "OUT_A")
        .and_then(|(_, v)| v.as_ref())
        .and_then(|c| c.v.to_i128());
    let out_b = elab_sfcu
        .design
        .instance(top)
        .params
        .iter()
        .find(|(n, _)| n == "OUT_B")
        .and_then(|(_, v)| v.as_ref())
        .and_then(|c| c.v.to_i128());
    assert_eq!(out_a, Some(10), "mod_a must see its own file's $unit::UNIT_K == 10");
    assert_eq!(out_b, Some(25), "top must see its own file's $unit::UNIT_K == 25");

    // Cross-file `$unit` reference must be diagnosed in `-sfcu` mode.
    let sfcu_leak_a = "localparam int SECRET_UNIT = 7;\nmodule m1; endmodule\n";
    let sfcu_leak_b = "module m2(output int y); assign y = SECRET_UNIT; endmodule\n";
    let comp_leak =
        Driver::new().sfcu().add_source("l1.sv", sfcu_leak_a).add_source("l2.sv", sfcu_leak_b).compile().unwrap();
    let (leak_diags, _) = semantic_diags(comp_leak.trees(), &[]);
    assert!(
        leak_diags.iter().any(|d| d.message.contains("SECRET_UNIT")),
        "expected undeclared diagnostic for cross-file $unit ref in -sfcu, got: {leak_diags:?}"
    );

    // 4. `` `resetall `` restores default_nettype, celldefine, and clears active timescale.
    let reset_src = r#"
`timescale 1ns / 1ps
`default_nettype none
`celldefine
module cell_m; endmodule
`resetall
module plain_m; endmodule
"#;
    let mut pp = Preprocessor::new(PpOptions::default());
    let out = pp.run_source(reset_src, "reset.sv");
    assert!(out.diagnostics.is_empty(), "pp diags: {:?}", out.diagnostics);
    assert_eq!(out.default_nettypes.last().map(|(_, s)| s.as_ref()), Some("wire"));
    assert_eq!(out.celldefines.last().map(|(_, c)| *c), Some(false));
    assert_eq!(out.timescale_specs.last().map(|(_, s)| *s), Some(None));

    // `` `resetall `` inside a module must produce a preprocessor diagnostic.
    let bad_reset = "module m;\n`resetall\nendmodule\n";
    let mut pp2 = Preprocessor::new(PpOptions::default());
    let out2 = pp2.run_source(bad_reset, "bad_reset.sv");
    assert!(
        out2.diagnostics.iter().any(|d| d.message.contains("resetall")),
        "expected diagnostic for `resetall inside module, got: {:?}",
        out2.diagnostics
    );
}

#[test]
fn preprocessor_macro_paste_stringify_defaults_and_line() {
    let src = r#"
`define PASTE(a, b) a``_``b
`define DECL_OPT(pfx, name) logic pfx``name;
`define STR_QUOTE(msg) `"hello `\`"msg`\`"`"
`define DEF_ADD(x = 10, y = 20) ((x) + (y))

module m;
    logic `PASTE(sig, 0);
    `DECL_OPT(pre_, bus)
    `DECL_OPT(, bare_sig)
    localparam string S = `STR_QUOTE(world);
    localparam int A1 = `DEF_ADD();
    localparam int A2 = `DEF_ADD(5, );
    localparam int A3 = `DEF_ADD(, 7);
`line 500 "generated_rtl.sv" 0
    localparam string F = `__FILE__;
    localparam int    L = `__LINE__;
endmodule
"#;
    let mut pp = Preprocessor::new(PpOptions::default());
    let out = pp.run_source(src, "orig.sv");
    assert!(out.diagnostics.is_empty(), "pp diags: {:?}", out.diagnostics);

    let toks: Vec<&str> = out.tokens.iter().map(|t| &*t.text).collect();
    assert!(toks.contains(&"sig_0"), "token pasting failed: {toks:?}");
    assert!(toks.contains(&"pre_bus"), "non-empty prefix paste failed: {toks:?}");
    // Empty LHS of `` must NOT glue `logic` + `bare_sig` into `logicbare_sig`.
    assert!(toks.contains(&"bare_sig"), "empty LHS paste failed: {toks:?}");
    assert!(!toks.contains(&"logicbare_sig"), "empty LHS wrongly glued preceding token: {toks:?}");
    // Stringification with escaped quotes.
    assert!(toks.contains(&"\"hello \\\"world\\\"\""), "stringify with escaped quotes failed: {toks:?}");
    // Default macro arguments and empty actuals.
    let joined = toks.join(" ");
    assert!(joined.contains("A1 = ( ( 10 ) + ( 20 ) )"), "all-default args failed: {joined}");
    assert!(joined.contains("A2 = ( ( 5 ) + ( 20 ) )"), "trailing empty actual failed: {joined}");
    assert!(joined.contains("A3 = ( ( 10 ) + ( 7 ) )"), "leading empty actual failed: {joined}");
    // `line directive updates `__FILE__ and `__LINE__ and records metadata.
    assert!(joined.contains("F = \"generated_rtl.sv\""), "`line did not update `__FILE__: {joined}");
    assert!(joined.contains("L = 501"), "`line did not update `__LINE__: {joined}");
    assert_eq!(out.line_directives.len(), 1);
    assert_eq!(out.line_directives[0].1, 500);
    assert_eq!(&*out.line_directives[0].2, "generated_rtl.sv");
    assert_eq!(out.line_directives[0].3, 0);
}

#[test]
fn nettype_rnm_resolution_function_signature() {
    let good = r#"
package rnm_pkg;
    typedef struct {
        real v;
        real r;
    } rnm_t;

    function automatic rnm_t resolve_rnm(input rnm_t drivers[]);
        rnm_t out;
        out.v = 0.0;
        out.r = 1.0;
        return out;
    endfunction
endpackage

module top;
    function automatic real resolve_real(input real d[]);
        return d.size() > 0 ? d[0] : 0.0;
    endfunction

    nettype real wreal_net with resolve_real;
    nettype rnm_pkg::rnm_t rnm_net with rnm_pkg::resolve_rnm;
    wreal_net a;
    rnm_net b;
endmodule
"#;
    let good_diags = all_diags(good);
    assert!(good_diags.is_empty(), "valid nettype declarations produced diags: {good_diags:?}");

    // Bad 1: return type mismatch (`int` instead of `real`).
    let bad_ret = r#"
module m;
    function automatic int bad_ret(input real d[]);
        return 0;
    endfunction
    nettype real wreal_net with bad_ret;
endmodule
"#;
    let d1 = all_diags(bad_ret);
    assert!(d1.iter().any(|m| m.contains("return type")), "expected return type mismatch diag, got: {d1:?}");

    // Bad 2: argument element type mismatch (`int []` instead of `real []`).
    let bad_arg_ty = r#"
module m;
    function automatic real bad_arg(input int d[]);
        return 0.0;
    endfunction
    nettype real wreal_net with bad_arg;
endmodule
"#;
    let d2 = all_diags(bad_arg_ty);
    assert!(d2.iter().any(|m| m.contains("argument type")), "expected argument type mismatch diag, got: {d2:?}");

    // Bad 3: scalar (non-dynamic-array) argument.
    let bad_scalar = r#"
module m;
    function automatic real bad_scalar(input real d);
        return d;
    endfunction
    nettype real wreal_net with bad_scalar;
endmodule
"#;
    let d3 = all_diags(bad_scalar);
    assert!(d3.iter().any(|m| m.contains("dynamic array")), "expected dynamic array diag, got: {d3:?}");

    // Bad 4: non-input direction (`output`).
    let bad_dir = r#"
module m;
    function automatic real bad_dir(output real d[]);
        return 0.0;
    endfunction
    nettype real wreal_net with bad_dir;
endmodule
"#;
    let d4 = all_diags(bad_dir);
    assert!(d4.iter().any(|m| m.contains("input")), "expected input direction diag, got: {d4:?}");
}

#[test]
fn parameterized_class_static_specializations_and_forward_typedef() {
    let src = r#"
package p_cls;
    typedef class NodeB;

    class NodeA;
        NodeB peer;
        int id;
    endclass

    class NodeB;
        NodeA peer;
        int id;
    endclass

    class Counter #(int W = 8);
        static int cnt = 0;
        logic [W-1:0] val;
    endclass
endpackage

module top;
    import p_cls::*;
    NodeA a;
    NodeB b;
    Counter#(8) c8;
    Counter#(16) c16;

    initial begin
        a = new();
        b = new();
        a.peer = b;
        b.peer = a;
        Counter#(8)::cnt = 1;
        Counter#(16)::cnt = 2;
        p_cls::Counter#(32)::cnt = 3;
    end
endmodule
"#;
    let comp = Driver::new().add_source("param_cls.sv", src).compile().unwrap();
    assert!(comp.trees()[0].errors.is_empty(), "parse errors: {:?}", comp.trees()[0].errors);
    let (diags, _) = semantic_diags(comp.trees(), &[]);
    assert!(diags.is_empty(), "unexpected diagnostics for parameterized static / forward typedef: {diags:?}");

    let scopes = comp.scopes();
    let spec_dump = spec_symbol_lines(comp.trees(), &scopes, true, true).join("\n");
    assert!(spec_dump.contains("Counter#(8)"), "missing Counter#(8) specialization:\n{spec_dump}");
    assert!(spec_dump.contains("Counter#(16)"), "missing Counter#(16) specialization:\n{spec_dump}");
    assert!(spec_dump.contains("Counter#(32)"), "missing Counter#(32) specialization from scoped expr:\n{spec_dump}");
    assert!(spec_dump.contains("Counter#(8) variable cnt : int"), "missing static cnt on Counter#(8):\n{spec_dump}");
    assert!(spec_dump.contains("Counter#(16) variable cnt : int"), "missing static cnt on Counter#(16):\n{spec_dump}");
    assert!(spec_dump.contains("Counter#(8) variable val : logic[7:0]"), "missing W=8 val width:\n{spec_dump}");
    assert!(spec_dump.contains("Counter#(16) variable val : logic[15:0]"), "missing W=16 val width:\n{spec_dump}");
}

#[test]
fn abstract_class_instance_const_and_extern_method_signatures() {
    // Valid baseline: concrete derived class, instance const assigned in new(), matching extern body,
    // shallow copy, and $cast.
    let good = r#"
virtual class Base;
    const int id;
    const int TAG = 7;

    function new(int init_id);
        this.id = init_id;
    endfunction

    pure virtual function int compute(input int x);
endclass

class Derived extends Base;
    int extra;

    function new(int init_id, int e);
        super.new(init_id);
        extra = e;
    endfunction

    extern virtual function int compute(input int x);
endclass

function int Derived::compute(input int x);
    return x + id + extra;
endfunction

module top;
    Base b;
    Derived d1, d2, d3;
    int ok;
    initial begin
        d1 = new(42, 3);
        b = d1;
        d2 = new d1;
        ok = $cast(d3, b);
    end
endmodule
"#;
    let good_diags = all_diags(good);
    assert!(good_diags.is_empty(), "valid OOP baseline produced diags: {good_diags:?}");

    // Bad 1: direct instantiation of abstract `virtual class`.
    let bad_abs = r#"
virtual class AbstractBase;
    int x;
endclass
module top;
    AbstractBase a;
    initial begin
        a = new();
    end
endmodule
"#;
    let d_abs = all_diags(bad_abs);
    assert!(
        d_abs.iter().any(|m| m.contains("cannot instantiate abstract class")),
        "expected abstract class instantiation error, got: {d_abs:?}"
    );

    // Bad 2: assigning instance `const` outside `new()` AND assigning global `const` inside `new()`.
    let bad_const = r#"
class Holder;
    const int inst_c;
    const int glob_c = 1;

    function new(int v);
        inst_c = v;
        glob_c = v;
    endfunction

    function void mutate(int v);
        this.inst_c = v;
    endfunction
endclass
module top;
    Holder h;
    initial begin
        h = new(1);
        h.inst_c = 2;
    end
endmodule
"#;
    let d_const = all_diags(bad_const);
    assert!(
        d_const.iter().any(|m| m.contains("cannot assign to const variable 'glob_c'")),
        "expected global const error in new(), got: {d_const:?}"
    );
    assert!(
        d_const.iter().filter(|m| m.contains("instance const property 'inst_c'")).count() >= 2,
        "expected instance const errors in mutate() and top, got: {d_const:?}"
    );

    // Bad 3: `extern` out-of-block method prototype/body signature mismatches.
    let bad_extern = r#"
class Svc;
    extern function int foo(input int a, output int b);
    extern task bar(input int x);
endclass

function int Svc::foo(input string a, input int b);
    return 0;
endfunction

function void Svc::bar(input int x);
endfunction
"#;
    let d_ext = all_diags(bad_extern);
    assert!(
        d_ext.iter().any(|m| m.contains("type 'string', expected 'int'")),
        "expected arg type mismatch diag on extern method, got: {d_ext:?}"
    );
    assert!(
        d_ext.iter().any(|m| m.contains("direction 'input', expected 'output'")),
        "expected arg direction mismatch diag on extern method, got: {d_ext:?}"
    );
    assert!(
        d_ext.iter().any(|m| m.contains("function/task kind")),
        "expected function/task kind mismatch diag on extern method, got: {d_ext:?}"
    );
}

#[test]
fn tagged_union_member_typing_and_matches_patterns() {
    let src = r#"
module top(
    input  logic [15:0] din,
    output logic        is_valid,
    output logic        is_gt10
);
    typedef union tagged packed {
        void         Invalid;
        logic [15:0] Valid;
    } opt16_t;

    typedef union tagged {
        void None;
        int  Some;
    } opt_unpacked_t;

    opt16_t u_p;
    opt_unpacked_t u_u;

    assign u_p = tagged Valid 16'h002A;
    assign is_valid = (u_p matches tagged Valid .v);
    assign is_gt10  = (u_p matches tagged Valid .v &&& (v > 16'd10));
endmodule
"#;
    let tree = parse_source(src, "tagged_u.sv", PpOptions::default());
    assert!(tree.errors.is_empty(), "parse errors: {:?}", tree.errors);
    let trees = vec![tree];
    let elab = elaborate_full(&trees, &["top".to_string()]);
    assert!(elab.diags.is_empty(), "elab diags: {:?}", elab.diags);

    let top_id = elab.design.instance_by_path("top").unwrap();
    let inst = elab.design.instance(top_id);

    // Check packed tagged union RtlType: 1 tag bit + 16 payload bits = 17 bits.
    let up_sym = inst.symbol("u_p").unwrap();
    match &elab.design.symbol(up_sym).ty {
        RtlType::TaggedUnion { packed, tag_width, width, fields, .. } => {
            assert!(*packed);
            assert_eq!(*tag_width, 1);
            assert_eq!(*width, Some(17));
            assert_eq!(fields.len(), 2);
            assert_eq!(fields[0].0, "Invalid");
            assert!(matches!(fields[0].1, RtlType::Void));
            assert_eq!(fields[1].0, "Valid");
            assert_eq!(fields[1].1.bit_width(), Some(16));
        }
        other => panic!("expected TaggedUnion for u_p, got {other:?}"),
    }

    // Check unpacked tagged union RtlType.
    let uu_sym = inst.symbol("u_u").unwrap();
    match &elab.design.symbol(uu_sym).ty {
        RtlType::TaggedUnion { packed, tag_width, width, fields, .. } => {
            assert!(!*packed);
            assert_eq!(*tag_width, 1);
            assert_eq!(*width, None);
            assert_eq!(fields.len(), 2);
        }
        other => panic!("expected unpacked TaggedUnion for u_u, got {other:?}"),
    }

    // Bind `tagged Valid 16'h002A` and both `matches` expressions through ExprBinder.
    let mut arena = ExprArena::default();
    let mut binder = ExprBinder::new(&trees, &elab.design, top_id, "", &[], &mut arena);
    let up_ty = elab.design.symbol(up_sym).ty.clone();
    let assigns: Vec<_> = inst.items.iter().filter(|it| it.kind == ElabItemKind::ContinuousAssign).collect();
    assert_eq!(assigns.len(), 3);

    let assign_rhs = |t: &svlang::syntax::Tree, assign_node: svlang::syntax::NodeId| {
        let bin = t.children(assign_node).find(|&c| t.kind(c) == SyntaxKind::BinaryExpr).unwrap();
        t.children(bin).nth(1).unwrap()
    };

    // Assign 0: `u_p = tagged Valid 16'h002A;`
    let rhs0 = assign_rhs(&trees[0], assigns[0].node);
    let e0 = binder.bind_assigned(0, rhs0, &up_ty).expect("bind tagged Valid");
    assert!(binder.diags.is_empty(), "diags on tagged Valid: {:?}", binder.diags);
    match &binder.arena.get(e0).kind {
        ExprKind::Tagged { member, tag_index, value } => {
            assert_eq!(member, "Valid");
            assert_eq!(*tag_index, 1);
            assert!(value.is_some());
        }
        other => panic!("expected ExprKind::Tagged, got {other:?}"),
    }
    // Folded constant value: tag=1 (MSB bit 16), payload=0x002A => 0x1002A.
    assert_eq!(binder.arena.get(e0).cval.as_ref().and_then(|c| c.v.to_i128()), Some(0x1_002A));

    // Assign 1: `(u_p matches tagged Valid .v)` -> 1-bit 2-state `bit`
    let rhs1 = assign_rhs(&trees[0], assigns[1].node);
    let e1 = binder.bind_self(0, rhs1).expect("bind matches");
    assert!(binder.diags.is_empty(), "diags on matches: {:?}", binder.diags);
    assert_eq!(binder.arena.get(e1).ty, RtlType::Integral { width: 1, signed: false, four_state: false });
    assert!(matches!(&binder.arena.get(e1).kind, ExprKind::Matches { tagged_member: Some(m), .. } if m == "Valid"));

    // Assign 2: `(u_p matches tagged Valid .v &&& (v > 16'd10))` -> `.v` bound for guard!
    let rhs2 = assign_rhs(&trees[0], assigns[2].node);
    let e2 = binder.bind_self(0, rhs2).expect("bind matches with &&& guard");
    assert!(binder.diags.is_empty(), "diags on matches &&&: {:?}", binder.diags);
    assert_eq!(binder.arena.get(e2).ty, RtlType::Integral { width: 1, signed: false, four_state: false });
    assert!(matches!(&binder.arena.get(e2).kind, ExprKind::Matches { guard: Some(_), .. }));

    // Negative check: unknown member in `tagged` expression and `matches` pattern must diagnose.
    let bad_src = r#"
module bad_u(output logic hit);
    typedef union tagged packed {
        void Invalid;
        logic [7:0] Valid;
    } opt8_t;
    opt8_t u;
    assign u = tagged Missing 8'd1;
    assign hit = (u matches tagged Invalid .x);
endmodule
"#;
    let bad_trees = vec![parse_source(bad_src, "bad_u.sv", PpOptions::default())];
    let bad_elab = elaborate_full(&bad_trees, &["bad_u".to_string()]);
    let bad_top = bad_elab.design.instance_by_path("bad_u").unwrap();
    let bad_inst = bad_elab.design.instance(bad_top);
    let bad_u_ty = bad_elab.design.symbol(bad_inst.symbol("u").unwrap()).ty.clone();
    let bad_assigns: Vec<_> = bad_inst.items.iter().filter(|it| it.kind == ElabItemKind::ContinuousAssign).collect();
    let mut bad_arena = ExprArena::default();
    let mut bad_binder = ExprBinder::new(&bad_trees, &bad_elab.design, bad_top, "", &[], &mut bad_arena);
    let brhs0 = assign_rhs(&bad_trees[0], bad_assigns[0].node);
    assert!(bad_binder.bind_assigned(0, brhs0, &bad_u_ty).is_none());
    assert!(bad_binder.diags.iter().any(|d| d.message.contains("no member 'Missing'")));
    let brhs1 = assign_rhs(&bad_trees[0], bad_assigns[1].node);
    assert!(bad_binder.bind_self(0, brhs1).is_none());
    assert!(bad_binder.diags.iter().any(|d| d.message.contains("void tagged union member 'Invalid'")));

    // Ensure SyntaxKind::TaggedExpr and MatchExpr were parsed cleanly.
    assert!(trees[0].preorder().into_iter().any(|n| trees[0].kind(n) == SyntaxKind::TaggedExpr));
    assert!(trees[0].preorder().into_iter().any(|n| trees[0].kind(n) == SyntaxKind::MatchExpr));
}
