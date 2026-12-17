use svlang_lint::{lint, rules};

fn findings(src: &str) -> Vec<(String, u32, u32, &'static str)> {
    let tree = svlang::syntax::parse_source(src, "t.sv", Default::default());
    let d = svlang_model::build(&[tree]);
    lint(&d, |_| true)
        .iter()
        .map(|f| {
            let (file, line, col) = f.position(&d);
            (file.to_string(), line, col, f.rule)
        })
        .collect()
}

const MOCK: &str = "class uvm_object; function new(string name = \"\"); endfunction endclass\n\
    class uvm_phase extends uvm_object; function void raise_objection(uvm_object o); endfunction endclass\n\
    class uvm_component extends uvm_object; function new(string name, uvm_component parent); super.new(name); endfunction endclass\n\
    class uvm_monitor extends uvm_component; function new(string name, uvm_component parent); super.new(name, parent); endfunction endclass\n";

#[test]
fn rules_have_unique_ids() {
    let r = rules();
    assert_eq!(r.len(), 449);
    let mut ids: Vec<_> = r.iter().map(|r| r.id).collect();
    ids.dedup();
    assert_eq!(ids.len(), 449);
}

#[test]
fn oop_rules() {
    let src = "class a; int x; function void f(); endfunction endclass\n\
               class b extends a; int x; function void f(); endfunction function new(); endfunction endclass\n";
    let got = findings(src);
    assert!(got.contains(&("t.sv".into(), 2, 24, "SVL-OOP-004")), "{got:?}");
    assert!(got.contains(&("t.sv".into(), 2, 41, "SVL-OOP-001")), "{got:?}");
    assert!(got.contains(&("t.sv".into(), 2, 67, "SVL-OOP-003")), "{got:?}");
}

#[test]
fn component_rules() {
    let src = format!(
        "{MOCK}class my_mon extends uvm_monitor;\n  static int count;\n  int depth;\n\
         function new(string name, uvm_component parent); super.new(name, parent); endfunction\n\
         function void build_phase(uvm_phase phase); #1; endfunction\n\
         function void connect_phase(uvm_phase phase); phase.raise_objection(this); endfunction\n\
         endclass\n"
    );
    let got: Vec<_> = findings(&src).into_iter().map(|f| f.3).collect();
    for id in ["UVM-CMP-028", "UVM-NAM-003", "UVM-PHS-002", "UVM-PHS-009", "UVM-OBJ-001", "UVM-NAM-001"] {
        assert!(got.contains(&id), "{id} missing in {got:?}");
    }
    // my_mon derives from uvm_monitor but lacks the _monitor suffix.
    assert!(got.contains(&"UVM-NAM-001"), "{got:?}");
}

#[test]
fn macro_code_is_reported_at_the_expansion() {
    let src = "`define DECL static int n;\nclass uvm_component; endclass\n\
               class c_env extends uvm_component;\n  `DECL\nendclass\n";
    let got = findings(src);
    assert!(got.contains(&("t.sv".into(), 4, 0, "UVM-CMP-028")), "{got:?}");
}

#[test]
fn factory_and_phase_rules() {
    let src = "`define uvm_object_utils(T) typedef int type_id;\n\
               class uvm_object; virtual function void do_print(); endfunction endclass\n\
               class uvm_phase; endclass\n\
               class uvm_component extends uvm_object; virtual function void build_phase(uvm_phase phase); endfunction endclass\n\
               class a_env extends uvm_component;\n  `uvm_object_utils(a_env)\n\
               function void build_phase(uvm_phase phase); endfunction\nendclass\n\
               class b_obj extends uvm_object; function void f(); do_print(); endfunction endclass\n";
    let got: Vec<_> = findings(src).into_iter().map(|f| (f.1, f.3)).collect();
    assert!(got.contains(&(6, "UVM-FAC-002")), "{got:?}");
    assert!(got.contains(&(7, "UVM-PHS-001")), "{got:?}");
    assert!(got.contains(&(9, "UVM-FAC-003")), "{got:?}");
    assert!(got.contains(&(9, "UVM-SEQ-021")), "{got:?}");
    assert!(!got.contains(&(5, "UVM-FAC-003")), "{got:?}");
}

#[test]
fn syntax_rules() {
    let src = "module m; defparam m.P = 2;\n\
               always @* casex (a) 1: ; endcase\n\
               initial begin fork join -> ev; x = #1 y; if (y == y) ; force y = 1; release y; end\n\
               endmodule\n\
               program p; endprogram\n\
               class c; mailbox mb = new; semaphore sem; task t(); sem.get(0); endtask endclass\n";
    let tree = svlang::syntax::parse_source(src, "t.sv", Default::default());
    let d = svlang_model::build(std::slice::from_ref(&tree));
    let (files, found) = svlang_lint::lint_all(&d, std::slice::from_ref(&tree), |_| true);
    let got: Vec<_> = found
        .iter()
        .map(|f| {
            let (_, line, col) = f.position_in(&files);
            (line, col, f.rule)
        })
        .collect();
    for want in [
        (1, 11, "SVL-DEP-002"),
        (2, 1, "SVL-DEP-003"),
        (2, 11, "RTL-DAT-002"),
        (2, 11, "RTL-DAT-001"),
        (3, 15, "SVL-DED-010"),
        (3, 25, "SVL-CON-026"),
        (3, 34, "SVL-COR-018"),
        (3, 48, "SVL-COR-004"),
        (3, 56, "SVL-DEP-005"),
        (5, 1, "SVL-DEP-001"),
        (6, 23, "SVL-CON-003"),
        (6, 61, "SVL-CON-002"),
    ] {
        assert!(got.contains(&want), "{want:?} not in {got:?}");
    }
    assert_eq!(got.iter().filter(|g| g.2 == "SVL-DEP-005").count(), 1, "{got:?}");
}

#[test]
fn syntax_rules_batch_two() {
    let src = "package foo; endpackage\n\
               interface bus; endinterface\n\
               module m(a); input a; wire w; reg r; endmodule\n\
               class c; covergroup cg @(posedge k); cp: coverpoint x { bins d = default; } cross cp; endgroup\n\
               static constraint sk { x > 0; }\n\
               task int t(); assert (x); disable fork; wait (0); void'(randomize() with {}); phase.jump(p); endtask endclass\n";
    let tree = svlang::syntax::parse_source(src, "t.sv", Default::default());
    let d = svlang_model::build(std::slice::from_ref(&tree));
    let (_, found) = svlang_lint::lint_all(&d, std::slice::from_ref(&tree), |_| true);
    let got: Vec<_> = found.iter().map(|f| f.rule).collect();
    for want in [
        "SVL-NAM-001",
        "SVL-NAM-002",
        "SVL-DEP-006",
        "SVL-DEP-007",
        "SVL-COV-015",
        "SVL-COV-009",
        "SVL-COV-008",
        "SVL-RND-008",
        "SVL-TYP-004",
        "SVA-PRP-013",
        "SVL-CON-006",
        "SVL-CON-001",
        "SVL-RND-013",
        "UVM-PHS-007",
    ] {
        assert!(got.contains(&want), "{want} not in {got:?}");
    }
    assert_eq!(got.iter().filter(|r| **r == "SVL-DEP-007").count(), 1, "{got:?}");
}

#[test]
fn syntax_rules_batch_three() {
    let src = "class c; rand int x; constraint k { x inside {[10:2], [1:5]}; }\n\
               task t(); int a; event e; c o, q[$];\n\
               if ((a = 3) > 1) a += 1;\n\
               repeat (2) for (a = 0; a < 2; a++) begin o = new(); q.push_back(new); end\n\
               @(posedge e) -> e; @(e) -> e; #($urandom_range(1, 5));\n\
               s.start(sqr, null, -2); s.start(sqr, null, -1);\n\
               endtask endclass\n\
               module m; logic clk, a, b;\n\
               assert property (@(posedge clk) a ##[1:$] b[=0] ##1 b[->1]);\n\
               endmodule\n";
    let tree = svlang::syntax::parse_source(src, "t.sv", Default::default());
    let d = svlang_model::build(std::slice::from_ref(&tree));
    let (_, found) = svlang_lint::lint_all(&d, std::slice::from_ref(&tree), |_| true);
    let count = |id: &str| found.iter().filter(|f| f.rule == id).count();
    assert_eq!(count("SVL-RND-020"), 1);
    assert_eq!(count("SVL-COR-006"), 1);
    // Once (two enclosing loops, one finding); a `new` argument is not
    // slang's NewClassExpression.
    assert_eq!(count("SVL-PRF-016"), 1);
    assert_eq!(count("SVL-CON-009"), 1);
    assert_eq!(count("SVA-PRP-012"), 2);
    assert_eq!(count("SVA-PRP-004"), 1);
    assert_eq!(count("UVM-SEQ-007"), 1);
}

