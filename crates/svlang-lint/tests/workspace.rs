//! A workspace reports what the command line reports for the project, and
//! reads the editor's text in place of the files it has open.

fn rules(c: &svlang_lint::Checked) -> Vec<(&'static str, u32)> {
    c.findings.iter().map(|f| (f.rule, f.position_in(&c.files).1)).collect()
}

fn project(name: &str, sources: &[(&str, &str)]) -> std::path::PathBuf {
    let dir = std::env::temp_dir().join(format!("svlang-lint-{name}-{}", std::process::id()));
    for (path, text) in sources {
        let file = dir.join(path);
        std::fs::create_dir_all(file.parent().unwrap()).unwrap();
        std::fs::write(file, text).unwrap();
    }
    dir.canonicalize().unwrap()
}

const RTL: &[(&str, &str)] = &[
    ("rtl/top.sv", "module top;\n  gate_byte u_gate();\nendmodule\n"),
    ("rtl/gate_byte.sv", "module gate_byte;\nendmodule\n"),
];

#[test]
fn inferred_rtl_resolves_closed_sources_and_honors_open_edits() {
    let dir = project("auto-rtl", RTL);
    let top = dir.join("rtl/top.sv");
    let gate = dir.join("rtl/gate_byte.sv");
    let ws = svlang_lint::Workspace::open(&dir).unwrap();
    let only_top = std::slice::from_ref(&top);
    for checked in [ws.check_compiler_only(only_top).unwrap(), ws.check(only_top).unwrap()] {
        assert!(checked.findings.iter().all(|f| f.rule != "CMP-ERR-001"), "{:?}", checked.findings);
    }

    // Rename the child in the editor, then close it without saving.
    svlang::syntax::overlay::set(&gate, "module renamed; endmodule\n");
    let broken = ws.check_compiler_only(&[top.clone(), gate.clone()]).unwrap();
    svlang::syntax::overlay::clear(&gate);
    assert!(broken.findings.iter().any(|f| f.rule == "CMP-ERR-001" && f.message.contains("gate_byte")));
    assert!(ws.check_compiler_only(only_top).unwrap().findings.is_empty());

    svlang::syntax::overlay::set(&top, "module top; missing_gate u(); endmodule\n");
    let broken = [ws.check_compiler_only(only_top).unwrap(), ws.check(only_top).unwrap()];
    svlang::syntax::overlay::clear(&top);
    for checked in broken {
        assert!(checked.findings.iter().any(|f| f.rule == "CMP-ERR-001" && f.message.contains("missing_gate")));
    }
    std::fs::remove_dir_all(dir).unwrap();
}

#[test]
fn inferred_rtl_only_loads_referenced_units_and_their_packages() {
    let dir = project(
        "rtl-deps",
        &[
            ("top.sv", "module top; child u(); endmodule\n"),
            ("leaf.sv", "module leaf; import types_pkg::*; data_t d; endmodule\n"),
            ("units.sv", "module child; leaf u_leaf(); endmodule\n"),
            ("types_pkg.sv", "package types_pkg; typedef logic data_t; endpackage\n"),
            ("unrelated.sv", "module top; absent x(); endmodule\n"),
        ],
    );
    let ws = svlang_lint::Workspace::open(&dir).unwrap();
    let checked = ws.check_compiler_only(&[dir.join("top.sv")]).unwrap();
    assert!(checked.findings.is_empty(), "{:?}", checked.findings);
    assert!(checked.files.iter().any(|f| f.ends_with("types_pkg.sv")));
    assert!(!checked.files.iter().any(|f| f.ends_with("unrelated.sv")));
    std::fs::remove_dir_all(dir).unwrap();
}

#[test]
fn unrelated_editor_file_stays_standalone() {
    let dir = project("standalone", RTL);
    let ws = svlang_lint::Workspace::open(&dir).unwrap();
    let scratch = dir.join("scratch.sv");
    svlang::syntax::overlay::set(&scratch, "module demo; gate_byte u_gate(); endmodule\n");
    let checked = ws.check_compiler_only(std::slice::from_ref(&scratch)).unwrap();
    let mixed = ws.check_compiler_only(&[scratch.clone(), dir.join("rtl/top.sv")]).unwrap();
    svlang::syntax::overlay::clear(&scratch);
    assert!(checked.findings.iter().any(|f| f.rule == "CMP-ERR-001" && f.message.contains("gate_byte")));
    assert!(!checked.files.iter().any(|f| f.ends_with("gate_byte.sv")));
    assert_eq!(mixed.findings.len(), 1, "{:?}", mixed.findings);
    assert!(mixed.findings[0].position_in(&mixed.files).0.ends_with("scratch.sv"));
    std::fs::remove_dir_all(dir).unwrap();
}

