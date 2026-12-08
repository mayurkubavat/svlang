fn design(src: &str) -> sv_semantic::Design {
    let tree = sv_syntax::parse_source(src, "t.sv", Default::default());
    sv_semantic::build(&[tree])
}

#[test]
fn classes_bases_and_lineage() {
    let d = design(
        "class root_obj; endclass\nclass comp extends root_obj; endclass\n\
         class drv #(type T = int) extends comp; endclass\n\
         class my_drv extends drv #(int); endclass\n",
    );
    let drv = d.find_class("my_drv").unwrap();
    assert_eq!(drv.base_name, "drv");
    let names: Vec<&str> = drv.lineage.iter().map(|&id| d.class(id).name.as_str()).collect();
    assert_eq!(names, ["my_drv", "drv", "comp", "root_obj"]);
    assert!(d.find_class("drv").unwrap().is_parameterized);
}

#[test]
fn implements_is_not_a_base() {
    let d = design(
        "interface class printable; pure virtual function string show(); endclass\n\
         class shape implements printable; virtual function string show(); return \"\"; endfunction endclass\n",
    );
    let shape = d.find_class("shape").unwrap();
    assert_eq!(shape.base_name, "");
    let names: Vec<&str> = shape.methods.iter().map(|m| m.name.as_str()).collect();
    assert!(names.contains(&"rand_mode"));
    let printable = d.find_class("printable").unwrap();
    let names: Vec<&str> = printable.methods.iter().map(|m| m.name.as_str()).collect();
    assert!(names.contains(&"randomize") && !names.contains(&"rand_mode"));
}

#[test]
fn virtual_overrides_and_extern_bodies() {
    let d = design(
        "class a; virtual function void f(); endfunction endclass\n\
         class b extends a; function void f(); endfunction extern function void g(int x); endclass\n\
         function void b::g(int x); endfunction\n",
    );
    let b = d.find_class("b").unwrap();
    let f = b.methods.iter().find(|m| m.name == "f").unwrap();
    assert!(f.is_virtual && !f.declared_virtual);
    let g = b.methods.iter().find(|m| m.name == "g").unwrap();
    assert!(g.is_extern && g.returns_void);
    assert_eq!(g.arguments.len(), 1);
}

fn method<'d>(d: &'d sv_semantic::Design, class: &str, name: &str) -> &'d sv_semantic::Method {
    d.find_class(class).unwrap().methods.iter().find(|m| m.name == name).unwrap()
}

#[test]
fn body_calls_assignments_and_timing() {
    let d = design(
        "class base; function new(string n); endfunction virtual function void f(int x); endfunction endclass\n\
         class c extends base;\n\
           int q[$]; base h;\n\
           function new(string n); super.new(n); h = new(\"x\"); endfunction\n\
           task run(); #1 h.f(1); q.push_back(2); q[0] <= 3; @(q.size()); endtask\n\
         endclass\n",
    );
    let new = method(&d, "c", "new");
    assert!(new.calls_super_new);
    assert!(new.super_new.is_some_and(|(i, _)| i == 0));
    let calls: Vec<(&str, &str)> = new.calls.iter().map(|c| (c.name.as_str(), c.callee_scope.as_str())).collect();
    assert_eq!(calls, [("new", "base"), ("new", "base")]);
    assert_eq!(new.assignments[0].lhs, "h");
    assert_eq!(new.assignments[0].root_kind, sv_semantic::RootKind::Property);

    let run = method(&d, "c", "run");
    assert_eq!(run.timing_controls.len(), 2);
    let f = run.calls.iter().find(|c| c.name == "f").unwrap();
    assert!(f.callee_declared_virtual && f.receiver == "h");
    let push = run.calls.iter().find(|c| c.name == "push_back").unwrap();
    assert!(push.is_system && push.receiver == "q");
    assert!(run.assignments.iter().any(|a| a.is_non_blocking && a.root_name == "q"));
}

#[test]
fn bodies_slang_rejects_keep_only_timing() {
    let d = design(
        "class c;\n\
           missing_t m;\n\
           function void f(); m.go(); $display(\"x\"); endfunction\n\
           function void g(); #1 $display(\"y\"); endfunction\n\
           task t(); undeclared_task(); endtask\n\
         endclass\n",
    );
    assert!(method(&d, "c", "f").calls.is_empty());
    let g = method(&d, "c", "g");
    assert!(g.calls.is_empty() && g.timing_controls.len() == 1);
    assert!(method(&d, "c", "t").calls.is_empty());
}

