//! Semantic and elaboration tests for IEEE 1800-2023
//! Clauses 22.10, 23.3, 23.8, 23.11, 27.5, 33.3, 33.4, and 33.7.

use std::fs;
use std::path::PathBuf;

use sv_semantic::expr::{ExprArena, ExprBinder, ExprKind};
use sv_semantic::{elaborate_full, elaborate_with_params, ArrayPortMode, CVal, ElabItemKind, PortDir, RtlType};
use sv_syntax::{parse_source, Options, SyntaxKind};

fn scratch_dir(tag: &str) -> PathBuf {
    let dir = std::env::temp_dir().join(format!("svlang-config-bind-hier-{}-{tag}", std::process::id()));
    fs::remove_dir_all(&dir).ok();
    fs::create_dir_all(&dir).unwrap();
    dir
}

fn param_i128(design: &sv_semantic::ElaboratedDesign, inst_path: &str, name: &str) -> i128 {
    let iid = design.instance_by_path(inst_path).unwrap_or_else(|| panic!("missing instance {inst_path}"));
    let inst = design.instance(iid);
    let (_, cv) = inst
        .params
        .iter()
        .find(|(k, _)| k == name)
        .unwrap_or_else(|| panic!("missing param {name} on {inst_path}: {:?}", inst.params));
    cv.as_ref().unwrap_or_else(|| panic!("unevaluated param {name} on {inst_path}")).i()
}

fn rhs_of_assign(tree: &sv_syntax::Tree, assign_node: sv_syntax::NodeId) -> sv_syntax::NodeId {
    let bin = tree.child(assign_node, SyntaxKind::BinaryExpr).unwrap_or(assign_node);
    let mut exprs = tree.children(bin).filter(|&k| tree.kind(k) != SyntaxKind::Attribute);
    let _lhs = exprs.next().expect("assign lhs");
    exprs.next().expect("assign rhs")
}

#[test]
fn config_libmap_multi_view_selection() {
    let dir = scratch_dir("config-libmap");
    fs::create_dir_all(dir.join("rtl")).unwrap();
    fs::create_dir_all(dir.join("gate")).unwrap();

    fs::write(
        dir.join("rtl/alu.sv"),
        "module alu #(parameter int IMPL = 1) (input logic a, output logic y);\n\
         assign y = a;\n\
         endmodule\n\
         module sub_cell #(parameter int VIEW = 10) (input logic x, output logic z);\n\
         assign z = x;\n\
         endmodule\n",
    )
    .unwrap();
    fs::write(
        dir.join("gate/alu.sv"),
        "module alu #(parameter int IMPL = 2) (input logic a, output logic y);\n\
         assign y = ~a;\n\
         endmodule\n\
         module sub_cell #(parameter int VIEW = 20) (input logic x, output logic z);\n\
         assign z = ~x;\n\
         endmodule\n",
    )
    .unwrap();
    fs::write(
        dir.join("top.sv"),
        "module wrap (input logic a, output logic y);\n\
         alu u_inner (.a(a), .y(y));\n\
         endmodule\n\
         module top (input logic a, output logic y0, output logic y1, output logic y2, output logic y3);\n\
         alu u_rtl (.a(a), .y(y0));\n\
         alu u_gate (.a(a), .y(y1));\n\
         sub_cell u_sub (.x(a), .z(y2));\n\
         wrap u_wrap (.a(a), .y(y3));\n\
         endmodule\n\
         config cfg_mixed;\n\
           design top_lib.top;\n\
           default liblist rtl_lib top_lib;\n\
           instance top.u_gate use gate_lib.alu;\n\
           cell sub_cell liblist gate_lib;\n\
           instance top.u_wrap liblist gate_lib;\n\
         endconfig\n\
         config cfg_all_gate;\n\
           design top_lib.top;\n\
           default liblist gate_lib top_lib;\n\
         endconfig\n",
    )
    .unwrap();
    fs::write(
        dir.join("lib.map"),
        "// IEEE 1800-2023 Clause 33.3 library map\n\
         library rtl_lib rtl/*.sv;\n\
         library gate_lib gate/*.sv;\n\
         library top_lib top.sv;\n",
    )
    .unwrap();

    let p = |s: &str| dir.join(s).display().to_string();
    let args = vec!["-libmap".into(), p("lib.map"), p("top.sv")];
    let (trees, _) = sv_semantic::parse_args(&args).unwrap();
    assert!(trees.iter().all(|t| t.errors.is_empty()), "parse errors in libmap test");

    // 1. Mixed configuration: default rtl_lib, instance use gate_lib, cell liblist gate_lib,
    //    and instance liblist inheritance into `top.u_wrap.u_inner`.
    let mixed = elaborate_full(&trees, &["cfg_mixed".into()]);
    assert!(mixed.diags.is_empty(), "cfg_mixed diags: {:?}", mixed.diags);
    let d = &mixed.design;
    assert_eq!(d.instance(d.instance_by_path("top").unwrap()).library, "top_lib");
    assert_eq!(d.instance(d.instance_by_path("top.u_rtl").unwrap()).library, "rtl_lib");
    assert_eq!(d.instance(d.instance_by_path("top.u_gate").unwrap()).library, "gate_lib");
    assert_eq!(d.instance(d.instance_by_path("top.u_sub").unwrap()).library, "gate_lib");
    assert_eq!(d.instance(d.instance_by_path("top.u_wrap.u_inner").unwrap()).library, "gate_lib");
    assert_eq!(param_i128(d, "top.u_rtl", "IMPL"), 1);
    assert_eq!(param_i128(d, "top.u_gate", "IMPL"), 2);
    assert_eq!(param_i128(d, "top.u_sub", "VIEW"), 20);
    assert_eq!(param_i128(d, "top.u_wrap.u_inner", "IMPL"), 2);

    // 2. All-gate configuration: default liblist selects gate_lib views for every cell.
    let all_gate = elaborate_full(&trees, &["cfg_all_gate".into()]);
    assert!(all_gate.diags.is_empty(), "cfg_all_gate diags: {:?}", all_gate.diags);
    let dg = &all_gate.design;
    assert_eq!(param_i128(dg, "top.u_rtl", "IMPL"), 2);
    assert_eq!(param_i128(dg, "top.u_gate", "IMPL"), 2);
    assert_eq!(param_i128(dg, "top.u_sub", "VIEW"), 20);
    assert_eq!(param_i128(dg, "top.u_wrap.u_inner", "IMPL"), 2);

    fs::remove_dir_all(&dir).ok();
}

