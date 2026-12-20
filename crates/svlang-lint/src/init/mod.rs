//! `--init`: zero-config workspace discovery, topological source ordering,
//! UVM naming inference, and project manifest generation (`.svlang/project.json`,
//! `.svlang-lint/config.json`, `.svlang-lint/config.py`).
//!
//! # Architecture
//! - `discover`: Cycle-safe directory walk, collateral sniffing, UVM detection,
//!   and RTL/DV/FPV target partitioning ([`discover()`]).
//! - `units`: Comment-aware lexical unit summarization and package topological
//!   sorting ([`extract_imported_packages`]).
//! - `emit`: Config/project JSON and Python rendering plus house naming
//!   inference ([`render_project_json`], [`render_config_json`],
//!   [`render_config`], [`infer_naming`]).

mod discover;
mod emit;
mod units;

use std::collections::BTreeMap;
use std::path::PathBuf;

pub use discover::{discover, looks_like_ipxact_text, looks_like_ipxact_xml};
pub use emit::{infer_naming, render_config, render_config_json, render_project_json};
pub use units::extract_imported_packages;

pub(super) const MAX_FILES: usize = 50_000;

/// An auto-discovered or generated build/verification target (`rtl`, `dv`, `dv:<tb>`, `fpv`).
#[derive(Clone, Default, Debug, PartialEq, Eq)]
pub struct ProjectTarget {
    /// Target identifier (e.g. `"rtl"`, `"dv:dma_tb"`, `"fpv"`).
    pub name: String,
    /// Filesystem-safe slug used for generated `.f` filenames.
    pub slug: String,
    /// Target kind (`"rtl"`, `"dv"`, `"fpv"`).
    pub kind: String,
    /// Inferred top module or UVM test name, if any.
    pub top: Option<String>,
    /// Recommended lint preset for this target.
    pub preset: String,
    /// Filelists relative to project root.
    pub filelists_rel: Vec<String>,
    /// Top-level source files relative to project root.
    pub sources_rel: Vec<String>,
    /// Include directories relative to project root.
    pub include_dirs_rel: Vec<String>,
    /// Preprocessor defines for this target.
    pub defines: Vec<String>,
    /// Subtree root relative to project root for per-TB DV clusters.
    pub subtree_rel: Option<String>,
}

/// What `--init` (and zero-config project discovery) found. The `*_rel` lists
/// are relative to `root` (or start with `$UVM_HOME`) and go into the config.
#[derive(Clone, Default, Debug)]
pub struct Discovery {
    /// Canonical project root directory.
    pub root: PathBuf,
    /// Top-level SystemVerilog sources relative to `root`.
    pub sources_rel: Vec<String>,
    /// Usable filelists relative to `root`.
    pub filelists_rel: Vec<String>,
    /// Include directories relative to `root`.
    pub include_dirs_rel: Vec<String>,
    /// Preprocessor defines discovered from build metadata.
    pub defines: Vec<String>,
    /// Library paths relative to `root` (or `$UVM_HOME`).
    pub library_rel: Vec<String>,
    /// File lists found but not readable as they are.
    pub unused_filelists: Vec<String>,
    /// All candidate `.f`/`.F`/`.vc` filelists found in the workspace (relative to `root`).
    pub all_filelists_rel: Vec<String>,
    /// Package name -> canonical defining source path.
    pub package_files: BTreeMap<String, PathBuf>,
    /// Package name -> package names imported by that package.
    pub package_imports: BTreeMap<String, Vec<String>>,
    /// Candidate uninstantiated RTL top modules discovered during scan.
    pub top_modules: Vec<String>,
    /// Candidate `uvm_test` subclasses discovered during scan.
    pub uvm_tests: Vec<String>,
    /// Auto-partitioned RTL, per-testbench DV, and FPV targets.
    pub targets: Vec<ProjectTarget>,
    /// Recommended default target name.
    pub default_target: Option<String>,
    /// Discovered SystemRDL 2.0 (`.rdl`) files relative to `root`.
    pub rdl_files_rel: Vec<String>,
    /// Discovered IEEE 1685 IP-XACT XML (`.ipxact` / `ipxact:`/`spirit:` `.xml`) files relative to `root`.
    pub ipxact_files_rel: Vec<String>,
    /// Discovered Synopsys Design Constraints (`.sdc`) files relative to `root`.
    pub sdc_files_rel: Vec<String>,
    /// Discovered IEEE 1801 UPF / CPF (`.upf`, `.cpf`) files relative to `root`.
    pub upf_files_rel: Vec<String>,
    /// Resolved `uvm_pkg.sv` path when discovered (in-tree, `$UVM_HOME`, or `~/.cache/svlang`).
    pub uvm_pkg_path: Option<PathBuf>,
    /// Where UVM came from, for the config comment / status tooltip.
    pub uvm_note: String,
    /// Total SystemVerilog files scanned.
    pub sv_files: usize,
}

