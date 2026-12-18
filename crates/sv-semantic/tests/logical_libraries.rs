//! Integration tests for persistent multi-library compilation artifacts
//! (`LogicalLibraryStore`), separate analyze -> elaborate flows, cross-library
//! symbol/package/module resolution, and transitive dependency invalidation.

use std::fs;
use std::path::PathBuf;

use sv_semantic::{LibraryDepKind, LogicalLibraryStore};
use sv_syntax::Options;

fn scratch_dir(tag: &str) -> PathBuf {
    let dir = std::env::temp_dir().join(format!("svlang-logical-libs-{}-{tag}", std::process::id()));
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

#[test]
fn logical_library_store_separate_analyze_persist_reload_and_elaborate() {
    let dir = scratch_dir("three-step-flow");
    let src_dir = dir.join("src");
    let store_dir = dir.join("libstore");
    fs::create_dir_all(src_dir.join("rtl")).unwrap();
    fs::create_dir_all(src_dir.join("vip")).unwrap();
    fs::create_dir_all(src_dir.join("tb")).unwrap();

    let rtl_pkg_path = src_dir.join("rtl/rtl_pkg.sv");
    let rtl_alu_path = src_dir.join("rtl/alu.sv");
    let vip_pkg_path = src_dir.join("vip/vip_pkg.sv");
    let vip_mon_path = src_dir.join("vip/alu_mon.sv");
    let tb_top_path = src_dir.join("tb/tb_top.sv");

    fs::write(
        &rtl_pkg_path,
        "package rtl_pkg;\n\
           localparam int DATA_W = 16;\n\
           localparam int BIAS = 8;\n\
         endpackage\n",
    )
    .unwrap();

    fs::write(
        &rtl_alu_path,
        "module alu\n\
           import rtl_pkg::*;\n\
           #(parameter int WIDTH = DATA_W, parameter int STAGE_SUM = DATA_W + BIAS)\n\
           (input logic [WIDTH-1:0] a, output logic [WIDTH-1:0] y);\n\
           assign y = a;\n\
         endmodule\n",
    )
    .unwrap();

    fs::write(
        &vip_pkg_path,
        "package vip_pkg;\n\
           import rtl_pkg::*;\n\
           localparam int TAG_W = DATA_W + 4;\n\
         endpackage\n",
    )
    .unwrap();

    fs::write(
        &vip_mon_path,
        "module alu_mon\n\
           import vip_pkg::*;\n\
           #(parameter int MON_W = TAG_W)\n\
           (input logic [MON_W-1:0] obs);\n\
         endmodule\n",
    )
    .unwrap();

    fs::write(
        &tb_top_path,
        "module tb_top;\n\
           import rtl_pkg::*;\n\
           import vip_pkg::*;\n\
           logic [DATA_W-1:0] a, y;\n\
           logic [TAG_W-1:0] obs;\n\
           alu u_alu (.a(a), .y(y));\n\
           alu_mon u_mon (.obs(obs));\n\
         endmodule\n",
    )
    .unwrap();

    // Step 1: Analyze each logical library separately and persist to disk.
    let opts = Options::default();
    let mut store = LogicalLibraryStore::new(&store_dir);
    store.set_search_order(["work", "rtl_lib", "vip_lib"]);
    store.analyze_file("rtl_lib", &rtl_pkg_path, &opts).unwrap();
    store.analyze_file("rtl_lib", &rtl_alu_path, &opts).unwrap();
    store.analyze_file("vip_lib", &vip_pkg_path, &opts).unwrap();
    store.analyze_file("vip_lib", &vip_mon_path, &opts).unwrap();
    store.analyze_file("work", &tb_top_path, &opts).unwrap();
    assert_eq!(store.analyze_misses(), 5);
    assert_eq!(store.analyze_hits(), 0);
    assert_eq!(store.libraries(), vec!["rtl_lib", "vip_lib", "work"]);

    // Verify cross-library dependency graph edges before persistence.
    let deps = store.dependency_graph();
    assert!(deps.iter().any(|e| {
        e.from_library == "vip_lib"
            && e.to_library == "rtl_lib"
            && e.kind == LibraryDepKind::PackageImport
            && e.symbol == "rtl_pkg"
    }));
    assert!(deps.iter().any(|e| {
        e.from_library == "work"
            && e.to_library == "rtl_lib"
            && e.kind == LibraryDepKind::CellInstantiation
            && e.symbol == "alu"
    }));
    assert!(deps.iter().any(|e| {
        e.from_library == "work"
            && e.to_library == "vip_lib"
            && e.kind == LibraryDepKind::CellInstantiation
            && e.symbol == "alu_mon"
    }));

    store.save().unwrap();
    assert!(store_dir.join("manifest.svlib").is_file());
    assert!(store_dir.join("libraries/rtl_lib.svlib").is_file());
    assert!(store_dir.join("libraries/vip_lib.svlib").is_file());
    assert!(store_dir.join("libraries/work.svlib").is_file());

    // Step 2: Reload the logical library store in a fresh session and elaborate.
    let mut reloaded = LogicalLibraryStore::load(&store_dir).unwrap();
    assert_eq!(reloaded.libraries(), vec!["rtl_lib", "vip_lib", "work"]);
    assert_eq!(reloaded.dependency_graph(), deps);
    assert!(reloaded.detect_stale_units().is_empty());

    let elab = reloaded.elaborate(&["tb_top".into()], &["work", "rtl_lib", "vip_lib"], &[]).unwrap();
    assert!(elab.diags.is_empty(), "unexpected elaboration diags: {:?}", elab.diags);
    let d = &elab.design;
    assert_eq!(d.instance(d.instance_by_path("tb_top").unwrap()).library, "work");
    assert_eq!(d.instance(d.instance_by_path("tb_top.u_alu").unwrap()).library, "rtl_lib");
    assert_eq!(d.instance(d.instance_by_path("tb_top.u_mon").unwrap()).library, "vip_lib");
    assert_eq!(param_i128(d, "tb_top.u_alu", "WIDTH"), 16);
    assert_eq!(param_i128(d, "tb_top.u_alu", "STAGE_SUM"), 24);
    assert_eq!(param_i128(d, "tb_top.u_mon", "MON_W"), 20);

    fs::remove_dir_all(&dir).ok();
}

#[test]
fn logical_library_store_invalidation_and_refresh_on_source_and_header_edits() {
    let dir = scratch_dir("invalidation-refresh");
    let inc_dir = dir.join("inc");
    let src_dir = dir.join("src");
    let store_dir = dir.join("libstore");
    fs::create_dir_all(&inc_dir).unwrap();
    fs::create_dir_all(&src_dir).unwrap();

    let hdr_path = inc_dir.join("rtl_defs.svh");
    let rtl_pkg_path = src_dir.join("rtl_pkg.sv");
    let rtl_alu_path = src_dir.join("alu.sv");
    let vip_pkg_path = src_dir.join("vip_pkg.sv");
    let tb_top_path = src_dir.join("tb_top.sv");

    fs::write(&hdr_path, "`define BASE_W 12\n").unwrap();
    fs::write(
        &rtl_pkg_path,
        "`include \"rtl_defs.svh\"\n\
         package rtl_pkg;\n\
           localparam int DATA_W = `BASE_W;\n\
         endpackage\n",
    )
    .unwrap();
    fs::write(
        &rtl_alu_path,
        "module alu\n\
           import rtl_pkg::*;\n\
           #(parameter int WIDTH = DATA_W)\n\
           (input logic [WIDTH-1:0] d, output logic [WIDTH-1:0] q);\n\
           assign q = d;\n\
         endmodule\n",
    )
    .unwrap();
    fs::write(
        &vip_pkg_path,
        "package vip_pkg;\n\
           import rtl_pkg::*;\n\
           localparam int SCORE_W = DATA_W + 2;\n\
         endpackage\n",
    )
    .unwrap();
    fs::write(
        &tb_top_path,
        "module tb_top;\n\
           import rtl_pkg::*;\n\
           import vip_pkg::*;\n\
           localparam int TB_SCORE_W = SCORE_W;\n\
           logic [DATA_W-1:0] d, q;\n\
           alu u_alu (.d(d), .q(q));\n\
         endmodule\n",
    )
    .unwrap();

    let opts = Options { include_dirs: vec![inc_dir.clone()], ..Options::default() };
    let mut store = LogicalLibraryStore::new(&store_dir);
    store.set_search_order(["work", "rtl_lib", "vip_lib"]);
    store.analyze_file("rtl_lib", &rtl_pkg_path, &opts).unwrap();
    store.analyze_file("rtl_lib", &rtl_alu_path, &opts).unwrap();
    store.analyze_file("vip_lib", &vip_pkg_path, &opts).unwrap();
    store.analyze_file("work", &tb_top_path, &opts).unwrap();

    // Re-analyzing unchanged units hits cache.
    store.analyze_file("rtl_lib", &rtl_pkg_path, &opts).unwrap();
    store.analyze_file("work", &tb_top_path, &opts).unwrap();
    assert_eq!(store.analyze_hits(), 2);

    store.save().unwrap();

    // Mutate included header `rtl_defs.svh`: must transitively invalidate rtl_pkg, alu, vip_pkg, tb_top.
    fs::write(&hdr_path, "`define BASE_W 24\n").unwrap();
    let mut reloaded = LogicalLibraryStore::load(&store_dir).unwrap();
    let stale = reloaded.detect_stale_units();
    assert!(stale.iter().any(|(lib, p)| lib == "rtl_lib" && p.ends_with("rtl_pkg.sv")));
    assert!(stale.iter().any(|(lib, p)| lib == "rtl_lib" && p.ends_with("alu.sv")));
    assert!(stale.iter().any(|(lib, p)| lib == "vip_lib" && p.ends_with("vip_pkg.sv")));
    assert!(stale.iter().any(|(lib, p)| lib == "work" && p.ends_with("tb_top.sv")));

    let elab = reloaded.elaborate(&["tb_top".into()], &["work", "rtl_lib", "vip_lib"], &[]).unwrap();
    assert!(elab.diags.is_empty(), "unexpected diags after header refresh: {:?}", elab.diags);
    assert_eq!(param_i128(&elab.design, "tb_top.u_alu", "WIDTH"), 24);
    assert_eq!(param_i128(&elab.design, "tb_top", "TB_SCORE_W"), 26);

    // Explicitly invalidate `rtl_pkg.sv` and edit it directly to DATA_W = 40.
    let inv = reloaded.invalidate_unit("rtl_lib", &rtl_pkg_path);
    assert!(inv.iter().any(|(lib, p)| lib == "work" && p.ends_with("tb_top.sv")));
    fs::write(
        &rtl_pkg_path,
        "`include \"rtl_defs.svh\"\n\
         package rtl_pkg;\n\
           localparam int DATA_W = `BASE_W + 16;\n\
         endpackage\n",
    )
    .unwrap();
    let elab2 = reloaded.elaborate(&["tb_top".into()], &["work", "rtl_lib", "vip_lib"], &[]).unwrap();
    assert!(elab2.diags.is_empty(), "unexpected diags after source refresh: {:?}", elab2.diags);
    assert_eq!(param_i128(&elab2.design, "tb_top.u_alu", "WIDTH"), 40);
    assert_eq!(param_i128(&elab2.design, "tb_top", "TB_SCORE_W"), 42);

    fs::remove_dir_all(&dir).ok();
}

#[test]
fn logical_library_store_cross_library_symbol_resolution_and_manifest_integrity() {
    let dir = scratch_dir("multiview-integrity");
    let store_dir = dir.join("libstore");
    let opts = Options::default();

    let mut store = LogicalLibraryStore::new(&store_dir);
    store
        .analyze_source(
            "rtl_lib",
            "rtl/leaf.sv",
            "module leaf #(parameter int IMPL_ID = 101) (input logic a, output logic y);\n\
               assign y = a;\n\
             endmodule\n",
            &opts,
        )
        .unwrap();
    store
        .analyze_source(
            "gate_lib",
            "gate/leaf.sv",
            "module leaf #(parameter int IMPL_ID = 202) (input logic a, output logic y);\n\
               assign y = ~a;\n\
             endmodule\n",
            &opts,
        )
        .unwrap();
    store
        .analyze_source(
            "work",
            "tb/top.sv",
            "module top (input logic a, output logic y0, output logic y1);\n\
               leaf u0 (.a(a), .y(y0));\n\
               leaf u1 (.a(a), .y(y1));\n\
             endmodule\n\
             config cfg_split;\n\
               design work.top;\n\
               default liblist rtl_lib work;\n\
               instance top.u1 use gate_lib.leaf;\n\
             endconfig\n",
            &opts,
        )
        .unwrap();

    // Symbol resolution honors preferred library and explicit search order.
    assert_eq!(store.resolve_symbol(Some("gate_lib"), "leaf", &["rtl_lib"]).unwrap().library, "gate_lib");
    assert_eq!(store.resolve_symbol(None, "leaf", &["rtl_lib", "gate_lib"]).unwrap().library, "rtl_lib");
    assert_eq!(store.resolve_symbol(None, "leaf", &["gate_lib", "rtl_lib"]).unwrap().library, "gate_lib");

    store.save().unwrap();

    // Reload virtual snapshot-backed libraries in a fresh store and elaborate both default and config views.
    let mut reloaded = LogicalLibraryStore::load(&store_dir).unwrap();
    let elab_rtl = reloaded.elaborate(&["top".into()], &["work", "rtl_lib", "gate_lib"], &[]).unwrap();
    assert!(elab_rtl.diags.is_empty());
    assert_eq!(param_i128(&elab_rtl.design, "top.u0", "IMPL_ID"), 101);
    assert_eq!(param_i128(&elab_rtl.design, "top.u1", "IMPL_ID"), 101);

    let elab_cfg = reloaded.elaborate(&["cfg_split".into()], &["work", "rtl_lib", "gate_lib"], &[]).unwrap();
    assert!(elab_cfg.diags.is_empty());
    assert_eq!(param_i128(&elab_cfg.design, "top.u0", "IMPL_ID"), 101);
    assert_eq!(param_i128(&elab_cfg.design, "top.u1", "IMPL_ID"), 202);
    assert_eq!(elab_cfg.design.instance(elab_cfg.design.instance_by_path("top.u0").unwrap()).library, "rtl_lib");
    assert_eq!(elab_cfg.design.instance(elab_cfg.design.instance_by_path("top.u1").unwrap()).library, "gate_lib");

    // Corrupt manifest checksum -> load must fail cleanly with InvalidData.
    let manifest_path = store_dir.join("manifest.svlib");
    let corrupted = fs::read_to_string(&manifest_path).unwrap().replace("rtl_lib", "corrupt");
    fs::write(&manifest_path, corrupted).unwrap();
    assert!(LogicalLibraryStore::load(&store_dir).is_err());

    fs::remove_dir_all(&dir).ok();
}
