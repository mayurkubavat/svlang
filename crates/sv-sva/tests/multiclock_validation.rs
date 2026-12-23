//! Adversarial regression tests for multi-clock validation (MC-6),
//! leading-clock lifting (MC-4 frontend), and property `case` equality (SVL-M4).

use sv_expr::{BinaryOp, ExprArena, ExprDiag, ExprKind};
use sv_ir::elab_ir::{
    ElabItem, ElabItemKind, ElaboratedDesign, Instance, InstanceId, PortDir, Symbol, SymbolId, SymbolKind,
};
use sv_ir::{Loc, RtlType};
use sv_sva::{BoundProperty, PropExpr, SeqExpr, SvaBinder, SvaEdge};
use sv_syntax::{NodeId, Options, SyntaxKind, Tree};

fn collect_items(t: &Tree, node: NodeId, out: &mut Vec<ElabItem>) {
    let kind = match t.kind(node) {
        SyntaxKind::ConcurrentAssert => Some(ElabItemKind::ConcurrentAssert),
        SyntaxKind::SequenceDecl => Some(ElabItemKind::SequenceDecl),
        SyntaxKind::PropertyDecl => Some(ElabItemKind::PropertyDecl),
        SyntaxKind::ProceduralBlock => Some(ElabItemKind::ProceduralBlock),
        _ => None,
    };
    if let Some(k) = kind {
        out.push(ElabItem {
            kind: k,
            tree: 0,
            node,
            scope_prefix: String::new(),
            gen_consts: Vec::new(),
            loc: Loc::default(),
        });
        return;
    }
    for c in t.children(node) {
        collect_items(t, c, out);
    }
}

fn bind_props(src: &str, signals: &[(&str, u32, bool)]) -> (Vec<BoundProperty>, Vec<ExprDiag>, ExprArena) {
    let tree = sv_syntax::parse_source(src, "mc.sv", Options::default());
    assert!(tree.errors.is_empty(), "syntax errors: {:?}", tree.errors);

    let mut design = ElaboratedDesign::default();
    design.files.push(String::new());
    design.files.push("mc.sv".to_string());

    let inst_id = InstanceId(0);
    let mut items = Vec::new();
    collect_items(&tree, tree.root, &mut items);

    let mut inst = Instance {
        id: inst_id,
        parent: None,
        name: "top".to_string(),
        rel_path: "top".to_string(),
        path: "top".to_string(),
        definition: "top".to_string(),
        library: "work".to_string(),
        is_cell: false,
        is_interface: false,
        is_checker: false,
        is_bound: false,
        is_blackbox_stub: false,
        checker_events: Vec::new(),
        checker_untyped: Vec::new(),
        def_node: (0, tree.root),
        timescale: None,
        params: Vec::new(),
        type_params: Vec::new(),
        typedefs: Vec::new(),
        typedef_bounds: Vec::new(),
        array_meta: None,
        imports: Vec::new(),
        ports: Vec::new(),
        port_conns: Vec::new(),
        symbols: Vec::new(),
        enum_consts: Vec::new(),
        modports: Vec::new(),
        items,
        subroutines: Vec::new(),
        children: Vec::new(),
        net_strengths: Default::default(),
        charge_strengths: Default::default(),
        gate_insts: Vec::new(),
        net_aliases: Vec::new(),
        specify_blocks: Vec::new(),
        loc: Loc::default(),
        sym_by_rel: Default::default(),
    };

    for (idx, &(name, width, four_state)) in signals.iter().enumerate() {
        let sid = SymbolId(idx as u32);
        let full_path = format!("top.{name}");
        design.symbols.push(Symbol {
            id: sid,
            instance: inst_id,
            name: name.to_string(),
            rel_path: name.to_string(),
            full_path: full_path.clone(),
            kind: SymbolKind::Port { dir: PortDir::Input, is_net: false },
            ty: RtlType::Integral { width, signed: false, four_state },
            packed_bounds: if width > 1 { Some((i128::from(width - 1), 0)) } else { None },
            decl_node: (0, tree.root),
            init_node: None,
            init_scope_prefix: String::new(),
            cval: None,
            loc: Loc::default(),
        });
        inst.ports.push(sid);
        inst.symbols.push(sid);
        inst.sym_by_rel.insert(name.to_string(), sid);
        design.sym_by_path.insert(full_path, sid);
    }

    design.inst_by_path.insert("top".to_string(), inst_id);
    design.instances.push(inst);
    design.tops.push(inst_id);

    let trees = [tree];
    let mut arena = ExprArena::new();
    let mut binder = SvaBinder::new(&trees, &design, &mut arena);
    let props = binder.bind_instance_properties(inst_id);
    let diags = binder.diags;
    (props, diags, arena)
}