#[test]
fn type_strings_as_slang_prints_them() {
    let d = design(
        "localparam int W = 8;\n\
         typedef enum logic [3:0] {P0, P1 = 4'hA, P2} pe_t;\n\
         package p; typedef logic [W-1:0] w_t; endpackage\n\
         class box #(type T = int, int N = 2); T t; endclass\n\
         class c;\n\
           int unsigned a; logic signed [W-1:0] b; int q[$]; int m[string]; bit [3:0] f[3];\n\
           p::w_t w; box #(string, 3) bx; box dflt; mailbox mb;\n\
           function pe_t g(pe_t e, p::w_t x); endfunction\n\
         endclass\n",
    );
    let c = d.find_class("c").unwrap();
    let ty = |n: &str| c.properties.iter().find(|p| p.name == n).unwrap().ty.clone();
    assert_eq!(ty("a"), "int unsigned");
    assert_eq!(ty("b"), "logic signed[7:0]");
    assert_eq!(ty("q"), "int$[$]");
    assert_eq!(ty("m"), "int$[string]");
    assert_eq!(ty("f"), "bit[3:0]$[0:2]");
    assert_eq!(ty("w"), "p::w_t");
    assert_eq!(ty("bx"), "box#(string,3)");
    assert_eq!(ty("dflt"), "box#(int,2)");
    assert_eq!(ty("mb"), "mailbox#(untyped)");
    let g = method(&d, "c", "g");
    assert_eq!(g.return_type, "pe_t");
    assert_eq!(g.arguments[0].canonical_type, "enum{P0=4'd0,P1=4'd10,P2=4'd11}pe_t");
    assert_eq!(g.arguments[1].canonical_type, "logic[7:0]");
    let bx = d.find_class("box").unwrap();
    assert_eq!(bx.properties[0].ty, "box::T");
}

#[test]
fn class_body_import_and_inheritance_visibility() {
    let d = design(
        "package my_pkg;\n\
           typedef int word_t;\n\
           localparam int DEPTH = 16;\n\
           class item;\n\
             static function void ping(); endfunction\n\
           endclass\n\
         endpackage\n\
         class base_with_import;\n\
           import my_pkg::*;\n\
           word_t w;\n\
           logic [DEPTH-1:0] mask;\n\
           function word_t get_w(); item::ping(); return w; endfunction\n\
         endclass\n\
         class child_inherits_import extends base_with_import;\n\
           import my_pkg::item;\n\
           function void run(); get_w(); endfunction\n\
         endclass\n\
         class sibling_no_import;\n\
           word_t nope;\n\
         endclass\n",
    );
    let base = d.find_class("base_with_import").unwrap();
    let child = d.find_class("child_inherits_import").unwrap();
    let sibling = d.find_class("sibling_no_import").unwrap();

    assert_eq!(base.imports, vec!["my_pkg::*"]);
    assert_eq!(base.properties.iter().find(|p| p.name == "w").unwrap().ty, "my_pkg::word_t");
    assert_eq!(base.properties.iter().find(|p| p.name == "mask").unwrap().ty, "logic[15:0]");
    let get_w = base.methods.iter().find(|m| m.name == "get_w").unwrap();
    assert_eq!(get_w.return_type, "my_pkg::word_t");
    assert!(get_w.calls.iter().any(|c| c.callee_scope == "item" && c.name == "ping"), "{:?}", get_w.calls);

    assert!(d.has_class_import(child.id, "my_pkg"));
    assert!(d.has_class_import(child.id, "my_pkg::*"));
    assert!(d.has_class_import(child.id, "my_pkg::item"));
    assert_eq!(d.class_imports(child.id), vec!["my_pkg::item", "my_pkg::*"]);

    assert!(sibling.imports.is_empty());
    assert!(!d.has_class_import(sibling.id, "my_pkg"));
    assert_eq!(sibling.properties.iter().find(|p| p.name == "nope").unwrap().ty, "word_t");
}

#[test]
fn interface_class_multi_extends_implements_override_and_spans() {
    let m: sv_semantic::SemanticModel = design(
        "package p;\n\
           interface class i_a;\n\
             pure virtual function void do_a();\n\
             pure virtual function void shared();\n\
           endclass\n\
           interface class i_b;\n\
             pure virtual function void do_b();\n\
           endclass\n\
           interface class i_ab extends i_a, i_b;\n\
             pure virtual function void do_ab();\n\
           endclass\n\
           virtual class base_impl implements i_a;\n\
             virtual function void do_a(); endfunction\n\
             virtual function void shared(); endfunction\n\
           endclass\n\
           class leaf extends base_impl implements i_ab, i_b;\n\
             function void do_b(); endfunction\n\
             function void do_ab(); endfunction\n\
             function void shared(); endfunction\n\
           endclass\n\
         endpackage\n",
    );

    let pkg = m.find_package("p").expect("package p recorded");
    assert!(pkg.span.is_known());
    assert!(pkg.span.byte_len() > 10);

    let i_a = m.find_class("i_a").unwrap();
    let i_b = m.find_class("i_b").unwrap();
    let i_ab = m.find_class("i_ab").unwrap();
    let base = m.find_class("base_impl").unwrap();
    let leaf = m.find_class("leaf").unwrap();

    assert!(i_ab.is_interface);
    assert_eq!(i_ab.base_name, "i_a");
    assert_eq!(i_ab.extra_base_names, vec!["i_b"]);
    assert_eq!(m.direct_bases(i_ab.id), vec![i_a.id, i_b.id]);
    assert!(m.derives_from(i_ab.id, "i_b"));
    assert!(m.conforms_to_interface(i_ab.id, i_a.id));

    assert_eq!(leaf.base_name, "base_impl");
    assert_eq!(leaf.implements_names, vec!["i_ab", "i_b"]);
    assert!(m.implements_name(leaf.id, "i_ab"));
    assert!(m.implements_name(leaf.id, "i_a"));
    assert!(m.implements_name(leaf.id, "i_b"));
    assert!(m.conforms_to_interface(leaf.id, i_a.id));
    assert!(m.conforms_to_interface(leaf.id, i_b.id));
    assert!(m.conforms_to_interface(leaf.id, i_ab.id));
    assert!(m.all_ancestors(leaf.id).contains(&base.id));

    let (ovr_cls, ovr_m) = m.resolve_method_override(leaf.id, "shared").unwrap();
    assert_eq!(ovr_cls, base.id);
    assert_eq!(ovr_m.name, "shared");
    let chain = m.method_override_chain(leaf.id, "shared");
    let chain_names: Vec<&str> = chain.iter().map(|(cid, _)| m.class(*cid).name.as_str()).collect();
    assert_eq!(chain_names, vec!["leaf", "base_impl", "i_a"]);

    let leaf_shared = leaf.methods.iter().find(|mm| mm.name == "shared").unwrap();
    assert!(leaf_shared.is_virtual, "implements interface virtual method counts as override");
    assert!(leaf.span.is_known() && leaf.span.byte_len() > 20);
    assert!(leaf_shared.span.is_known() && leaf_shared.span.start_offset >= leaf.span.start_offset);
}

