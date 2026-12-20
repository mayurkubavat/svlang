//! Scopes and name checks (builder phase N1). The scope dump is checked
//! against Slang's on sv-tests and the repo by tools/gates/sym_gate.py; these
//! cases pin the shapes that decide it.

use sv_semantic::{names, scopes};

fn trees(src: &str) -> Vec<sv_syntax::Tree> {
    vec![sv_syntax::parse_source(src, "t.sv", sv_syntax::Options::default())]
}

fn dump(src: &str) -> Vec<String> {
    scopes::build(&trees(src)).dump()
}

fn errors(src: &str) -> Vec<String> {
    let t = trees(src);
    names::check(&t, &scopes::build(&t)).into_iter().map(|d| d.message).collect()
}

#[test]
fn ansi_ports_name_a_net_or_variable() {
    let d = dump("module m (input int a, output int b, output [1:0] c, input var logic e, intf.mp p);\nendmodule\ninterface intf; modport mp(); endinterface\n");
    for l in ["m net a", "m variable b", "m net c", "m variable e", "m port p", "m port a"] {
        assert!(d.contains(&l.to_string()), "{l} in {d:?}");
    }
    assert!(!d.iter().any(|l| l.starts_with("m net p") || l.starts_with("m variable p")));
}

#[test]
fn non_ansi_ports_take_their_declarations() {
    let d =
        dump("module n (a, b, .d(x), {e1, e2});\n input int a; output b; reg b; input x; input e1, e2;\nendmodule\n");
    for l in ["n port a", "n port b", "n port d", "n variable a", "n variable b", "n net x", "n net e1"] {
        assert!(d.contains(&l.to_string()), "{l} in {d:?}");
    }
    assert_eq!(d.iter().filter(|l| l.starts_with("n port")).count(), 3);
}

#[test]
fn classes_subroutines_and_enums() {
    let d = dump("package p;\n class c #(type T = int, N = 2);\n  typedef enum {A, B[2]} e_t;\n  rand T r; covergroup cg; endgroup\n  extern function void f();\n  task t(int x); int y; endtask\n endclass\n function void c::f(); endfunction\nendpackage\n");
    for l in [
        "$root package p",
        "p class c",
        "p.c type_parameter T",
        "p.c type_parameter N",
        "p.c enum_value A",
        "p.c enum_value B0",
        "p.c enum_value B1",
        "p.c variable cg",
        "p.c function f",
        "p.c.t argument x",
        "p.c.t variable y",
    ] {
        assert!(d.contains(&l.to_string()), "{l} in {d:?}");
    }
    // The out-of-block body is the prototype's, not the package's.
    assert!(!d.contains(&"p function c::f".to_string()));
}

#[test]
fn bind_adds_instances_to_its_target() {
    let d = dump("module t; endmodule\nmodule chk; endmodule\nbind t chk u_chk();\n");
    assert!(d.contains(&"t instance u_chk".to_string()), "{d:?}");
}

#[test]
fn name_checks() {
    assert_eq!(errors("module m; reg v; wire v; endmodule\n"), ["redefinition of 'v'"]);
    assert!(errors("module m(a); input a; wire a; endmodule\n").is_empty());
    assert_eq!(errors("typedef missing_t;\n"), ["forward typedef 'missing_t' is never defined"]);
    assert_eq!(errors("typedef other_t my_t;\n"), ["unknown type 'other_t'"]);
    assert!(errors("typedef class c; typedef c c_alias; class c; endclass\n").is_empty());
    assert_eq!(errors("class a; extern constraint k; endclass\n"), ["extern constraint 'k' has no body"]);
    assert!(errors("class a; extern constraint k; endclass\nconstraint a::k { }\n").is_empty());
    assert_eq!(
        errors("class a; function void randomize(); endfunction endclass\n"),
        ["'randomize' is a built-in method and cannot be overridden"]
    );
    assert_eq!(errors("class a; pure virtual task t; endclass\n").len(), 1);
    assert!(errors("virtual class a; pure virtual task t; endclass\n").is_empty());
    assert_eq!(
        errors("module m; virtual class b; endclass\n b o; initial o = new; endmodule\n"),
        ["cannot instantiate 'b': it is an abstract or interface class"]
    );
    assert!(errors(
        "module m; virtual class b; endclass\n class c extends b; endclass\n c o; initial o = new; endmodule\n"
    )
    .is_empty());
    assert_eq!(
        errors("module m; initial randsequence(main) main: first secnd; first: {}; endsequence endmodule\n"),
        ["unknown production 'secnd'"]
    );
}

