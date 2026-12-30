use sv_semantic::expr::{ExprArena, ExprBinder, ExprKind};
use sv_semantic::{
    elaborate_with_params, BitState, CVal, CycleBound, CycleRange, PortDir, PropExpr, RtlType, SeqExpr, SvaBinder,
    SymbolKind,
};
use sv_syntax::{parse_source, Options, SyntaxKind};

#[test]
fn elaborated_design_per_instance_symbols_and_param_overrides() {
    let src = r#"
module leaf #(parameter int W = 4) (
    input  logic         clk,
    input  logic [W-1:0] d,
    output logic [W-1:0] q
);
    genvar i;
    for (i = 0; i < 2; i++) begin : g
        logic [W-1:0] stage;
    end
endmodule

module top #(parameter int TOP_W = 8) (
    input  logic             clk,
    output logic [TOP_W-1:0] out_a,
    output logic [3:0]       out_b
);
    leaf #(.W(TOP_W)) u0 (.clk(clk), .d('0), .q(out_a));
    leaf #(.W(4))     u1 (.clk,      .d('1), .q(out_b));
endmodule
"#;
    let tree = parse_source(src, "test.sv", Options::default());
    assert!(tree.errors.is_empty());
    let trees = [tree];
    let params = vec![("TOP_W".to_string(), "12".to_string())];
    let elab = elaborate_with_params(&trees, &["top".to_string()], &params);
    assert!(elab.diags.is_empty(), "diags: {:?}", elab.diags);

    let d = &elab.design;
    assert_eq!(d.tops.len(), 1);
    let u0 = d.instance_by_path("top.u0").expect("top.u0");
    let u1 = d.instance_by_path("top.u1").expect("top.u1");
    assert_ne!(u0, u1);

    let u0_q = d.symbol_by_path("top.u0.q").expect("top.u0.q");
    let u1_q = d.symbol_by_path("top.u1.q").expect("top.u1.q");
    assert_ne!(u0_q, u1_q, "two instances must own distinct SymbolIds");
    assert_eq!(d.symbol(u0_q).ty.bit_width(), Some(12));
    assert_eq!(d.symbol(u1_q).ty.bit_width(), Some(4));
    assert!(matches!(d.symbol(u0_q).kind, SymbolKind::Port { dir: PortDir::Output, is_net: false }));

    let g0_stage = d.symbol_by_path("top.u0.g[0].stage").expect("top.u0.g[0].stage");
    let g1_stage = d.symbol_by_path("top.u0.g[1].stage").expect("top.u0.g[1].stage");
    assert_ne!(g0_stage, g1_stage);
    assert_eq!(d.symbol(g0_stage).ty.bit_width(), Some(12));

    // ScopeNode browser tree includes generate scopes and child instances.
    let browser = d.scope_tree();
    assert_eq!(browser.len(), 1);
    assert_eq!(browser[0].path, "top");
    assert!(browser[0].children.iter().any(|c| c.path == "top.u0" && c.module == "leaf"));

    // Unknown `-G` parameter override must fail closed.
    let bad = elaborate_with_params(&trees, &["top".to_string()], &[("NO_SUCH_PARAM".into(), "1".into())]);
    assert!(bad.diags.iter().any(|dg| dg.message.contains("unknown parameter override")));
}

#[test]
fn expr_binder_inserts_explicit_conversions_and_preserves_four_state() {
    let src = r#"
module m (
    input  logic signed [3:0] a,
    input  logic        [7:0] b,
    output logic        [7:0] y_ext,
    output logic        [7:0] y_mix,
    output logic        [3:0] xz_const
);
    assign y_ext = a;
    assign y_mix = a + b;
    assign xz_const = 4'b10xz;
endmodule
"#;
    let tree = parse_source(src, "conv.sv", Options::default());
    let trees = [tree];
    let elab = elaborate_with_params(&trees, &[], &[]);
    assert!(elab.diags.is_empty());
    let top = elab.design.tops[0];
    let assigns: Vec<_> = elab
        .design
        .instance(top)
        .items
        .iter()
        .filter(|it| it.kind == sv_semantic::ElabItemKind::ContinuousAssign)
        .collect();
    assert_eq!(assigns.len(), 3);

    let mut arena = ExprArena::new();
    let mut binder = ExprBinder::new(&trees, &elab.design, top, "", &[], &mut arena);
    let u8_ty = RtlType::Integral { width: 8, signed: false, four_state: true };

    // 1. `assign y_ext = a;` -> `a` (signed 4b) sign-extends to 8b (`Resize { width: 8, signed: true }`), then `CastSign(false)`.
    let rhs0 = rhs_of_assign(&trees[0], assigns[0].node);
    let e0 = binder.bind_assigned(0, rhs0, &u8_ty).expect("bind y_ext");
    let ExprKind::CastSign { arg: r0, signed: false } = binder.arena.get(e0).kind else {
        panic!("expected outer CastSign(false), got {:?}", binder.arena.get(e0));
    };
    assert!(
        matches!(binder.arena.get(r0).kind, ExprKind::Resize { width: 8, signed: true, .. }),
        "expected signed Resize to 8 bits, got {:?}",
        binder.arena.get(r0)
    );

    // 2. `assign y_mix = a + b;` -> `b` is unsigned, so `a` converts `CastSign(false)` BEFORE zero-extending `Resize { width: 8, signed: false }`!
    let rhs1 = rhs_of_assign(&trees[0], assigns[1].node);
    let e1 = binder.bind_assigned(0, rhs1, &u8_ty).expect("bind y_mix");
    let ExprKind::Binary { lhs, .. } = binder.arena.get(e1).kind else {
        panic!("expected Binary Add, got {:?}", binder.arena.get(e1));
    };
    let ExprKind::Resize { arg: cast_a, width: 8, signed: false } = binder.arena.get(lhs).kind else {
        panic!("expected zero-extend Resize(8, signed=false) on `a`, got {:?}", binder.arena.get(lhs));
    };
    assert!(matches!(binder.arena.get(cast_a).kind, ExprKind::CastSign { signed: false, .. }));

    // 3. `4'b10xz` preserves exact X and Z bit states!
    let rhs2 = rhs_of_assign(&trees[0], assigns[2].node);
    let u4_ty = RtlType::Integral { width: 4, signed: false, four_state: true };
    let e2 = binder.bind_assigned(0, rhs2, &u4_ty).expect("bind xz");
    let cv = binder.arena.get(e2).cval.as_ref().expect("const 4'b10xz");
    assert_eq!(cv.bit_state(0), BitState::Z);
    assert_eq!(cv.bit_state(1), BitState::X);
    assert_eq!(cv.bit_state(2), BitState::Zero);
    assert_eq!(cv.bit_state(3), BitState::One);
    assert!(binder.diags.is_empty());
}

#[test]
fn expr_binder_fails_closed_on_unknown_ident_and_variable_wildcard_eq() {
    let src = r#"
module m (input logic [3:0] a, input logic [3:0] b, output logic y1, output logic y2);
    assign y1 = typo_sig;
    assign y2 = (a ==? b);
endmodule
"#;
    let tree = parse_source(src, "bad.sv", Options::default());
    let trees = [tree];
    let elab = elaborate_with_params(&trees, &[], &[]);
    let top = elab.design.tops[0];
    let assigns: Vec<_> = elab.design.instance(top).items.iter().collect();
    let mut arena = ExprArena::new();
    let mut binder = ExprBinder::new(&trees, &elab.design, top, "", &[], &mut arena);

    assert!(binder.bind_self(0, rhs_of_assign(&trees[0], assigns[0].node)).is_none());
    assert!(binder.diags.iter().any(|d| d.message.contains("undeclared identifier 'typo_sig'")));

    binder.diags.clear();
    assert!(binder.bind_self(0, rhs_of_assign(&trees[0], assigns[1].node)).is_none());
    assert!(binder.diags.iter().any(|d| d.message.contains("wildcard equality")));
}