#[test]
fn lib_cell_search_celldefine_and_multiview() {
    let dir = scratch_dir("lib-cell-search");
    fs::create_dir_all(dir.join("stdcells")).unwrap();
    fs::create_dir_all(dir.join("alt_lib")).unwrap();

    // `-v` library file with `celldefine / `endcelldefine and `resetall scoping.
    fs::write(
        dir.join("prim_lib.v"),
        "`celldefine\n\
         module prim_buf #(parameter int DRIVE = 4) (input wire a, output wire y);\n\
           assign y = a;\n\
         endmodule\n\
         `endcelldefine\n\
         module non_cell_helper (input wire a, output wire y);\n\
           assign y = a;\n\
         endmodule\n\
         `celldefine\n\
         module reset_cell (input wire a, output wire y);\n\
           assign y = a;\n\
         endmodule\n\
         `resetall\n\
         module post_reset_mod (input wire a, output wire y);\n\
           assign y = a;\n\
         endmodule\n",
    )
    .unwrap();

    // `-y` library directory cells discovered via `+libext+.sv+.v`.
    fs::write(
        dir.join("stdcells/inv_cell.sv"),
        "`celldefine\n\
         module inv_cell #(parameter int STRENGTH = 2) (input wire a, output wire y);\n\
           prim_buf #(.DRIVE(STRENGTH)) u_drv (.a(a), .y(y));\n\
         endmodule\n\
         `endcelldefine\n",
    )
    .unwrap();

    // Multi-view library file mapped via `lib.map` defining the same cell name `inv_cell` in `alt_lib`.
    fs::write(
        dir.join("alt_lib/inv_cell.sv"),
        "`celldefine\n\
         module inv_cell #(parameter int STRENGTH = 9) (input wire a, output wire y);\n\
           assign y = ~a;\n\
         endmodule\n\
         `endcelldefine\n",
    )
    .unwrap();
    fs::write(dir.join("lib.map"), "library alt_lib alt_lib/*.sv;\n").unwrap();

    fs::write(
        dir.join("top.sv"),
        "module top (input wire a, output wire y0, output wire y1, output wire y2, output wire y3, output wire y4);\n\
           inv_cell u_std (.a(a), .y(y0));\n\
           inv_cell u_alt (.a(a), .y(y1));\n\
           non_cell_helper u_nc (.a(a), .y(y2));\n\
           reset_cell u_rc (.a(a), .y(y3));\n\
           post_reset_mod u_pr (.a(a), .y(y4));\n\
         endmodule\n\
         config cfg_cells;\n\
           design work.top;\n\
           default liblist work;\n\
           instance top.u_alt use alt_lib.inv_cell;\n\
         endconfig\n",
    )
    .unwrap();

    let p = |s: &str| dir.join(s).display().to_string();
    let args = vec![
        "-v".into(),
        p("prim_lib.v"),
        "-y".into(),
        p("stdcells"),
        "+libext+.sv+.v".into(),
        "-libmap".into(),
        p("lib.map"),
        p("top.sv"),
    ];
    let (trees, _) = sv_semantic::parse_args(&args).unwrap();
    assert!(trees.iter().all(|t| t.errors.is_empty()), "unexpected syntax errors");

    let res = elaborate_full(&trees, &["cfg_cells".into()]);
    assert!(res.diags.is_empty(), "diags: {:?}", res.diags);
    let d = &res.design;

    // Verify `celldefine / `endcelldefine / `resetall scoping on elaborated instances.
    assert!(d.instance(d.instance_by_path("top.u_std").unwrap()).is_cell);
    assert!(d.instance(d.instance_by_path("top.u_std.u_drv").unwrap()).is_cell);
    assert!(d.instance(d.instance_by_path("top.u_alt").unwrap()).is_cell);
    assert!(d.instance(d.instance_by_path("top.u_rc").unwrap()).is_cell);
    assert!(!d.instance(d.instance_by_path("top.u_nc").unwrap()).is_cell);
    assert!(!d.instance(d.instance_by_path("top.u_pr").unwrap()).is_cell);
    assert!(!d.instance(d.instance_by_path("top").unwrap()).is_cell);

    // Multi-view resolution without name collision between `-y` default view and `alt_lib` view.
    assert_eq!(param_i128(d, "top.u_std", "STRENGTH"), 2);
    assert_eq!(param_i128(d, "top.u_std.u_drv", "DRIVE"), 2);
    assert_eq!(param_i128(d, "top.u_alt", "STRENGTH"), 9);
    assert_eq!(d.instance(d.instance_by_path("top.u_alt").unwrap()).library, "alt_lib");

    fs::remove_dir_all(&dir).ok();
}