fn types(src: &str) -> Vec<String> {
    let t = trees(src);
    let s = scopes::build(&t);
    let ty = sv_semantic::symbol_types(&t, &s);
    s.dump_with(Some(&ty)).into_iter().filter(|l| l.contains(" : ")).collect()
}

#[test]
fn types_as_slang_prints_them() {
    let d = types(
        "package q; typedef int t; endpackage\nmodule m import q::*; #(parameter W = 8, type T = bit) (input [3:0] a, output int b);\n typedef enum {A, B} e_t;\n localparam S = \"ab\";\n t x; e_t e; T y; nettype logic [7:0] n_t; n_t n;\nendmodule\n",
    );
    for l in [
        "m parameter W : logic signed[31:0]",
        "m net a : logic[3:0]",
        "m variable b : int",
        "m typedef e_t : enum{A=32'sd0,B=32'sd1}m.e_t",
        "m parameter S : logic[15:0]",
        "m variable x : q::t",
        "m variable e : m.e_t",
        "m variable y : m.T",
        "m net n : logic[7:0]",
    ] {
        assert!(d.contains(&l.to_string()), "{l} in {d:?}");
    }
}

#[test]
fn packed_dimensions_after_an_alias() {
    // slang prints the alias, then the dimensions written after it.
    let d = types(
        "module m #(parameter N = 2, type T = logic) (input T [N-1:0] a);\n typedef struct packed {logic v;} s_t;\n s_t [3:0] q;\nendmodule\n",
    );
    let v = types(
        "module m #(type V = logic [3:0], type E = bit signed [2:0]) (input V [1:0] b, input E [1:0] e);\n typedef logic [3:0] v_t; typedef logic b_t; typedef int i_t;\n v_t [1:0] z; b_t [1:0] w; i_t [1:0] ii; v_t zz;\nendmodule\n",
    );
    // A packed vector alias merges with the dimensions after it.
    for l in [
        "m net b : logic[1:0][3:0]",
        "m net e : bit signed[1:0][2:0]",
        "m variable z : logic[1:0][3:0]",
        "m variable w : m.b_t[1:0]",
        "m variable ii : m.i_t[1:0]",
        "m variable zz : m.v_t",
    ] {
        assert!(v.contains(&l.to_string()), "{l} in {v:?}");
    }
    for l in ["m net a : m.T[1:0]", "m variable q : m.s_t[3:0]"] {
        assert!(d.contains(&l.to_string()), "{l} in {d:?}");
    }
}

#[test]
fn dimensions_slang_rejects_make_an_error_type() {
    let d = types(
        "module m #(parameter N = 0, parameter W = 0, parameter K = 2) ();\n logic a [N]; logic [8/W-1:0] b; logic c [K]; logic [N-1:0] d;\nendmodule\n",
    );
    for l in
        ["m variable a : <error>", "m variable b : <error>", "m variable c : logic$[0:1]", "m variable d : logic[-1:0]"]
    {
        assert!(d.contains(&l.to_string()), "{l} in {d:?}");
    }
}