#[test]
fn expr_binder_binds_lrm_ch11_operators() {
    let path = std::path::Path::new(env!("CARGO_MANIFEST_DIR"))
        .parent()
        .unwrap()
        .parent()
        .unwrap()
        .join("testdata/conformance/lrm/ch11_operators.sv");
    let src = std::fs::read_to_string(&path).expect("read ch11_operators.sv");
    let tree = parse_source(&src, &path.to_string_lossy(), Options::default());
    assert!(tree.errors.is_empty());
    let trees = [tree];
    let elab = elaborate_with_params(&trees, &[], &[]);
    assert!(!elab.design.tops.is_empty());
    let top = elab.design.tops[0];
    let mut arena = ExprArena::new();
    let mut binder = ExprBinder::new(&trees, &elab.design, top, "", &[], &mut arena);
    let mut bound_count = 0usize;
    for item in &elab.design.instance(top).items {
        if item.kind == sv_semantic::ElabItemKind::ContinuousAssign {
            let rhs = rhs_of_assign(&trees[item.tree], item.node);
            if binder.bind_self(item.tree, rhs).is_some() {
                bound_count += 1;
            }
        }
    }
    // Also bind initializers on declarations in `top`.
    for &sid in &elab.design.instance(top).symbols {
        let sym = elab.design.symbol(sid);
        if let Some((tr, init_n)) = sym.init_node {
            if binder.bind_assigned(tr, init_n, &sym.ty).is_some() {
                bound_count += 1;
            }
        }
    }
    assert!(bound_count > 0, "expected bound expressions in ch11_operators.sv");
    assert!(binder.diags.is_empty(), "unexpected binder diags on ch11_operators.sv: {:?}", binder.diags);
}

fn rhs_of_assign(t: &sv_syntax::Tree, ca: sv_syntax::NodeId) -> sv_syntax::NodeId {
    let be = t.child(ca, SyntaxKind::BinaryExpr).expect("BinaryExpr in ContinuousAssign");
    let kids: Vec<_> = t.children(be).filter(|&c| t.kind(c) != SyntaxKind::Attribute).collect();
    kids[1]
}

#[test]
fn sva_named_property_disable_iff_lifting_and_nested_rejection() {
    let src = r#"
module m (input logic clk, input logic rst, input logic rst2, input logic req, input logic ack, input logic en);
    property p_with_rst(a, b);
        disable iff (rst) a |-> ##1 b;
    endproperty

    ok_top: assert property (@(posedge clk) p_with_rst(req, ack));
endmodule
"#;
    let tree = parse_source(src, "sva_dis.sv", Options::default());
    assert!(tree.errors.is_empty());
    let trees = [tree];
    let elab = elaborate_with_params(&trees, &[], &[]);
    assert!(elab.diags.is_empty());
    let top = elab.design.tops[0];
    let mut arena = ExprArena::new();
    let mut sva = SvaBinder::new(&trees, &elab.design, &mut arena);
    let props = sva.bind_instance_properties(top);
    assert!(sva.diags.is_empty(), "unexpected diags: {:?}", sva.diags);
    assert_eq!(props.len(), 1);
    assert!(props[0].disable_iff.is_some(), "named property disable iff must lift to BoundProperty");
    assert!(matches!(props[0].expr, PropExpr::OverlappedImplication { .. }));

    for bad_assert in [
        "assert property (@(posedge clk) disable iff (rst2) p_with_rst(req, ack));",
        "assert property (@(posedge clk) not p_with_rst(req, ack));",
        "assert property (@(posedge clk) en |-> p_with_rst(req, ack));",
    ] {
        let bad_src = format!(
            "module m (input logic clk, rst, rst2, req, ack, en);\n\
             property p_with_rst(a, b); disable iff (rst) a |-> ##1 b; endproperty\n\
             {bad_assert}\n\
             endmodule\n"
        );
        let btree = parse_source(&bad_src, "bad_dis.sv", Options::default());
        assert!(btree.errors.is_empty());
        let btrees = [btree];
        let belab = elaborate_with_params(&btrees, &[], &[]);
        let btop = belab.design.tops[0];
        let mut barena = ExprArena::new();
        let mut bsva = SvaBinder::new(&btrees, &belab.design, &mut barena);
        let bprops = bsva.bind_instance_properties(btop);
        assert!(bprops.is_empty(), "nested disable iff should fail closed on: {bad_assert}");
        assert!(
            bsva.diags.iter().any(|d| d.message.contains("`disable iff` is only legal at the top level of a property")),
            "missing top-level disable iff diagnostic on {bad_assert}: {:?}",
            bsva.diags
        );
    }
}

#[test]
fn sva_unary_precedence_matches_ieee_1800_table_16_1() {
    let src = r#"
module m (input logic clk, input logic a, input logic b);
    p_not_and:     assert property (@(posedge clk) not a and b);
    p_not_implies: assert property (@(posedge clk) not a implies b);
    p_not_delay:   assert property (@(posedge clk) not a ##1 b);
    p_next_imp:    assert property (@(posedge clk) nexttime a implies b);
    p_alw_not_imp: assert property (@(posedge clk) always not a implies b);
endmodule
"#;
    let tree = parse_source(src, "sva_prec.sv", Options::default());
    assert!(tree.errors.is_empty());
    let trees = [tree];
    let elab = elaborate_with_params(&trees, &[], &[]);
    let top = elab.design.tops[0];
    let mut arena = ExprArena::new();
    let mut sva = SvaBinder::new(&trees, &elab.design, &mut arena);
    let props = sva.bind_instance_properties(top);
    assert!(sva.diags.is_empty(), "unexpected SVA diags: {:?}", sva.diags);
    assert_eq!(props.len(), 5);

    match &props[0].expr {
        PropExpr::And(lhs, rhs) => {
            assert!(matches!(lhs.as_ref(), PropExpr::Not(_)), "lhs of `not a and b` must be Not: {:?}", props[0].expr);
            assert!(matches!(rhs.as_ref(), PropExpr::Seq(SeqExpr::Bool(_))));
        }
        other => panic!("expected And(Not(a), b), got {other:?}"),
    }
    match &props[1].expr {
        PropExpr::Implies(lhs, rhs) => {
            assert!(matches!(lhs.as_ref(), PropExpr::Not(_)));
            assert!(matches!(rhs.as_ref(), PropExpr::Seq(SeqExpr::Bool(_))));
        }
        other => panic!("expected Implies(Not(a), b), got {other:?}"),
    }
    match &props[2].expr {
        PropExpr::Not(inner) => {
            assert!(
                matches!(
                    inner.as_ref(),
                    PropExpr::Seq(SeqExpr::Delay {
                        range: CycleRange { min: 1, max: CycleBound::Const(1) },
                        lhs: Some(_),
                        ..
                    })
                ),
                "expected Not(a ##1 b), got {inner:?}"
            );
        }
        other => panic!("expected Not(a ##1 b), got {other:?}"),
    }
    match &props[3].expr {
        PropExpr::Implies(lhs, rhs) => {
            assert!(matches!(lhs.as_ref(), PropExpr::Nexttime { strong: false, cycles: 1, .. }));
            assert!(matches!(rhs.as_ref(), PropExpr::Seq(SeqExpr::Bool(_))));
        }
        other => panic!("expected Implies(Nexttime(a), b), got {other:?}"),
    }
    match &props[4].expr {
        PropExpr::Always { prop, .. } => match prop.as_ref() {
            PropExpr::Implies(lhs, _) => assert!(matches!(lhs.as_ref(), PropExpr::Not(_))),
            other => panic!("expected Always(Implies(Not(a), b)), got {other:?}"),
        },
        other => panic!("expected outer Always, got {other:?}"),
    }
}

#[test]
fn hierarchical_cli_param_override_typo_and_empty_tops_fail_closed() {
    let src = r#"
module sub #(parameter int W = 4) (output logic [W-1:0] q);
    assign q = '0;
endmodule

module top (output logic [15:0] qa, output logic [3:0] qb);
    sub u0 (.q(qa));
    sub u1 (.q(qb));
endmodule
"#;
    let tree = parse_source(src, "hier_param.sv", Options::default());
    let trees = [tree];

    let ok = elaborate_with_params(&trees, &["top".into()], &[("top.u0.W".into(), "16".into())]);
    assert!(ok.diags.is_empty(), "valid hierarchical override failed: {:?}", ok.diags);
    let u0_q = ok.design.symbol_by_path("top.u0.q").expect("top.u0.q");
    let u1_q = ok.design.symbol_by_path("top.u1.q").expect("top.u1.q");
    assert_eq!(ok.design.symbol(u0_q).ty.bit_width(), Some(16));
    assert_eq!(ok.design.symbol(u1_q).ty.bit_width(), Some(4));

    let bad_inst = elaborate_with_params(&trees, &["top".into()], &[("top.bad_inst.W".into(), "16".into())]);
    assert!(
        bad_inst.diags.iter().any(|d| d.message.contains("top.bad_inst.W")),
        "expected diagnostic on hierarchical instance typo, got {:?}",
        bad_inst.diags
    );

    let bad_leaf = elaborate_with_params(&trees, &["top".into()], &[("top.u0.NO_SUCH".into(), "16".into())]);
    assert!(
        bad_leaf.diags.iter().any(|d| d.message.contains("top.u0.NO_SUCH")),
        "expected diagnostic on hierarchical leaf parameter typo, got {:?}",
        bad_leaf.diags
    );

    let pkg_only = parse_source("package p; localparam int X = 1; endpackage\n", "pkg.sv", Options::default());
    let empty_tops = elaborate_with_params(&[pkg_only], &[], &[("BOGUS".into(), "1".into())]);
    assert!(
        empty_tops.diags.iter().any(|d| d.message.contains("BOGUS")),
        "expected unmatched -G diagnostic even when tops is empty, got {:?}",
        empty_tops.diags
    );
}

#[test]
fn zero_replication_and_empty_concat_follow_ieee_1800_11_4_12_1() {
    let src = r#"
module m (input logic a, input logic b);
    wire [3:0] w_ok     = {4'b1010, {0{1'b1}}};
    wire [3:0] w_undecl = {4'b1010, {0{missing_sig}}};
    wire       w_zero   = {0{a}};
    wire       w_all0   = {{0{a}}, {0{b}}};
    wire       w_empty  = {};
endmodule
"#;
    let tree = parse_source(src, "zero_rep.sv", Options::default());
    let trees = [tree];
    let elab = elaborate_with_params(&trees, &[], &[]);
    let top = elab.design.tops[0];
    let mut arena = ExprArena::new();
    let mut binder = ExprBinder::new(&trees, &elab.design, top, "", &[], &mut arena);

    let init_of = |name: &str| {
        let sid = elab.design.symbol_by_path(&format!("m.{name}")).unwrap();
        elab.design.symbol(sid).init_node.unwrap().1
    };

    let ok_id = binder.bind_self(0, init_of("w_ok")).expect("{4'b1010, {0{1'b1}}} must bind");
    assert!(binder.diags.is_empty(), "unexpected diags on valid zero-rep concat: {:?}", binder.diags);
    assert_eq!(binder.arena.get(ok_id).ty.bit_width(), Some(4));
    assert_eq!(binder.arena.get(ok_id).cval.as_ref().map(CVal::i), Some(0b1010));

    binder.diags.clear();
    assert!(binder.bind_self(0, init_of("w_undecl")).is_none());
    assert!(binder.diags.iter().any(|d| d.message.contains("undeclared identifier 'missing_sig'")));

    for bad_sym in ["w_zero", "w_all0", "w_empty"] {
        binder.diags.clear();
        assert!(binder.bind_self(0, init_of(bad_sym)).is_none(), "{bad_sym} must be rejected");
        assert!(!binder.diags.is_empty(), "{bad_sym} must record an ExprDiag");
    }
}