const DEFAULT_SIGS: &[(&str, u32, bool)] = &[
    ("clk1", 1, true),
    ("clk2", 1, true),
    ("en1", 1, true),
    ("en2", 1, true),
    ("req", 1, true),
    ("gnt", 1, true),
    ("a", 1, true),
    ("b", 1, true),
    ("c", 1, true),
    ("sel", 2, true),
];

fn wrap_module(body: &str) -> String {
    format!(
        "module top(\n\
           input logic clk1, input logic clk2, input logic en1, input logic en2,\n\
           input logic req, input logic gnt, input logic a, input logic b, input logic c,\n\
           input logic [1:0] sel\n\
         );\n{body}\nendmodule\n"
    )
}

#[test]
fn mc6_clocks_differ_compares_iff_guards_structurally() {
    // Distinct `iff` guards across `##0` and `##2` must be rejected (IEEE §16.13.1).
    for bad in [
        "assert property (@(posedge clk1 iff en1) a ##0 @(posedge clk1 iff en2) b);",
        "assert property (@(posedge clk1 iff en1) a ##0 @(posedge clk1) b);",
        "assert property (@(posedge clk1 iff en1) a ##2 @(posedge clk1 iff en2) b);",
        "assert property (@(posedge clk1 iff (en1 && en2)) a ##0 @(posedge clk1 iff (en1 || en2)) b);",
    ] {
        let src = wrap_module(bad);
        let (props, diags, _) = bind_props(&src, DEFAULT_SIGS);
        assert!(props.is_empty(), "expected multiclock rejection for `{bad}`");
        assert!(
            diags.iter().any(|d| d.message.contains("multi-clock")),
            "expected multi-clock diagnostic for `{bad}`, got {diags:?}"
        );
    }

    // Identical `iff` guards (including compound expressions) across `##0`, and distinct `iff`
    // guards across `##1`, must be accepted.
    for good in [
        "assert property (@(posedge clk1 iff en1) a ##0 @(posedge clk1 iff en1) b);",
        "assert property (@(posedge clk1 iff (en1 && en2)) a ##0 @(posedge clk1 iff (en1 && en2)) b);",
        "assert property (@(posedge clk1 iff en1) a ##1 @(posedge clk1 iff en2) b);",
    ] {
        let src = wrap_module(good);
        let (props, diags, _) = bind_props(&src, DEFAULT_SIGS);
        assert!(diags.is_empty(), "unexpected diags for `{good}`: {diags:?}");
        assert_eq!(props.len(), 1, "expected 1 bound property for `{good}`");
    }
}