#[test]
fn syntax_rules_batch_three_b() {
    let src = "`define M(a) a /* TODO in body */ + 1\n\
               class c; rand int x; int q[$];\n\
               constraint k { x dist {1 := 0, 2 :/ 0}; x dist {1 := 0, 2}; }\n\
               // FIXME before code\n\
               task t(); x = q[q.size()]; x = q[q.size() - 1]; x = `M(2); endtask\n\
               // TODO dropped before a macro use\n\
               `M(3);\n\
               endclass\n\
               `ifdef NOPE\n// TODO in a branch not taken\n`endif\n\
               // XXX at the end\n";
    let tree = svlang::syntax::parse_source(src, "t.sv", Default::default());
    let d = svlang_model::build(std::slice::from_ref(&tree));
    let (_, found) = svlang_lint::lint_all(&d, std::slice::from_ref(&tree), |_| true);
    let count = |id: &str| found.iter().filter(|f| f.rule == id).count();
    assert_eq!(count("SVL-COR-007"), 1);
    assert_eq!(count("SVL-RND-011"), 1);
    let todo: Vec<_> = found.iter().filter(|f| f.rule == "SVL-STY-002").map(|f| f.message.as_str()).collect();
    // The body comment once per expansion.
    assert_eq!(todo.len(), 4, "{todo:?}");
    assert!(todo.iter().all(|m| !m.contains("dropped") && !m.contains("not taken")), "{todo:?}");
}

#[test]
fn syntax_rules_batch_four() {
    let src = "module m; int q[$]; string s; int a, b, i;\n\
               initial begin\n\
               if ((a == 1) & b) a = 1;\n\
               if ((a = 1)) ;\n\
               for (i = 0; i < 3; i++) begin\n\
               // a comment before the change\n\
               i += 1; s = {s, \"x\"}; s = {2{s}}; end\n\
               foreach (q[n]) fork q[n] = 1; join_none\n\
               end endmodule\n";
    let tree = svlang::syntax::parse_source(src, "t.sv", Default::default());
    let d = svlang_model::build(std::slice::from_ref(&tree));
    let (_, found) = svlang_lint::lint_all(&d, std::slice::from_ref(&tree), |_| true);
    let count = |id: &str| found.iter().filter(|f| f.rule == id).count();
    assert_eq!(count("SVL-COR-002"), 1);
    assert_eq!(count("SVL-COR-003"), 1);
    assert_eq!(count("SVL-COR-005"), 1);
    // A replication is not slang's ConcatenationExpression.
    assert_eq!(count("SVL-PRF-010"), 1);
    assert_eq!(count("SVL-CON-008"), 1);
}

#[test]
fn syntax_rules_batch_five() {
    let src = "class b; endclass\n\
               class d extends b;\n\
               function void f();\n\
               $fsdbDumpvars;\n\
               uvm_config_db#(int)::set(null, \"*\", \"x\", 1);\n\
               uvm_config_db#(int)::get(this, \"\", \"x\", x);\n\
               // a comment before a void cast\n\
               void'(uvm_config_db#(int)::get(this, \"\", \"x\", x));\n\
               port.try_get(p);\n\
               p = c::type_id::create(\"c\", null);\n\
               c1.constraint_mode(0);\n\
               if ($cast(a, b)) ; else if ($cast(a, y)) ; else if ($cast(a, z)) ;\n\
               a = {<< {b}}; a = {>> byte {b}};\n\
               endfunction endclass\n";
    let tree = svlang::syntax::parse_source(src, "t.sv", Default::default());
    let d = svlang_model::build(std::slice::from_ref(&tree));
    let (_, found) = svlang_lint::lint_all(&d, std::slice::from_ref(&tree), |_| true);
    let count = |id: &str| found.iter().filter(|f| f.rule == id).count();
    for id in [
        "SVL-PRT-001",
        "UVM-CFG-003",
        "UVM-CFG-004",
        "UVM-TLM-002",
        "UVM-FAC-007",
        "SVL-OOP-018",
        "SVL-OOP-019",
        "SVL-COR-025",
    ] {
        assert_eq!(count(id), 1, "{id}");
    }
}

#[test]
fn syntax_rules_batch_six() {
    let src = "module m(input clk, rst, a, b, c);\n\
               property p2(x); @(posedge clk) 0 |=> b; endproperty\n\
               assert property (@(posedge clk) disable iff (rst) a |-> b);\n\
               covergroup cg @(posedge clk); cpa: coverpoint a; cpb: coverpoint b { bins b0 = {0}; }\n\
               cpc: coverpoint c { bins b1 = {1}; }\n\
               x: cross cpa, cpb, cpc; y: cross cpb, cpc { ignore_bins i = binsof(cpb); } endgroup\n\
               endmodule\n\
               class k; rand int q[];\n\
               constraint k1 { q.size() < 10; }\n\
               function void build_phase(uvm_phase phase); s.start(sqr); endfunction\n\
               task t(); s.start(null); endtask\n\
               endclass\n";
    let tree = svlang::syntax::parse_source(src, "t.sv", Default::default());
    let d = svlang_model::build(std::slice::from_ref(&tree));
    let (_, found) = svlang_lint::lint_all(&d, std::slice::from_ref(&tree), |_| true);
    let count = |id: &str| found.iter().filter(|f| f.rule == id).count();
    for id in [
        "SVL-COV-006",
        "SVL-COV-010",
        "SVL-COV-012",
        "UVM-PHS-004",
        "SVA-PRP-015",
        "SVA-PRP-014",
        "SVL-PRF-012",
        "UVM-SEQ-012",
    ] {
        assert!(count(id) >= 1, "{id}");
    }
}

/// The `(rule, line)` pairs an `expect.json` lists for `bad.sv`.
fn expected(json: &str) -> Vec<(String, u32)> {
    let mut out = Vec::new();
    let mut rule = None;
    for part in json.split(',').flat_map(|p| p.split('{')) {
        let Some((k, v)) = part.split_once(':') else { continue };
        let v = v.trim().trim_matches(|c: char| c == '}' || c == ']' || c.is_whitespace());
        match k.trim().trim_matches('"') {
            "rule" => rule = Some(v.trim_matches('"').to_string()),
            "line" => {
                if let (Some(r), Ok(l)) = (rule.take(), v.parse()) {
                    out.push((r, l));
                }
            }
            _ => {}
        }
    }
    out
}

/// Each uvm/ral rule finds what its repo fixture expects.
#[test]
fn uvm_and_ral_rules_on_fixtures() {
    let root = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("../..");
    let ids = [
        "UVM-RAL-001",
        "UVM-RAL-002",
        "UVM-RAL-004",
        "UVM-RAL-005",
        "UVM-RAL-007",
        "UVM-RAL-008",
        "UVM-TLM-007",
        "UVM-CFG-012",
        "UVM-FAC-004",
        "UVM-FAC-005",
        "UVM-CMP-009",
        "UVM-OBJ-002",
        "UVM-OBJ-003",
        "UVM-OBJ-004",
        "UVM-OBJ-005",
        "UVM-TLM-009",
        "UVM-PHS-005",
        "UVM-PHS-006",
        "UVM-PHS-008",
        "UVM-PHS-010",
        "UVM-RAL-010",
        "UVM-CMP-013",
        "UVM-TLM-010",
        "UVM-TLM-011",
        "UVM-SEQ-005",
        "UVM-SEQ-006",
        "UVM-SEQ-008",
        "UVM-SEQ-009",
        "UVM-SEQ-010",
        "UVM-SEQ-011",
        "UVM-SEQ-014",
        "UVM-SEQ-015",
        "UVM-CMP-027",
        "UVM-TLM-003",
        "UVM-TLM-004",
        "UVM-TLM-005",
    ];
    for id in ids {
        let area = if id == "UVM-RAL-010" { "oop" } else { "uvm" };
        let dir = root.join("testdata/rules").join(area).join(id);
        let json = std::fs::read_to_string(dir.join("expect.json")).unwrap();
        let args =
            [format!("+incdir+{}", root.join("testdata/common").display()), dir.join("bad.sv").display().to_string()];
        let (d, trees) = svlang_model::load_with_trees(&args).unwrap();
        let (files, found) = svlang_lint::lint_all(&d, &trees, |r| r == id);
        let lines: Vec<u32> = found.iter().map(|f| f.position_in(&files).1).collect();
        let want: Vec<u32> = expected(&json).into_iter().filter(|(r, _)| r == id).map(|(_, l)| l).collect();
        assert!(!want.is_empty(), "{id}: no expectation");
        for l in want {
            assert!(lines.contains(&l), "{id}: line {l} not in {lines:?}");
        }
    }
}

#[test]
fn early_return_before_finish_item() {
    let src = "class item; endclass\n\
               class my_seq;\n  item req;\n\
               task body(); start_item(req); if (req == null) return; finish_item(req); endtask\n\
               task other(); if (req == null) return; endtask\n\
               endclass\n";
    let tree = svlang::syntax::parse_source(src, "t.sv", Default::default());
    let d = svlang_model::build(std::slice::from_ref(&tree));
    let (files, found) = svlang_lint::lint_all(&d, std::slice::from_ref(&tree), |r| r == "UVM-SEQ-004");
    let got: Vec<_> = found.iter().map(|f| f.position_in(&files)).map(|(_, l, c)| (l, c)).collect();
    assert_eq!(got, vec![(4, 6)]);
}