#[test]
fn bind_inside_and_targeting_generate_scopes() {
    let src = r#"
module probe #(parameter int ID = 0, parameter int W = 4) (
    input logic [W-1:0] sig
);
endmodule

module lane #(parameter int LANE_W = 8) (
    input logic [LANE_W-1:0] d
);
endmodule

module top #(parameter int EN = 1, parameter int MODE = 2) (
    input logic [7:0] bus0,
    input logic [7:0] bus1
);
    // Named for-generate block containing instances AND an unqualified generate-local `bind`.
    for (genvar i = 0; i < 2; i++) begin : g_arr
        lane #(.LANE_W(4 + i * 4)) u_lane (.d(i == 0 ? bus0[3:0] : bus1));
        bind u_lane probe #(.ID(200 + i), .W(LANE_W)) u_local_probe (.sig(d));
        if (i == 1) begin : g_nested_bind
            bind u_lane probe #(.ID(300 + i), .W(LANE_W)) u_nested_local_probe (.sig(d));
        end
    end

    // Unnamed generate block (`genblk2`) containing a nested instance.
    if (EN) begin
        lane #(.LANE_W(6)) u_anon (.d(bus0[5:0]));
    end

    // Parameterized `bind` inside `for` + `if` generate targeting `g_arr[k].u_lane`,
    // referencing BOTH enclosing `genvar k` AND target-instance parameter `LANE_W`.
    for (genvar k = 0; k < 2; k++) begin : g_bind
        if (EN) begin : g_en
            bind g_arr[k].u_lane probe #(.ID(100 + k), .W(LANE_W)) u_for_probe (.sig(d));
        end else begin : g_dis
            bind g_arr[k].u_lane probe #(.ID(999), .W(LANE_W)) u_dead_probe (.sig(d));
        end
    end

    // Parameterized `bind` inside `case` generate targeting unnamed `genblk2.u_anon`.
    case (MODE)
        2: begin : g_mode2
            bind genblk2.u_anon probe #(.ID(42), .W(LANE_W)) u_case_probe (.sig(d));
        end
        default: begin : g_other
            bind genblk2.u_anon probe #(.ID(99), .W(LANE_W)) u_other_probe (.sig(d));
        end
    endcase