#[test]
fn mc6_trailing_clock_propagates_across_linear_and_implication_operators() {
    // `lhs` starts on `clk1` and ends on `clk2`; trailing clock `clk2` propagates to `rhs`,
    // so `c ##0 @(posedge clk1) a` has `clk2 ##0 clk1` and MUST fail.
    for bad in [
        "assert property ((@(posedge clk1) a ##1 @(posedge clk2) b) ##0 @(posedge clk1) c);",
        "assert property ((@(posedge clk1) a ##1 @(posedge clk2) b) |-> c ##0 @(posedge clk1) a);",
        "assert property ((@(posedge clk1) a ##1 @(posedge clk2) b) |=> c ##0 @(posedge clk1) a);",
        "assert property ((@(posedge clk1) a ##1 @(posedge clk2) b) #-# c ##0 @(posedge clk1) a);",
        "assert property ((@(posedge clk1) a ##1 @(posedge clk2) b) #=# c ##0 @(posedge clk1) a);",
    ] {
        let src = wrap_module(bad);
        let (props, diags, _) = bind_props(&src, DEFAULT_SIGS);
        assert!(props.is_empty(), "expected trailing-clock ##0 rejection for `{bad}`");
        assert!(diags.iter().any(|d| d.message.contains("##0")), "expected ##0 diagnostic for `{bad}`, got {diags:?}");
    }

    // Matching trailing clock `clk2` on `rhs` succeeds.
    for good in [
        "assert property ((@(posedge clk1) a ##1 @(posedge clk2) b) ##0 @(posedge clk2) c);",
        "assert property ((@(posedge clk1) a ##1 @(posedge clk2) b) |-> c ##0 @(posedge clk2) a);",
        "assert property ((@(posedge clk1) a ##1 @(posedge clk2) b) |=> c ##0 @(posedge clk2) a);",
        "assert property ((@(posedge clk1) a ##1 @(posedge clk2) b) #-# c ##0 @(posedge clk2) a);",
        "assert property ((@(posedge clk1) a ##1 @(posedge clk2) b) #=# c ##0 @(posedge clk2) a);",
    ] {
        let src = wrap_module(good);
        let (props, diags, _) = bind_props(&src, DEFAULT_SIGS);
        assert!(diags.is_empty(), "unexpected diags for `{good}`: {diags:?}");
        assert_eq!(props.len(), 1);
    }
}

#[test]
fn mc6_leading_clock_rules_enforce_ieee_16_16_1() {
    // Temporal operators without an active leading clock must be rejected.
    for bad in [
        "assert property (always (@(posedge clk1) a));",
        "assert property (s_eventually (@(posedge clk1) gnt));",
        "assert property (nexttime (@(posedge clk1) a));",
        "assert property ((@(posedge clk1) a) until (@(posedge clk2) b));",
        "assert property (req |-> (@(posedge clk2) gnt));",
        "assert property (req |=> (@(posedge clk2) gnt));",
        "assert property (req #-# (@(posedge clk2) gnt));",
        "assert property (req #=# (@(posedge clk2) gnt));",
    ] {
        let src = wrap_module(bad);
        let (props, diags, _) = bind_props(&src, DEFAULT_SIGS);
        assert!(props.is_empty(), "expected missing leading-clock rejection for `{bad}`");
        assert!(
            diags.iter().any(|d| d.message.contains("leading clock")),
            "expected leading-clock diagnostic for `{bad}`, got {diags:?}"
        );
    }

    // Valid multiclock temporal forms must succeed.
    for good in [
        "assert property (@(posedge clk1) req |-> @(posedge clk2) s_eventually gnt);",
        "assert property ((@(posedge clk1) req) |-> (@(posedge clk2) s_eventually gnt));",
        "assert property (@(posedge clk1) req |-> s_eventually (@(posedge clk2) gnt));",
        "assert property ((@(posedge clk1) req) |-> s_eventually (@(posedge clk2) gnt));",
        "assert property (@(posedge clk1) always (@(posedge clk2) a));",
        "assert property (@(posedge clk1) nexttime (@(posedge clk2) a));",
        "assert property (@(posedge clk1) req |-> ((@(posedge clk2) a) until (@(posedge clk2) b)));",
    ] {
        let src = wrap_module(good);
        let (props, diags, _) = bind_props(&src, DEFAULT_SIGS);
        assert!(diags.is_empty(), "unexpected diags for `{good}`: {diags:?}");
        assert_eq!(props.len(), 1, "expected 1 bound property for `{good}`");
    }
}