/// An element-select receiver reports as 'reg' and always fires, as in slang.
#[test]
fn mirror_set_on_element_select() {
    let src = "class fld; function void set(int v); endfunction endclass\n\
               class blk; fld foo[4]; fld bar;\n\
               function void f(); foo[2].set(1); bar.set(3); (bar).set(1); endfunction\nendclass\n";
    let tree = svlang::syntax::parse_source(src, "t.sv", Default::default());
    let d = svlang_model::build(std::slice::from_ref(&tree));
    let (_, found) = svlang_lint::lint_all(&d, std::slice::from_ref(&tree), |r| r == "UVM-RAL-001");
    assert_eq!(found.len(), 1);
    assert!(found[0].message.starts_with("Direct mirror update 'reg.set(...)'"));
}

#[test]
fn group_g_rules() {
    let dir = concat!(env!("CARGO_MANIFEST_DIR"), "/tests/g_misc");
    let mut files: Vec<_> = std::fs::read_dir(dir)
        .unwrap()
        .map(|e| e.unwrap().path())
        .filter(|p| p.extension().is_some_and(|x| x == "sv" || x == "svh"))
        .collect();
    files.sort();
    let mut found = Vec::new();
    for p in files {
        let tree = svlang::syntax::parse_file(&p, Default::default());
        let d = svlang_model::build(std::slice::from_ref(&tree));
        found.extend(svlang_lint::lint_all(&d, std::slice::from_ref(&tree), |_| true).1.into_iter().map(|f| f.rule));
    }
    let count = |id: &str| found.iter().filter(|r| **r == id).count();
    for id in [
        "SVL-DPI-002",
        "SVL-PRF-015",
        "SVL-PRF-011",
        "SVL-PRF-013",
        "SVL-SEC-002",
        "SVL-DED-005",
        "SVL-DED-006",
        "SVL-DED-011",
        "SVL-PRT-003",
        "SVL-PRT-004",
        "SVL-COR-021",
        "UVM-OBJ-006",
        "SVL-PRT-002",
        "SVL-SEC-001",
        "SVL-PRF-005",
        "SVL-PRF-004",
        "SVL-PRF-003",
        "SVL-PRF-009",
        "SVL-PRF-008",
    ] {
        assert!(count(id) >= 1, "{id}");
    }
    // One NBA per specialization-free class site plus the module one; the
    // interface member and the local are not class properties.
    assert_eq!(count("SVL-PRF-009"), 7);
}

/// Group C (concurrency, SVA, coverage): each rule fires on its repo fixture
/// as often as the C++ rule does.
#[test]
fn concurrency_sva_coverage_rules() {
    let root = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("../../testdata");
    let cases = [
        ("SVL-CON-016", "concurrency/SVL-CON-016", 1),
        ("SVL-CON-017", "concurrency/SVL-CON-017", 2),
        ("SVL-CON-018", "concurrency/SVL-CON-018", 2),
        ("RTL-SYN-007", "concurrency/RTL-SYN-007", 1),
        ("SVL-CON-004", "concurrency/SVL-CON-004", 1),
        ("SVL-CON-005", "concurrency/SVL-CON-005", 1),
        ("SVL-CON-007", "concurrency/SVL-CON-007", 1),
        ("SVL-CON-010", "concurrency/SVL-CON-010", 3),
        ("SVL-CON-011", "concurrency/SVL-CON-011", 3),
        ("SVL-COV-001", "coverage/SVL-COV-001", 1),
        ("SVL-COV-002", "coverage/SVL-COV-002", 1),
        ("SVL-COV-004", "coverage/SVL-COV-004", 1),
        ("SVL-COV-005", "coverage/SVL-COV-005", 1),
        ("SVL-COV-011", "coverage/SVL-COV-011", 1),
        ("SVL-COV-013", "coverage/SVL-COV-013", 1),
        ("SVL-COV-016", "coverage/SVL-COV-016", 1),
        ("SVL-COV-017", "coverage/SVL-COV-017", 1),
        ("SVL-CON-019", "concurrency/SVL-CON-019", 1),
        ("SVL-CON-020", "concurrency/SVL-CON-020", 1),
        ("SVL-CON-021", "rtl_tb_bridge/SVL-CON-021", 1),
        ("SVL-CON-022", "concurrency/SVL-CON-022", 1),
        ("SVL-CON-023", "concurrency/SVL-CON-023", 1),
        ("SVL-CON-024", "rtl_tb_bridge/SVL-CON-024", 1),
        ("SVL-CON-025", "concurrency/SVL-CON-025", 1),
        ("SVL-CON-027", "concurrency/SVL-CON-027", 3),
        ("SVL-COR-024", "concurrency/SVL-COR-024", 1),
        ("SVA-PRP-001", "sva/SVA-PRP-001", 1),
        ("SVA-PRP-002", "sva/SVA-PRP-002", 1),
        ("SVA-PRP-003", "sva/SVA-PRP-003", 1),
        ("SVA-PRP-005", "sva/SVA-PRP-005", 1),
        ("SVL-CON-028", "concurrency/SVL-CON-028", 1),
        ("SVL-CON-029", "concurrency/SVL-CON-029", 1),
        ("SVL-CON-030", "concurrency/SVL-CON-030", 1),
        ("SVA-PRP-008", "sva/SVA-PRP-008", 1),
        ("SVA-PRP-009", "sva/SVA-PRP-009", 1),
        ("SVA-PRP-010", "sva/SVA-PRP-010", 4),
        ("SVA-PRP-011", "sva/SVA-PRP-011", 1),
    ];
    for (id, dir, want) in cases {
        let opts = svlang::syntax::Options { include_dirs: vec![root.join("common")], ..Default::default() };
        let tree = svlang::syntax::parse_file(&root.join("rules").join(dir).join("bad.sv"), opts);
        let d = svlang_model::build(std::slice::from_ref(&tree));
        let (_, found) = svlang_lint::lint_all(&d, std::slice::from_ref(&tree), |_| true);
        let got = found.iter().filter(|f| f.rule == id).count();
        assert_eq!(got, want, "{id}");
    }
}

#[test]
fn group_e_random_and_correctness_rules() {
    let src = "class beat; rand bit [7:0] data; endclass\n\
               class item;\n\
               localparam int MAX = 200;\n\
               rand bit [3:0] mode; rand int len; rand int unsigned d;\n\
               randc bit [31:0] wide; randc bit flag;\n\
               rand beat beats[];\n\
               real util; int unsigned bytes, cycles;\n\
               constraint c1 { mode -> len > 10; }\n\
               constraint c2 { d dist { 0 := 50, [1:MAX] := 50 }; }\n\
               constraint c3 { solve mode before d; }\n\
               function new(int len = 1);\n\
               len = len;\n\
               srandom(7);\n\
               endfunction\n\
               function void f(int a, int b);\n\
               util = bytes / cycles;\n\
               if (util == 1.5) a = 1;\n\
               if (a == 1) b = 1; else if (a == 1) b = 2;\n\
               g(b, a);\n\
               endfunction\n\
               function void g(int a, int b); endfunction\n\
               endclass\n";
    let tree = svlang::syntax::parse_source(src, "t.sv", Default::default());
    let d = svlang_model::build(std::slice::from_ref(&tree));
    let (_, found) = svlang_lint::lint_all(&d, std::slice::from_ref(&tree), |_| true);
    let count = |id: &str| found.iter().filter(|f| f.rule == id).count();
    for id in [
        "SVL-RND-018",
        "SVL-RND-024",
        "SVL-RND-025",
        "SVL-RND-006",
        "SVL-RND-016",
        "SVL-RND-022",
        "SVL-COR-010",
        "SVL-RND-037",
        "SVL-COR-012",
        "SVL-COR-013",
        "SVL-COR-009",
        "SVL-COR-014",
    ] {
        assert_eq!(count(id), 1, "{id}: {found:?}");
    }
    let hint = found.iter().find(|f| f.rule == "SVL-COR-010").unwrap();
    assert!(hint.message.contains("write 'this.len = len;'"), "{}", hint.message);
}

#[test]
fn methodology_rules_group_a() {
    let src = "`define DEPTH 16\n\
               `define TWO_STEPS(a) a = 0; a = 1;\n\
               package p;\n\
               typedef enum {A, B} e_t;\n\
               class c;\n\
               integer n;\n\
               string mode;\n\
               bit [31:0] h;\n\
               rand int x;\n\
               constraint c1 { soft x == 1; }\n\
               constraint c2 { soft x == 2; }\n\
               function void f(string op);\n\
               case (mode) \"a\": ; \"b\": ; \"c\": ; endcase\n\
               if (op == \"r\") ; else if (op == \"w\") ;\n\
               h[7:0] = 0; h[15:8] = 0; h[31:16] = 0;\n\
               endfunction\n\
               endclass\n\
               endpackage\n";
    let tree = svlang::syntax::parse_source(src, "t.sv", Default::default());
    let d = svlang_model::build(std::slice::from_ref(&tree));
    let (_, found) = svlang_lint::lint_all(&d, std::slice::from_ref(&tree), |_| true);
    let at = |id: &str| found.iter().filter(|f| f.rule == id).map(|f| f.message.as_str()).collect::<Vec<_>>();
    assert_eq!(at("SVL-MNT-002"), ["`define DEPTH holds the constant '16'. As a macro it has no type, no scope and can be redefined by any later file. Declare it as a parameter or localparam in a package instead."]);
    assert_eq!(at("SVL-MNT-003").len(), 1);
    assert_eq!(at("SVL-TYP-008").len(), 1);
    assert_eq!(at("SVL-TYP-009").len(), 1);
    assert_eq!(at("SVL-MNT-005").len(), 1);
    assert_eq!(at("SVL-MNT-008").len(), 1);
    assert_eq!(at("SVL-MNT-006").len(), 1);
    assert_eq!(at("SVL-RND-026").len(), 1);
}

