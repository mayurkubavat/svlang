//! Regression tests for IEEE 1800-2023 Clause 35 `import "DPI-C"` lowering diagnostics.
//!
//! Valid SV calling `import "DPI-C"` functions or tasks must pass semantic/non-netlist checking
//! with 0 errors, while RTL/formal netlist lowering must fail closed with an explicit `"DPI-C"`
//! unsupported diagnostic (never `"undeclared function"` or `"undeclared task"`).

use sv_netlist::{lower_trees, LowerConfig, LowerOutcome};

fn assert_dpi_unsupported(src: &str, expected_kind: &str, expected_name: &str) {
    let tree = sv_syntax::parse_source(src, "dpi_test.sv", Default::default());
    assert!(tree.errors.is_empty(), "parse errors on valid DPI-C SV: {:?}", tree.errors);

    let trees = [tree];

    // Non-netlist semantic check MUST accept valid DPI-C SV with 0 errors.
    let (sem_diags, _) = sv_semantic::semantic_diags(&trees, &[]);
    assert!(sem_diags.is_empty(), "non-netlist semantic check must accept valid DPI-C SV, got: {sem_diags:?}");

    // RTL/formal lowering MUST fail closed with an explicit DPI-C unsupported diagnostic.
    let out = lower_trees(&trees, &[], &[], &LowerConfig::default());
    match out {
        LowerOutcome::Unsupported(diags) => {
            assert!(!diags.is_empty(), "expected at least one DPI-C diagnostic");
            let want = format!("DPI-C import {expected_kind} '{expected_name}'");
            assert!(
                diags.iter().any(|d| d.message.contains(&want) && d.message.contains("not supported")),
                "expected diagnostic containing \"{want}\", got: {diags:?}"
            );
            assert!(
                !diags.iter().any(|d| d.message.contains("undeclared")),
                "must never report 'undeclared' for declared DPI-C import, got: {diags:?}"
            );
        }
        other => panic!("expected LowerOutcome::Unsupported for DPI-C call '{expected_name}', got: {other:?}"),
    }
}

#[test]
fn module_scope_dpi_function_in_assign_and_always_comb() {
    let src_assign = r#"
module top (input int a, output int y);
  import "DPI-C" function int c_fn(input int x);
  assign y = c_fn(a);
endmodule
"#;
    assert_dpi_unsupported(src_assign, "function", "c_fn");

    let src_comb = r#"
module top (input int a, output int y);
  import "DPI-C" pure function int c_fn(input int x);
  always_comb begin
    y = c_fn(a);
  end
endmodule
"#;
    assert_dpi_unsupported(src_comb, "function", "c_fn");
}

#[test]
fn module_scope_dpi_task_and_void_function_stmt_calls() {
    let src_task = r#"
module top (input int a, output int y);
  import "DPI-C" task c_task(input int x);
  always_comb begin
    c_task(a);
    y = a;
  end
endmodule
"#;
    assert_dpi_unsupported(src_task, "task", "c_task");

    let src_void_fn = r#"
module top (input int a, output int y);
  import "DPI-C" context function void c_log(input int x);
  always_comb begin
    c_log(a);
    y = a;
  end
endmodule
"#;
    assert_dpi_unsupported(src_void_fn, "function", "c_log");

    let src_zero_arg_task = r#"
module top (input int a, output int y);
  import "DPI-C" task c_ping();
  always_comb begin
    c_ping;
    y = a;
  end
endmodule
"#;
    assert_dpi_unsupported(src_zero_arg_task, "task", "c_ping");
}

#[test]
fn package_scope_dpi_wildcard_explicit_scoped_and_indirect() {
    let src_wildcard = r#"
package p;
  import "DPI-C" function int c_fn(input int x);
endpackage

module top (input int a, output int y);
  import p::*;
  assign y = c_fn(a);
endmodule
"#;
    assert_dpi_unsupported(src_wildcard, "function", "c_fn");

    let src_explicit = r#"
package p;
  import "DPI-C" function int c_fn(input int x);
endpackage

module top (input int a, output int y);
  import p::c_fn;
  always_comb y = c_fn(a);
endmodule
"#;
    assert_dpi_unsupported(src_explicit, "function", "c_fn");

    let src_scoped = r#"
package p;
  import "DPI-C" function int c_fn(input int x);
endpackage

module top (input int a, output int y);
  assign y = p::c_fn(a);
endmodule
"#;
    assert_dpi_unsupported(src_scoped, "function", "p::c_fn");

    let src_pkg_task = r#"
package p;
  import "DPI-C" task c_task(input int x);
endpackage

module top (input int a, output int y);
  always_comb begin
    p::c_task(a);
    y = a;
  end
endmodule
"#;
    assert_dpi_unsupported(src_pkg_task, "task", "p::c_task");

    let src_indirect = r#"
package p;
  import "DPI-C" function int c_fn(input int x);
  function automatic int wrap(input int x);
    return c_fn(x);
  endfunction
endpackage

module top (input int a, output int y);
  assign y = p::wrap(a);
endmodule
"#;
    assert_dpi_unsupported(src_indirect, "function", "c_fn");
}