#[test]
fn canonical_type_formatting_and_scoped_calls() {
    assert_eq!(sv_semantic::format_type("int"), "int");
    assert_eq!(sv_semantic::format_type("string"), "string");
    assert_eq!(sv_semantic::format_type("real"), "real");
    assert_eq!(sv_semantic::format_type("logic"), "logic");
    assert_eq!(sv_semantic::format_type("bit"), "bit");
    assert_eq!(sv_semantic::format_type("uvm_config_db#( int )"), "uvm_config_db#(int)");
    assert_eq!(sv_semantic::format_type("uvm_config_db #( string )"), "uvm_config_db#(string)");
    assert_eq!(sv_semantic::format_type("pkg :: uvm_config_db #( logic [3:0] )"), "pkg::uvm_config_db#(logic[3:0])");
    assert_eq!(sv_semantic::format_scoped_chain(&["seq", "type_id", "get"]), "seq::type_id::get");

    let d = design(
        "package uvm_pkg;\n\
           class uvm_object_wrapper; endclass\n\
           class uvm_object_registry #(type T = int, string Tname = \"\") extends uvm_object_wrapper;\n\
             static function T create(); return null; endfunction\n\
             static function uvm_object_registry#(T, Tname) get(); return null; endfunction\n\
           endclass\n\
           class uvm_component; endclass\n\
           class uvm_config_db #(type T = int);\n\
             static function bit get(uvm_component cntxt, string inst, string field, inout T val); return 1; endfunction\n\
             static function void set(uvm_component cntxt, string inst, string field, T val); endfunction\n\
           endclass\n\
         endpackage\n\
         import uvm_pkg::*;\n\
         class my_seq;\n\
           typedef uvm_object_registry#(my_seq, \"my_seq\") type_id;\n\
         endclass\n\
         class test;\n\
           uvm_config_db#(int) cfg_i;\n\
           uvm_config_db#(string) cfg_s;\n\
           uvm_config_db#(real) cfg_r;\n\
           uvm_config_db#(logic) cfg_l;\n\
           uvm_config_db#(bit) cfg_b;\n\
           function void run();\n\
             int v;\n\
             void'(uvm_config_db#(int)::get(null, \"*\", \"v\", v));\n\
             void'(my_seq::type_id::get());\n\
           endfunction\n\
         endclass\n",
    );
    let t = d.find_class("test").unwrap();
    let prop = |n: &str| t.properties.iter().find(|p| p.name == n).unwrap().ty.as_str();
    assert_eq!(prop("cfg_i"), "uvm_config_db#(int)");
    assert_eq!(prop("cfg_s"), "uvm_config_db#(string)");
    assert_eq!(prop("cfg_r"), "uvm_config_db#(real)");
    assert_eq!(prop("cfg_l"), "uvm_config_db#(logic)");
    assert_eq!(prop("cfg_b"), "uvm_config_db#(bit)");

    assert_eq!(d.format_type("uvm_config_db #( int )"), "uvm_config_db#(int)");
    assert_eq!(d.format_scoped_call("uvm_config_db #( int )::get"), "uvm_config_db#(int)::get");
    assert_eq!(d.format_scoped_call("seq :: type_id :: get"), "seq::type_id::get");

    let run = t.methods.iter().find(|m| m.name == "run").unwrap();
    assert!(run.calls.iter().any(|c| c.name == "get" && c.callee_scope == "uvm_config_db"), "{:?}", run.calls);
    assert!(
        run.calls
            .iter()
            .any(|c| c.name == "get" && (c.callee_scope == "uvm_object_registry" || c.receiver == "type_id")),
        "{:?}",
        run.calls
    );
}