#[test]
fn identical_branches_and_mismatched_fields() {
    let src = "class item;\n\
               bit [31:0] addr, data;\n\
               function void do_copy(item r);\n\
               addr = r.addr;\n\
               data = r.addr;\n\
               endfunction\n\
               function int pick(bit s, int a, int b);\n\
               if (s) begin a = a + b; return a; end\n\
               else begin a = a + b; return a; end\n\
               endfunction\n\
               endclass\n";
    let tree = svlang::syntax::parse_source(src, "t.sv", Default::default());
    let d = svlang_model::build(std::slice::from_ref(&tree));
    let (_, found) = svlang_lint::lint_all(&d, std::slice::from_ref(&tree), |_| true);
    let of =
        |id: &str| found.iter().filter(|f| f.rule == id).map(|f| (f.loc.line, f.message.clone())).collect::<Vec<_>>();
    let bug1 = of("SVL-COR-008");
    assert_eq!(bug1.len(), 1, "{found:?}");
    assert_eq!(bug1[0].0, 9);
    assert!(bug1[0].1.contains("branch at line 8"), "{}", bug1[0].1);
    let bug4 = of("SVL-COR-011");
    assert_eq!(bug4.len(), 1, "{found:?}");
    assert!(bug4[0].1.contains("field 'data' is paired with 'r.addr'"), "{}", bug4[0].1);
}

#[test]
fn virtual_class_new_only_in_named_specializations() {
    let src = "virtual class base; endclass\n\
               class leaf extends base; endclass\n\
               class maker #(type T = base);\n\
               function T make(); T o; o = new(); return o; endfunction\n\
               endclass\n\
               module top;\n\
               base b;\n\
               maker #(leaf) m;\n\
               initial b = new();\n\
               endmodule\n";
    let tree = svlang::syntax::parse_source(src, "t.sv", Default::default());
    let d = svlang_model::build(std::slice::from_ref(&tree));
    let (_, found) = svlang_lint::lint_all(&d, std::slice::from_ref(&tree), |_| true);
    let lines: Vec<u32> = found.iter().filter(|f| f.rule == "SVL-OOP-011").map(|f| f.loc.line).collect();
    // The default specialization (T = base) is not reported, as in slang.
    assert_eq!(lines, vec![9], "{found:?}");
}

fn rule_lines(src: &str, rule: &str) -> Vec<u32> {
    let tree = svlang::syntax::parse_source(src, "t.sv", Default::default());
    let d = svlang_model::build(std::slice::from_ref(&tree));
    let (_, found) = svlang_lint::lint_all(&d, std::slice::from_ref(&tree), |_| true);
    let mut lines: Vec<u32> = found.iter().filter(|f| f.rule == rule).map(|f| f.loc.line).collect();
    lines.sort();
    lines
}

#[test]
fn language_gotcha_rules() {
    let src = "module m;\n\
               logic [3:0] a; logic [7:0] w;\n\
               initial if (a == 4'b1x0x) $display(\"x\");\n\
               initial w = {a, 5};\n\
               function void f(); a <= 1; endfunction\n\
               endmodule\n";
    assert_eq!(rule_lines(src, "RTL-DAT-003"), vec![3]);
    assert_eq!(rule_lines(src, "RTL-DAT-005"), vec![4]);
    assert_eq!(rule_lines(src, "SVL-COR-022"), vec![5]);
}

#[test]
fn literal_width_follows_bound_expressions() {
    let src = "class p extends unknown_base; int d; endclass\n\
               module m #(parameter int W = 4);\n\
               int n; p r; logic [W-1:0] v;\n\
               initial n = 'hff + 7;\n\
               initial if (r.d == 9) n = 3;\n\
               function void f(); #10; endfunction\n\
               endmodule\n\
               module top; m #(.W(8)) u(); endmodule\n";
    // The overridden default (line 2) is written code and counts; member
    // access through a class with an unknown base (line 5) and a delay in a
    // function (line 6) do not bind in slang, so it never sees those.
    assert_eq!(rule_lines(src, "SVL-STY-008"), vec![2, 4, 4, 8]);
}

#[test]
fn ref_args_and_string_keys() {
    let src = "class c;\n\
               int a[string];\n\
               function int f(ref int q[$], int v); return q[0] + v; endfunction\n\
               function void g(ref int q[$]); q.push_back(1); endfunction\n\
               endclass\n";
    assert_eq!(rule_lines(src, "SVL-MNT-001"), vec![3]);
    assert_eq!(rule_lines(src, "SVL-PRF-006"), vec![2]);
}

#[test]
fn casts_reports_and_pattern_sizes() {
    let src = "class b; endclass\n\
               class c extends b;\n\
               int f[4];\n\
               function void g(b x); c y;\n\
               $cast(y, x);\n\
               void'($cast(y, x));\n\
               if (!$cast(y, x)) return;\n\
               endfunction\n\
               function void h(); f = '{1, 2, 3}; endfunction\n\
               endclass\n";
    assert_eq!(rule_lines(src, "SVL-OOP-002"), vec![5, 6]);
    assert_eq!(rule_lines(src, "SVL-TYP-003"), vec![9]);
}

#[test]
fn out_of_bounds_selects_and_magic_numbers() {
    let src = "class c;\n\
               logic [7:0] v; int a[4];\n\
               function void f();\n\
               v[8] = 0; a[4] = 1; v[7] = 0;\n\
               if (a[0] == 42) v[2] = 0;\n\
               endfunction\n\
               endclass\n";
    assert_eq!(rule_lines(src, "RTL-DAT-004"), vec![4, 4]);
    // 2 on line 5 is the first use of 2 after 8 and 4 on line 4.
    assert_eq!(rule_lines(src, "SVL-MNT-043"), vec![4, 4, 4, 5, 5]);
}

#[test]
fn enum_case_with_default() {
    let src = "typedef enum {IDLE, RUN, DONE} st_t;\n\
               module m; st_t s;\n\
               initial case (s) IDLE: ; default: ; endcase\n\
               initial case (s) IDLE, RUN, DONE: ; default: ; endcase\n\
               endmodule\n";
    assert_eq!(rule_lines(src, "RTL-FSM-001"), vec![3]);
}

#[test]
fn enum_case_lists_missing_variants_in_declaration_order() {
    // Declaration order, not a hash table's: the message must read the same
    // whichever standard library the C++ twin was built with.
    let src = "typedef enum {A, B, C, D, E, F, G, H, I, J} e_t;\n\
               module m; e_t s; initial case (s) C: ; default: ; endcase endmodule\n";
    let tree = svlang::syntax::parse_source(src, "t.sv", Default::default());
    let d = svlang_model::build(std::slice::from_ref(&tree));
    let (_, found) = svlang_lint::lint_all(&d, std::slice::from_ref(&tree), |_| true);
    let msgs: Vec<String> = found.into_iter().filter(|f| f.rule == "RTL-FSM-001").map(|f| f.message).collect();
    assert_eq!(msgs.len(), 1);
    assert!(msgs[0].contains("variant(s): 'A', 'B', 'D', 'E', 'F', 'G', 'H', 'I', 'J'."), "{}", msgs[0]);
}

#[test]
fn enum_case_through_a_package_type_and_scoped_labels() {
    let src = "package p; typedef enum logic [1:0] {OFF, TOR, NA4, NAPOT} m_t; endpackage\n\
               module m(input p::m_t mi); logic x;\n\
               always_comb case (mi) p::TOR: x = 1; p::NAPOT: x = 0; default: x = 0; endcase\n\
               endmodule\n";
    let tree = svlang::syntax::parse_source(src, "t.sv", Default::default());
    let d = svlang_model::build(std::slice::from_ref(&tree));
    let (_, found) = svlang_lint::lint_all(&d, std::slice::from_ref(&tree), |_| true);
    let msgs: Vec<String> = found.into_iter().filter(|f| f.rule == "RTL-FSM-001").map(|f| f.message).collect();
    assert_eq!(msgs.len(), 1);
    assert!(msgs[0].contains("enum 'm_t' does not explicitly handle variant(s): 'OFF', 'NA4'."), "{}", msgs[0]);
}

#[test]
fn part_select_reversed() {
    let src = "module m;\n\
               logic [7:0] v;\n\
               logic [0:7] u;\n\
               initial begin v[0:3] = 0; u[3:0] = 0; v[3:0] = 0; u[0:3] = 0; end\n\
               endmodule\n";
    assert_eq!(rule_lines(src, "RTL-DAT-006"), vec![4, 4]);
}

