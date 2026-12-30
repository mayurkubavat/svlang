//! System calls, assignability, constant expressions, declaration before
//! use and top-level interface ports (builder slice N6.2c). Slang's own
//! unit tests are the wider check (tools/gates/slang_unit_gate.py); these cases
//! pin each rule, legal forms included.

fn errors(src: &str) -> Vec<String> {
    let t = sv_syntax::parse_source(src, "t.sv", sv_syntax::Options::default());
    assert!(t.errors.is_empty(), "syntax errors: {:?}", t.errors);
    let t = vec![t];
    let scopes = sv_semantic::scopes::build(&t);
    let mut e: Vec<String> = sv_semantic::calls::check(&t).into_iter().map(|d| d.message).collect();
    e.extend(sv_semantic::checks::check(&t, &scopes).into_iter().map(|d| d.message));
    e.extend(sv_semantic::order::check(&t, &scopes).into_iter().map(|d| d.message));
    e.extend(sv_semantic::elaborate_full(&t, &[]).diags.into_iter().map(|d| d.message));
    e
}

fn assert_has(e: &[String], want: &[&str]) {
    for w in want {
        assert!(e.iter().any(|x| x == w), "missing {w:?} in {e:?}");
    }
}

#[test]
fn legal_code_has_no_errors() {
    let e = errors(
        "interface I; logic x; modport mp(input x); endinterface\n\
         module sub(I.mp p); endmodule\n\
         module m(input logic clk);\n\
         localparam int W = $clog2(16);\n\
         typedef enum {A, B} e_t;\n\
         int seed, i, q[4], k;\n\
         string s;\n\
         logic [W-1:0] v [$bits(q)];\n\
         I bus(); sub u(.p(bus));\n\
         for (genvar g = 0; g < W; g++) assign v[g] = g;\n\
         genvar j;\n\
         for (j = 0; j < 2; j++) begin : b int k; end\n\
         if (W > 2) begin : c end\n\
         $info(\"%d\", W);\n\
         initial begin\n\
           $display; $display(); $finish;\n\
           i = $random(seed); i = $urandom(1); i = $countbits(i, , 1);\n\
           $sformat(s, \"%d\", i); i = $sscanf(s, \"%d\", i); void'($cast(k, i));\n\
           i++; --q[0]; {i, k} = 2; i <= 1;\n\
           if ((i + 1) <= 3) i = $past(i, , , @(posedge clk));\n\
           foreach (q[n]) q[n] = n;\n\
         end\n\
         specify $setup(clk, clk, 1); $width(posedge clk, 1); endspecify\n\
         function [W-1:0] f; input [W-1:0] W; f = W; endfunction\n\
         endmodule\n",
    );
    assert!(e.is_empty(), "{e:?}");
}

#[test]
fn system_call_argument_counts() {
    let e = errors(
        "module m; int a;\n\
         specify $setup(a); $hold(a, a, 1, a, a); $foobar(a); endspecify\n\
         initial begin a = $clog2(); a = $clog2(3, 4); $readmemb(\"x\"); a = $fclose; a = $typename(a, a); end\n\
         endmodule\n",
    );
    assert_has(
        &e,
        &[
            "too few arguments for '$setup'; expected 3 but 1 were provided",
            "too many arguments for '$hold'; expected 4 but 5 were provided",
            "unknown system timing check '$foobar'",
            "too few arguments for '$clog2'; expected 1 but 0 were provided",
            "too many arguments for '$clog2'; expected 1 but 2 were provided",
            "too few arguments for '$readmemb'; expected 2 but 1 were provided",
            "too many arguments for '$typename'; expected 1 but 2 were provided",
        ],
    );
}

#[test]
fn not_assignable() {
    let e = errors(
        "module m; parameter P = 1; int i; string s;\n\
         initial begin ++(1 + 1); (1 + 1) = 2; P = 3; $swrite(1, \"a\"); i = $fgets(1, i);\n\
         i = $dist_uniform(5, 1, 2); i = $sscanf(s, \"%d\", i, 1); end\n\
         endmodule\n",
    );
    assert_eq!(e.iter().filter(|x| *x == "expression is not assignable").count(), 7, "{e:?}");
}