endmodule

// Top-level `bind` using module-type + nested generate instance list.
bind lane : top.g_arr[1].u_lane probe #(.ID(77), .W(LANE_W)) u_list_probe (.sig(d));
"#;
    let tree = parse_source(src, "bind_gen.sv", Options::default());
    assert!(tree.errors.is_empty(), "syntax errors: {:?}", tree.errors);
    let trees = [tree];
    let elab = elaborate_with_params(&trees, &["top".into()], &[]);
    assert!(elab.diags.is_empty(), "elab diags: {:?}", elab.diags);
    let d = &elab.design;

    // For-generate bound probes exist with golden (ID, W) parameter values.
    let p0 = d.instance_by_path("top.g_arr[0].u_lane.u_for_probe").expect("u_for_probe on g_arr[0]");
    let p1 = d.instance_by_path("top.g_arr[1].u_lane.u_for_probe").expect("u_for_probe on g_arr[1]");
    assert!(d.instance(p0).is_bound);
    assert!(d.instance(p1).is_bound);
    assert_eq!(param_i128(d, "top.g_arr[0].u_lane.u_for_probe", "ID"), 100);
    assert_eq!(param_i128(d, "top.g_arr[0].u_lane.u_for_probe", "W"), 4);
    assert_eq!(param_i128(d, "top.g_arr[1].u_lane.u_for_probe", "ID"), 101);
    assert_eq!(param_i128(d, "top.g_arr[1].u_lane.u_for_probe", "W"), 8);

    // Case-generate bound probe attached to unnamed `genblk2.u_anon`.
    let pc = d.instance_by_path("top.genblk2.u_anon.u_case_probe").expect("u_case_probe on genblk2.u_anon");
    assert!(d.instance(pc).is_bound);
    assert_eq!(param_i128(d, "top.genblk2.u_anon.u_case_probe", "ID"), 42);
    assert_eq!(param_i128(d, "top.genblk2.u_anon.u_case_probe", "W"), 6);

    // Instance-list bind attached ONLY to `g_arr[1].u_lane` and NOT `g_arr[0].u_lane`.
    let pl = d.instance_by_path("top.g_arr[1].u_lane.u_list_probe").expect("u_list_probe on g_arr[1]");
    assert!(d.instance(pl).is_bound);
    assert_eq!(param_i128(d, "top.g_arr[1].u_lane.u_list_probe", "ID"), 77);
    assert_eq!(param_i128(d, "top.g_arr[1].u_lane.u_list_probe", "W"), 8);
    assert!(d.instance_by_path("top.g_arr[0].u_lane.u_list_probe").is_none());

    // Unqualified generate-local `bind u_lane ...` inside `g_arr[i]` and nested `g_nested_bind`.
    let lp0 = d.instance_by_path("top.g_arr[0].u_lane.u_local_probe").expect("u_local_probe on g_arr[0]");
    let lp1 = d.instance_by_path("top.g_arr[1].u_lane.u_local_probe").expect("u_local_probe on g_arr[1]");
    assert!(d.instance(lp0).is_bound);
    assert!(d.instance(lp1).is_bound);
    assert_eq!(param_i128(d, "top.g_arr[0].u_lane.u_local_probe", "ID"), 200);
    assert_eq!(param_i128(d, "top.g_arr[0].u_lane.u_local_probe", "W"), 4);
    assert_eq!(param_i128(d, "top.g_arr[1].u_lane.u_local_probe", "ID"), 201);
    assert_eq!(param_i128(d, "top.g_arr[1].u_lane.u_local_probe", "W"), 8);
    let nlp1 =
        d.instance_by_path("top.g_arr[1].u_lane.u_nested_local_probe").expect("u_nested_local_probe on g_arr[1]");
    assert!(d.instance(nlp1).is_bound);
    assert_eq!(param_i128(d, "top.g_arr[1].u_lane.u_nested_local_probe", "ID"), 301);
    assert!(d.instance_by_path("top.g_arr[0].u_lane.u_nested_local_probe").is_none());

    // Untaken generate branches must NOT bind.
    assert!(d.instance_by_path("top.g_arr[0].u_lane.u_dead_probe").is_none());
    assert!(d.instance_by_path("top.genblk2.u_anon.u_other_probe").is_none());
}