#[test]
fn literal_per_generate_copy() {
    // Once per line that some elaborated copy holds: an untaken branch is
    // still built once (with its loops unrolled).
    let src = "module leaf #(parameter int W = 2) (output logic [7:0] y);\n\
                 if (W == 1) begin : g_one\n\
                   assign y = 5;\n\
                 end else begin : g_many\n\
                   for (genvar i = 0; i < W; i++) begin : g_bit\n\
                     assign y[i] = 7 > i;\n\
                   end\n\
                 end\n\
               endmodule\n\
               module top;\n\
                 logic [7:0] a, b;\n\
                 leaf #(.W(3)) u_a (.y(a));\n\
                 leaf #(.W(1)) u_b (.y(b));\n\
               endmodule\n";
    let mut lines = rule_lines(src, "SVL-STY-008");
    lines.sort();
    // Line 1: the default `W = 2`, though both instances override it.
    assert_eq!(lines, vec![1, 3, 6, 12]);
}

#[test]
fn error_reporting_rules() {
    let src = "class uvm_report_catcher; endclass\n\
               class uvm_scoreboard; endclass\n\
               class demote extends uvm_report_catcher;\n\
               function int catch(); set_severity(UVM_INFO); return 0; endfunction\n\
               endclass\n\
               class quiet_sb extends uvm_scoreboard;\n\
               function void check(); endfunction\n\
               endclass\n\
               class loud_sb extends uvm_scoreboard;\n\
               function void check(); uvm_report_error(\"X\", \"bad\"); endfunction\n\
               endclass\n";
    assert_eq!(rule_lines(src, "UVM-CMP-014"), vec![4]);
    assert_eq!(rule_lines(src, "UVM-TLM-012"), vec![6]);
}

#[test]
fn failure_not_reported() {
    let src = "class c;\n\
               rand int a;\n\
               function void uvm_report_error(string i, string m); endfunction\n\
               function void f(c o);\n\
               if (!randomize()) $display(\"failed\");\n\
               if (!randomize()) uvm_report_error(\"X\", \"failed\");\n\
               if (!$cast(o, this)) begin end\n\
               endfunction\n\
               endclass\n";
    assert_eq!(rule_lines(src, "SVL-COR-019"), vec![5, 7]);
}

#[test]
fn use_after_failed_null_check() {
    let src = "class item; int d; endclass\n\
               class c;\n\
               item a, b; int x;\n\
               function void f(item o);\n\
               if (a == null) $display(\"no a\");\n\
               x = a.d;\n\
               if (b == null) b = new();\n\
               x = b.d;\n\
               if (!$cast(a, o)) $display(\"bad\");\n\
               if (a.randomize()) x = a.d;\n\
               endfunction\n\
               endclass\n";
    assert_eq!(rule_lines(src, "SVL-COR-020"), vec![6, 10]);
}

#[test]
fn assoc_mutating_read() {
    let src = "class c;\n\
               int s[int]; int q[$];\n\
               function void f(int k);\n\
               if (s[k] == 1) ;\n\
               if (q[0] == 1) ;\n\
               if (s.exists(k)) ;\n\
               endfunction\n\
               endclass\n";
    assert_eq!(rule_lines(src, "SVL-PRF-014"), vec![4]);
}

#[test]
fn clocking_output_read() {
    let src = "interface bi(input logic clk); logic d, i;\n\
               clocking cb @(posedge clk); output d; input i; endclocking\n\
               endinterface\n\
               class c; virtual bi vif; int x;\n\
               task t(); x = vif.cb.i; x = vif.cb.d + 1; endtask\n\
               endclass\n";
    assert_eq!(rule_lines(src, "SVL-CON-015"), vec![5, 5]);
}

#[test]
fn compiler_errors() {
    let src = "module m;\n\
               int a;\n\
               initial b = 1;\n\
               endmodule\n";
    assert_eq!(rule_lines(src, "CMP-ERR-001"), vec![3]);
    assert!(rule_lines("module m; endmodule\n", "CMP-ERR-001").is_empty());
}

#[test]
fn compiler_errors_implicit_static_init_6_21() {
    let bad = "module m;\n\
               int ok_mod = 1;\n\
               initial begin\n\
                 static int ok_s = 1;\n\
                 automatic int ok_a = 2;\n\
                 int bad_x = 3;\n\
                 for (int i = 0; i < 2; i++) ok_mod = i + ok_s + ok_a + bad_x;\n\
               end\n\
               endmodule\n";
    assert_eq!(rule_lines(bad, "CMP-ERR-001"), vec![6]);
    let good = "module automatic m_auto;\n\
                initial begin\n\
                  int ok_auto = 1;\n\
                  void'(ok_auto);\n\
                end\n\
                endmodule\n";
    assert!(rule_lines(good, "CMP-ERR-001").is_empty());
}

#[test]
fn unused_variable() {
    let src = "class c;\n\
               int q[$];\n\
               function void f();\n\
               int a;\n\
               int b = a;\n\
               int k;\n\
               int u;\n\
               foreach (q[k]) u = k;\n\
               endfunction\n\
               endclass\n";
    // `a` is read only by an initializer, `k` is shadowed by the loop.
    assert_eq!(rule_lines(src, "SVL-DED-001"), vec![4, 5, 6]);
}

#[test]
fn unreferenced_parameter() {
    let src = "class box #(type T = int, int N = 2, int M = 3);\n\
               T items[N];\n\
               function int f(); return M; endfunction\n\
               endclass\n\
               class user; box#(byte, 4) b; endclass\n";
    // A dimension is a reference (`items[N]`), as `return M` is; `int N`
    // after `type T` is a value parameter.
    assert_eq!(rule_lines(src, "SVL-DED-012"), Vec::<u32>::new());
    let unused = "class box #(int N = 2, int M = 3); int items[N]; endclass\n";
    assert_eq!(rule_lines(unused, "SVL-DED-012"), vec![1], "M is never used");
}

#[test]
fn unused_routine_argument() {
    let src = "class item; rand int addr; endclass\n\
               class c;\n\
               function void a(int x, int y, int _z);\n\
               $display(x);\n\
               endfunction\n\
               task drive(int addr, int lim);\n\
               item it = new();\n\
               void'(it.randomize() with { addr == addr; addr < lim; });\n\
               endtask\n\
               task keep(int addr);\n\
               item it = new();\n\
               void'(it.randomize() with { addr == local::addr; });\n\
               endtask\n\
               virtual function void v(int unused_ok, int w); $display(1); endfunction\n\
               endclass\n";
    // Names in a randomize-with block resolve into the object first.
    assert_eq!(rule_lines(src, "SVL-DED-013"), vec![3, 6]);
}

#[test]
fn unused_local_method() {
    let src = "class c;\n\
               local function void used(); $display(1); endfunction\n\
               local function void dead(); $display(2); endfunction\n\
               function void run(); used(); endfunction\n\
               endclass\n";
    assert_eq!(rule_lines(src, "SVL-DED-014"), vec![3]);
}

#[test]
fn style_engine() {
    let long = "x".repeat(130);
    let src = format!(
        "class c;\n\
         \tint a; \n\
         function void f(); endfunction\n\
         task t(); endtask : t\n\
         endclass\n\
         interface i; endinterface\n\
         // {long}\n"
    );
    assert_eq!(rule_lines(&src, "SVL-STY-101"), vec![2]);
    assert_eq!(rule_lines(&src, "SVL-STY-102"), vec![2]);
    assert_eq!(rule_lines(&src, "SVL-STY-103"), vec![7]);
    assert_eq!(rule_lines(&src, "SVL-STY-104"), vec![3, 5, 6]);
}

#[test]
fn naming_engine() {
    let src = "package Foo; endpackage\n\
               package bar_pkg; endpackage\n\
               interface bus; endinterface\n\
               class c;\n\
               localparam int lowp = 1;\n\
               localparam int OK_P = 3;\n\
               constraint bad { }\n\
               constraint good_c { }\n\
               covergroup g;\n\
               a: coverpoint lowp;\n\
               cp_b: coverpoint lowp;\n\
               x: cross a, cp_b;\n\
               endgroup\n\
               typedef enum {A} st;\n\
               typedef int w_t;\n\
               endclass\n";
    assert_eq!(rule_lines(src, "SVL-NAM-101"), vec![1]);
    assert_eq!(rule_lines(src, "SVL-NAM-102"), vec![3]);
    assert_eq!(rule_lines(src, "SVL-NAM-109"), vec![5]);
    assert_eq!(rule_lines(src, "SVL-NAM-112"), vec![7]);
    assert_eq!(rule_lines(src, "SVL-NAM-105"), vec![9]);
    assert_eq!(rule_lines(src, "SVL-NAM-106"), vec![10]);
    assert_eq!(rule_lines(src, "SVL-NAM-107"), vec![12]);
    assert_eq!(rule_lines(src, "SVL-NAM-110"), vec![14]);
    assert!(rule_lines(src, "SVL-NAM-111").is_empty());
}

