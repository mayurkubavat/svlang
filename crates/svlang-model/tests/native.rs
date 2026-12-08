use svlang_model::{PhaseKind, UvmKind};

fn design(src: &str) -> svlang_model::Design {
    let tree = svlang::syntax::parse_source(src, "t.sv", Default::default());
    svlang_model::build(&[tree])
}

#[test]
fn uvm_roles_and_phases_from_pure_sv_model() {
    let d = design(
        "class uvm_object; endclass\n\
         class uvm_component extends uvm_object; endclass\n\
         class uvm_driver #(type T = int) extends uvm_component; endclass\n\
         class unused_seq #(type T = int) extends uvm_object; endclass\n\
         class my_drv extends uvm_driver #(int);\n\
           virtual function void build_phase(); endfunction\n\
           virtual task run_phase(); endtask\n\
           function void helper(); endfunction\n\
         endclass\n",
    );
    let drv = d.find_class("my_drv").unwrap();
    assert_eq!(drv.base_name, "uvm_driver");
    assert_eq!(drv.uvm, UvmKind::Driver);
    assert_eq!(d.find_class("unused_seq").unwrap().uvm, UvmKind::None);

    let phase_of = |n: &str| drv.methods.iter().find(|m| m.name == n).unwrap().phase;
    assert_eq!(phase_of("build_phase"), PhaseKind::Function);
    assert_eq!(phase_of("run_phase"), PhaseKind::Task);
    assert_eq!(phase_of("helper"), PhaseKind::None);
}

#[test]
fn semantic_model_oop_imports_formatting_and_spans() {
    let m: svlang_model::SemanticModel = design(
        "package uvm_like;\n\
           typedef logic [7:0] byte_t;\n\
           class uvm_config_db #(type T = int);\n\
             static function void set(string k, T v); endfunction\n\
           endclass\n\
         endpackage\n\
         interface class i_rx;\n\
           pure virtual function void on_rx();\n\
         endclass\n\
         interface class i_tx;\n\
           pure virtual function void on_tx();\n\
         endclass\n\
         interface class i_trx extends i_rx, i_tx; endclass\n\
         class base_drv;\n\
           import uvm_like::*;\n\
           byte_t b;\n\
           virtual function void on_rx(); endfunction\n\
         endclass\n\
         class drv extends base_drv implements i_trx;\n\
           function void on_tx(); uvm_config_db#(int)::set(\"b\", b); endfunction\n\
         endclass\n",
    );

    assert!(m.find_package("uvm_like").is_some_and(|p| p.span.is_known()));
    let i_rx = m.find_class("i_rx").unwrap();
    let i_tx = m.find_class("i_tx").unwrap();
    let i_trx = m.find_class("i_trx").unwrap();
    let drv = m.find_class("drv").unwrap();

    assert!(i_trx.is_interface);
    assert_eq!(m.direct_bases(i_trx.id), vec![i_rx.id, i_tx.id]);
    assert!(m.conforms_to_interface(drv.id, i_rx.id));
    assert!(m.conforms_to_interface(drv.id, i_tx.id));
    assert!(m.implements_name(drv.id, "i_trx"));
    assert!(m.has_class_import(drv.id, "uvm_like::*"));
    assert_eq!(m.resolve_method_override(drv.id, "on_tx").map(|(c, _)| c), Some(i_tx.id));
    assert!(drv.methods.iter().find(|mm| mm.name == "on_tx").unwrap().span.is_known());
    assert_eq!(svlang_model::format_type("uvm_config_db #( int )"), "uvm_config_db#(int)");
    assert_eq!(m.format_scoped_call("uvm_config_db #( int )::set"), "uvm_config_db#(int)::set");
    let on_tx = drv.methods.iter().find(|mm| mm.name == "on_tx").unwrap();
    assert!(on_tx.calls.iter().any(|c| c.name == "set" && c.callee_scope == "uvm_config_db"), "{:?}", on_tx.calls);
}