#[test]
fn constant_expressions() {
    let e = errors(
        "module m(input int j = foo); int foo; logic [7:0] w;\n\
         localparam int a = $countbits(foo, 0) + $bits(foo);\n\
         logic [foo:0] x;\n\
         struct { int x = foo; } s;\n\
         if (w) begin end\n\
         endmodule\n",
    );
    let n = e.iter().filter(|x| x.starts_with("reference to non-constant variable")).count();
    assert_eq!(n, 5, "{e:?}");
}

#[test]
fn declared_before_use() {
    let e = errors(
        "module m;\n\
         function int f; return x1; endfunction int x1;\n\
         initial x2 = 1; int x2;\n\
         t1 v; typedef logic t1;\n\
         initial g(); task g; endtask\n\
         typedef enum e2; e2 y; typedef enum {E} e2;\n\
         endmodule\n\
         interface I; logic a; modport mp(input a, b); logic b; endinterface\n\
         module n(a); input [s-1:0] a; parameter s = 2; endmodule\n",
    );
    let got: Vec<&str> = e.iter().map(String::as_str).filter(|x| x.contains("before its declaration")).collect();
    assert_eq!(
        got,
        [
            "identifier 'x1' used before its declaration",
            "identifier 'x2' used before its declaration",
            "identifier 't1' used before its declaration",
            "identifier 'b' used before its declaration",
            "identifier 's' used before its declaration",
        ]
    );
}

#[test]
fn top_level_interface_ports() {
    let e = errors(
        "interface I; modport mp(); endinterface\n\
         module m(I a, I.mp b, interface c, input logic d); endmodule\n\
         module n(x); I x; endmodule\n\
         module used(I a); endmodule\n\
         module top; I i(); used u(i); endmodule\n",
    );
    assert_eq!(
        e,
        [
            "top-level module 'm' has unconnected interface port 'a'",
            "top-level module 'm' has unconnected interface port 'b'",
            "top-level module 'm' has unconnected interface port 'c'",
            "top-level module 'n' has unconnected interface port 'x'",
        ]
    );
}

fn class_errors(src: &str) -> Vec<String> {
    let t = sv_syntax::parse_source(src, "t.sv", sv_syntax::Options::default());
    assert!(t.errors.is_empty(), "syntax errors: {:?}", t.errors);
    sv_semantic::classes::check(&[t]).into_iter().map(|d| d.message).collect()
}

#[test]
fn legal_classes_have_no_errors() {
    let e = class_errors(
        "class A; static int n; int p; static int w = $bits(p);\n\
         static function int get; int p; p = n; return p; endfunction\n\
         virtual function void f(int a, output int b); endfunction\n\
         extern function int g(); endclass\n\
         function int A::g(); return p; endfunction\n\
         class B extends A; function void f(int a, output int b); super.f(a, b); endfunction endclass\n\
         class C #(type T = int, int N); endclass\n\
         module m #(parameter int P) (); parameter int Q = 1; localparam R = 2; endmodule\n",
    );
    assert!(e.is_empty(), "{e:?}");
}

#[test]
fn class_rules() {
    let e = class_errors(
        "class A; int p; static int s = p; function void f; super.f(); endfunction\n\
         virtual function int v(output int x); endfunction virtual task w(int a); endtask\n\
         extern function int g(); endclass\n\
         function real A::g(); endfunction\n\
         function real A::g(); endfunction\n\
         class B extends A; function int v(input int x); endfunction task w; endtask endclass\n\
         module m #(localparam int L) (); localparam x; parameter type T; endmodule\n",
    );
    assert_has(
        &e,
        &[
            "invalid use of non-static class property 'p'",
            "class 'A' does not have a super class",
            "return type 'real' of method 'g' does not match 'int' declared in its prototype",
            "redefinition of 'A::g'",
            "direction of virtual method argument 'x' differs from the direction given in its superclass method",
            "virtual method 'w' has different number of arguments from its superclass method",
            "local parameter is missing an initializer",
            "parameter declaration is missing an initializer",
        ],
    );
}

fn typed_errors(src: &str) -> Vec<String> {
    let t = sv_syntax::parse_source(src, "t.sv", sv_syntax::Options::default());
    assert!(t.errors.is_empty(), "syntax errors: {:?}", t.errors);
    let t = vec![t];
    let scopes = sv_semantic::scopes::build(&t);
    sv_semantic::typed::check(&t, &scopes).into_iter().map(|d| d.message).collect()
}