#[test]
fn queue_concat_append() {
    let src = "typedef int iq_t[$];\n\
               class c #(type T = int);\n\
               int q[$]; iq_t r; int a[4]; int x;\n\
               function void f();\n\
               q = {q, x};\n\
               r = {x, r};\n\
               a = {a[1:3], x};\n\
               q = {q, x, x};\n\
               endfunction\n\
               endclass\n\
               class u; c#(byte) b; endclass\n";
    // Once, though both the default specialization and c#(byte) hold it.
    assert_eq!(rule_lines(src, "SVL-PRF-007"), vec![5, 6]);
}

fn rule_count(src: &str, rule: &str) -> usize {
    let tree = svlang::syntax::parse_source(src, "t.sv", Default::default());
    let d = svlang_model::build(std::slice::from_ref(&tree));
    let (_, found) = svlang_lint::lint_all(&d, std::slice::from_ref(&tree), |_| true);
    found.iter().filter(|f| f.rule == rule).count()
}

#[test]
fn bodies_that_fail_in_the_default_specialization_are_not_walked() {
    // With T at its default (int), `x == null`, `x = null` and `x.put()`
    // do not bind, so slang drops those bodies from the default
    // specialization; `$cast(x, h)` binds, and so does an untouched body.
    let src = "package p;\n\
               class H; endclass\n\
               class E #(type T=int); T x; H h; function void f(); int y; y = 11; $cast(x, h); endfunction endclass\n\
               class F #(type T=int); T x; function void f(); int y; y = 12; x = null; endfunction endclass\n\
               class I #(type T=int); typedef T tt; tt x; function void f(); int y; y = 14; if (x == null) y = 1; endfunction endclass\n\
               class J #(type T=int, type U=T); U x; function void f(); int y; y = 15; if (x != null) y = 1; endfunction endclass\n\
               class C #(type T=int); T x; function void f(); int y; y = 16; x.put(y); endfunction endclass\n\
               class N #(type T=int); T x; task f(); int y; y = 19; begin if (x == null) y = 1; end endtask\n\
               function void g(); int z; z = 20; endfunction endclass\n\
               endpackage\n";
    assert_eq!(rule_lines(src, "SVL-STY-008"), vec![3, 9]);
}

#[test]
fn coverpoint_on_a_member_of_a_sample_argument() {
    let src = "parameter int XLEN = 32;\n\
               class ins; rand bit [XLEN-1:0] v; endclass\n\
               class cov;\n\
               covergroup cg with function sample(ins instr);\n\
               cp_v : coverpoint instr.v { bins big[] = {64'h7ff0_0000_0000_0000}; bins ok = {1}; }\n\
               endgroup\n\
               function new(); cg = new(); endfunction\n\
               endclass\n";
    assert_eq!(rule_count(src, "SVL-COV-017"), 1);
}

#[test]
fn macro_body_text_keeps_the_first_tokens_trivia() {
    // slang's toString() of `create_item(...)` expanded from
    // `$cast(X , mk(1))` keeps the space the macro body has before it.
    let src = "class sqr; endclass\n\
               class seq; sqr p_sequencer; sqr m_sequencer;\n\
               `define CR(X) begin $cast(X , mk(1)); end\n\
               function sqr mk(int i); return null; endfunction\n\
               task body(); `CR(p_sequencer) endtask\n\
               endclass\n";
    let tree = svlang::syntax::parse_source(src, "t.sv", Default::default());
    let d = svlang_model::build(std::slice::from_ref(&tree));
    let (_, found) = svlang_lint::lint_all(&d, std::slice::from_ref(&tree), |_| true);
    let msgs: Vec<String> = found.into_iter().filter(|f| f.rule == "UVM-SEQ-011").map(|f| f.message).collect();
    assert_eq!(msgs.len(), 1);
    assert!(msgs[0].starts_with("Dynamic cast '$cast(p_sequencer,  mk(1))'"), "{}", msgs[0]);
}

#[test]
fn redundant_cast_in_a_body_that_fails_in_the_default_specialization() {
    // `x = null` with T at int makes slang drop f's whole body there, the
    // `$cast` included; g's body binds.
    let src = "class H; endclass\n\
               class C #(type T=int); T x; H a, b;\n\
               function void f(); x = null; $cast(a, b); endfunction\n\
               function void g(); $cast(a, b); endfunction\n\
               endclass\n";
    assert_eq!(rule_lines(src, "SVL-TYP-002"), vec![4]);
}

#[test]
fn component_new_through_a_type_parameter() {
    // `T obj; obj = new(...)`: where some specialization makes T a
    // concrete component, named as the declaration writes it (once).
    let src = "class uvm_object; endclass\n\
               class uvm_component extends uvm_object; function new(string n, uvm_component p); endfunction endclass\n\
               class my_comp extends uvm_component; function new(string n, uvm_component p); super.new(n, p); endfunction endclass\n\
               class my_obj extends uvm_object; endclass\n\
               class reg_t #(type T=uvm_component, string Tname=\"x\");\n\
               function uvm_component make(string name, uvm_component parent); T obj; obj = new(name, parent); return obj; endfunction\n\
               endclass\n\
               class user; reg_t #(my_comp, \"a\") r1; reg_t #(my_obj, \"b\") r2; endclass\n";
    let tree = svlang::syntax::parse_source(src, "t.sv", Default::default());
    let d = svlang_model::build(std::slice::from_ref(&tree));
    let (_, found) = svlang_lint::lint_all(&d, std::slice::from_ref(&tree), |_| true);
    let msgs: Vec<String> = found.into_iter().filter(|f| f.rule == "UVM-FAC-001").map(|f| f.message).collect();
    assert_eq!(msgs.len(), 1, "{msgs:?}");
    assert!(msgs.iter().all(|m| m.contains("uvm_component 'T'")), "{msgs:?}");
}

#[test]
fn reg_keyword_and_non_ansi_ports_in_expression_types() {
    // slang keeps `reg` on selects of a reg vector, and a non-ANSI port
    // takes the type of its separate `reg` declaration.
    let src = "module m(o, clk); output o; input clk; reg o; reg signed [7:0] a; reg [7:0] b;\n\
               initial begin a[3:0] = b[5:2]; o = b[2]; end endmodule\n";
    let tree = svlang::syntax::parse_source(src, "t.sv", Default::default());
    let d = svlang_model::build(std::slice::from_ref(&tree));
    let lines = svlang_lint::expr_types::expr_dump(d.files().to_vec(), std::slice::from_ref(&tree));
    for want in ["RangeSelect 4 u 4 reg[3:0]", "ElementSelect 1 u 4 reg", "NamedValue 1 u 4 reg"] {
        assert!(lines.iter().any(|l| l.ends_with(want)), "{want} in {lines:?}");
    }
}

fn messages(src: &str, rule: &str) -> Vec<String> {
    let tree = svlang::syntax::parse_source(src, "t.sv", Default::default());
    let d = svlang_model::build(std::slice::from_ref(&tree));
    let (_, found) = svlang_lint::lint_all(&d, std::slice::from_ref(&tree), |r| r == rule);
    let mut m: Vec<String> = found.iter().map(|f| f.message.split(". ").next().unwrap_or("").to_string()).collect();
    m.sort();
    m
}

/// Widths come from each instance's parameters (a struct parameter built by
/// a constant function here), not the definition's defaults.
#[test]
fn widths_per_instance() {
    let src = "package cfg_pkg;\n\
               typedef struct packed { int unsigned N; int unsigned W; } cfg_t;\n\
               localparam cfg_t empty = cfg_t'(0);\n\
               function automatic cfg_t build(int unsigned n); cfg_t c; c.N = n; c.W = $clog2(n); return c; endfunction\n\
               endpackage\n\
               module leaf #(parameter cfg_pkg::cfg_t Cfg = cfg_pkg::empty) (input logic [Cfg.W-1:0] p_i, output logic o);\n\
               integer k;\n  assign o = (k < p_i);\nendmodule\n\
               module top;\n  logic [2:0] p; logic [3:0] q; logic o1, o2, o3;\n\
               leaf #(.Cfg(cfg_pkg::build(8))) u1 (.p_i(p), .o(o1));\n\
               leaf #(.Cfg(cfg_pkg::build(8))) u2 (.p_i(p), .o(o2));\n\
               leaf #(.Cfg(cfg_pkg::build(16))) u3 (.p_i(q), .o(o3));\nendmodule\n";
    let m = messages(src, "SVL-TYP-001");
    let want = |t: &str| format!("Comparison between signed type 'integer' and unsigned type '{t}'");
    // u1 and u2 give the same finding, reported once; u3 differs.
    assert_eq!(m, vec![want("logic[2:0]"), want("logic[3:0]")]);
}

/// A struct type parameter passed down two levels: its enum member's case.
#[test]
fn enum_case_through_type_parameters() {
    let src = "package p; typedef enum logic [1:0] {ADD, SUB, MUL} op_t; endpackage\n\
               module alu #(parameter type fu_data_t = logic) (input fu_data_t fu_data_i, output logic [3:0] r);\n\
               always_comb begin unique case (fu_data_i.operation) p::ADD: r = 1; default: r = 0; endcase end\nendmodule\n\
               module mid #(parameter type fu_data_t = logic) (input fu_data_t f, output logic [3:0] r);\n\
               alu #(.fu_data_t(fu_data_t)) u (.fu_data_i(f), .r(r));\nendmodule\n\
               module top;\n  localparam type fu_t = struct packed { p::op_t operation; logic [3:0] a; };\n\
               fu_t f; logic [3:0] r; mid #(.fu_data_t(fu_t)) u (.f(f), .r(r));\nendmodule\n";
    let m = messages(src, "RTL-FSM-001");
    assert_eq!(m.len(), 1);
    assert!(m[0].contains("enum 'op_t'") && m[0].contains("'SUB', 'MUL'"), "{m:?}");
}