#[test]
fn upward_xmr_root_unit_generate_and_subprograms() {
    let src = r#"
localparam logic [7:0] UNIT_BIAS = 8'h10;
function automatic logic [7:0] unit_inc(input logic [7:0] v);
    return v + UNIT_BIAS;
endfunction

class helper_c;
    extern function int calc(int x);
endclass

function int helper_c::calc(int x);
    return x + 1;
endfunction

module leaf (
    input  logic [7:0] a,
    output logic [7:0] y_up_inst,
    output logic [7:0] y_up_mod,
    output logic [7:0] y_up_gen,
    output logic [7:0] y_root,
    output logic [7:0] y_unit_fn,
    output logic [7:0] y_up_fn
);
    assign y_up_inst = u_mid.mid_sig + top.top_sig;
    assign y_up_mod  = mid_mod.mid_sig;
    assign y_up_gen  = inner.gen_sig;
    assign y_root    = $root.top.genblk1[1].peer_sig;
    assign y_unit_fn = $unit::unit_inc(a);
    assign y_up_fn   = mid_mod.mid_fn(a) + $root.top.top_fn(a);
endmodule

module mid_mod (
    input  logic [7:0] a,
    output logic [7:0] o0,
    output logic [7:0] o1,
    output logic [7:0] o2,
    output logic [7:0] o3,
    output logic [7:0] o4,
    output logic [7:0] o5
);
    logic [7:0] mid_sig;
    function automatic logic [7:0] mid_fn(input logic [7:0] x);
        return x ^ 8'h55;
    endfunction
    for (genvar i = 0; i < 1; i++) begin : g_outer
        begin : inner
            logic [7:0] gen_sig;
            leaf u_leaf (
                .a(a),
                .y_up_inst(o0),
                .y_up_mod(o1),
                .y_up_gen(o2),
                .y_root(o3),
                .y_unit_fn(o4),
                .y_up_fn(o5)
            );
        end
    end
endmodule

module top (
    input  logic [7:0] a,
    output logic [7:0] o0,
    output logic [7:0] o1,
    output logic [7:0] o2,
    output logic [7:0] o3,
    output logic [7:0] o4,
    output logic [7:0] o5
);
    logic [7:0] top_sig;
    function automatic logic [7:0] top_fn(input logic [7:0] x);
        return x + 8'h03;
    endfunction
    for (genvar j = 0; j < 2; j++) begin
        logic [7:0] peer_sig;
    end
    mid_mod u_mid (.a(a), .o0(o0), .o1(o1), .o2(o2), .o3(o3), .o4(o4), .o5(o5));
endmodule
"#;
    let tree = parse_source(src, "upward_xmr.sv", Options::default());
    assert!(tree.errors.is_empty(), "syntax errors: {:?}", tree.errors);
    let trees = [tree];

    // Out-of-block class method definition binds cleanly.
    let bind_diags = sv_semantic::bind::check(&trees);
    assert!(bind_diags.is_empty(), "bind diags: {:?}", bind_diags);

    let elab = elaborate_with_params(&trees, &["top".into()], &[]);
    assert!(elab.diags.is_empty(), "elab diags: {:?}", elab.diags);
    let d = &elab.design;

    let leaf_id = d.instance_by_path("top.u_mid.g_outer[0].inner.u_leaf").expect("leaf instance");
    let mid_id = d.instance_by_path("top.u_mid").expect("mid instance");
    let top_id = d.instance_by_path("top").expect("top instance");

    // Golden-value hierarchical symbol lookups from inside `leaf`.
    assert_eq!(d.resolve_hierarchical(leaf_id, "", "u_mid.mid_sig"), d.symbol_by_path("top.u_mid.mid_sig"));
    assert_eq!(d.resolve_hierarchical(leaf_id, "", "mid_mod.mid_sig"), d.symbol_by_path("top.u_mid.mid_sig"));
    assert_eq!(d.resolve_hierarchical(leaf_id, "", "top.top_sig"), d.symbol_by_path("top.top_sig"));
    assert_eq!(
        d.resolve_hierarchical(leaf_id, "", "inner.gen_sig"),
        d.symbol_by_path("top.u_mid.g_outer[0].inner.gen_sig")
    );
    assert_eq!(
        d.resolve_hierarchical(leaf_id, "", "$root.top.genblk1[1].peer_sig"),
        d.symbol_by_path("top.genblk1[1].peer_sig")
    );

    // Golden-value hierarchical subroutine lookups (upward module name, $root, $unit).
    let (k_mid, _, _, inst_mid, _) =
        d.resolve_hierarchical_subroutine(leaf_id, "", "mid_mod.mid_fn").expect("mid_mod.mid_fn");
    assert_eq!(k_mid, ElabItemKind::FunctionDecl);
    assert_eq!(inst_mid, Some(mid_id));

    let (k_top, _, _, inst_top, _) =
        d.resolve_hierarchical_subroutine(leaf_id, "", "$root.top.top_fn").expect("$root.top.top_fn");
    assert_eq!(k_top, ElabItemKind::FunctionDecl);
    assert_eq!(inst_top, Some(top_id));

    let (k_unit, _, _, inst_unit, _) =
        d.resolve_hierarchical_subroutine(leaf_id, "", "$unit::unit_inc").expect("$unit::unit_inc");
    assert_eq!(k_unit, ElabItemKind::FunctionDecl);
    assert_eq!(inst_unit, None);

    // Verify ExprBinder binds every continuous assignment RHS inside `leaf` cleanly.
    let assigns: Vec<_> =
        d.instance(leaf_id).items.iter().filter(|it| it.kind == ElabItemKind::ContinuousAssign).collect();
    assert_eq!(assigns.len(), 6);
    let u8_ty = RtlType::Integral { width: 8, signed: false, four_state: true };
    let mut arena = ExprArena::new();
    let mut binder = ExprBinder::new(&trees, d, leaf_id, "", &[], &mut arena);
    let mut bound_ids = Vec::new();
    for item in &assigns {
        let rhs = rhs_of_assign(&trees[item.tree], item.node);
        let eid = binder.bind_assigned(item.tree, rhs, &u8_ty).expect("bind xmr assign");
        bound_ids.push(eid);
    }
    assert!(binder.diags.is_empty(), "ExprBinder diags: {:?}", binder.diags);
    assert!(matches!(binder.arena.get(bound_ids[4]).kind, ExprKind::FuncCall { callee_inst: None, .. }));
    let ExprKind::Binary { lhs: up_lhs, rhs: up_rhs, .. } = binder.arena.get(bound_ids[5]).kind else {
        panic!("expected binary add of two hierarchical calls");
    };
    assert!(
        matches!(binder.arena.get(up_lhs).kind, ExprKind::FuncCall { callee_inst, .. } if callee_inst == Some(mid_id))
    );
    assert!(
        matches!(binder.arena.get(up_rhs).kind, ExprKind::FuncCall { callee_inst, .. } if callee_inst == Some(top_id))
    );
}