#[test]
fn values_as_slang_prints_them() {
    let t = trees(
        "package glb; localparam int arr[3] = '{1, 2, 3}; endpackage\nfunction int clog(int n); int r = 0; for (int i = 1; i < n; i = i * 2) r++; return r; endfunction\nmodule m;\n parameter int A = clog(17);\n parameter logic [7:0] B = {2{4'ha}};\n parameter int C = glb::arr[1] + 1;\n parameter int X = 32'hzz;\n parameter int F = '1;\n parameter logic [31:0] P [1:0] = '{5, 6};\n enum integer {a = 0, b = {32{1'bx}}, c = 1} e;\nendmodule\n",
    );
    let s = scopes::build(&t);
    let (ty, val) = sv_semantic::symbol_info(&t, &s);
    let d = s.dump_full(Some(&ty), Some(&val));
    for l in [
        "m parameter A : int = 5",
        "m parameter B : logic[7:0] = 8'd170",
        "m parameter C : int = 3",
        "m parameter X : int = 0",
        "m parameter F : int = -1",
        "m parameter P : logic[31:0]$[1:0] = [32'd5,32'd6]",
        "m enum_value b = 32'sdx",
    ] {
        assert!(d.contains(&l.to_string()), "{l} in {d:?}");
    }
}

fn type_errors(src: &str) -> Vec<String> {
    let t = trees(src);
    sv_semantic::checks::check(&t, &scopes::build(&t)).into_iter().map(|d| d.message).collect()
}

#[test]
fn type_checks() {
    let bad = [
        "module m; real a; wire b; assign b = a[2]; endmodule\n",
        "module m; real a; always @(posedge a) ; endmodule\n",
        "module m; struct packed { bit [3:0] lo = 1; } p; endmodule\n",
        "module m; wire w; initial w = 1; endmodule\n",
        "module m; int a, b; initial a = b = 5; endmodule\n",
        "module m; function void f(); return 1; endfunction endmodule\n",
        "module m; function int f(); fork join_any return 1; endfunction endmodule\n",
        "module m; task t; fork return; join_none endtask endmodule\n",
        "module m; enum bit [1:0] {a = 0, b = 2'bxx} v; endmodule\n",
        "module m; enum logic [2:0] {a = 4'h2} v; endmodule\n",
        "module m; typedef enum {a, b} e; initial begin e v; v = 1; end endmodule\n",
        "module m; typedef enum {a, b} e; initial begin e v; v += 1; end endmodule\n",
        "module m; specparam d = 5; parameter p = d + 1; endmodule\n",
        "class c; randc int b; constraint k { soft b > 4; } endclass\n",
        "virtual class a; pure constraint k; endclass\nclass b extends a; endclass\n",
    ];
    for src in bad {
        assert_eq!(type_errors(src).len(), 1, "{src}: {:?}", type_errors(src));
    }
    let good = [
        "module m; real a[]; real s; initial s = a[0]; endmodule\n",
        "module m; logic w; initial w = 1; wire x; assign x = w; endmodule\n",
        "module m; int a, b; initial a = (b = 5); endmodule\n",
        "module m; function int f(); fork join_none return 1; endfunction endmodule\n",
        "module m; typedef enum {a, b} e; initial begin e v; v = b; end endmodule\n",
        "module m; enum logic [1:0] {a = 2'b0x, b = 2'b11} v; endmodule\n",
        "virtual class a; pure constraint k; endclass\nclass b extends a; constraint k { } endclass\n",
    ];
    for src in good {
        assert!(type_errors(src).is_empty(), "{src}: {:?}", type_errors(src));
    }
}

#[test]
fn vectored_arrays_allow_only_whole_nets() {
    let bad = [
        "module m; wire vectored [7:0] v [0:1]; assign v[0][1] = 1; endmodule",
        "module m; wire vectored [7:0] v [0:1][3:0]; wire [2:0] x = v[1][2][4:2]; endmodule",
        "module m; wire vectored [7:0] v [0:1][3:0]; assign v[0][1][2] = 1; endmodule",
        "module m; wire vectored [7:0] a[2], v; assign v[1] = 1; endmodule",
    ];
    for src in bad {
        let got = type_errors(src);
        assert_eq!(got.len(), 1, "{src}: {got:?}");
        assert!(got[0].contains("vectored net 'v'"), "{src}: {got:?}");
    }
    let good = [
        "module m; wire vectored [7:0] v [0:1]; assign v[1] = 8'h01; endmodule",
        "module m; wire vectored [7:0] v [0:1][3:0]; wire [7:0] x = v[1][2]; endmodule",
        "module m; wire vectored [7:0] a, v [0:1]; assign v[1] = a; endmodule",
        "module m; wire vectored [7:0] v [0:1]; wire [255:0] b; wire x = b[v[0]]; endmodule",
        "module m; wire vectored [7:0] v [0:1]; initial begin logic [7:0] v[2]; v[1][0] = 0; end endmodule",
    ];
    for src in good {
        let got = type_errors(src);
        assert!(got.is_empty(), "{src}: {got:?}");
    }
}