#[test]
fn oversized_inferred_target_stays_standalone() {
    let dir = project("large-rtl", RTL);
    for i in 0..499 {
        std::fs::write(dir.join(format!("extra_{i}.sv")), "").unwrap();
    }
    let ws = svlang_lint::Workspace::open(&dir).unwrap();
    let checked = ws.check_compiler_only(&[dir.join("rtl/top.sv")]).unwrap();
    assert!(checked.findings.iter().any(|f| f.rule == "CMP-ERR-001" && f.message.contains("gate_byte")));
    std::fs::remove_dir_all(dir).unwrap();
}

#[test]
fn clean_project_counts_all_files() {
    let dir = project("clean", RTL);
    let ws = svlang_lint::Workspace::open(&dir).unwrap();
    let checked = ws.check_all_project().unwrap();
    assert!(checked.findings.is_empty(), "{:?}", checked.findings);
    assert_eq!(checked.files.iter().filter(|f| !f.is_empty()).count(), 2, "{:?}", checked.files);
    std::fs::remove_dir_all(dir).unwrap();
}

#[test]
fn failed_filelist_stops_the_whole_project_scan() {
    let dir = project(
        "broken-target",
        &[
            (".svlang/project.json", r#"{"targets":{"rtl":{"sources":["core.sv"]},"dv":{"filelists":["missing.f"]}}}"#),
            ("core.sv", "module core; endmodule\n"),
        ],
    );
    let ws = svlang_lint::Workspace::open(&dir).unwrap();
    for result in [ws.check_all_project(), ws.check_all_project_with_preset("style")] {
        assert!(result.err().is_some_and(|e| e.contains("missing.f")));
    }
    std::fs::remove_dir_all(dir).unwrap();
}

#[test]
fn flat_project_does_not_claim_a_stale_target() {
    let dir = project(
        "flat",
        &[(".svlang/project.json", r#"{"sources":["core.sv"]}"#), ("core.sv", "module core; endmodule\n")],
    );
    let opts = svlang_lint::EditorOptions { target: Some("dv:old".into()), ..Default::default() };
    let ws = svlang_lint::Workspace::open_with_editor(&dir, &opts).unwrap();
    assert_eq!(ws.active_target_name(), None);
    std::fs::remove_dir_all(dir).unwrap();
}

#[test]
fn inferred_testbenches_are_isolated_and_shared_files_count_once() {
    let dir = project(
        "multi-tb",
        &[
            ("rtl/core.sv", "module core; endmodule\n"),
            ("dv/a_tb/tb_top.sv", "module tb_top; core u(); endmodule\nmodule only_a; endmodule\n"),
            ("dv/b_tb/tb_top.sv", "module tb_top; core u(); only_a missing(); endmodule\n"),
        ],
    );
    let ws = svlang_lint::Workspace::open(&dir).unwrap();
    let b = dir.join("dv/b_tb/tb_top.sv");
    let live = ws.check_compiler_only(std::slice::from_ref(&b)).unwrap();
    assert!(!live.files.iter().any(|f| f.ends_with("a_tb/tb_top.sv")));
    let a = dir.join("dv/a_tb/tb_top.sv");
    let both = ws.check_compiler_only(&[a.clone(), b.clone()]).unwrap();
    let reversed = ws.check(&[b, a]).unwrap();
    let all = ws.check_all_project().unwrap();
    for checked in [&live, &both, &reversed, &all] {
        assert!(
            checked.findings.iter().any(|f| {
                f.rule == "CMP-ERR-001"
                    && f.message.contains("only_a")
                    && f.position_in(&checked.files).0.ends_with("b_tb/tb_top.sv")
            }),
            "{:?}",
            checked.findings
        );
    }
    assert_eq!(all.files.iter().filter(|f| std::path::Path::new(f).starts_with(&dir)).count(), 3, "{:?}", all.files);
    std::fs::remove_dir_all(dir).unwrap();
}

#[test]
fn audit_preset_overrides_each_target_for_one_run_and_keeps_waivers() {
    let dir = project(
        "audit",
        &[
            (
                ".svlang/project.json",
                r#"{
                "targets": {
                    "rtl": {"preset": "soundness", "sources": ["rtl/core.sv"]},
                    "dv": {"preset": "default", "sources": ["dv/tb.sv"]}
                },
                "waivers": [{"rule": "SVL-STY-002", "path": "dv/tb.sv", "line": 2, "reason": "known"}]
            }"#,
            ),
            ("rtl/core.sv", "module core; // TODO rtl\nendmodule\n"),
            ("dv/tb.sv", "module tb; // TODO waived\nlogic a; // TODO dv\nendmodule\n"),
        ],
    );
    let ws = svlang_lint::Workspace::open(&dir).unwrap();
    let todos = |c: &svlang_lint::Checked| rules(c).into_iter().filter(|(id, _)| *id == "SVL-STY-002").count();
    assert_eq!(todos(&ws.check_all_project().unwrap()), 0);
    let audit = ws.check_all_project_with_preset("style").unwrap();
    assert_eq!(todos(&audit), 2, "{:?}", audit.findings);
    assert_eq!(audit.waived, 1);
    assert_eq!(todos(&ws.check_all_project().unwrap()), 0);
    assert_eq!(ws.check_all_project_with_preset("invalid").err().as_deref(), Some("unknown preset 'invalid'"));
    let editor = svlang_lint::EditorOptions {
        config_preference: "editorFirst".into(),
        target: Some("rtl".into()),
        ignore: vec!["SVL-STY-002".into()],
        ..Default::default()
    };
    let pinned = svlang_lint::Workspace::open_with_editor(&dir, &editor).unwrap();
    let checked = pinned.check_all_project_with_preset("style").unwrap();
    assert_eq!(todos(&checked), 0);
    assert_eq!(checked.files.iter().filter(|f| !f.is_empty()).count(), 1);
    std::fs::remove_dir_all(dir).unwrap();
}

#[test]
fn a_workspace_applies_the_project_and_reads_editor_text() {
    let dir = std::env::temp_dir().join(format!("svlang-lint-workspace-{}", std::process::id()));
    std::fs::create_dir_all(dir.join(".svlang-lint")).unwrap();
    std::fs::create_dir_all(dir.join("tb")).unwrap();
    // SVL-STY-002 (a TODO comment, reported at the token after it) is a style
    // rule: off by default, on when the config configures it. The waiver
    // takes out the one reported on line 4.
    std::fs::write(
        dir.join(".svlang-lint/config.json"),
        r#"{"sources": ["tb/top.sv"], "rules": {"SVL-STY-002": {"severity": "ERROR"}},
            "waivers": [{"rule": "SVL-STY-002", "path": "tb/top.sv", "line": 4, "reason": "known"}]}"#,
    )
    .unwrap();
    let top = dir.join("tb/top.sv");
    std::fs::write(&top, "module top; // TODO first\nlogic a;\n// TODO waived\nendmodule\n").unwrap();
    let other = dir.join("tb/other.sv");
    std::fs::write(&other, "module other; // TODO elsewhere\nendmodule\n").unwrap();

    let ws = svlang_lint::Workspace::open(&dir).expect("the project opens");
    assert!(ws.config_file().is_some_and(|f| f.ends_with(".svlang-lint/config.json")));
    let checked = ws.check(&[]).expect("the project checks");
    assert_eq!(rules(&checked), vec![("SVL-STY-002", 2)]);
    assert_eq!(checked.findings[0].severity, svlang_lint::Severity::Error);
    assert_eq!(checked.waived, 1);

    // A file the project does not compile is checked on its own when open.
    let checked = ws.check(std::slice::from_ref(&other)).unwrap();
    assert_eq!(checked.findings.len(), 2);

    // The editor's text stands in for the file: the first TODO moved down a
    // line, and the waived line now holds another.
    svlang::syntax::overlay::set(&top, "module top;\n// TODO moved\nlogic a; // TODO new\nendmodule\n");
    let checked = ws.check(&[]).unwrap();
    svlang::syntax::overlay::clear(&top);
    assert_eq!(rules(&checked), vec![("SVL-STY-002", 3)], "line 4 is waived");
    assert_eq!(rules(&ws.check(&[]).unwrap()), vec![("SVL-STY-002", 2)]);

    let _ = std::fs::remove_dir_all(&dir);
}