#[test]
fn inout_collapsing_ref_aliasing_and_implicit_ports() {
    let good_src = r#"
module io_child (
    input  logic       clk,
    inout  wire  [7:0] pad,
    ref    logic [7:0] shared_var,
    output logic [7:0] obs
);
    assign obs = shared_var;
endmodule

module top;
    logic       clk;
    wire  [7:0] pad;
    logic [7:0] shared_var;
    logic [7:0] obs;
    logic [7:0] obs2;

    // Implicit `.name` connections for `clk`, `pad`, `shared_var` + explicit `.obs`.
    io_child u_named (.clk, .pad, .shared_var, .obs(obs));
    // Wildcard `.*` connection with explicit override on `.obs`.
    io_child u_wild (.*, .obs(obs2));
endmodule
"#;
    let tree = parse_source(good_src, "inout_ref_good.sv", Options::default());
    assert!(tree.errors.is_empty(), "syntax errors: {:?}", tree.errors);
    let trees = [tree];
    let elab = elaborate_with_params(&trees, &["top".into()], &[]);
    assert!(elab.diags.is_empty(), "unexpected diags on legal inout/ref/implicit ports: {:?}", elab.diags);
    let d = &elab.design;

    for path in ["top.u_named", "top.u_wild"] {
        let cid = d.instance_by_path(path).unwrap();
        let bindings = d.port_bindings(cid);
        assert_eq!(bindings.len(), 4, "{path} bindings: {bindings:?}");

        let pad_b = bindings.iter().find(|b| d.symbol(b.child_port).name == "pad").unwrap();
        assert_eq!(pad_b.dir, PortDir::Inout);
        assert!(pad_b.is_collapsed_inout, "{path}.pad must collapse onto parent net");
        assert!(pad_b.is_implicit);
        assert_eq!(pad_b.parent_sym, d.symbol_by_path("top.pad"));

        let ref_b = bindings.iter().find(|b| d.symbol(b.child_port).name == "shared_var").unwrap();
        assert_eq!(ref_b.dir, PortDir::Ref);
        assert!(ref_b.is_ref_alias, "{path}.shared_var must bind as ref alias");
        assert!(ref_b.is_implicit);
        assert_eq!(ref_b.parent_sym, d.symbol_by_path("top.shared_var"));
    }

    // Negative cases: inout to var, ref to net, ref type mismatch, undeclared `.name`.
    let bad_src = r#"
module io_child (
    input  logic       clk,
    inout  wire  [7:0] pad,
    ref    logic [7:0] shared_var
);
endmodule

module top;
    logic [7:0] var_not_net;
    wire  [7:0] net_not_var;
    logic [3:0] narrow_var;
    io_child u_bad1 (.clk, .pad(var_not_net), .shared_var(net_not_var));
    io_child u_bad2 (.clk(1'b0), .pad(8'h00), .shared_var(narrow_var));
endmodule
"#;
    let bad_tree = parse_source(bad_src, "inout_ref_bad.sv", Options::default());
    assert!(bad_tree.errors.is_empty(), "syntax errors: {:?}", bad_tree.errors);
    let bad_trees = [bad_tree];
    let bad_elab = elaborate_with_params(&bad_trees, &["top".into()], &[]);
    let msgs: Vec<&str> = bad_elab.diags.iter().map(|dg| dg.message.as_str()).collect();
    assert!(
        msgs.iter().any(|m| m.contains("undeclared identifier 'clk' in implicit port connection")),
        "expected undeclared implicit port diag, got: {msgs:?}"
    );
    assert!(
        msgs.iter().any(|m| m.contains("inout port 'pad' must connect to a net")),
        "expected inout-to-var diag, got: {msgs:?}"
    );
    assert!(
        msgs.iter().any(|m| m.contains("ref port 'shared_var' cannot connect to net")),
        "expected ref-to-net diag, got: {msgs:?}"
    );
    assert!(
        msgs.iter().any(|m| m.contains("inout port 'pad' cannot be connected to a non-lvalue")),
        "expected inout-to-literal diag, got: {msgs:?}"
    );
    assert!(
        msgs.iter().any(|m| m.contains("ref port 'shared_var' requires an equivalent data type")),
        "expected ref type-mismatch diag, got: {msgs:?}"
    );
}