#[test]
fn typed_members_and_method_arguments() {
    let src = "package p; int x; endpackage\n\
         module m; typedef enum {A, B} e_t; e_t e; int q[$]; int aa[string]; int d[]; string s;\n\
         typedef struct packed { logic foo; logic bar; } st_t; st_t st;\n\
         class C; int x; endclass C c;\n\
         function int f(int a, int b = 1); endfunction\n\
         initial begin\n\
         e = e.next(); e = e.next(2); q.insert(0, 1); void'(aa.num()); void'(s.substr(0, 1));\n\
         st.foo = 1; c.x = 1; void'(c.randomize()); void'(f(1)); void'(f(1, 2)); void'(p::x);\n\
         begin int e; e = 1; end\n\
         e = e.first(1); void'(q.pop_front(1)); q.push_back(); void'(aa.exists()); d.delete(1);\n\
         st.foi = 1; c.y = 1; void'(f()); void'(p::z);\n\
         end endmodule\n";
    let e = typed_errors(src);
    assert_eq!(
        e,
        [
            "too many arguments for 'first'; expected 0 but 1 were provided",
            "too many arguments for 'pop_front'; expected 0 but 1 were provided",
            "too few arguments for 'push_back'; expected 1 but 0 were provided",
            "too few arguments for 'exists'; expected 1 but 0 were provided",
            "too many arguments for 'delete'; expected 0 but 1 were provided",
            "no member named 'foi' in 'struct packed{logic foo;logic bar;}m.s$1'",
            "no member named 'y' in class 'C'",
            "too few arguments for 'f'; expected 1 but 0 were provided",
            "no member named 'z' in package 'p'",
        ]
    );
}