#[test]
fn aliased_dpi_import_uses_sv_name() {
    let src_alias_fn = r#"
module top (input int a, output int y);
  import "DPI-C" c_impl = function int sv_fn(input int x);
  assign y = sv_fn(a);
endmodule
"#;
    assert_dpi_unsupported(src_alias_fn, "function", "sv_fn");

    let src_alias_pkg = r#"
package p;
  import "DPI-C" pure c_impl = function int sv_fn(input int x);
endpackage

module top (input int a, output int y);
  import p::*;
  always_comb y = sv_fn(a);
endmodule
"#;
    assert_dpi_unsupported(src_alias_pkg, "function", "sv_fn");

    let src_alias_task = r#"
module top (input int a, output int y);
  import "DPI-C" context c_task_impl = task sv_task(input int x);
  always_comb begin
    sv_task(a);
    y = a;
  end
endmodule
"#;
    assert_dpi_unsupported(src_alias_task, "task", "sv_task");

    // Calling the C identifier (not the SV alias) is still an undeclared function error.
    let src_wrong_c_name = r#"
module top (input int a, output int y);
  import "DPI-C" c_impl = function int sv_fn(input int x);
  assign y = c_impl(a);
endmodule
"#;
    let tree = sv_syntax::parse_source(src_wrong_c_name, "dpi_wrong_name.sv", Default::default());
    let out = lower_trees(&[tree], &[], &[], &LowerConfig::default());
    match out {
        LowerOutcome::Error(diags) => {
            assert!(
                diags.iter().any(|d| d.message.contains("undeclared function 'c_impl'")),
                "expected undeclared function 'c_impl', got: {diags:?}"
            );
        }
        other => panic!("expected LowerOutcome::Error when calling C alias instead of SV name, got: {other:?}"),
    }
}

#[test]
fn unit_and_generate_scope_dpi_imports() {
    let src_unit = r#"
import "DPI-C" function int unit_c_fn(input int x);

module top (input int a, output int y);
  assign y = unit_c_fn(a);
endmodule
"#;
    assert_dpi_unsupported(src_unit, "function", "unit_c_fn");

    let src_unit_scoped = r#"
import "DPI-C" function int unit_c_fn(input int x);

module top (input int a, output int y);
  assign y = $unit::unit_c_fn(a);
endmodule
"#;
    assert_dpi_unsupported(src_unit_scoped, "function", "$unit::unit_c_fn");

    let src_gen = r#"
module top #(parameter bit EN = 1'b1) (input int a, output int y);
  if (EN) begin : g
    import "DPI-C" function int gen_c_fn(input int x);
    assign y = gen_c_fn(a);
  end
endmodule
"#;
    assert_dpi_unsupported(src_gen, "function", "gen_c_fn");
}

#[test]
fn uncalled_dpi_import_does_not_reject_rtl_lowering() {
    let src = r#"
package p;
  import "DPI-C" function int sim_only_fn(input int x);
  localparam int K = 32'd7;
endpackage

module top (input int a, output int y);
  import p::*;
  import "DPI-C" c_helper = function int unused_fn(input int x);
  assign y = a + K;
endmodule
"#;
    let tree = sv_syntax::parse_source(src, "dpi_unused.sv", Default::default());
    assert!(tree.errors.is_empty(), "{:?}", tree.errors);
    let trees = [tree];
    assert!(sv_semantic::semantic_diags(&trees, &[]).0.is_empty());
    match lower_trees(&trees, &[], &[], &LowerConfig::default()) {
        LowerOutcome::Lowered(_) => {}
        other => panic!("uncalled DPI-C import should not block RTL lowering, got: {other:?}"),
    }
}