#[test]
fn package_and_unit_let_sequence_and_property_resolution() {
    let src = r#"
let unit_is_zero(x) = (x == '0);
property unit_next(a, b);
    a |=> b;
endproperty

package assertion_pkg;
    localparam int DELAY = 2;
    let is_max(x) = (x == 8'hff);
    sequence s_ pipe(req, ack);
        req ##DELAY ack;
    endsequence
endpackage
"#;
    let clean_src = src.replace("s_ pipe", "s_pipe");
    let full_src = format!(
        "{clean_src}\n\
         package prop_pkg;\n\
             import assertion_pkg::*;\n\
             property p_handshake(r, g);\n\
                 s_pipe(r, g);\n\
             endproperty\n\
         endpackage\n\
         module top_imp (input logic clk, input logic req, input logic ack, input logic [7:0] v, output logic y, output logic z);\n\
             import assertion_pkg::*;\n\
             import prop_pkg::*;\n\
             assign y = is_max(v);\n\
             assign z = unit_is_zero(v);\n\
             a1: assert property (@(posedge clk) p_handshake(req, ack));\n\
             a2: assert property (@(posedge clk) unit_next(req, ack));\n\
         endmodule\n\
         module top_qual (input logic clk, input logic req, input logic ack, input logic [7:0] v, output logic y);\n\
             assign y = assertion_pkg::is_max(v);\n\
             a1: assert property (@(posedge clk) prop_pkg::p_handshake(req, ack));\n\
         endmodule\n"
    );
    let tree = parse_source(&full_src, "pkg_sva.sv", Options::default());
    assert!(tree.errors.is_empty(), "parse errors: {:?}", tree.errors);
    let trees = [tree];
    let elab = elaborate_with_params(&trees, &["top_imp".into(), "top_qual".into()], &[]);
    assert!(elab.diags.is_empty(), "elab diags: {:?}", elab.diags);

    for top_name in ["top_imp", "top_qual"] {
        let inst = elab.design.instance_by_path(top_name).unwrap();
        let mut arena = ExprArena::new();
        let mut binder = ExprBinder::new(&trees, &elab.design, inst, "", &[], &mut arena);
        for item in &elab.design.instance(inst).items {
            if item.kind == sv_semantic::ElabItemKind::ContinuousAssign {
                let rhs = rhs_of_assign(&trees[item.tree], item.node);
                assert!(binder.bind_self(item.tree, rhs).is_some(), "failed assign in {top_name}: {:?}", binder.diags);
            }
        }
        assert!(binder.diags.is_empty(), "expr diags in {top_name}: {:?}", binder.diags);

        let mut sva = SvaBinder::new(&trees, &elab.design, &mut arena);
        let props = sva.bind_instance_properties(inst);
        assert!(sva.diags.is_empty(), "sva diags in {top_name}: {:?}", sva.diags);
        let expected = if top_name == "top_imp" { 2 } else { 1 };
        assert_eq!(props.len(), expected);
        assert!(matches!(
            props[0].expr,
            PropExpr::Seq(SeqExpr::Delay { range: CycleRange { min: 2, max: CycleBound::Const(2) }, .. })
        ));
    }
}

#[test]
fn let_and_sva_unbased_unsized_actuals_expand_to_context_width() {
    let src = r#"
module m (input logic clk, output logic y_ones, output logic y_zeros);
    let is_all_ones(x) = (x == 8'hff);
    assign y_ones  = is_all_ones('1);
    assign y_zeros = is_all_ones('0);

    property p_match_ones(x);
        @(posedge clk) (x == 8'hff);
    endproperty
    ap: assert property (p_match_ones('1));
endmodule
"#;
    let tree = parse_source(src, "let_unbased.sv", Options::default());
    assert!(tree.errors.is_empty());
    let trees = [tree];
    let elab = elaborate_with_params(&trees, &[], &[]);
    let top = elab.design.tops[0];
    let assigns: Vec<_> = elab
        .design
        .instance(top)
        .items
        .iter()
        .filter(|it| it.kind == sv_semantic::ElabItemKind::ContinuousAssign)
        .collect();

    let mut arena = ExprArena::new();
    let mut binder = ExprBinder::new(&trees, &elab.design, top, "", &[], &mut arena);
    let u1_ty = RtlType::Integral { width: 1, signed: false, four_state: true };
    let e_ones = binder.bind_assigned(0, rhs_of_assign(&trees[0], assigns[0].node), &u1_ty).unwrap();
    let e_zeros = binder.bind_assigned(0, rhs_of_assign(&trees[0], assigns[1].node), &u1_ty).unwrap();
    assert!(binder.diags.is_empty());
    assert_eq!(binder.arena.get(e_ones).cval.as_ref().map(CVal::i), Some(1));
    assert_eq!(binder.arena.get(e_zeros).cval.as_ref().map(CVal::i), Some(0));

    let mut sva = SvaBinder::new(&trees, &elab.design, &mut arena);
    let props = sva.bind_instance_properties(top);
    assert!(sva.diags.is_empty(), "sva diags: {:?}", sva.diags);
    assert_eq!(props.len(), 1);
    let PropExpr::Seq(SeqExpr::Bool(cond_id)) = props[0].expr else {
        panic!("expected Bool leaf in p_match_ones('1), got {:?}", props[0].expr);
    };
    assert_eq!(sva.arena.get(cond_id).cval.as_ref().map(CVal::i), Some(1));
}

#[test]
fn cval_implication_equivalence_unsigned_shifts_and_signed_power() {
    let src = r#"
module m;
    wire c_imp_10  = (1'b1 -> 1'b0);
    wire c_imp_0x  = (1'b0 -> 1'bx);
    wire c_imp_1x  = (1'b1 -> 1'bx);
    wire c_iff_11  = (1'b1 <-> 1'b1);
    wire c_iff_10  = (1'b1 <-> 1'b0);
    wire c_iff_x1  = (1'bx <-> 1'b1);
    wire [31:0] sh_neg_rhs = (32'h1 << 4'sb1111);
    wire [31:0] sh_huge_u  = (32'h1 << 128'h8000_0000_0000_0000_0000_0000_0000_0000);
    wire signed [31:0] pw_pos_neg = (32'sd2 ** -32'sd3);
    wire signed [31:0] pw_one_neg = (32'sd1 ** -32'sd5);
    wire signed [31:0] pw_m1_odd  = (-32'sd1 ** -32'sd3);
    wire signed [31:0] pw_m1_even = (-32'sd1 ** -32'sd2);
    wire signed [31:0] pw_z_neg   = (32'sd0 ** -32'sd1);
endmodule
"#;
    let tree = parse_source(src, "cval_ops.sv", Options::default());
    assert!(tree.errors.is_empty());
    let trees = [tree];
    let elab = elaborate_with_params(&trees, &[], &[]);
    let top = elab.design.tops[0];
    let mut arena = ExprArena::new();
    let mut binder = ExprBinder::new(&trees, &elab.design, top, "", &[], &mut arena);

    let eval_sym = |binder: &mut ExprBinder<'_>, name: &str| -> CVal {
        let sid = elab.design.symbol_by_path(&format!("m.{name}")).unwrap();
        let sym = elab.design.symbol(sid);
        let (_, init_n) = sym.init_node.unwrap();
        let eid = binder.bind_assigned(0, init_n, &sym.ty).unwrap_or_else(|| panic!("bind {name} failed"));
        binder.arena.get(eid).cval.clone().unwrap_or_else(|| panic!("{name} did not constant-fold"))
    };

    assert_eq!(eval_sym(&mut binder, "c_imp_10").i(), 0);
    assert_eq!(eval_sym(&mut binder, "c_imp_0x").i(), 1);
    assert_eq!(eval_sym(&mut binder, "c_imp_1x").bit_state(0), BitState::X);
    assert_eq!(eval_sym(&mut binder, "c_iff_11").i(), 1);
    assert_eq!(eval_sym(&mut binder, "c_iff_10").i(), 0);
    assert_eq!(eval_sym(&mut binder, "c_iff_x1").bit_state(0), BitState::X);
    assert_eq!(eval_sym(&mut binder, "sh_neg_rhs").i(), 0x8000);
    assert_eq!(eval_sym(&mut binder, "sh_huge_u").i(), 0);
    assert_eq!(eval_sym(&mut binder, "pw_pos_neg").i(), 0);
    assert_eq!(eval_sym(&mut binder, "pw_one_neg").i(), 1);
    assert_eq!(eval_sym(&mut binder, "pw_m1_odd").i(), -1);
    assert_eq!(eval_sym(&mut binder, "pw_m1_even").i(), 1);
    assert!(!eval_sym(&mut binder, "pw_z_neg").known(), "0 ** -1 must evaluate to unknown x");
    assert!(binder.diags.is_empty(), "unexpected diags: {:?}", binder.diags);
}

#[test]
fn scope_tree_ascending_generate_order_and_assertion_only_generate() {
    let src = r#"
module top (input logic clk, input logic a);
    for (genvar i = 0; i < 11; i++) begin : g
        logic sig;
        if (1) begin : sub
            logic inner_sig;
        end
    end
    if (1) begin : chk_only
        ap: assert property (@(posedge clk) a);
    end
endmodule
"#;
    let tree = parse_source(src, "scope_tree.sv", Options::default());
    assert!(tree.errors.is_empty());
    let trees = [tree];
    let elab = elaborate_with_params(&trees, &[], &[]);
    assert!(elab.diags.is_empty());

    let browser = elab.design.scope_tree();
    assert_eq!(browser.len(), 1);
    let child_paths: Vec<&str> = browser[0].children.iter().map(|c| c.path.as_str()).collect();
    let mut expected = vec!["top.chk_only".to_string()];
    for i in 0..11 {
        expected.push(format!("top.g[{i}]"));
    }
    let expected_refs: Vec<&str> = expected.iter().map(String::as_str).collect();
    assert_eq!(child_paths, expected_refs);
    assert_eq!(browser[0].children[1].children.len(), 1);
    assert_eq!(browser[0].children[1].children[0].path, "top.g[0].sub");
}

#[test]
fn sva_and_expr_fail_closed_guards() {
    let sva_bad_cases: &[(&str, &str)] = &[
        (
            "module m(input logic clk, input logic [3:0] x); assert property (@(posedge clk) x dist { 1 := 2, 2 := 3 }); endmodule",
            "dist expressions in assertions are unsupported",
        ),
        (
            "module m(input logic clk, a, b); logic v; assert property (@(posedge clk) first_match(a ##1 b, v = 1'b1)); endmodule",
            "not a declared SVA local variable",
        ),
        (
            "module m(input logic clk, a, b); sequence s; a |-> b; endsequence assert property (@(posedge clk) s); endmodule",
            "property operator is illegal inside a sequence declaration",
        ),
        (
            "module m(input logic clk, a); assert property (@(posedge clk) nexttime [1:2] a); endmodule",
            "single constant cycle count",
        ),
        (
            "module m(input logic a); clocking cb @(cb); endclocking assert property (@(cb) a); endmodule",
            "clocking block",
        ),
    ];
    for &(src, needle) in sva_bad_cases {
        let tree = parse_source(src, "sva_guard.sv", Options::default());
        assert!(tree.errors.is_empty(), "parse error on {src}: {:?}", tree.errors);
        let trees = [tree];
        let elab = elaborate_with_params(&trees, &[], &[]);
        let top = elab.design.tops[0];
        let mut arena = ExprArena::new();
        let mut sva = SvaBinder::new(&trees, &elab.design, &mut arena);
        let props = sva.bind_instance_properties(top);
        assert!(props.is_empty(), "expected SVA failure on: {src}");
        assert!(
            sva.diags.iter().any(|d| d.message.contains(needle)),
            "expected '{needle}' in SVA diags {:?} for {src}",
            sva.diags
        );
    }

    let expr_src = r#"
module m (input logic cond, input logic [7:0] x);
    typedef struct packed {
        logic [3:0] a;
        logic [3:0] b;
    } pkt_t;
    function automatic logic [3:0] sub4(input logic [3:0] lhs, input logic [3:0] rhs);
        return lhs - rhs;
    endfunction
    logic [7:0] mem [0:3];

    wire [3:0] pat_member = (pkt_t'{a: 4'ha, b: 4'h5}).a;
    wire [3:0] named_ok   = sub4(.rhs(4'd3), .lhs(4'd10));
    wire [3:0] bad_empty  = sub4(, 4'd1);
    wire [3:0] bad_excess = sub4(4'd1, 4'd2, 4'd3);
    wire [3:0] bad_named  = sub4(.bogus(4'd1));
    wire [31:0] bad_dim0  = $size(mem, 0);
    wire [31:0] bad_dim9  = $size(mem, 9);
    wire [31:0] bad_dim_x = $size(mem, 1, 2);
    wire [7:0]  bad_cond  = cond ? mem : 8'h00;
endmodule
"#;
    let tree = parse_source(expr_src, "expr_guard.sv", Options::default());
    assert!(tree.errors.is_empty(), "parse errors: {:?}", tree.errors);
    let trees = [tree];
    let elab = elaborate_with_params(&trees, &[], &[]);
    let top = elab.design.tops[0];
    let mut arena = ExprArena::new();
    let mut binder = ExprBinder::new(&trees, &elab.design, top, "", &[], &mut arena);

    let sym_init = |name: &str| {
        let sid = elab.design.symbol_by_path(&format!("m.{name}")).unwrap();
        let sym = elab.design.symbol(sid);
        (sym.init_node.unwrap().1, sym.ty.clone())
    };

    let (pat_n, pat_ty) = sym_init("pat_member");
    let pat_id = binder.bind_assigned(0, pat_n, &pat_ty).expect("typed pattern member select must bind");
    assert_eq!(binder.arena.get(pat_id).cval.as_ref().map(CVal::i), Some(0xa));
    assert!(binder.diags.is_empty());

    let (nm_n, nm_ty) = sym_init("named_ok");
    let nm_id = binder.bind_assigned(0, nm_n, &nm_ty).expect("named function call must bind");
    let ExprKind::FuncCall { args, .. } = &binder.arena.get(nm_id).kind else {
        panic!("expected FuncCall on named_ok");
    };
    assert_eq!(args.len(), 2);
    assert_eq!(binder.arena.get(args[0]).cval.as_ref().map(CVal::i), Some(10));
    assert_eq!(binder.arena.get(args[1]).cval.as_ref().map(CVal::i), Some(3));
    assert!(binder.diags.is_empty());

    for bad_name in ["bad_empty", "bad_excess", "bad_named", "bad_dim0", "bad_dim9", "bad_dim_x", "bad_cond"] {
        binder.diags.clear();
        let (bn, bty) = sym_init(bad_name);
        assert!(binder.bind_assigned(0, bn, &bty).is_none(), "{bad_name} must fail closed");
        assert!(!binder.diags.is_empty(), "{bad_name} must emit at least one ExprDiag");
    }

    binder.diags.clear();
    let mem_sid = elab.design.symbol_by_path("m.mem").unwrap();
    let mem_ty = elab.design.symbol(mem_sid).ty.clone();
    let scalar_lit = sym_init("pat_member").0;
    assert!(binder.bind_assigned(0, scalar_lit, &mem_ty).is_none(), "scalar assigned to unpacked array must fail");
    assert!(binder.diags.iter().any(|d| d.message.contains("incompatible types in unpacked aggregate assignment")));
}

#[test]
fn countbits_const_folding_and_binding() {
    let src = r#"
module m (input logic [7:0] x, input logic c);
    localparam int P_DUP   = $countbits(8'b1010_0011, 1'b1, 1'b1);
    localparam int P_ZERO  = $countbits(8'b1010_0011, 1'b0);
    localparam int P_BOTH  = $countbits(8'b1010_0011, 1'b0, 1'b1);
    localparam int P_XZ    = $countbits(4'b10xz, 1'bx, 1'bz);
    localparam int P_XONLY = $countbits(4'b10xz, 1'bx);
    localparam int P_INT0  = $countbits(8'b1010_0011, 0);
    logic [P_DUP-1:0] sized_vec;

    int dyn_one  = $countbits(x, 1'b1);
    int dyn_ctrl = $countbits(x, c, 1'b0);
    int bad_arity = $countbits(x);
endmodule
"#;
    let tree = parse_source(src, "countbits.sv", Options::default());
    assert!(tree.errors.is_empty(), "parse errors: {:?}", tree.errors);
    let trees = [tree];
    let elab = elaborate_with_params(&trees, &[], &[]);
    assert!(elab.diags.is_empty(), "elab diags: {:?}", elab.diags);
    let top = elab.design.tops[0];

    let vec_sid = elab.design.symbol_by_path("m.sized_vec").expect("m.sized_vec");
    assert_eq!(elab.design.symbol(vec_sid).ty.bit_width(), Some(4));

    let mut arena = ExprArena::new();
    let mut binder = ExprBinder::new(&trees, &elab.design, top, "", &[], &mut arena);

    for (name, expected) in [("P_DUP", 4i128), ("P_ZERO", 4), ("P_BOTH", 8), ("P_XZ", 2), ("P_XONLY", 1), ("P_INT0", 4)]
    {
        let sid = elab.design.symbol_by_path(&format!("m.{name}")).unwrap();
        let sym = elab.design.symbol(sid);
        let init_n = sym.init_node.unwrap().1;
        let eid = binder.bind_self(0, init_n).unwrap_or_else(|| panic!("failed to bind {name}: {:?}", binder.diags));
        let be = binder.arena.get(eid);
        assert_eq!(be.ty, RtlType::Integral { width: 32, signed: true, four_state: false }, "{name}");
        assert_eq!(be.cval.as_ref().map(CVal::i), Some(expected), "{name}");
    }
    assert!(binder.diags.is_empty(), "unexpected diags: {:?}", binder.diags);

    for name in ["dyn_one", "dyn_ctrl"] {
        let sid = elab.design.symbol_by_path(&format!("m.{name}")).unwrap();
        let init_n = elab.design.symbol(sid).init_node.unwrap().1;
        let eid = binder.bind_self(0, init_n).unwrap_or_else(|| panic!("failed to bind {name}: {:?}", binder.diags));
        let be = binder.arena.get(eid);
        assert_eq!(be.ty, RtlType::Integral { width: 32, signed: true, four_state: false });
        assert!(be.cval.is_none());
        assert!(matches!(be.kind, ExprKind::SysCall { func: sv_semantic::SysFunc::CountBits, .. }));
    }
    assert!(binder.diags.is_empty());

    let bad_sid = elab.design.symbol_by_path("m.bad_arity").unwrap();
    let bad_n = elab.design.symbol(bad_sid).init_node.unwrap().1;
    assert!(binder.bind_self(0, bad_n).is_none());
    assert!(binder.diags.iter().any(|d| d.message.contains("$countbits expects at least 2 arguments")));
}

#[test]
fn assign_pattern_comparisons_recursive_defaults_and_nested_replications() {
    let src = r#"
module pat_expr (
    input  logic [3:0][1:0] pa,
    input  logic [3:0]      ua_a [0:1],
    input  logic [3:0]      ua_b [0:1]
);
    typedef struct packed { logic [3:0] hi; logic [3:0] lo; } p_pair_t;
    typedef struct { logic [3:0] a; logic [3:0] b; } u_pair_t;

    // sv-semantic packed constant evaluation: scalar default bit-replication,
    // index-keyed scalar, and nested `'{N{M{...}}}` replications.
    localparam byte        LP_DEF_ONE  = '{default: 1'b1};
    localparam byte        LP_REP_ALT  = '{4{1'b1, 1'b0}};
    localparam byte        LP_IDX_BYTE = '{0: 1'b1, 7: 1'b1, default: 1'b0};
    localparam logic [3:0] LP_NEST_ONE = '{2{2{1'b1}}};
    localparam logic [3:0] LP_NEST_Z   = '{2{2{1'b0}}};
    localparam logic [1:0][1:0][3:0] LP_PA3_DEF = '{default: 4'h5};

    // sv-expr binding: untyped patterns in comparisons, inside, recursive defaults,
    // index-keyed integral patterns, and nested replications.
    logic        cmp_pa_rhs = (pa == '{2'd1, 2'd1, 2'd0, 2'd0});
    logic        cmp_pa_lhs = ('{2'd1, 2'd1, 2'd0, 2'd0} == pa);
    logic        cmp_ua_eq  = (ua_a == ua_b);
    logic        cmp_ua_pat = (ua_a == '{4'hA, 4'h5});
    logic        cmp_ua_neq = (ua_a != '{4'hA, 4'h5});
    logic        in_pa      = (pa inside { '{2'd1, 2'd1, 2'd0, 2'd0}, '{default: 2'd0} });
    logic        in_ua      = (ua_a inside { '{4'h1, 4'h2}, '{4'h3, 4'h4} });
    logic [3:0]  idx_int    = '{0: 1'b1, 2: 1'b1, default: 1'b0};
    logic [3:0]  nest_zero  = '{2{2{1'b0}}};
    logic [3:0]  nest_one   = '{2{2{1'b1}}};
    logic [1:0][1:0][3:0] pa3_def = '{default: 4'h5};
    p_pair_t     p_arr [0:1]      = '{default: 4'h3};
    logic [3:0]  mat [0:1][0:1]   = '{default: 4'h9};
    u_pair_t     u_arr [0:1]      = '{default: 4'h7};
endmodule
"#;
    let tree = parse_source(src, "pat_expr.sv", Options::default());
    assert!(tree.errors.is_empty(), "parse errors: {:?}", tree.errors);
    let trees = [tree];
    let elab = elaborate_with_params(&trees, &[], &[]);
    assert!(elab.diags.is_empty(), "elab diags: {:?}", elab.diags);
    let top = elab.design.tops[0];

    for (name, expected_u) in [
        ("LP_DEF_ONE", 0xFFu128),
        ("LP_REP_ALT", 0xAAu128),
        ("LP_IDX_BYTE", 0x81u128),
        ("LP_NEST_ONE", 0xFu128),
        ("LP_NEST_Z", 0x0u128),
        ("LP_PA3_DEF", 0x5555u128),
    ] {
        let sid = elab.design.symbol_by_path(&format!("pat_expr.{name}")).unwrap();
        let cv = elab.design.symbol(sid).cval.as_ref().unwrap_or_else(|| panic!("missing cval for {name}"));
        assert!(cv.known(), "{name} should be known: {cv:?}");
        let got = (cv.i() as u128) & ((1u128 << cv.w) - 1);
        assert_eq!(got, expected_u, "wrong value for {name}");
    }

    let mut arena = ExprArena::new();
    let mut binder = ExprBinder::new(&trees, &elab.design, top, "", &[], &mut arena);

    for (name, expected_cval) in [
        ("cmp_pa_rhs", None),
        ("cmp_pa_lhs", None),
        ("cmp_ua_eq", None),
        ("cmp_ua_pat", None),
        ("cmp_ua_neq", None),
        ("in_pa", None),
        ("in_ua", None),
        ("idx_int", Some(0b0101i128)),
        ("nest_zero", Some(0b0000i128)),
        ("nest_one", Some(0b1111i128)),
        ("pa3_def", Some(0x5555i128)),
        ("p_arr", None),
        ("mat", None),
        ("u_arr", None),
    ] {
        let sid = elab.design.symbol_by_path(&format!("pat_expr.{name}")).unwrap();
        let sym = elab.design.symbol(sid);
        let init_n = sym.init_node.unwrap().1;
        let ty = sym.ty.clone();
        let eid =
            binder.bind_assigned(0, init_n, &ty).unwrap_or_else(|| panic!("failed to bind {name}: {:?}", binder.diags));
        assert!(binder.diags.is_empty(), "unexpected diags binding {name}: {:?}", binder.diags);
        if let Some(exp) = expected_cval {
            let cv = binder.arena.get(eid).cval.as_ref().unwrap_or_else(|| panic!("expected const for {name}"));
            assert_eq!(cv.i(), exp, "const mismatch for {name}");
        }
    }
}

#[test]
fn assign_pattern_strict_structural_default_cond_four_state_and_zero_rep_rejection() {
    let src = r#"
module pat_review (
    input  logic            cond,
    input  bit [7:0]        a2,
    input  logic [1:0][3:0] row_2x4
);
    typedef struct packed { logic [3:0] a; logic [3:0] b; } small_t;
    typedef struct packed { small_t hi; small_t lo; }       big_t;

    // 1. Nested PackedStruct & PackedArray recursive defaults must match strictly structurally,
    //    recursing into `big_t` fields and outer `[1:0]` dim instead of zero-extending.
    localparam small_t      SMALL_C     = '{4'hA, 4'h5};
    localparam big_t        BIG_DEF     = '{default: SMALL_C};
    localparam big_t        BIG_NIB     = '{default: 4'h5};
    localparam small_t [1:0] ARR_NIB    = '{default: 4'h5};
    localparam logic [1:0][3:0] ROW_C   = '{4'hC, 4'h3};
    localparam logic [1:0][1:0][3:0] CUBE_C      = '{default: ROW_C};
    localparam logic [1:0][3:0]      LP_PA2_DEF  = '{default: 4'h5};
    localparam logic [1:0][1:0][3:0] LP_PA3_8BIT = '{default: 8'h12};

    big_t                   big_arr [0:1] = '{default: SMALL_C};
    logic [1:0][1:0][3:0]   cube_arr [0:1] = '{default: row_2x4};

    // 2. 4-state `cond` promotes 2-state branch + untyped pattern to 4-state RtlType.
    logic [7:0] cond_dyn = cond ? a2 : '{default: 1'b0};
    logic [7:0] cond_x   = 1'bx ? 8'b1010_0101 : '{default: 1'b0};

    // 3. Zero replication count `'{0{...}}` must fail closed per IEEE 1800-2023 §10.9.1.
    localparam logic [3:0] LP_ZERO_REP = '{0{1'b1}};
    logic [3:0] bad_rep_only  = '{0{1'b1}};
    logic [3:0] bad_rep_mixed = '{0{1'b1}, 4{1'b0}};
endmodule
"#;
    let tree = parse_source(src, "pat_review.sv", Options::default());
    assert!(tree.errors.is_empty(), "parse errors: {:?}", tree.errors);
    let trees = [tree];
    let elab = elaborate_with_params(&trees, &[], &[]);
    let top = elab.design.tops[0];

    // Zero-count replication in localparam must NOT produce a valid CVal.
    let lp_zero_sid = elab.design.symbol_by_path("pat_review.LP_ZERO_REP").unwrap();
    assert!(
        elab.design.symbol(lp_zero_sid).cval.is_none(),
        "zero-count replication localparam must not evaluate to a valid constant"
    );

    let mut arena = ExprArena::new();
    let mut binder = ExprBinder::new(&trees, &elab.design, top, "", &[], &mut arena);

    // Both `sv-semantic` (`elab.design.symbol(...).cval`) and `sv-expr` (`binder.bind_assigned`)
    // must agree identically on all nested packed-struct and packed-array `default:` localparams.
    for (name, expected) in [
        ("BIG_DEF", 0xA5A5i128),
        ("CUBE_C", 0xC3C3i128),
        ("BIG_NIB", 0x5555i128),
        ("ARR_NIB", 0x5555i128),
        ("LP_PA2_DEF", 0x55i128),
        ("LP_PA3_8BIT", 0x2222i128),
    ] {
        let sid = elab.design.symbol_by_path(&format!("pat_review.{name}")).unwrap();
        let sym = elab.design.symbol(sid);
        let elab_cv = sym.cval.as_ref().unwrap_or_else(|| panic!("missing elab cval for {name}"));
        assert!(elab_cv.known(), "elab cval for {name} should be known: {elab_cv:?}");
        assert_eq!(elab_cv.i(), expected, "elab cval mismatch for {name}");

        let eid = binder
            .bind_assigned(0, sym.init_node.unwrap().1, &sym.ty)
            .unwrap_or_else(|| panic!("failed to bind {name}: {:?}", binder.diags));
        let expr_cv = binder.arena.get(eid).cval.as_ref().unwrap_or_else(|| panic!("missing expr cval for {name}"));
        assert_eq!(expr_cv.i(), expected, "expr cval mismatch for {name}");
    }

    // Unpacked array of big_t with default small_t must produce two 16-bit elements each equal to 0xA5A5.
    let big_arr_sid = elab.design.symbol_by_path("pat_review.big_arr").unwrap();
    let big_arr_sym = elab.design.symbol(big_arr_sid);
    let big_arr_eid = binder.bind_assigned(0, big_arr_sym.init_node.unwrap().1, &big_arr_sym.ty).unwrap();
    if let ExprKind::AssignPattern(elems) = &binder.arena.get(big_arr_eid).kind {
        assert_eq!(elems.len(), 2);
        for (_, el) in elems {
            assert_eq!(binder.arena.get(*el).cval.as_ref().map(CVal::i), Some(0xA5A5));
        }
    } else {
        panic!("expected AssignPattern for big_arr");
    }

    // Unpacked array of [1:0][1:0][3:0] with default row_2x4 must bind cleanly as Concat([row_2x4, row_2x4]) per element.
    let cube_arr_sid = elab.design.symbol_by_path("pat_review.cube_arr").unwrap();
    let cube_arr_sym = elab.design.symbol(cube_arr_sid);
    let cube_arr_eid = binder.bind_assigned(0, cube_arr_sym.init_node.unwrap().1, &cube_arr_sym.ty).unwrap();
    if let ExprKind::AssignPattern(elems) = &binder.arena.get(cube_arr_eid).kind {
        assert_eq!(elems.len(), 2);
        for (_, el) in elems {
            assert!(
                matches!(&binder.arena.get(*el).kind, ExprKind::Concat(parts) if parts.len() == 2),
                "expected 2-part Concat for cube_arr element, got {:?}",
                binder.arena.get(*el).kind
            );
        }
    } else {
        panic!("expected AssignPattern for cube_arr");
    }
    assert!(binder.diags.is_empty(), "unexpected diags: {:?}", binder.diags);

    // 4-state `cond` promotes 2-state `bit [7:0] a2` + untyped pattern to 4-state RtlType.
    let cd_sid = elab.design.symbol_by_path("pat_review.cond_dyn").unwrap();
    let cd_eid = binder.bind_self(0, elab.design.symbol(cd_sid).init_node.unwrap().1).unwrap();
    assert!(binder.arena.get(cd_eid).ty.is_four_state(), "4-state cond must promote Cond RtlType to four_state");

    // Constant `1'bx ? 8'b1010_0101 : '{default: 1'b0}` must have four_state RtlType and preserve X bits on differing bits.
    let cx_sid = elab.design.symbol_by_path("pat_review.cond_x").unwrap();
    let cx_eid = binder.bind_self(0, elab.design.symbol(cx_sid).init_node.unwrap().1).unwrap();
    let cx_be = binder.arena.get(cx_eid);
    assert!(cx_be.ty.is_four_state());
    let cx_cv = cx_be.cval.as_ref().expect("const merged cval");
    assert!(!cx_cv.known(), "1'bx merge of 8'b1010_0101 and 8'b0000_0000 must contain X bits: {cx_cv:?}");
    assert!(binder.diags.is_empty(), "unexpected diags: {:?}", binder.diags);

    // Zero replication counts must be rejected with diagnostics.
    for bad_name in ["bad_rep_only", "bad_rep_mixed"] {
        binder.diags.clear();
        let sid = elab.design.symbol_by_path(&format!("pat_review.{bad_name}")).unwrap();
        let sym = elab.design.symbol(sid);
        assert!(binder.bind_assigned(0, sym.init_node.unwrap().1, &sym.ty).is_none(), "{bad_name} must be rejected");
        assert!(
            binder.diags.iter().any(|d| d.message.contains("positive constant")),
            "expected positive-constant diag for {bad_name}, got {:?}",
            binder.diags
        );
    }
}