#[test]
fn typed_parameterized_class_specialization_visibility() {
    // Same-specialization access (`Box#(N)`, bare `Box`, `this_type`, `Box#(N)::s`) is legal;
    // cross-specialization access (`Box#(2)` from `Box#(1)` or `Box#(N)`) and external access
    // to `local`/`protected` members must fail (IEEE 1800-2023 §8.18, §8.25).
    let legal = r#"
class Box #(int N = 1);
  typedef Box#(N) this_type;
  local int secret;
  local static int s_secret;
  protected int prot_val;
  function int ok_same(Box#(N) o);
    return o.secret + o.prot_val;
  endfunction
  function int ok_bare(Box o);
    return o.secret + Box::s_secret + Box#(N)::s_secret;
  endfunction
  function int ok_typedef(this_type o);
    return o.secret;
  endfunction
  extern function int ok_oob(Box#(N) o);
endclass
function int Box#(N)::ok_oob(Box#(N) o);
  return o.secret;
endfunction
class Sub1 extends Box#(1);
  function int ok_prot(Box#(1) o);
    return o.prot_val;
  endfunction
endclass
module m;
  Box#(1) b1;
  Box#(2) b2;
  Sub1 s1;
endmodule
"#;
    assert_eq!(typed_errors(legal), Vec::<String>::new(), "valid same-specialization accesses must have no errors");

    // Cross-specialization `local` access: `Box#(1)` reading `Box#(2)`'s `local` member and static `local` member.
    let bad_cross_local = r#"
class Box #(int N = 1);
  local int secret;
  local static int s_secret;
  function int steal(Box#(2) other);
    return other.secret + Box#(2)::s_secret;
  endfunction
endclass
module m;
  Box#(1) b1;
  Box#(2) b2;
  int x;
  initial x = b2.secret + Box#(2)::s_secret;
endmodule
"#;
    assert_eq!(
        typed_errors(bad_cross_local),
        [
            "cannot access non-public member 'secret' of class 'Box'",
            "cannot access non-public member 's_secret' of class 'Box'",
            "cannot access non-public member 'secret' of class 'Box'",
            "cannot access non-public member 's_secret' of class 'Box'",
        ]
    );

    // Subclass of `Box#(1)` cannot access `protected` member of `Box#(2)` or `local` member of `Box#(1)`.
    let bad_sub_spec = r#"
class Box #(int N = 1);
  local int secret;
  protected int prot_val;
endclass
class Sub1 extends Box#(1);
  function int f(Box#(1) b1, Box#(2) b2);
    return b1.secret + b2.prot_val;
  endfunction
endclass
"#;
    assert_eq!(
        typed_errors(bad_sub_spec),
        [
            "cannot access non-public member 'secret' of class 'Box'",
            "cannot access non-public member 'prot_val' of class 'Box'",
        ]
    );
}

#[test]
fn typed_parameterized_class_spec_vis_multilevel_defaults_multiword_and_bare_default() {
    // MUST-FIX 1: Multi-level parameterized inheritance substitutes intermediate formals (`M -> bit`).
    let multilevel = r#"
class Box #(type T = int);
  protected int p;
endclass
class Mid #(type M = int) extends Box#(M);
endclass
class Leaf extends Mid#(bit);
  function int ok(Box#(bit) b);
    return b.p;
  endfunction
  function int bad(Box#(int) b);
    return b.p;
  endfunction
endclass
"#;
    assert_eq!(typed_errors(multilevel), ["cannot access non-public member 'p' of class 'Box'"]);

    // MUST-FIX 2 Repro A: Unevaluated constant/localparam parameter args (`Box#(K)` vs `Box#(1)`) fail open.
    let param_arg = r#"
localparam int K = 1;
class Box #(int N = 1);
  protected int p;
endclass
class Sub extends Box#(K);
  function int ok(Box#(1) b);
    return b.p;
  endfunction
endclass
module m;
  Box#(K) bk;
  Box#(1) b1;
endmodule
"#;
    assert_eq!(typed_errors(param_arg), Vec::<String>::new());

    // MUST-FIX 2 Repro B: Dependent defaults (`type RSP = REQ`) substitute earlier params cleanly.
    let dep_default = r#"
class my_item; endclass
class other_item; endclass
class uvm_driver #(type REQ = int, type RSP = REQ);
  protected int p;
endclass
class my_drv extends uvm_driver#(my_item);
  function int ok(uvm_driver#(my_item, my_item) o);
    return o.p;
  endfunction
  function int bad(uvm_driver#(other_item, other_item) o);
    return o.p;
  endfunction
endclass
"#;
    assert_eq!(typed_errors(dep_default), ["cannot access non-public member 'p' of class 'uvm_driver'"]);

    // MUST-FIX 3 & Note 3: Multi-word (`int unsigned`) & packed-dim (`logic [7:0]`) type args in
    // both `ScopedExpr` and `MemberExpr`.
    let multiword_and_dims = r#"
class Box #(type T = int);
  local int secret;
  protected static int s_prot;
endclass
class SubU extends Box#(int unsigned);
  function int ok(Box#(int unsigned) b);
    return Box#(int unsigned)::s_prot + b.s_prot;
  endfunction
  function int bad(Box#(int) b);
    return Box#(int)::s_prot + b.s_prot;
  endfunction
endclass
module m;
  Box#(logic [7:0]) b8;
  Box#(int unsigned) bu;
  int x;
  initial x = b8.secret + bu.secret;
endmodule
"#;
    assert_eq!(
        typed_errors(multiword_and_dims),
        [
            "cannot access non-public member 's_prot' of class 'Box'",
            "cannot access non-public member 's_prot' of class 'Box'",
            "cannot access non-public member 'secret' of class 'Box'",
            "cannot access non-public member 'secret' of class 'Box'",
        ]
    );

    // MUST-FIX 4: Outside `Box`, bare `Box::s_prot` refers to the default specialization `Box#(1)`,
    // NOT `Box#(2)`, while `Sub2::s_prot` and `Box#(2)::s_prot` refer to `Box#(2)`.
    let bare_default = r#"
class Box #(int N = 1);
  protected static int s_prot;
endclass
class Sub2 extends Box#(2);
  function int ok();
    return Sub2::s_prot + Box#(2)::s_prot;
  endfunction
  function int bad();
    return Box::s_prot;
  endfunction
endclass
"#;
    assert_eq!(typed_errors(bare_default), ["cannot access non-public member 's_prot' of class 'Box'"]);

    // Note 2: Unused default specialization is not forced into `spec_uses` when only `Box#(2)` is used.
    let only_spec2 = r#"
class Box #(int N = 1);
  local int secret;
  function int ok(Box#(2) o);
    return o.secret;
  endfunction
endclass
module m;
  Box#(2) b2;
endmodule
"#;
    assert_eq!(typed_errors(only_spec2), Vec::<String>::new());
}

#[test]
fn typed_parameterized_class_spec_vis_named_keys_formal_subst_and_matching_types() {
    // Round 2 MUST-FIX 1: Named parameter keys `.A(A), .B(B)` and scoped paths `pkg::T` must not be
    // corrupted by `substitute_idents` when intermediate formals swap/shadow names.
    let named_swap = r#"
class A; endclass
class B; endclass
class Box #(type A = int, type B = int);
  protected int p;
endclass
class Mid #(type A = int, type B = int) extends Box#(.A(A), .B(B));
endclass
class Leaf extends Mid#(B, A);
  function int ok(Box#(B, A) b);
    return b.p;
  endfunction
  function int bad(Box#(A, B) b);
    return b.p;
  endfunction
endclass
"#;
    assert_eq!(typed_errors(named_swap), ["cannot access non-public member 'p' of class 'Box'"]);

    // Round 2 MUST-FIX 2: Partial formal specialization inside a generic class (`uvm_driver#(REQ)` / `Box#(T)`)
    // is allowed when all observed uses match after substitution, and rejected when a conflicting use exists.
    let formal_ok = r#"
class my_item; endclass
class uvm_driver #(type REQ = int, type RSP = REQ);
  local int secret;
  function int ok(uvm_driver#(REQ) o);
    return o.secret;
  endfunction
endclass
class Box #(type T = int, int N = 1);
  local int secret;
  function int ok(Box#(T) o);
    return o.secret;
  endfunction
endclass
module m;
  uvm_driver#(my_item) d;
  Box#(bit) b;
endmodule
"#;
    assert_eq!(typed_errors(formal_ok), Vec::<String>::new());

    let formal_bad = r#"
class my_item; endclass
class other_item; endclass
class uvm_driver #(type REQ = int, type RSP = REQ);
  local int secret;
  function int bad(uvm_driver#(REQ) o);
    return o.secret;
  endfunction
endclass
module m;
  uvm_driver#(my_item, other_item) d;
endmodule
"#;
    assert_eq!(typed_errors(formal_bad), ["cannot access non-public member 'secret' of class 'uvm_driver'"]);

    // Round 2 MUST-FIX 3: IEEE matching types & sized/signed integer literals (`4'sb1111 == -1`,
    // `8'd257 == 8'd1`, `realtime == real`, `int unsigned == bit [31:0]`).
    let matching_types = r#"
class IBox #(int N = 0);
  protected int p;
endclass
class SubNeg extends IBox#(4'sb1111);
  function int ok(IBox#(-1) b);
    return b.p;
  endfunction
endclass
class SubWrap extends IBox#(8'd257);
  function int ok(IBox#(8'd1) b);
    return b.p;
  endfunction
endclass
class TBox #(type T = int);
  protected int p;
endclass
class SubReal extends TBox#(realtime);
  function int ok(TBox#(real) b);
    return b.p;
  endfunction
endclass
class SubUInt extends TBox#(int unsigned);
  function int ok(TBox#(bit [31:0]) b);
    return b.p;
  endfunction
endclass
"#;
    assert_eq!(typed_errors(matching_types), Vec::<String>::new());
}

#[test]
fn typed_parameterized_class_spec_vis_round3_ieee_edge_cases() {
    // Round 3 MUST-FIX 1: Underscore-prefixed identifier `_1` is NOT integer literal `1`.
    let underscore_ident = r#"
localparam int _1 = 2;
class Box #(int N = 0);
  protected int p;
endclass
class Sub extends Box#(_1);
  function int ok(Box#(2) b);
    return b.p;
  endfunction
endclass
"#;
    assert_eq!(typed_errors(underscore_ident), Vec::<String>::new());

    // Round 3 MUST-FIX 2: Value-parameter coercion (`int` / `bit [7:0]`), untyped/typedef'd fail-open,
    // and unary `-` on unsigned/signed-MIN sized literals (`-4'd1`, `-4'sb1000`).
    let value_coercion = r#"
class IBox #(int N = 0);
  protected int p;
endclass
class SubIntNeg extends IBox#(32'hFFFF_FFFF);
  function int ok(IBox#(-1) b);
    return b.p;
  endfunction
endclass
class SubNegSized extends IBox#(-4'd1);
  function int ok(IBox#(15) b);
    return b.p;
  endfunction
endclass
class SubSignedMin extends IBox#(-4'sb1000);
  function int ok(IBox#(-8) b);
    return b.p;
  endfunction
endclass
class B8Box #(bit [7:0] N = 0);
  protected int p;
endclass
class SubB8Neg extends B8Box#(8'hFF);
  function int ok(B8Box#(-1) b);
    return b.p;
  endfunction
endclass
class SubB8Wrap extends B8Box#(257);
  function int ok(B8Box#(1) b);
    return b.p;
  endfunction
endclass
typedef bit [7:0] byte_u_t;
class TdBox #(byte_u_t N = 0);
  protected int p;
endclass
class SubTd extends TdBox#(257);
  function int ok(TdBox#(1) b);
    return b.p;
  endfunction
endclass
"#;
    assert_eq!(typed_errors(value_coercion), Vec::<String>::new());

    // Round 3 MUST-FIX 3: Numeric literal suffixes (`1'b0`) never trigger formal-name match,
    // and `spec_uses` filters against ENCLOSING class formals (recording external `Box#(T, 2)`
    // while skipping `Wrapper#(type A)`'s `Box#(A)`).
    let enclosing_formal_filter = r#"
class T; endclass
class Box #(type T = int, int N = 1);
  local int secret;
  function int steal(Box#(T, 1) o);
    return o.secret;
  endfunction
endclass
module m;
  Box#(T, 2) b2;
endmodule
"#;
    assert_eq!(typed_errors(enclosing_formal_filter), ["cannot access non-public member 'secret' of class 'Box'"]);

    let wrapper_not_concrete = r#"
class Box #(type T = int);
  local int secret;
  function int ok(Box#(bit) o);
    return o.secret;
  endfunction
endclass
class Wrapper #(type A = int);
  Box#(A) b;
endclass
module m;
  Box#(bit) b;
endmodule
"#;
    assert_eq!(typed_errors(wrapper_not_concrete), Vec::<String>::new());

    let literal_suffix_formal = r#"
class LBox #(int b0 = 1);
  local int secret;
  function int ok(LBox#(1'b0) o);
    return o.secret;
  endfunction
endclass
module m;
  LBox#(0) z;
endmodule
"#;
    assert_eq!(typed_errors(literal_suffix_formal), Vec::<String>::new());

    // Round 3 MUST-FIX 4: Inner `type T` formal shadows outer `typedef Box#(2) T;` in `raw_handle_type`,
    // and scope-qualified `pkg::T` skips unqualified typedef walk.
    let shadowed_typedef = r#"
class Box #(int N = 1);
  local int secret;
endclass
typedef Box#(2) T;
class GenericUser #(type T = int);
  function int ok(T x);
    return x.secret;
  endfunction
endclass
"#;
    assert_eq!(typed_errors(shadowed_typedef), Vec::<String>::new());

    // Round 4 MUST-FIX 1: String literal canonicalization applies only to unescaped single string
    // literals on `string`-typed value formals (never integral params like `"AB"` vs `16'h4142`,
    // compound expressions like `"a"=="a"`, or escape sequences like `"\x41"` vs `"A"`).
    let string_edge_cases = r#"
class B16Box #(bit [15:0] N = 0);
  protected int p;
endclass
class SubStrInt extends B16Box#("AB");
  function int ok(B16Box#(16'h4142) b);
    return b.p;
  endfunction
endclass
class IBoxCmp #(int N = 0);
  protected int p;
endclass
class SubStrCmp extends IBoxCmp#("a"=="a");
  function int ok(IBoxCmp#(1) b);
    return b.p;
  endfunction
endclass
class SBox #(string S = "");
  protected int p;
endclass
class SubEsc extends SBox#("\x41");
  function int ok(SBox#("A") b);
    return b.p;
  endfunction
endclass
class SubStrDiff extends SBox#("foo");
  function int ok(SBox#("foo") b);
    return b.p;
  endfunction
  function int bad(SBox#("bar") b);
    return b.p;
  endfunction
endclass
"#;
    assert_eq!(typed_errors(string_edge_cases), ["cannot access non-public member 'p' of class 'SBox'"]);
}