#[test]
fn instance_interface_array_slicing_fanout_and_vif() {
    let src = r#"
interface bus_if #(parameter int W = 8);
    logic [W-1:0] data;
endinterface

class drv_c #(parameter int W = 8);
    virtual bus_if #(.W(W)) vif;
    function void set_vif(virtual bus_if #(.W(W)) v);
        vif = v;
    endfunction
endclass

module lane (
    input  logic       clk,
    input  logic [3:0] din,
    output logic [3:0] dout
);
    assign dout = din;
endmodule

module top;
    logic        clk;
    logic [15:0] bus16;
    logic [15:0] out_desc;
    logic [15:0] out_asc;

    // Descending and ascending 4-element instance arrays with scalar fanout + 4b vector slicing.
    lane u_desc[3:0] (.clk(clk), .din(bus16), .dout(out_desc));
    lane u_asc[0:3]  (.clk(clk), .din(bus16), .dout(out_asc));

    // Parameterized interface array + virtual interface handle passing.
    bus_if #(.W(8)) ifs[0:3] ();
    drv_c  #(.W(8)) drv;
    initial begin
        drv = new();
        drv.set_vif(ifs[0]);
    end
endmodule
"#;
    let tree = parse_source(src, "array_slice.sv", Options::default());
    assert!(tree.errors.is_empty(), "syntax errors: {:?}", tree.errors);
    let trees = [tree];
    let bind_diags = sv_semantic::bind::check(&trees);
    assert!(bind_diags.is_empty(), "bind diags: {:?}", bind_diags);

    let elab = elaborate_with_params(&trees, &["top".into()], &[]);
    assert!(elab.diags.is_empty(), "elab diags: {:?}", elab.diags);
    let d = &elab.design;

    // Descending array `u_desc[3:0]`: element [0] gets LSB slice [3:0] (lsb=0), element [3] gets [15:12] (lsb=12).
    for (idx, expected_lsb) in [(0, 0u32), (1, 4), (2, 8), (3, 12)] {
        let cid = d.instance_by_path(&format!("top.u_desc[{idx}]")).unwrap();
        let bindings = d.port_bindings(cid);
        let clk_b = bindings.iter().find(|b| d.symbol(b.child_port).name == "clk").unwrap();
        assert_eq!(clk_b.array_slice.unwrap().mode, ArrayPortMode::ScalarFanout);
        let din_b = bindings.iter().find(|b| d.symbol(b.child_port).name == "din").unwrap();
        assert_eq!(din_b.array_slice.unwrap().mode, ArrayPortMode::Slice { lsb: expected_lsb, width: 4 });
    }

    // Ascending array `u_asc[0:3]`: leftmost [0] gets MSB slice [15:12] (lsb=12), rightmost [3] gets [3:0] (lsb=0).
    for (idx, expected_lsb) in [(0, 12u32), (1, 8), (2, 4), (3, 0)] {
        let cid = d.instance_by_path(&format!("top.u_asc[{idx}]")).unwrap();
        let bindings = d.port_bindings(cid);
        let din_b = bindings.iter().find(|b| d.symbol(b.child_port).name == "din").unwrap();
        assert_eq!(din_b.array_slice.unwrap().mode, ArrayPortMode::Slice { lsb: expected_lsb, width: 4 });
    }

    // Parameterized interface array `ifs[0:3]` elaborated with W=8.
    for idx in 0..4 {
        let if_id = d.instance_by_path(&format!("top.ifs[{idx}]")).unwrap();
        let inst = d.instance(if_id);
        assert!(inst.is_interface);
        assert_eq!(inst.params, vec![("W".to_string(), Some(CVal::new(32, true, 8)))]);
    }

    // Negative check: 12-bit vector on 4x4-bit instance array must diagnose width mismatch.
    let bad_src = r#"
module lane (input logic [3:0] din); endmodule
module top;
    logic [11:0] bad_bus;
    lane u_bad[3:0] (.din(bad_bus));
endmodule
"#;
    let bad_tree = parse_source(bad_src, "array_slice_bad.sv", Options::default());
    let bad_trees = [bad_tree];
    let bad_elab = elaborate_with_params(&bad_trees, &["top".into()], &[]);
    assert!(
        bad_elab.diags.iter().any(|dg| dg.message.contains("incompatible with connection width (12)")),
        "expected width mismatch diagnostic, got: {:?}",
        bad_elab.diags
    );
}

#[test]
fn defparam_nested_generate_precedence() {
    let src = r#"
module lane #(parameter int BASE = 1, localparam int DERIVED = BASE * 10) ();
endmodule

module top;
    for (genvar i = 0; i < 2; i++) begin : g_lane
        lane #(.BASE(3)) u_lane ();
        if (i == 1) begin : g_ov
            // Nested child generate block targeting `u_lane` in enclosing `g_lane[1]`.
            defparam u_lane.BASE = 7;
        end
    end

    // Forward defparam inside nested generate before target in parent scope.
    if (1) begin : g_fwd
        defparam u_late.BASE = 9;
    end
    lane #(.BASE(2)) u_late ();
endmodule
"#;
    let tree = parse_source(src, "defparam_nested_gen.sv", Options::default());
    assert!(tree.errors.is_empty(), "syntax errors: {:?}", tree.errors);
    let trees = [tree];
    let elab = elaborate_with_params(&trees, &["top".into()], &[]);
    assert!(elab.diags.is_empty(), "elab diags: {:?}", elab.diags);
    let d = &elab.design;

    // `g_lane[0].u_lane` keeps `#(.BASE(3))`, `g_lane[1].u_lane` gets `defparam` 7 over `#(.BASE(3))`.
    assert_eq!(param_i128(d, "top.g_lane[0].u_lane", "BASE"), 3);
    assert_eq!(param_i128(d, "top.g_lane[0].u_lane", "DERIVED"), 30);
    assert_eq!(param_i128(d, "top.g_lane[1].u_lane", "BASE"), 7);
    assert_eq!(param_i128(d, "top.g_lane[1].u_lane", "DERIVED"), 70);
    assert_eq!(param_i128(d, "top.u_late", "BASE"), 9);
    assert_eq!(param_i128(d, "top.u_late", "DERIVED"), 90);
}