/// `this_type v; v = new(...)` resolves the typedef of the class around it,
/// not another class's typedef of the same name.
#[test]
fn component_new_through_the_class_own_this_type() {
    let src = "class uvm_object; endclass\n\
               class uvm_component extends uvm_object; function new(string n, uvm_component p = null); endfunction endclass\n\
               class chan #(type REQ = int) extends uvm_component;\n\
               typedef chan #(REQ) this_type;\n\
               function new(string n, uvm_component p = null); super.new(n, p); endfunction\n\
               function uvm_object create(string name = \"\"); this_type v; v = new(name); return v; endfunction\n\
               endclass\n\
               class item extends uvm_object; typedef item this_type; endclass\n";
    assert_eq!(rule_lines(src, "UVM-FAC-001"), vec![6]);
}

#[test]
fn hardcoded_bounds_in_base_class_fixtures() {
    let root = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("../..");
    let dir = root.join("testdata/rules/random/SVL-RND-030");
    let json = std::fs::read_to_string(dir.join("expect.json")).unwrap();
    let want: Vec<u32> = expected(&json).into_iter().filter(|(r, _)| r == "SVL-RND-030").map(|(_, l)| l).collect();

    let bad_args =
        [format!("+incdir+{}", root.join("testdata/common").display()), dir.join("bad.sv").display().to_string()];
    let (d_bad, trees_bad) = svlang_model::load_with_trees(&bad_args).unwrap();
    let (files_bad, found_bad) = svlang_lint::lint_all(&d_bad, &trees_bad, |r| r == "SVL-RND-030");
    let got_bad: Vec<u32> = found_bad.iter().map(|f| f.position_in(&files_bad).1).collect();
    assert_eq!(got_bad, want);

    let good_args =
        [format!("+incdir+{}", root.join("testdata/common").display()), dir.join("good.sv").display().to_string()];
    let (d_good, trees_good) = svlang_model::load_with_trees(&good_args).unwrap();
    let (_, found_good) = svlang_lint::lint_all(&d_good, &trees_good, |r| r == "SVL-RND-030");
    assert!(found_good.is_empty(), "{found_good:?}");
}

#[test]
fn all_native_rule_fixtures_pass() {
    let root = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("../..");
    let rules_dir = root.join("testdata/rules");
    let inc_common = format!("+incdir+{}", root.join("testdata/common").display());
    let native_ids: std::collections::HashSet<&str> =
        svlang_lint::rules().iter().filter(|r| r.native).map(|r| r.id).collect();
    let mut tested = 0usize;
    for cat in std::fs::read_dir(&rules_dir).unwrap() {
        let cat_path = cat.unwrap().path();
        if !cat_path.is_dir() {
            continue;
        }
        for entry in std::fs::read_dir(&cat_path).unwrap() {
            let dir = entry.unwrap().path();
            let Some(rid) = dir.file_name().and_then(|s| s.to_str()) else { continue };
            if !native_ids.contains(rid) || !dir.join("expect.json").is_file() {
                continue;
            }
            tested += 1;
            let json = std::fs::read_to_string(dir.join("expect.json")).unwrap();
            let want: Vec<u32> = expected(&json).into_iter().filter(|(r, _)| r == rid).map(|(_, l)| l).collect();

            let bad_args = [inc_common.clone(), dir.join("bad.sv").display().to_string()];
            let (d_bad, trees_bad) = svlang_model::load_with_trees(&bad_args).unwrap();
            let (files_bad, found_bad) = svlang_lint::lint_all(&d_bad, &trees_bad, |r| r == rid);
            let mut got_bad: Vec<u32> = found_bad.iter().map(|f| f.position_in(&files_bad).1).collect();
            got_bad.sort_unstable();
            let mut sorted_want = want.clone();
            sorted_want.sort_unstable();
            assert_eq!(got_bad, sorted_want, "mismatch in {rid}/bad.sv: {found_bad:?}");

            let good_args = [inc_common.clone(), dir.join("good.sv").display().to_string()];
            let (d_good, trees_good) = svlang_model::load_with_trees(&good_args).unwrap();
            let (_, found_good) = svlang_lint::lint_all(&d_good, &trees_good, |r| r == rid);
            assert!(found_good.is_empty(), "unexpected finding in {rid}/good.sv: {found_good:?}");
        }
    }
    assert!(tested >= 32, "expected >= 32 native rule fixture suites, tested {tested}");
}

#[test]
fn formal_ready_preset_and_guideline_selector_work() {
    let keep = svlang_lint::rule_selection(Some("formal-ready"), false).unwrap();
    for id in [
        "SVA-FPV-001",
        "SVA-FPV-002",
        "SVA-FPV-003",
        "SVA-FPV-004",
        "SVA-FPV-005",
        "SVA-PRP-007",
        "RTL-CDC-001",
        "RTL-DAT-007",
        "RTL-DAT-008",
        "RTL-DAT-009",
    ] {
        assert!(keep(id), "expected {id} in formal-ready preset");
    }
    assert!(!keep("UVM-NAM-003"));
    let parsed = svlang_lint::catalog::parse_guideline_selectors(&["formal-ready".to_string()]).unwrap();
    assert_eq!(parsed, vec!["formal-ready"]);
}

/// Regression tests for SVLANG-BUG-01..04 (zero false positives + true positives intact).
#[test]
fn svlang_bug_01_cfg_db_specialization_type() {
    let root = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("../..");
    let inc = format!("+incdir+{}", root.join("testdata/common").display());
    for id in ["UVM-CFG-001", "UVM-CFG-005"] {
        let dir = root.join("testdata/rules/uvm").join(id);
        let (d_good, t_good) =
            svlang_model::load_with_trees(&[inc.clone(), dir.join("good.sv").display().to_string()]).unwrap();
        let (_, found_good) = svlang_lint::lint_all(&d_good, &t_good, |r| r == id);
        assert!(found_good.is_empty(), "{id}/good.sv unexpected findings: {found_good:?}");

        let (d_bad, t_bad) =
            svlang_model::load_with_trees(&[inc.clone(), dir.join("bad.sv").display().to_string()]).unwrap();
        let (_, found_bad) = svlang_lint::lint_all(&d_bad, &t_bad, |r| r == id);
        assert!(!found_bad.is_empty(), "{id}/bad.sv should report mismatch");
    }
}

#[test]
fn svlang_bug_02_tlm_parent_connect_single_and_multifile() {
    let root = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("../..");
    let inc = format!("+incdir+{}", root.join("testdata/common").display());
    // Single-file parent env connect (good.sv) + unconnected port (bad.sv).
    let dir = root.join("testdata/rules/uvm/UVM-TLM-001");
    let (d_good, t_good) =
        svlang_model::load_with_trees(&[inc.clone(), dir.join("good.sv").display().to_string()]).unwrap();
    let (_, found_good) = svlang_lint::lint_all(&d_good, &t_good, |r| r == "UVM-TLM-001");
    assert!(found_good.is_empty(), "UVM-TLM-001/good.sv unexpected findings: {found_good:?}");

    let (d_bad, t_bad) =
        svlang_model::load_with_trees(&[inc.clone(), dir.join("bad.sv").display().to_string()]).unwrap();
    let (_, found_bad) = svlang_lint::lint_all(&d_bad, &t_bad, |r| r == "UVM-TLM-001");
    assert_eq!(found_bad.len(), 1, "UVM-TLM-001/bad.sv should flag m_item_port: {found_bad:?}");

    // Multi-file: monitor in file A, parent env connecting mon.ap in file B,
    // plus an unrelated monitor with same port name `ap` left unconnected (must still fire!).
    let mock = std::fs::read_to_string(root.join("testdata/common/uvm_mock.svh")).unwrap();
    let mon_src = format!(
        "{mock}\n\
         class mf_mon_a extends uvm_monitor;\n\
           uvm_analysis_port#(int) ap;\n\
           function new(string name, uvm_component parent); super.new(name, parent); endfunction\n\
         endclass\n\
         class mf_mon_b extends uvm_monitor;\n\
           uvm_analysis_port#(int) ap;\n\
           function new(string name, uvm_component parent); super.new(name, parent); endfunction\n\
         endclass\n"
    );
    let env_src = "\
         class mf_scb extends uvm_scoreboard;\n\
           uvm_analysis_imp#(int, mf_scb) ap_imp;\n\
           function new(string name, uvm_component parent); super.new(name, parent); endfunction\n\
         endclass\n\
         class mf_env extends uvm_env;\n\
           mf_mon_a mon_a;\n\
           mf_mon_b mon_b;\n\
           mf_scb scb;\n\
           function new(string name, uvm_component parent); super.new(name, parent); endfunction\n\
           function void connect_phase(uvm_phase phase);\n\
             super.connect_phase(phase);\n\
             mon_a.ap.connect(scb.ap_imp);\n\
           endfunction\n\
         endclass\n";
    let trees = vec![
        svlang::syntax::parse_source(&mon_src, "mon.sv", Default::default()),
        svlang::syntax::parse_source(env_src, "env.sv", Default::default()),
    ];
    let d = svlang_model::build(&trees);
    let (_, found) = svlang_lint::lint_all(&d, &trees, |r| r == "UVM-TLM-001");
    assert_eq!(found.len(), 1, "expected only mf_mon_b::ap unconnected: {found:?}");
    assert!(found[0].message.contains("mf_mon_b"), "unexpected finding: {}", found[0].message);
}