#[test]
fn packed_default_sv_semantic_and_sv_expr_parity_on_typedefs_signed_casts_nominal_and_1d() {
    let src = r#"
module pat_parity;
    // 1. Typedef 2-state vs 4-state (`int` vs `integer`) and same-2-state alias.
    typedef int my_int_t;
    typedef my_int_t my_int_alias_t;
    typedef integer my_integer_t;

    localparam my_int_t [1:0]       A_INT2      = '{32'd1, 32'd2};
    localparam my_integer_t [1:0][1:0] B_INT4   = '{default: A_INT2};
    localparam my_int_alias_t [1:0][1:0] B_SAME = '{default: A_INT2};

    // 2. Signed vs unsigned packed array (`logic signed [1:0][3:0]` vs `logic [1:0][1:0][3:0]`).
    localparam logic signed [1:0][3:0] SROW  = '{4'hC, 4'h3};
    localparam logic [1:0][1:0][3:0]   UCUBE = '{default: SROW};

    // 3. Type-casted `CastExpr` (both pattern cast and value cast) and parenthesized cast.
    typedef struct packed { logic [3:0] a; logic [3:0] b; } small_t;
    typedef struct packed { small_t hi; small_t lo; }       big_t;

    localparam big_t B_CAST_PAT   = '{default: small_t'{4'hA, 4'h5}};
    localparam big_t B_CAST_VAL   = '{default: small_t'(8'hA5)};
    localparam big_t B_CAST_PAREN = '{default: (small_t'(8'hA5))};

    // 4. Nominal identity for packed structs & enums, plus 1D vector parity.
    typedef struct packed { logic [3:0] a; logic [3:0] b; } s1_t;
    typedef s1_t                                            s1_alias_t;
    typedef struct packed { logic [3:0] a; logic [3:0] b; } s2_t;
    typedef struct packed { s1_t hi; s1_t lo; }             b1_t;
    typedef struct packed { s2_t hi; s2_t lo; }             b2_t;

    localparam s1_t       S1_VAL   = '{4'hA, 4'h5};
    localparam s1_alias_t S1A_VAL  = '{4'hA, 4'h5};
    localparam b2_t       B2_MISM  = '{default: S1_VAL};
    localparam b1_t       B1_ALIAS = '{default: S1A_VAL};

    typedef enum int { E_A = 32'd1, E_B = 32'd2 } e1_t;
    localparam e1_t [1:0]       E_PAIR      = '{E_A, E_B};
    localparam int [1:0][1:0]   INT_FROM_E  = '{default: E_PAIR};

    localparam logic [1:0][0:7]      ROW_ASC  = '{8'hAA, 8'h55};
    localparam logic [1:0][1:0][7:0] MAT_DESC = '{default: ROW_ASC};

    // 5. Typedef signed 1D element (`s8_t [1:0]`), 2-state struct typedef/inline-array X coercion,
    //    and `my_int_t [1:0]` matching `int [1:0][1:0]`'s element.
    typedef logic signed [7:0] s8_t;
    localparam s8_t [1:0]            S8_ROW    = '{8'h01, 8'h02};
    localparam logic [1:0][1:0][7:0] U8_MAT    = '{default: S8_ROW};

    typedef bit [3:0] nib2_t;
    typedef struct packed { nib2_t a; nib2_t b; } ts2_t;
    localparam ts2_t TS2_X = '{default: 4'hx};

    typedef struct packed { bit [3:0] a; bit [3:0] b; } [1:0] row2_t;
    localparam row2_t ROW2_X = '{default: 4'hx};

    localparam int [1:0][1:0] INT_MATCH = '{default: A_INT2};