#[test]
fn vectored_selects_follow_resolved_net() {
    let bad = [
        "module m; wire vectored [15:0] a; assign a[1] = 1; endmodule",
        "module m; tri1 vectored [7:0] a; wire x = a[2]; endmodule",
        "module m; wire vectored [7:0] b, a; wire [2:0] x = a[3:1]; endmodule",
        "module m; tri vectored [7:0] a; assign a[1 +: 2] = 0; endmodule",
        "module m; wire vectored [7:0] a; function logic f(); return a[0]; endfunction endmodule",
    ];
    for src in bad {
        let got = type_errors(src);
        assert_eq!(got.len(), 1, "{src}: {got:?}");
        assert!(got[0].contains("vectored net 'a'"), "{src}: {got:?}");
    }
    let good = [
        "module m; wire vectored [7:0] a; assign a = 0; wire [7:0] b = a; endmodule",
        "module m; wire scalared [7:0] a; assign a[3:1] = 0; wire b = a[1]; endmodule",
        "module m; wire vectored [7:0] a; endmodule module n; wire [7:0] a; wire b = a[1]; endmodule",
        "module m; wire vectored [7:0] a; initial begin logic [7:0] a; a[0] = 1; end endmodule",
        "module m; wire vectored [7:0] a; function logic f(input logic [7:0] a); return a[0]; endfunction endmodule",
    ];
    for src in good {
        let got = type_errors(src);
        assert!(got.is_empty(), "{src}: {got:?}");
    }
}

#[test]
fn randc_constraints_follow_member_scope() {
    let bad = [
        (
            "class B; randc bit x; endclass class C extends B; constraint c { soft this.x == 1; } endclass",
            "soft constraint",
        ),
        ("class C; randc int x; extern constraint c; endclass constraint C::c { soft x != 2; }", "soft constraint"),
        (
            "class B; randc int x; endclass class C extends B; constraint c { x dist {3 := 1}; } endclass",
            "distribution",
        ),
        (
            "class B; randc int x; endclass class C extends B; rand int y; constraint c { solve x before y; } endclass",
            "solve ... before",
        ),
        (
            "class B; randc int x; endclass class C extends B; rand int x; constraint c { soft super.x > 2; } endclass",
            "soft constraint",
        ),
        (
            "class C; randc int i; rand int a[2]; constraint c { foreach(a[i]) soft a[i] > this.i; } endclass",
            "soft constraint",
        ),
        (
            "class C; randc int i; rand int a[2]; constraint c { foreach(a[i]) soft a[i] > i; soft i != 0; } endclass",
            "soft constraint",
        ),
    ];
    for (src, expected) in bad {
        let got = type_errors(src);
        assert_eq!(got.len(), 1, "{src}: {got:?}");
        assert!(got[0].contains(expected), "{src}: {got:?}");
    }
    let good = [
        "class C; randc int i; rand int a[2]; constraint c { foreach(a[i]) soft a[i] > i; } endclass",
        "class C; randc int i,j; rand int a[2][2]; constraint c { foreach(a[i,j]) soft a[i][j] > i+j; } endclass",
        "class B; randc int x; endclass class C extends B; rand int x; constraint c { soft this.x > 1; } endclass",
        "class D; rand int x; endclass class C; D d; randc int x; constraint c { soft d.x > 0; } endclass",
        "class C; randc int x; endclass class D; rand int x; extern constraint c; endclass constraint D::c { soft x > 0; }",
    ];
    for src in good {
        let got = type_errors(src);
        assert!(got.is_empty(), "{src}: {got:?}");
    }
}