/// A naming target most of the code does not follow by default.
#[derive(Clone, Debug)]
pub struct NamingChoice {
    /// Naming target identifier (e.g. `"UvmDriver"`).
    pub target: String,
    /// The learnt pattern; empty when the target is turned off.
    pub pattern: String,
    /// `true` when no common pattern could be inferred and the check should be disabled.
    pub disable: bool,
    /// Human-readable summary of the class names that led to this choice.
    pub evidence: String,
}

#[cfg(test)]
mod tests {
    use super::emit::ending;
    use super::units::includes;
    use super::*;

    #[test]
    fn endings_as_svlang_lint_groups_them() {
        assert_eq!(ending("axi_bfm"), "_bfm");
        assert_eq!(ending("AxiDriver"), "Driver");
        assert_eq!(ending("driver"), "");
        assert_eq!(ending("_x"), "");
    }

    #[test]
    fn finds_includes() {
        assert_eq!(
            includes("`include \"a.svh\"\n  `include   \"b/c.svh\" // x\n`include FOO"),
            vec!["a.svh".to_string(), "b/c.svh".to_string()]
        );
    }

    #[test]
    fn discover_orders_packages_topologically_and_materializes_pure_rust_json_and_filelist() {
        let dir = std::env::temp_dir().join(format!("svlang-init-topo-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(dir.join("pkg")).unwrap();
        std::fs::create_dir_all(dir.join("inc")).unwrap();
        std::fs::create_dir_all(dir.join("rtl")).unwrap();

        std::fs::write(dir.join("inc/defs.svh"), "typedef logic [7:0] byte_t;\n").unwrap();
        // Alphabetically `a_upper_pkg.sv` comes BEFORE `z_base_pkg.sv`, yet `a_upper_pkg` imports `z_base_pkg`!
        std::fs::write(
            dir.join("pkg/z_base_pkg.sv"),
            "package z_base_pkg;\n  `include \"defs.svh\"\n  localparam int W = 8;\nendpackage\n",
        )
        .unwrap();
        std::fs::write(
            dir.join("pkg/a_upper_pkg.sv"),
            "package a_upper_pkg;\n  import z_base_pkg::*;\n  localparam int W2 = W * 2;\nendpackage\n",
        )
        .unwrap();
        std::fs::write(
            dir.join("rtl/leaf.sv"),
            "module leaf(input logic clk, output logic q); assign q = clk; endmodule\n",
        )
        .unwrap();
        std::fs::write(
            dir.join("rtl/top_soc.sv"),
            "module top_soc(input logic clk, output logic q);\n  import a_upper_pkg::*;\n  leaf u_leaf(.clk(clk), .q(q));\nendmodule\n",
        )
        .unwrap();

        let d = discover(&dir, &[]);
        assert!(d.include_dirs_rel.contains(&"inc".to_string()), "{d:?}");
        assert_eq!(d.top_modules, vec!["top_soc".to_string()]);
        let pos_z = d.sources_rel.iter().position(|s| s == "pkg/z_base_pkg.sv").expect("z_base_pkg");
        let pos_a = d.sources_rel.iter().position(|s| s == "pkg/a_upper_pkg.sv").expect("a_upper_pkg");
        let pos_top = d.sources_rel.iter().position(|s| s == "rtl/top_soc.sv").expect("top_soc");
        assert!(pos_z < pos_a && pos_a < pos_top, "expected z < a < top, got {:?}", d.sources_rel);

        let cone = d.package_cone_for_files(&[dir.join("rtl/top_soc.sv")]);
        let cone_names: Vec<String> =
            cone.iter().filter_map(|p| p.file_name().map(|n| n.to_string_lossy().into_owned())).collect();
        assert_eq!(cone_names, vec!["z_base_pkg.sv", "a_upper_pkg.sv"]);

        // Materialize `svlang.f` and `.svlang-lint/config.json` and verify `project::Config::load` reads them without Python!
        let fl_text = d.render_filelist(&["SYNTHESIS".to_string()]);
        std::fs::write(dir.join("svlang.f"), &fl_text).unwrap();
        std::fs::create_dir_all(dir.join(".svlang-lint")).unwrap();
        let cfg_path = dir.join(".svlang-lint/config.json");
        let cfg_json = render_config_json(&d, &[], Some("soundness"), Some(&["svlang.f".to_string()]));
        std::fs::write(&cfg_path, &cfg_json).unwrap();

        let loaded = crate::project::Config::load(&cfg_path).expect("pure-Rust config.json loads cleanly");
        assert_eq!(loaded.preset.as_deref(), Some("soundness"));
        assert!(!loaded.compile_args.is_empty());

        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn discover_partitions_multi_tb_and_rtl_and_materializes_dot_svlang() {
        let dir = std::env::temp_dir().join(format!("svlang-multi-tb-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(dir.join("rtl")).unwrap();
        std::fs::create_dir_all(dir.join("dv/dma_tb")).unwrap();
        std::fs::create_dir_all(dir.join("dv/pcie_tb")).unwrap();
        std::fs::create_dir_all(dir.join("fpv")).unwrap();
        std::fs::create_dir_all(dir.join("rdl")).unwrap();

        std::fs::write(
            dir.join("rtl/dut_core.sv"),
            "module dut_core(input logic clk, output logic q); assign q = clk; endmodule\n",
        )
        .unwrap();
        // Both TBs intentionally declare `module tb_top` and their own `tb_defs.svh`!
        std::fs::write(dir.join("dv/dma_tb/tb_defs.svh"), "`define TB_ID 1\n").unwrap();
        std::fs::write(
            dir.join("dv/dma_tb/tb_top.sv"),
            "`include \"tb_defs.svh\"\nmodule tb_top; logic clk, q; dut_core u_dut(.clk(clk), .q(q)); endmodule\n",
        )
        .unwrap();
        std::fs::write(dir.join("dv/pcie_tb/tb_defs.svh"), "`define TB_ID 2\n").unwrap();
        std::fs::write(
            dir.join("dv/pcie_tb/tb_top.sv"),
            "`include \"tb_defs.svh\"\nmodule tb_top; logic clk, q; dut_core u_dut(.clk(clk), .q(q)); endmodule\n",
        )
        .unwrap();
        std::fs::write(
            dir.join("fpv/dut_binds.sv"),
            "module dut_sva(input logic clk, input logic q); endmodule\nbind dut_core dut_sva u_sva(.clk(clk), .q(q));\n",
        )
        .unwrap();
        std::fs::write(dir.join("rdl/regs.rdl"), "addrmap regs { reg { field {} en[0:0]; } ctrl @ 0x0; };\n").unwrap();

        let d = discover(&dir, &[]);
        let target_names: Vec<&str> = d.targets.iter().map(|t| t.name.as_str()).collect();
        assert_eq!(target_names, vec!["rtl", "dv:dma_tb", "dv:pcie_tb", "fpv"]);
        assert_eq!(d.rdl_files_rel, vec!["rdl/regs.rdl".to_string()]);

        // Verify sibling include dirs do not bleed between `dv:dma_tb` and `dv:pcie_tb`.
        let dma_t = d.target_named("dv:dma_tb").unwrap();
        assert!(dma_t.include_dirs_rel.iter().any(|i| i == "dv/dma_tb"));
        assert!(!dma_t.include_dirs_rel.iter().any(|i| i == "dv/pcie_tb"));

        // Materialize `.svlang/` and verify `Config::load` parses `.svlang/project.json` with `auto_discover == false`.
        let created = d.materialize_svlang_dir(&[], None, &[]).unwrap();
        assert!(created.iter().any(|p| p.ends_with(".svlang/project.json")));
        assert!(created.iter().any(|p| p.ends_with(".svlang/generated/rtl.f")));
        assert!(created.iter().any(|p| p.ends_with(".svlang/generated/dv_dma_tb.f")));
        assert!(created.iter().any(|p| p.ends_with(".svlang/generated/dv_pcie_tb.f")));
        assert!(created.iter().any(|p| p.ends_with(".svlang/generated/fpv.f")));

        let cfg = crate::project::Config::load(&dir.join(".svlang/project.json")).unwrap();
        assert!(!cfg.auto_discover);
        assert_eq!(cfg.targets.len(), 4);
        assert_eq!(cfg.target_for_file(&dir.join("dv/pcie_tb/tb_top.sv")).map(|t| t.name.as_str()), Some("dv:pcie_tb"));

        let _ = std::fs::remove_dir_all(&dir);
    }

    #[cfg(unix)]
    #[test]
    fn discover_breaks_cyclic_directory_symlinks_and_detects_uppercase_ipxact() {
        let dir = std::env::temp_dir().join(format!("svlang-init-symcycle-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(dir.join("rtl")).unwrap();
        std::fs::write(dir.join("rtl/top.sv"), "module top; endmodule\n").unwrap();
        std::fs::write(dir.join("rtl/REGS.IPXACT"), "<ipxact:memoryMap/>\n").unwrap();
        std::os::unix::fs::symlink(&dir, dir.join("rtl/loop")).unwrap();

        let d = discover(&dir, &[]);
        assert_eq!(d.sv_files, 1);
        assert_eq!(d.ipxact_files_rel, vec!["rtl/REGS.IPXACT".to_string()]);
        let _ = std::fs::remove_dir_all(&dir);
    }
}