endmodule
"#;
    let tree = parse_source(src, "pat_parity.sv", Options::default());
    assert!(tree.errors.is_empty(), "parse errors: {:?}", tree.errors);
    let trees = [tree];
    let elab = elaborate_with_params(&trees, &[], &[]);
    assert!(elab.diags.is_empty(), "elab diags: {:?}", elab.diags);
    let top = elab.design.tops[0];

    let mut arena = ExprArena::new();
    let mut binder = ExprBinder::new(&trees, &elab.design, top, "", &[], &mut arena);

    // Build expected 128-bit packed constants `{w3, w2, w1, w0}` (each 32-bit MSB-first).
    let pack4x32 = |w3: u128, w2: u128, w1: u128, w0: u128| -> u128 { (w3 << 96) | (w2 << 64) | (w1 << 32) | w0 };

    for (name, expected_u) in [
        ("B_INT4", pack4x32(2, 2, 2, 2)),
        ("B_SAME", pack4x32(1, 2, 1, 2)),
        ("UCUBE", 0x3333u128),
        ("B_CAST_PAT", 0xA5A5u128),
        ("B_CAST_VAL", 0xA5A5u128),
        ("B_CAST_PAREN", 0xA5A5u128),
        ("B2_MISM", 0x5555u128),
        ("B1_ALIAS", 0xA5A5u128),
        ("INT_FROM_E", pack4x32(2, 2, 2, 2)),
        ("MAT_DESC", 0xAA55_AA55u128),
        ("U8_MAT", 0x0202_0202u128),
        ("TS2_X", 0x00u128),
        ("ROW2_X", 0x0000u128),
        ("INT_MATCH", pack4x32(1, 2, 1, 2)),
    ] {
        let sid = elab.design.symbol_by_path(&format!("pat_parity.{name}")).unwrap();
        let sym = elab.design.symbol(sid);
        let elab_cv = sym.cval.as_ref().unwrap_or_else(|| panic!("missing elab cval for {name}"));
        assert!(elab_cv.known(), "elab cval for {name} should be known: {elab_cv:?}");
        let mask = if elab_cv.w >= 128 { u128::MAX } else { (1u128 << elab_cv.w) - 1 };
        let got_elab = (elab_cv.i() as u128) & mask;
        assert_eq!(got_elab, expected_u, "sv-semantic elab cval mismatch for {name}");

        let eid = binder
            .bind_assigned(0, sym.init_node.unwrap().1, &sym.ty)
            .unwrap_or_else(|| panic!("failed to bind {name}: {:?}", binder.diags));
        assert!(binder.diags.is_empty(), "unexpected diags for {name}: {:?}", binder.diags);
        let expr_cv = binder.arena.get(eid).cval.as_ref().unwrap_or_else(|| panic!("missing expr cval for {name}"));
        let got_expr = (expr_cv.i() as u128) & mask;
        assert_eq!(got_expr, expected_u, "sv-expr cval mismatch for {name}");
        assert_eq!(got_elab, got_expr, "sv-semantic vs sv-expr parity mismatch for {name}");
    }
}