#[test]
fn svlang_bug_03_objection_comment_trivia_and_strings() {
    let root = std::path::Path::new(env!("CARGO_MANIFEST_DIR")).join("../..");
    let inc = format!("+incdir+{}", root.join("testdata/common").display());
    let dir = root.join("testdata/rules/uvm/UVM-OBJ-003");
    let (d_good, t_good) =
        svlang_model::load_with_trees(&[inc.clone(), dir.join("good.sv").display().to_string()]).unwrap();
    let (_, found_good) = svlang_lint::lint_all(&d_good, &t_good, |r| r == "UVM-OBJ-003");
    assert!(found_good.is_empty(), "UVM-OBJ-003/good.sv unexpected findings: {found_good:?}");

    let (d_bad, t_bad) = svlang_model::load_with_trees(&[inc, dir.join("bad.sv").display().to_string()]).unwrap();
    let (_, found_bad) = svlang_lint::lint_all(&d_bad, &t_bad, |r| r == "UVM-OBJ-003");
    assert_eq!(found_bad.len(), 2, "UVM-OBJ-003/bad.sv should still report 2 violations: {found_bad:?}");
}

#[test]
fn svlang_bug_04_unread_class_property_unary_select_and_external() {
    let src = "\
        class uvm_void; endclass\n\
        class uvm_object extends uvm_void;\n\
          function new(string name = \"\"); endfunction\n\
        endclass\n\
        class uvm_component extends uvm_object;\n\
          function new(string name, uvm_component parent); super.new(name); endfunction\n\
        endclass\n\
        class uvm_scoreboard extends uvm_component;\n\
          function new(string name, uvm_component parent); super.new(name, parent); endfunction\n\
        endclass\n\
        class uvm_env extends uvm_component;\n\
          function new(string name, uvm_component parent); super.new(name, parent); endfunction\n\
        endclass\n\
        class uvm_analysis_imp #(type T = int, type IMP = int) extends uvm_component;\n\
          function new(string name, uvm_component parent); super.new(name, parent); endfunction\n\
        endclass\n\
        class scb_ok extends uvm_scoreboard;\n\
          uvm_analysis_imp#(int, scb_ok) ap_imp;\n\
          logic [15:0] pending_exp[int];\n\
          int          idx_prop;\n\
          protected bit m_check;\n\
          protected bit [7:0] m_mask;\n\
          int          pub_cnt;\n\
          local int    m_dead_local;\n\
          int          m_dead_pub;\n\
          function new(string name, uvm_component parent);\n\
            super.new(name, parent);\n\
            ap_imp = new(\"ap_imp\", this);\n\
            m_check = 1'b1;\n\
            m_mask = 8'hFF;\n\
            idx_prop = 3;\n\
            pub_cnt = 0;\n\
          endfunction\n\
          function void record(logic [15:0] v);\n\
            pending_exp[idx_prop] = v;\n\
            m_dead_local++;\n\
            m_dead_pub++;\n\
          endfunction\n\
          function int check(logic [15:0] got);\n\
            if (!m_check) return 0;\n\
            if (got !== pending_exp[idx_prop]) pub_cnt++;\n\
            return int'(~m_mask);\n\
          endfunction\n\
        endclass\n\
        class reader_ext;\n\
          function int get_cnt(scb_ok s);\n\
            return s.pub_cnt;\n\
          endfunction\n\
          function int fake_local(int m_dead_local);\n\
            return m_dead_local;\n\
          endfunction\n\
        endclass\n\
        class parent_env extends uvm_env;\n\
          scb_ok scb;\n\
          function new(string name, uvm_component parent); super.new(name, parent); endfunction\n\
          function void build();\n\
            scb = new(\"scb\", this);\n\
          endfunction\n\
        endclass\n";
    let tree = svlang::syntax::parse_source(src, "ded005.sv", Default::default());
    let d = svlang_model::build(std::slice::from_ref(&tree));
    let (_, found) = svlang_lint::lint_all(&d, std::slice::from_ref(&tree), |r| r == "SVL-DED-005");
    let flagged: Vec<&str> = found
        .iter()
        .map(|f| f.message.strip_prefix("Class property '").and_then(|s| s.split('\'').next()).unwrap_or(""))
        .collect();
    assert_eq!(flagged, vec!["m_dead_local", "m_dead_pub"], "unexpected SVL-DED-005 findings: {found:?}");
}

#[test]
fn unwritten_property_skips_event_handles() {
    let src = "\
class hb_mock;
  int fired = 0;
  int bad_uninit;
  event ev;
  static event s_ev;
  function void start_bg();
    fork
      begin
        @(ev);
        @(s_ev);
        fired = fired + bad_uninit;
      end
    join_none
  endfunction : start_bg
endclass : hb_mock
";
    let tree = svlang::syntax::parse_source(src, "ev.sv", Default::default());
    let d = svlang_model::build(std::slice::from_ref(&tree));
    let (_, found) = svlang_lint::lint_all(&d, std::slice::from_ref(&tree), |r| r == "SVL-DED-006");
    let flagged: Vec<&str> = found
        .iter()
        .map(|f| f.message.strip_prefix("Class property '").and_then(|s| s.split('\'').next()).unwrap_or(""))
        .collect();
    assert_eq!(flagged, vec!["bad_uninit"], "unexpected SVL-DED-006 findings: {found:?}");
}

#[test]
fn uvm_macro_expansions_skip_style_oop_and_case_false_positives() {
    let src = "\
`define mock_obj_utils(T) \\
  typedef int type_id; \\
  static function type_id get_type(); return 0; endfunction \\
  virtual function string get_type_name(); return `\"T`\"; endfunction \\
  const static string type_name = `\"T`\";
`define mock_field_int(F) \\
  function void __m_uvm_field_automation(int what__); \\
    case (what__) \\
      1: void'(F); \\
    endcase \\
  endfunction

class base_obj;
  `mock_obj_utils(base_obj)
  function void non_virt(); endfunction : non_virt
endclass : base_obj

class derived_obj extends base_obj;
  bit [7:0] a;
  `mock_obj_utils(derived_obj)
  `mock_field_int(a)
  function new(); endfunction : new
endclass : derived_obj
";
    let tree = svlang::syntax::parse_source(src, "uvm_macro_fp.sv", Default::default());
    let d = svlang_model::build(std::slice::from_ref(&tree));
    let (_, found) = svlang_lint::lint_all(&d, std::slice::from_ref(&tree), |r| {
        matches!(r, "SVL-STY-104" | "SVL-OOP-001" | "SVL-OOP-004" | "RTL-DAT-001")
    });
    assert!(found.is_empty(), "macro expansions should not fire style/OOP/case FPs: {found:?}");
}

#[test]
fn rtl_x_optimism_rules_edge_cases() {
    // RTL-DAT-007: 4-state literal with 'x -> 2-state flags, while 2-state / 2-state and class code do not.
    let src7 = "\
module m_x (input logic [3:0] a, output logic [3:0] y);
  bit [3:0] b, c;
  int       p, q, r;
  assign b = 4'b10xx;
  always_comb begin
    c = a;
    r = p / q;
    q = p + 1;
  end
  assign y = b ^ c ^ r[3:0];
endmodule
class helper;
  bit [3:0] x;
  function void set(logic [3:0] v); x = v; endfunction
endclass
";
    assert_eq!(rule_lines(src7, "RTL-DAT-007"), vec![4, 6]);

    // RTL-DAT-008: package localparam wildcard is constant; bit-select on a signal is variable.
    let src8 = "\
package dec_pkg;
  localparam logic [3:0] P_MASK = 4'b10??;
endpackage
module m_casez (input logic [3:0] sel, input logic [1:0] req, output logic y);
  always_comb begin
    casez (sel)
      dec_pkg::P_MASK: y = 1'b1;
      {2'b00, req}:    y = 1'b0;
      default:         y = 1'b0;
    endcase
  end
endmodule
";
    assert_eq!(rule_lines(src8, "RTL-DAT-008"), vec![8]);

    // RTL-DAT-009: ANSI inherited port type (`input bit a, b`) and non-ANSI port (`output int z;`).
    let src9 = "\
module m_ansi (
  input  bit a, b,
  input  logic c,
  output logic y
);
  assign y = a ^ b ^ c;
endmodule
module m_non_ansi (x, z);
  input  logic x;
  output int   z;
  assign z = {31'b0, bit'(x)};
endmodule
";
    assert_eq!(rule_lines(src9, "RTL-DAT-009"), vec![2, 2, 10]);
}