#[test]
fn mc4_lifts_leading_clock_from_clocked_antecedent_and_preserves_rhs_clock() {
    let cases = [
        "a_ov:  assert property ((@(posedge clk1) req) |-> (@(posedge clk2) gnt));",
        "a_nov: assert property ((@(posedge clk1) req) |=> (@(posedge clk2) gnt));",
        "a_fbo: assert property ((@(posedge clk1) req) #-# (@(posedge clk2) gnt));",
        "a_fbn: assert property ((@(posedge clk1) req) #=# (@(posedge clk2) gnt));",
        "a_ev:  assert property ((@(posedge clk1) req) |-> (@(posedge clk2) s_eventually gnt));",
    ];
    let src = wrap_module(&cases.join("\n"));
    let (props, diags, arena) = bind_props(&src, DEFAULT_SIGS);
    assert!(diags.is_empty(), "unexpected diags: {diags:?}");
    assert_eq!(props.len(), 5);

    let clk1_sym = SymbolId(0);
    let clk2_sym = SymbolId(1);

    for prop in &props {
        let clk = prop.clock.as_ref().expect("leading clock must be lifted into BoundProperty::clock");
        assert_eq!(clk.edge, SvaEdge::Posedge);
        assert_eq!(arena.get(clk.signal).kind, ExprKind::Symbol(clk1_sym));

        let (lhs, rhs) = match &prop.expr {
            PropExpr::OverlappedImplication { lhs, rhs }
            | PropExpr::NonOverlappedImplication { lhs, rhs }
            | PropExpr::FollowedBy { lhs, rhs, .. } => (lhs, rhs.as_ref()),
            other => panic!("unexpected expr for {:?}: {other:?}", prop.label),
        };
        assert!(
            matches!(lhs, SeqExpr::Bool(_)),
            "lifted lhs should unwrap outer Clocked for {:?}, got {lhs:?}",
            prop.label
        );
        let rhs_clk = match rhs {
            PropExpr::Clocked { clock, .. } => clock,
            PropExpr::Seq(SeqExpr::Clocked { clock, .. }) => clock,
            other => panic!("rhs must preserve inner Clocked for {:?}, got {other:?}", prop.label),
        };
        assert_eq!(rhs_clk.edge, SvaEdge::Posedge);
        assert_eq!(arena.get(rhs_clk.signal).kind, ExprKind::Symbol(clk2_sym));
    }
}

#[test]
fn svl_m4_property_case_emits_two_state_case_eq() {
    let src = wrap_module(
        "p_case: assert property (@(posedge clk1)\n\
           case (sel)\n\
             2'b0x: a;\n\
             2'b10, 2'b11: b;\n\
             default: c;\n\
           endcase);",
    );
    let (props, diags, arena) = bind_props(&src, DEFAULT_SIGS);
    assert!(diags.is_empty(), "unexpected diags: {diags:?}");
    assert_eq!(props.len(), 1);

    let PropExpr::IfElse { cond: cond1, else_prop: Some(branch2), .. } = &props[0].expr else {
        panic!("expected nested IfElse for property case, got {:?}", props[0].expr);
    };
    let e1 = arena.get(*cond1);
    assert!(
        matches!(e1.kind, ExprKind::Binary { op: BinaryOp::CaseEq, .. }),
        "first case arm must use BinaryOp::CaseEq, got {:?}",
        e1.kind
    );
    assert_eq!(
        e1.ty,
        RtlType::Integral { width: 1, signed: false, four_state: false },
        "CaseEq result must be 1-bit 2-state"
    );

    let PropExpr::IfElse { cond: cond2, .. } = branch2.as_ref() else {
        panic!("expected second IfElse arm, got {branch2:?}");
    };
    let e2 = arena.get(*cond2);
    let ExprKind::Binary { op: BinaryOp::LogOr, lhs, rhs } = e2.kind else {
        panic!("expected LogOr for multi-pattern case arm, got {:?}", e2.kind);
    };
    assert_eq!(e2.ty, RtlType::Integral { width: 1, signed: false, four_state: false });
    for part in [lhs, rhs] {
        let ep = arena.get(part);
        assert!(matches!(ep.kind, ExprKind::Binary { op: BinaryOp::CaseEq, .. }));
        assert_eq!(ep.ty, RtlType::Integral { width: 1, signed: false, four_state: false });
    }
}