#[test]
fn untyped_assign_patterns_in_chained_ternaries_comparisons_casts_and_inside() {
    let src = r#"
module pat_expr_ctx (
    input  logic       c1, c2,
    input  logic [7:0] a,
    output logic [7:0] o_chain_l,
    output logic [7:0] o_chain_r,
    output logic       o_eq_l,
    output logic       o_neq_r,
    output logic       o_ceq,
    output logic [7:0] o_wcast,
    output logic [7:0] o_wcast_paren,
    output logic signed [7:0] o_scast,
    output logic       o_ueq
);
    typedef struct { logic [3:0] hi; logic [3:0] lo; } u_pair_t;
    u_pair_t up;
    assign up = '{hi: a[7:4], lo: a[3:0]};

    assign o_chain_l     = c1 ? (c2 ? a : '{default: 1'b0}) : '{default: 1'b0};
    assign o_chain_r     = c1 ? '{default: 1'b0} : (c2 ? a : '{default: 1'b0});
    assign o_eq_l        = (c1 ? a : '{default: 1'b0}) == '{default: 1'b0};
    assign o_neq_r       = '{default: 1'b0} != (c1 ? a : '{default: 1'b0});
    assign o_ceq         = (c1 ? a : '{default: 1'b0}) === '{default: 1'b0};
    assign o_wcast       = 8'(c1 ? '{default: 1'b0} : '{default: 1'b1});
    assign o_wcast_paren = 8'(('{default: 1'b1}));
    assign o_scast       = signed'('{default: 1'b1});
    assign o_ueq         = (c1 ? up : '{default: 1'b0}) == '{default: 1'b0};
endmodule
"#;
    let tree = parse_source(src, "pat_expr_ctx.sv", Options::default());
    assert!(tree.errors.is_empty(), "parse errors: {:?}", tree.errors);
    let trees = [tree];
    let elab = elaborate_with_params(&trees, &[], &[]);
    assert!(elab.diags.is_empty(), "elab diags: {:?}", elab.diags);
    let top = elab.design.tops[0];

    let mut arena = ExprArena::new();
    let mut binder = ExprBinder::new(&trees, &elab.design, top, "", &[], &mut arena);
    let mut bound_count = 0usize;
    for item in &elab.design.instance(top).items {
        if item.kind == sv_semantic::ElabItemKind::ContinuousAssign {
            let t = &trees[item.tree];
            let be = t.child(item.node, SyntaxKind::BinaryExpr).expect("BinaryExpr in ContinuousAssign");
            let kids: Vec<_> = t.children(be).filter(|&c| t.kind(c) != SyntaxKind::Attribute).collect();
            let lhs_sid = elab.design.symbol_by_path(&format!("pat_expr_ctx.{}", t.bare_text(kids[0]).trim())).unwrap();
            let lhs_ty = elab.design.symbol(lhs_sid).ty.clone();
            let eid = binder
                .bind_assigned(item.tree, kids[1], &lhs_ty)
                .unwrap_or_else(|| panic!("failed to bind assign `{}`: {:?}", t.bare_text(item.node), binder.diags));
            assert!(binder.diags.is_empty(), "unexpected diags for `{}`: {:?}", t.bare_text(item.node), binder.diags);
            let _ = eid;
            bound_count += 1;
        }
    }
    assert_eq!(bound_count, 10, "expected all 10 continuous assigns to bind cleanly");

    // Negative check: untyped assignment patterns on BOTH sides of `==` with no target type must still error.
    let bad_src = "module bad_pat(output logic y); assign y = '{default: 1'b0} == '{default: 1'b1}; endmodule\n";
    let bad_tree = parse_source(bad_src, "bad_pat.sv", Options::default());
    let bad_trees = [bad_tree];
    let bad_elab = elaborate_with_params(&bad_trees, &[], &[]);
    let bad_top = bad_elab.design.tops[0];
    let mut bad_arena = ExprArena::new();
    let mut bad_binder = ExprBinder::new(&bad_trees, &bad_elab.design, bad_top, "", &[], &mut bad_arena);
    let item = bad_elab
        .design
        .instance(bad_top)
        .items
        .iter()
        .find(|i| i.kind == sv_semantic::ElabItemKind::ContinuousAssign)
        .unwrap();
    let rhs = rhs_of_assign(&bad_trees[item.tree], item.node);
    let res = bad_binder.bind_self(item.tree, rhs);
    assert!(res.is_none() && !bad_binder.diags.is_empty(), "both-untyped comparison must fail closed");
}

#[test]
fn shift_bind_with_context_narrower_than_lhs_does_not_truncate_before_shift() {
    let src = r#"
module sh_ctx (
    input  logic        [7:0] a,
    input  logic signed [7:0] sa,
    output logic        [3:0] o_const_lshr,
    output logic        [3:0] o_dyn_lshr,
    output logic signed [3:0] o_const_ashr,
    output logic signed [3:0] o_dyn_ashr
);
    assign o_const_lshr = 8'hF0 >> 4;
    assign o_dyn_lshr   = a >> 4;
    assign o_const_ashr = 8'sb1111_0000 >>> 4;
    assign o_dyn_ashr   = sa >>> 4;
endmodule
"#;
    let tree = parse_source(src, "sh_ctx.sv", Options::default());
    assert!(tree.errors.is_empty(), "parse errors: {:?}", tree.errors);
    let trees = [tree];
    let elab = elaborate_with_params(&trees, &[], &[]);
    assert!(elab.diags.is_empty(), "elab diags: {:?}", elab.diags);
    let top = elab.design.tops[0];

    let mut arena = ExprArena::new();
    let mut binder = ExprBinder::new(&trees, &elab.design, top, "", &[], &mut arena);
    let assigns: Vec<_> = elab
        .design
        .instance(top)
        .items
        .iter()
        .filter(|i| i.kind == sv_semantic::ElabItemKind::ContinuousAssign)
        .collect();
    assert_eq!(assigns.len(), 4);

    // 1. Constant `8'hF0 >> 4` bound with narrower context `width = 4` must fold to `4'hF`, not `4'h0`.
    let r0 = rhs_of_assign(&trees[assigns[0].tree], assigns[0].node);
    let e0 = binder.bind_with_context(assigns[0].tree, r0, 4, false).expect("const lshr");
    assert_eq!(binder.arena.get(e0).cval.as_ref().map(|c| c.i()), Some(0xF));

    // 2. Dynamic `a >> 4` bound with narrower context `width = 4` must keep 8-bit LHS in `BinaryOp::LShr`.
    let r1 = rhs_of_assign(&trees[assigns[1].tree], assigns[1].node);
    let e1 = binder.bind_with_context(assigns[1].tree, r1, 4, false).expect("dyn lshr");
    assert_eq!(binder.arena.get(e1).ty.bit_width(), Some(4));
    let inner1 = match binder.arena.get(e1).kind {
        sv_semantic::ExprKind::Resize { arg, .. } => arg,
        _ => e1,
    };
    match binder.arena.get(inner1).kind {
        sv_semantic::ExprKind::Binary { op: sv_semantic::BinaryOp::LShr, lhs, .. } => {
            assert_eq!(binder.arena.get(lhs).ty.bit_width(), Some(8), "LHS must not truncate to 4 bits before >> 4");
        }
        ref other => panic!("expected LShr inside Resize, got {other:?}"),
    }

    // 3. Signed constant `8'sb1111_0000 >>> 4` with `(width = 4, signed = true)` must fold to `-1` (`4'sb1111`).
    let r2 = rhs_of_assign(&trees[assigns[2].tree], assigns[2].node);
    let e2 = binder.bind_with_context(assigns[2].tree, r2, 4, true).expect("const ashr");
    assert_eq!(binder.arena.get(e2).cval.as_ref().map(|c| c.i()), Some(-1));

    // 4. Signed dynamic `sa >>> 4` with `(width = 4, signed = true)` must keep 8-bit signed LHS in `BinaryOp::AShr`.
    let r3 = rhs_of_assign(&trees[assigns[3].tree], assigns[3].node);
    let e3 = binder.bind_with_context(assigns[3].tree, r3, 4, true).expect("dyn ashr");
    let inner3 = match binder.arena.get(e3).kind {
        sv_semantic::ExprKind::Resize { arg, .. } => arg,
        _ => e3,
    };
    match binder.arena.get(inner3).kind {
        sv_semantic::ExprKind::Binary { op: sv_semantic::BinaryOp::AShr, lhs, .. } => {
            assert_eq!(binder.arena.get(lhs).ty.bit_width(), Some(8), "signed LHS must stay 8 bits before >>> 4");
        }
        ref other => panic!("expected AShr inside Resize, got {other:?}"),
    }
    assert!(binder.diags.is_empty(), "unexpected binder diags: {:?}", binder.diags);
}
