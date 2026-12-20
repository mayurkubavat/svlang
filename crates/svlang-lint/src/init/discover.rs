//! Directory scanning, collateral sniffing, UVM library detection, and
//! multi-target (RTL / DV / FPV) workspace partitioning.

use std::collections::{BTreeMap, BTreeSet, HashSet};
use std::path::{Path, PathBuf};

use super::emit::{infer_naming, json_escape, json_str_array};
use super::units::{extract_imported_packages, includes, order_top_sources, summarize_unit, UnitSummary};
use super::{Discovery, NamingChoice, ProjectTarget, MAX_FILES};

fn skip_dir(name: &str) -> bool {
    const SKIP: [&str; 19] = [
        "build",
        "node_modules",
        "work",
        "sim_build",
        "xcelium.d",
        "csrc",
        "simv.daidir",
        "__pycache__",
        "INCA_libs",
        "obj_dir",
        "target",
        "out",
        "dist",
        "references",
        "corpus",
        "third_party",
        "vendor",
        "venv",
        "informal_work",
    ];
    // .git, .svlang-lint, editor folders.
    name.starts_with('.') || SKIP.contains(&name) || name.starts_with("build-") || name.starts_with("cmake-build")
}

fn rel(p: &Path, root: &Path) -> String {
    match p.strip_prefix(root) {
        Ok(r) if !r.as_os_str().is_empty() => r.to_string_lossy().replace('\\', "/"),
        Ok(_) => ".".into(),
        Err(_) => p.to_string_lossy().replace('\\', "/"),
    }
}

#[derive(Default)]
struct CollateralsWalk {
    rdl: Vec<PathBuf>,
    ipxact: Vec<PathBuf>,
    sdc: Vec<PathBuf>,
    upf: Vec<PathBuf>,
}

/// Returns `true` when the leading bytes of an XML file look like an IEEE 1685
/// IP-XACT (`ipxact:` or `spirit:`) component or memoryMap document.
pub fn looks_like_ipxact_text(head: &str) -> bool {
    head.contains("<ipxact:")
        || head.contains("<spirit:")
        || head.contains("xmlns:ipxact")
        || head.contains("xmlns:spirit")
        || (head.contains("<component") && head.contains("<memoryMaps"))
}

/// Sniffs the first 4 KiB of `p` to determine whether an `.xml` file is IP-XACT.
pub fn looks_like_ipxact_xml(p: &Path) -> bool {
    use std::io::Read;
    let Ok(mut f) = std::fs::File::open(p) else { return false };
    let mut buf = [0u8; 4096];
    let n = f.read(&mut buf).unwrap_or(0);
    let head = String::from_utf8_lossy(&buf[..n]);
    looks_like_ipxact_text(&head)
}

fn walk(
    dir: &Path,
    sv: &mut Vec<PathBuf>,
    lists: &mut Vec<PathBuf>,
    cols: &mut CollateralsWalk,
    visited: &mut HashSet<PathBuf>,
) {
    let canon = std::fs::canonicalize(dir).unwrap_or_else(|_| dir.to_path_buf());
    if !visited.insert(canon) {
        return;
    }
    let Ok(rd) = std::fs::read_dir(dir) else { return };
    let mut entries: Vec<PathBuf> = rd.flatten().map(|e| e.path()).collect();
    entries.sort();
    for p in entries {
        if sv.len() >= MAX_FILES {
            return;
        }
        if p.is_dir() {
            if !p.file_name().is_some_and(|n| skip_dir(&n.to_string_lossy())) {
                walk(&p, sv, lists, cols, visited);
            }
            continue;
        }
        match p.extension().and_then(|e| e.to_str()) {
            Some("sv" | "svh" | "v" | "vh" | "svi" | "svp") => sv.push(p),
            Some("f" | "F" | "vc") => lists.push(p),
            Some("rdl" | "RDL") => cols.rdl.push(p),
            Some("ipxact" | "IPXACT") => cols.ipxact.push(p),
            Some("xml" | "XML") => {
                if looks_like_ipxact_xml(&p) {
                    cols.ipxact.push(p);
                }
            }
            Some("sdc" | "SDC") => cols.sdc.push(p),
            Some("upf" | "UPF" | "cpf" | "CPF") => cols.upf.push(p),
            _ => {}
        }
    }
}

fn discover_cached_uvm_src() -> Option<PathBuf> {
    let cache_base = std::env::var_os("XDG_CACHE_HOME")
        .map(PathBuf::from)
        .or_else(|| std::env::var_os("HOME").map(|h| PathBuf::from(h).join(".cache")))?;
    let rd = std::fs::read_dir(cache_base.join("svlang")).ok()?;
    let mut dirs: Vec<PathBuf> = rd
        .flatten()
        .map(|e| e.path())
        .filter(|p| p.file_name().and_then(|n| n.to_str()).is_some_and(|n| n.starts_with("uvm-core")))
        .collect();
    dirs.sort();
    dirs.reverse();
    dirs.into_iter().map(|d| d.join("src")).find(|src| src.join("uvm_pkg.sv").is_file())
}

/// Checks `.slang/server.json` (`"build": "<path.f>"`) or `.dvt/default.build` for existing project flags.
fn discover_external_tool_build(root: &Path, d: &mut Discovery) {
    let slang_cfg = root.join(".slang/server.json");
    if slang_cfg.is_file() {
        if let Ok(txt) = std::fs::read_to_string(&slang_cfg) {
            if let Ok(j) = crate::json::parse(&txt) {
                if let Some(b) = j.get("build").as_str().map(str::trim).filter(|s| !s.is_empty()) {
                    let cand = if Path::new(b).is_relative() { root.join(b) } else { PathBuf::from(b) };
                    if cand.is_file() && usable_filelist(&cand) {
                        let r = rel(&cand.canonicalize().unwrap_or(cand), root);
                        if !d.filelists_rel.contains(&r) {
                            d.filelists_rel.push(r);
                        }
                    }
                }
            }
        }
    }
    if d.filelists_rel.is_empty() {
        let dvt_build = root.join(".dvt/default.build");
        if dvt_build.is_file() {
            if let Ok(txt) = std::fs::read_to_string(&dvt_build) {
                let filtered: Vec<String> = txt
                    .lines()
                    .map(str::trim)
                    .filter(|l| !l.is_empty() && !l.starts_with('#') && !l.starts_with("//") && !l.starts_with("+dvt_"))
                    .flat_map(|l| l.split_whitespace().map(String::from))
                    .collect();
                if !filtered.is_empty() {
                    let fl = svlang::source::FileList::read_args(
                        &filtered,
                        root,
                        svlang::source::Dialect::Any,
                        &svlang::source::ProcessEnv,
                    );
                    if !fl.has_errors() && !fl.sources.is_empty() {
                        for inc in fl.include_dir_paths() {
                            let r = rel(&inc, root);
                            if !d.include_dirs_rel.contains(&r) {
                                d.include_dirs_rel.push(r);
                            }
                        }
                        for def in fl.preprocessor_defines() {
                            if !d.defines.contains(&def) {
                                d.defines.push(def);
                            }
                        }
                        for src in &fl.sources {
                            let r = rel(&src.value, root);
                            if !d.sources_rel.contains(&r) {
                                d.sources_rel.push(r);
                            }
                        }
                    }
                }
            }
        }
    }
}

/// A file list the native front end reads (relative to itself, as the
/// config's file lists are read) and that names a source.
fn usable_filelist(f: &Path) -> bool {
    let l = f.display().to_string();
    let cwd = f.parent().unwrap_or(Path::new("."));
    let fl = svlang::source::FileList::read_args(
        ["-F", l.as_str()],
        cwd,
        svlang::source::Dialect::Any,
        &svlang::source::ProcessEnv,
    );
    !fl.has_errors() && !fl.sources.is_empty()
}

fn sanitize_slug(s: &str) -> String {
    let mut out = String::with_capacity(s.len());
    for ch in s.chars() {
        if ch.is_ascii_alphanumeric() {
            out.push(ch.to_ascii_lowercase());
        } else if !out.ends_with('_') {
            out.push('_');
        }
    }
    let trimmed = out.trim_matches('_');
    if trimmed.is_empty() {
        "target".into()
    } else {
        trimmed.to_string()
    }
}

fn is_dv_dir_segment(seg: &str) -> bool {
    let low = seg.to_ascii_lowercase();
    matches!(
        low.as_str(),
        "dv" | "tb" | "verif" | "verification" | "testbench" | "testbenches" | "tests" | "uvm" | "vip" | "bfm"
    ) || low.ends_with("_tb")
        || low.starts_with("tb_")
}

fn is_fpv_dir_segment(seg: &str) -> bool {
    let low = seg.to_ascii_lowercase();
    matches!(low.as_str(), "fpv" | "formal" | "sva" | "props" | "properties")
        || low.ends_with("_fpv")
        || low.starts_with("fpv_")
        || low.ends_with("_sva")
}

/// Identifies a distinct testbench cluster key `(cluster_name, subtree_rel)` for multi-TB repos,
/// e.g. `dv/dma_tb/env.sv` -> `Some(("dma_tb", "dv/dma_tb"))` or `pcie_tb/tb_top.sv` -> `Some(("pcie_tb", "pcie_tb"))`.
fn dv_cluster_for_rel(rel_path: &str) -> Option<(String, String)> {
    const GENERIC_SUBDIRS: &[&str] = &[
        "agents",
        "agent",
        "env",
        "envs",
        "seq",
        "seqs",
        "sequences",
        "tests",
        "test",
        "include",
        "inc",
        "pkg",
        "pkgs",
        "common",
        "shared",
        "vip",
        "bfm",
        "ral",
        "cov",
        "coverage",
        "scoreboard",
        "scb",
        "monitors",
        "drivers",
        "src",
        "sv",
    ];
    let parts: Vec<&str> = rel_path.split('/').filter(|s| !s.is_empty()).collect();
    if parts.len() >= 3 {
        let p0 = parts[0].to_ascii_lowercase();
        if matches!(p0.as_str(), "dv" | "tb" | "verif" | "verification" | "testbench" | "testbenches" | "sim") {
            let sub = parts[1];
            let sub_low = sub.to_ascii_lowercase();
            if !GENERIC_SUBDIRS.contains(&sub_low.as_str()) {
                return Some((sub.to_string(), format!("{}/{}", parts[0], sub)));
            }
        }
    }
    if parts.len() >= 2 {
        let p0 = parts[0];
        let p0_low = p0.to_ascii_lowercase();
        if p0_low.ends_with("_tb") || p0_low.starts_with("tb_") {
            return Some((p0.to_string(), p0.to_string()));
        }
    }
    None
}

fn classify_unit_role(rel_path: &str, sum: &UnitSummary) -> &'static str {
    let parts: Vec<&str> = rel_path.split('/').collect();
    let dir_parts = if parts.len() > 1 { &parts[..parts.len() - 1] } else { &[][..] };
    let stem = Path::new(rel_path).file_stem().map(|s| s.to_string_lossy().to_ascii_lowercase()).unwrap_or_default();

    let in_fpv_dir = dir_parts.iter().any(|s| is_fpv_dir_segment(s));
    let in_dv_dir = dir_parts.iter().any(|s| is_dv_dir_segment(s));
    let imports_uvm = sum.imports.iter().any(|p| p == "uvm_pkg" || p.starts_with("uvm_"));

    if in_fpv_dir
        || ((sum.has_bind || sum.has_checker) && !sum.has_class && !imports_uvm && !sum.calls_run_test && !in_dv_dir)
    {
        return "fpv";
    }
    if in_dv_dir
        || sum.has_program
        || sum.has_class
        || imports_uvm
        || sum.calls_run_test
        || !sum.uvm_tests.is_empty()
        || stem == "tb_top"
        || stem == "tb"
        || stem.ends_with("_tb")
        || stem.ends_with("_tb_top")
    {
        return "dv";
    }
    "rtl"
}

fn build_filelist_targets(d: &mut Discovery) {
    let multi = d.filelists_rel.len() > 1;
    for fl in &d.filelists_rel {
        let stem =
            Path::new(fl).file_stem().map(|s| s.to_string_lossy().into_owned()).unwrap_or_else(|| "project".into());
        let low = stem.to_ascii_lowercase();
        let (kind, preset) = if matches!(low.as_str(), "rtl" | "design" | "synth" | "dut") || low.starts_with("rtl_") {
            ("rtl", "soundness")
        } else if low.contains("fpv") || low.contains("formal") {
            ("fpv", "formal-ready")
        } else {
            ("dv", "default")
        };
        let name = if !multi || low == kind { kind.to_string() } else { format!("{kind}:{stem}") };
        let slug = sanitize_slug(&name);
        let subtree_rel =
            Path::new(fl).parent().map(|p| p.to_string_lossy().into_owned()).filter(|s| !s.is_empty() && s != ".");
        d.targets.push(ProjectTarget {
            name,
            slug,
            kind: kind.to_string(),
            top: None,
            preset: preset.to_string(),
            filelists_rel: vec![fl.clone()],
            sources_rel: Vec::new(),
            include_dirs_rel: Vec::new(),
            defines: d.defines.clone(),
            subtree_rel,
        });
    }
    d.default_target = d.targets.first().map(|t| t.name.clone());
}

fn build_discovered_targets(
    d: &mut Discovery,
    ordered_all: &[PathBuf],
    summaries: &BTreeMap<PathBuf, UnitSummary>,
    uvm_pkg: &str,
    uvm_inc: &str,
) {
    let mut rtl_files: Vec<PathBuf> = Vec::new();
    let mut dv_files: Vec<PathBuf> = Vec::new();
    let mut fpv_files: Vec<PathBuf> = Vec::new();

    for f in ordered_all {
        let r = rel(f, &d.root);
        let role = summaries.get(f).map_or("rtl", |s| classify_unit_role(&r, s));
        match role {
            "fpv" => fpv_files.push(f.clone()),
            "dv" => dv_files.push(f.clone()),
            _ => rtl_files.push(f.clone()),
        }
    }

    // Group discovered include_dirs by cluster subtree so sibling testbenches never leak private headers.
    let user_incs: Vec<String> = d.include_dirs_rel.iter().filter(|inc| inc.as_str() != uvm_inc).cloned().collect();

    let rtl_inc_dirs: Vec<String> = user_incs
        .iter()
        .filter(|inc| !inc.split('/').any(|seg| is_dv_dir_segment(seg) || is_fpv_dir_segment(seg)))
        .cloned()
        .collect();

    // 1. Pure synthesizable RTL target (when RTL sources exist).
    if !rtl_files.is_empty() {
        let ordered_rtl = order_top_sources(&rtl_files, summaries, &d.package_files);
        let mut rtl_mods = BTreeSet::new();
        let mut rtl_inst = BTreeSet::new();
        for f in &ordered_rtl {
            if let Some(s) = summaries.get(f) {
                rtl_mods.extend(s.modules.iter().cloned());
                rtl_inst.extend(s.instantiated_modules.iter().cloned());
            }
        }
        let rtl_top = rtl_mods.iter().find(|m| !rtl_inst.contains(*m)).or_else(|| rtl_mods.iter().next()).cloned();
        d.targets.push(ProjectTarget {
            name: "rtl".into(),
            slug: "rtl".into(),
            kind: "rtl".into(),
            top: rtl_top,
            preset: "soundness".into(),
            filelists_rel: Vec::new(),
            sources_rel: ordered_rtl.iter().map(|f| rel(f, &d.root)).collect(),
            include_dirs_rel: rtl_inc_dirs.clone(),
            defines: d.defines.clone(),
            subtree_rel: None,
        });
    }

    // 2. DV target(s): detect multiple separate testbenches by cluster subtrees or distinct uninstantiated TB tops.
    if !dv_files.is_empty() {
        let mut clusters: BTreeMap<String, (String, Vec<PathBuf>)> = BTreeMap::new();
        let mut shared_dv: Vec<PathBuf> = Vec::new();
        for f in &dv_files {
            let r = rel(f, &d.root);
            if let Some((cname, cprefix)) = dv_cluster_for_rel(&r) {
                clusters.entry(cname).or_insert_with(|| (cprefix, Vec::new())).1.push(f.clone());
            } else {
                shared_dv.push(f.clone());
            }
        }

        let make_dv_sources = |extra_dv: &[PathBuf]| -> (Vec<String>, bool) {
            let mut combined: Vec<PathBuf> = rtl_files.clone();
            for f in extra_dv {
                if !combined.contains(f) {
                    combined.push(f.clone());
                }
            }
            let ordered = order_top_sources(&combined, summaries, &d.package_files);
            let needs_uvm = ordered.iter().any(|f| {
                summaries.get(f).is_some_and(|s| {
                    s.imports.iter().any(|p| p == "uvm_pkg") || !s.uvm_tests.is_empty() || s.calls_run_test
                })
            }) || !uvm_pkg.is_empty();
            let mut srcs = Vec::new();
            if needs_uvm && !uvm_pkg.is_empty() {
                srcs.push(uvm_pkg.to_string());
            }
            srcs.extend(ordered.iter().map(|f| rel(f, &d.root)));
            (srcs, needs_uvm)
        };

        if clusters.len() >= 2 {
            // Multiple directory-isolated testbenches (e.g. `dv/dma_tb` + `dv/pcie_tb`).
            let all_cluster_prefixes: Vec<String> = clusters.values().map(|(p, _)| p.clone()).collect();
            for (cname, (cprefix, cfiles)) in &clusters {
                let mut dv_unit_set = shared_dv.clone();
                dv_unit_set.extend(cfiles.iter().cloned());
                let (srcs, needs_uvm) = make_dv_sources(&dv_unit_set);

                let mut incs = Vec::new();
                if needs_uvm && !uvm_inc.is_empty() {
                    incs.push(uvm_inc.to_string());
                }
                for inc in &user_incs {
                    let belongs_to_other_cluster = all_cluster_prefixes.iter().any(|other_p| {
                        other_p != cprefix && (inc == other_p || inc.starts_with(&format!("{other_p}/")))
                    });
                    if !belongs_to_other_cluster && !incs.contains(inc) {
                        incs.push(inc.clone());
                    }
                }
                // Ensure the cluster's own directory is in `+incdir+` if headers exist inside it.
                if d.root.join(cprefix).is_dir() && !incs.contains(cprefix) {
                    incs.push(cprefix.clone());
                }

                let mut c_mods = BTreeSet::new();
                let mut c_inst = BTreeSet::new();
                for f in cfiles {
                    if let Some(s) = summaries.get(f) {
                        c_mods.extend(s.modules.iter().cloned());
                        c_inst.extend(s.instantiated_modules.iter().cloned());
                    }
                }
                let tb_top = c_mods.iter().find(|m| !c_inst.contains(*m)).or_else(|| c_mods.iter().next()).cloned();
                let tname = format!("dv:{cname}");
                d.targets.push(ProjectTarget {
                    slug: sanitize_slug(&tname),
                    name: tname,
                    kind: "dv".into(),
                    top: tb_top,
                    preset: "default".into(),
                    filelists_rel: Vec::new(),
                    sources_rel: srcs,
                    include_dirs_rel: incs,
                    defines: d.defines.clone(),
                    subtree_rel: Some(cprefix.clone()),
                });
            }
        } else {
            // Check if a flat DV folder holds >= 2 distinct uninstantiated TB top-module files.
            let mut all_inst = BTreeSet::new();
            for s in summaries.values() {
                all_inst.extend(s.instantiated_modules.iter().cloned());
            }
            let mut dv_top_files: Vec<(String, PathBuf)> = Vec::new();
            let mut non_top_dv: Vec<PathBuf> = Vec::new();
            for f in &dv_files {
                let top_mod = summaries.get(f).and_then(|s| {
                    if !s.packages.is_empty() || s.modules.is_empty() {
                        None
                    } else {
                        s.modules.iter().find(|m| !all_inst.contains(*m)).cloned()
                    }
                });
                if let Some(tm) = top_mod {
                    dv_top_files.push((tm, f.clone()));
                } else {
                    non_top_dv.push(f.clone());
                }
            }

            if dv_top_files.len() >= 2 {
                for (tm, tf) in &dv_top_files {
                    let mut dv_unit_set = non_top_dv.clone();
                    dv_unit_set.push(tf.clone());
                    let (srcs, needs_uvm) = make_dv_sources(&dv_unit_set);
                    let mut incs = Vec::new();
                    if needs_uvm && !uvm_inc.is_empty() {
                        incs.push(uvm_inc.to_string());
                    }
                    for inc in &user_incs {
                        if !incs.contains(inc) {
                            incs.push(inc.clone());
                        }
                    }
                    let tname = format!("dv:{tm}");
                    d.targets.push(ProjectTarget {
                        slug: sanitize_slug(&tname),
                        name: tname,
                        kind: "dv".into(),
                        top: Some(tm.clone()),
                        preset: "default".into(),
                        filelists_rel: Vec::new(),
                        sources_rel: srcs,
                        include_dirs_rel: incs,
                        defines: d.defines.clone(),
                        subtree_rel: None,
                    });
                }
            } else {
                let (srcs, needs_uvm) = make_dv_sources(&dv_files);
                let mut incs = Vec::new();
                if needs_uvm && !uvm_inc.is_empty() {
                    incs.push(uvm_inc.to_string());
                }
                for inc in &user_incs {
                    if !incs.contains(inc) {
                        incs.push(inc.clone());
                    }
                }
                let tb_top = dv_top_files.first().map(|(m, _)| m.clone());
                d.targets.push(ProjectTarget {
                    name: "dv".into(),
                    slug: "dv".into(),
                    kind: "dv".into(),
                    top: tb_top,
                    preset: "default".into(),
                    filelists_rel: Vec::new(),
                    sources_rel: srcs,
                    include_dirs_rel: incs,
                    defines: d.defines.clone(),
                    subtree_rel: clusters.values().next().map(|(p, _)| p.clone()),
                });
            }
        }
    }

    // 3. FPV / SVA target (when standalone SVA checker / bind files exist).
    if !fpv_files.is_empty() {
        let mut combined = rtl_files.clone();
        combined.extend(fpv_files);
        let ordered_fpv = order_top_sources(&combined, summaries, &d.package_files);
        let fpv_incs: Vec<String> =
            user_incs.iter().filter(|inc| !inc.split('/').any(is_dv_dir_segment)).cloned().collect();
        let rtl_top = d.targets.iter().find(|t| t.kind == "rtl").and_then(|t| t.top.clone());
        d.targets.push(ProjectTarget {
            name: "fpv".into(),
            slug: "fpv".into(),
            kind: "fpv".into(),
            top: rtl_top,
            preset: "formal-ready".into(),
            filelists_rel: Vec::new(),
            sources_rel: ordered_fpv.iter().map(|f| rel(f, &d.root)).collect(),
            include_dirs_rel: fpv_incs,
            defines: d.defines.clone(),
            subtree_rel: None,
        });
    }

    // Choose default target: single `dv` when unambiguous, else `rtl` when multiple colliding TBs exist, else first.
    let dv_count = d.targets.iter().filter(|t| t.kind == "dv").count();
    d.default_target = if dv_count == 1 {
        d.targets.iter().find(|t| t.kind == "dv").map(|t| t.name.clone())
    } else {
        d.targets.iter().find(|t| t.kind == "rtl").or_else(|| d.targets.first()).map(|t| t.name.clone())
    };
}

/// Scans `root`; `cli_files`, when given, are the sources instead.
pub fn discover(root: &Path, cli_files: &[PathBuf]) -> Discovery {
    let root = root.canonicalize().unwrap_or_else(|_| root.to_path_buf());
    let mut d = Discovery { root: root.clone(), ..Discovery::default() };
    let (mut sv, mut lists, mut cols) = (Vec::new(), Vec::new(), CollateralsWalk::default());
    let mut visited = HashSet::new();
    walk(&root, &mut sv, &mut lists, &mut cols, &mut visited);
    d.sv_files = sv.len();
    d.all_filelists_rel = lists.iter().map(|f| rel(f, &root)).collect();
    d.rdl_files_rel = cols.rdl.iter().map(|f| rel(f, &root)).collect();
    d.ipxact_files_rel = cols.ipxact.iter().map(|f| rel(f, &root)).collect();
    d.sdc_files_rel = cols.sdc.iter().map(|f| rel(f, &root)).collect();
    d.upf_files_rel = cols.upf.iter().map(|f| rel(f, &root)).collect();

    let uvm_src = sv
        .iter()
        .find(|f| f.file_name().is_some_and(|n| n == "uvm_pkg.sv"))
        .and_then(|f| f.parent())
        .map(Path::to_path_buf);

    let in_uvm = |f: &Path| uvm_src.as_ref().is_some_and(|u| f.starts_with(u));

    // Read user SV files once to resolve `include`s, packages, imports, top modules, and UVM usage.
    let mut by_name: BTreeMap<String, Vec<&PathBuf>> = BTreeMap::new();
    for f in &sv {
        by_name.entry(f.file_name().unwrap_or_default().to_string_lossy().into_owned()).or_default().push(f);
    }
    let mut included: BTreeSet<String> = BTreeSet::new();
    let mut inc_dirs: BTreeSet<String> = BTreeSet::new();
    let mut file_texts: BTreeMap<PathBuf, String> = BTreeMap::new();
    let mut summaries: BTreeMap<PathBuf, UnitSummary> = BTreeMap::new();
    let mut uses_uvm_pkg = false;
    let mut declares_uvm_in_tree = uvm_src.is_some();

    for f in sv.iter().filter(|f| !in_uvm(f)) {
        let text = String::from_utf8_lossy(&std::fs::read(f).unwrap_or_default()).into_owned();
        for inc in includes(&text) {
            let inc_p = Path::new(&inc);
            let name = inc_p.file_name().unwrap_or_default().to_string_lossy().into_owned();
            included.insert(name.clone());
            for cand in by_name.get(&name).into_iter().flatten().filter(|c| !in_uvm(c)) {
                let mut dir = cand.parent().map(Path::to_path_buf).unwrap_or_default();
                for _ in inc_p.parent().into_iter().flat_map(Path::components) {
                    dir = dir.parent().map(Path::to_path_buf).unwrap_or_default();
                }
                if Some(dir.as_path()) != f.parent() {
                    inc_dirs.insert(rel(&dir, &root));
                }
            }
        }
        let sum = summarize_unit(&text);
        if sum.declares_uvm_base {
            declares_uvm_in_tree = true;
        }
        if sum.imports.iter().any(|p| p == "uvm_pkg") {
            uses_uvm_pkg = true;
        }
        summaries.insert(f.clone(), sum);
        file_texts.insert(f.clone(), text);
    }

    let (mut uvm_pkg, mut uvm_inc) = (String::new(), String::new());
    if let Some(src) = &uvm_src {
        let home = if src.file_name().is_some_and(|n| n == "src") { src.parent().unwrap_or(src) } else { src };
        let pkg_file = src.join("uvm_pkg.sv");
        d.uvm_pkg_path = Some(pkg_file.clone());
        uvm_pkg = rel(&pkg_file, &root);
        uvm_inc = rel(src, &root);
        d.library_rel.push(rel(home, &root));
        d.uvm_note = format!("UVM library found in the project at {}", rel(home, &root));
    } else if let Some(env) =
        std::env::var_os("UVM_HOME").filter(|e| !e.is_empty() && Path::new(e).join("src/uvm_pkg.sv").is_file())
    {
        d.uvm_pkg_path = Some(Path::new(&env).join("src/uvm_pkg.sv"));
        uvm_pkg = "$UVM_HOME/src/uvm_pkg.sv".into();
        uvm_inc = "$UVM_HOME/src".into();
        d.library_rel.push("$UVM_HOME".into());
        d.uvm_note = format!("UVM library from $UVM_HOME ({})", env.to_string_lossy());
    } else if !declares_uvm_in_tree && uses_uvm_pkg {
        if let Some(cached_src) = discover_cached_uvm_src() {
            let pkg_file = cached_src.join("uvm_pkg.sv");
            let home = cached_src.parent().unwrap_or(&cached_src);
            d.uvm_pkg_path = Some(pkg_file.clone());
            uvm_pkg = pkg_file.to_string_lossy().replace('\\', "/");
            uvm_inc = cached_src.to_string_lossy().replace('\\', "/");
            d.library_rel.push(home.to_string_lossy().replace('\\', "/"));
            d.uvm_note = format!("UVM library from svlang cache ({})", home.display());
        } else {
            d.uvm_note = "UVM library not found: set UVM_HOME, or add its uvm_pkg.sv to sources".into();
        }
    } else {
        d.uvm_note = "UVM library not found: set UVM_HOME, or add its uvm_pkg.sv to sources".into();
    }

    // Build package map, candidate top modules, and UVM tests across all scanned user files.
    let mut all_modules: BTreeSet<String> = BTreeSet::new();
    let mut instantiated: BTreeSet<String> = BTreeSet::new();
    let mut uvm_tests: BTreeSet<String> = BTreeSet::new();
    for (f, sum) in &summaries {
        let header = f.extension().is_some_and(|e| matches!(e.to_str(), Some("svh" | "vh" | "svi" | "inc")));
        if !header {
            for pkg in &sum.packages {
                d.package_files.entry(pkg.clone()).or_insert_with(|| f.clone());
                let mut imps = sum.imports.clone();
                // Include imports appearing inside headers directly `include`d by this package file.
                if let Some(txt) = file_texts.get(f) {
                    for inc in includes(txt) {
                        let base = Path::new(&inc).file_name().unwrap_or_default().to_string_lossy().into_owned();
                        for cand in by_name.get(&base).into_iter().flatten() {
                            if let Some(h_sum) = summaries.get(*cand) {
                                for hi in &h_sum.imports {
                                    if !imps.contains(hi) {
                                        imps.push(hi.clone());
                                    }
                                }
                            }
                        }
                    }
                }
                d.package_imports.entry(pkg.clone()).or_insert(imps);
            }
        }
        for m in &sum.modules {
            all_modules.insert(m.clone());
        }
        for im in &sum.instantiated_modules {
            instantiated.insert(im.clone());
        }
        for ut in &sum.uvm_tests {
            uvm_tests.insert(ut.clone());
        }
    }
    // Propagate merged header imports back onto `summaries` so `order_top_sources` respects them.
    for (pkg, file) in &d.package_files {
        if let (Some(imps), Some(sum)) = (d.package_imports.get(pkg), summaries.get_mut(file)) {
            for imp in imps {
                if !sum.imports.contains(imp) {
                    sum.imports.push(imp.clone());
                }
            }
        }
    }
    d.top_modules = all_modules.iter().filter(|m| !instantiated.contains(*m)).cloned().collect();
    if d.top_modules.is_empty() {
        d.top_modules = all_modules.into_iter().collect();
    }
    d.uvm_tests = uvm_tests.into_iter().collect();

    if !uvm_pkg.is_empty() {
        d.sources_rel.push(uvm_pkg.clone());
    }
    if !uvm_inc.is_empty() {
        d.include_dirs_rel.push(uvm_inc.clone());
    }
    d.include_dirs_rel.extend(inc_dirs.into_iter().filter(|x| *x != uvm_inc));
    if !cli_files.is_empty() {
        let cwd = std::env::current_dir().unwrap_or_default();
        for f in cli_files {
            let abs = if f.is_relative() { cwd.join(f) } else { f.clone() };
            d.sources_rel.push(rel(&abs.canonicalize().unwrap_or(abs), &root));
        }
        return d;
    }

    // File lists no other list names are the tops; used when readable.
    let texts: Vec<String> = lists.iter().map(|f| std::fs::read_to_string(f).unwrap_or_default()).collect();
    for (i, f) in lists.iter().enumerate() {
        // Ignore our own previously generated `svlang.f` during fresh discovery so we don't loop on stale outputs.
        if f.file_name().is_some_and(|n| n == "svlang.f") && f.parent() == Some(root.as_path()) {
            continue;
        }
        let name = f.file_name().unwrap_or_default().to_string_lossy();
        if texts.iter().enumerate().any(|(j, t)| j != i && t.contains(name.as_ref())) {
            continue;
        }
        if usable_filelist(f) { &mut d.filelists_rel } else { &mut d.unused_filelists }.push(rel(f, &root));
    }

    if d.filelists_rel.is_empty() {
        discover_external_tool_build(&root, &mut d);
    }

    if d.filelists_rel.is_empty() && d.sources_rel.iter().all(|s| s.ends_with("uvm_pkg.sv")) {
        let mut top_candidates: Vec<PathBuf> = Vec::new();
        for f in &sv {
            let name = f.file_name().unwrap_or_default().to_string_lossy();
            let header = f.extension().is_some_and(|e| matches!(e.to_str(), Some("svh" | "vh" | "svi" | "inc")));
            if !in_uvm(f) && !included.contains(name.as_ref()) && !header {
                top_candidates.push(f.clone());
            }
        }
        let ordered = order_top_sources(&top_candidates, &summaries, &d.package_files);
        for f in &ordered {
            d.sources_rel.push(rel(f, &root));
        }
        build_discovered_targets(&mut d, &ordered, &summaries, &uvm_pkg, &uvm_inc);
    } else if !d.filelists_rel.is_empty() {
        build_filelist_targets(&mut d);
    }
    d
}

impl Discovery {
    /// Expands `$UVM_HOME` and anchors relative paths against `self.root`.
    pub fn resolve_path(&self, p: &str) -> PathBuf {
        let e = match p.strip_prefix("$UVM_HOME") {
            Some(rest) => format!("{}{rest}", std::env::var("UVM_HOME").unwrap_or_default()),
            None => p.to_string(),
        };
        let pb = Path::new(&e);
        if pb.is_relative() {
            self.root.join(pb)
        } else {
            pb.to_path_buf()
        }
    }

    /// The compile arguments the discovered settings stand for.
    pub fn compile_args(&self) -> Vec<String> {
        let mut out = Vec::new();
        for d in &self.include_dirs_rel {
            out.push(format!("+incdir+{}", self.resolve_path(d).display()));
        }
        for def in &self.defines {
            out.push(format!("+define+{def}"));
        }
        for f in &self.filelists_rel {
            out.extend(["-F".to_string(), self.resolve_path(f).display().to_string()]);
        }
        out.extend(self.sources_rel.iter().map(|s| self.resolve_path(s).display().to_string()));
        out
    }

    /// Returns `+incdir+` directory paths discovered for this workspace.
    pub fn include_dir_paths(&self) -> Vec<PathBuf> {
        let mut out = Vec::new();
        for inc in &self.include_dirs_rel {
            let p = self.resolve_path(inc);
            if p.is_dir() && !out.contains(&p) {
                out.push(p);
            }
        }
        for fl in &self.filelists_rel {
            let fp = self.resolve_path(fl);
            if fp.is_file() {
                let cwd = fp.parent().unwrap_or(&self.root);
                let parsed = svlang::source::FileList::read_args(
                    ["-F", &fp.display().to_string()],
                    cwd,
                    svlang::source::Dialect::Any,
                    &svlang::source::ProcessEnv,
                );
                for p in parsed.include_dir_paths() {
                    if !out.contains(&p) {
                        out.push(p);
                    }
                }
            }
        }
        out
    }

    /// Returns preprocessor defines discovered from filelists / `.dvt/default.build`.
    pub fn effective_defines(&self) -> Vec<String> {
        let mut out = self.defines.clone();
        for fl in &self.filelists_rel {
            let fp = self.resolve_path(fl);
            if fp.is_file() {
                let cwd = fp.parent().unwrap_or(&self.root);
                let parsed = svlang::source::FileList::read_args(
                    ["-F", &fp.display().to_string()],
                    cwd,
                    svlang::source::Dialect::Any,
                    &svlang::source::ProcessEnv,
                );
                for d in parsed.preprocessor_defines() {
                    if !out.contains(&d) {
                        out.push(d);
                    }
                }
            }
        }
        out
    }

    /// Computes the topologically ordered set of workspace `package` source files
    /// (plus `uvm_pkg.sv` when needed) transitively imported by `targets`,
    /// reading live unsaved editor text via `svlang::syntax::overlay::read`.
    pub fn package_cone_for_files(&self, targets: &[PathBuf]) -> Vec<PathBuf> {
        let canon = |p: &Path| p.canonicalize().unwrap_or_else(|_| p.to_path_buf());
        let target_set: BTreeSet<PathBuf> = targets.iter().map(|p| canon(p)).collect();
        let mut roots_needed: Vec<String> = Vec::new();
        for t in targets {
            if let Ok(txt) = svlang::syntax::overlay::read(t) {
                for pkg in extract_imported_packages(&txt) {
                    if !roots_needed.contains(&pkg) {
                        roots_needed.push(pkg);
                    }
                }
            }
        }
        let mut visited_pkgs: BTreeSet<String> = BTreeSet::new();
        let mut ordered_files: Vec<PathBuf> = Vec::new();
        let mut needs_uvm = roots_needed.iter().any(|p| p == "uvm_pkg");

        fn dfs_pkg(
            pkg: &str,
            d: &Discovery,
            visited: &mut BTreeSet<String>,
            ordered: &mut Vec<PathBuf>,
            target_set: &BTreeSet<PathBuf>,
            needs_uvm: &mut bool,
        ) {
            if pkg == "uvm_pkg" {
                *needs_uvm = true;
                return;
            }
            if !visited.insert(pkg.to_string()) {
                return;
            }
            if let Some(deps) = d.package_imports.get(pkg) {
                for dep in deps {
                    dfs_pkg(dep, d, visited, ordered, target_set, needs_uvm);
                }
            }
            if let Some(file) = d.package_files.get(pkg) {
                let cf = file.canonicalize().unwrap_or_else(|_| file.clone());
                if !target_set.contains(&cf) && !ordered.contains(&cf) {
                    ordered.push(cf);
                }
            }
        }

        for pkg in &roots_needed {
            dfs_pkg(pkg, self, &mut visited_pkgs, &mut ordered_files, &target_set, &mut needs_uvm);
        }

        if needs_uvm {
            if let Some(uvm_p) = &self.uvm_pkg_path {
                let cu = canon(uvm_p);
                if cu.is_file() && !target_set.contains(&cu) && !ordered_files.contains(&cu) {
                    ordered_files.insert(0, cu);
                }
            }
        }
        ordered_files
    }

    /// Best-effort UVM house-naming inference over discovered compile arguments.
    /// In multi-TB projects where distinct testbenches may define identically named top modules
    /// (`module tb_top`), falls back to per-target loading so naming inference succeeds cleanly.
    pub fn infer_naming_for_discovery(&self) -> Vec<NamingChoice> {
        let lib = self.library_rel.first().map(|l| self.resolve_path(l));
        if let Ok((design, _)) = svlang_model::load_with_trees(&self.compile_args()) {
            return infer_naming(&design, lib.as_deref());
        }
        let mut merged: Vec<NamingChoice> = Vec::new();
        for t in self.targets.iter().filter(|t| t.kind == "dv") {
            if let Ok((design, _)) = svlang_model::load_with_trees(&self.compile_args_for_target(t)) {
                for nc in infer_naming(&design, lib.as_deref()) {
                    if !merged.iter().any(|m| m.target == nc.target) {
                        merged.push(nc);
                    }
                }
            }
        }
        merged
    }

    /// Looks up an auto-discovered target by name (`"rtl"`, `"dv"`, `"dv:dma_tb"`, `"fpv"`).
    pub fn target_named(&self, name: &str) -> Option<&ProjectTarget> {
        let trimmed = name.trim();
        if trimmed.is_empty() {
            return None;
        }
        self.targets.iter().find(|t| t.name == trimmed)
    }

    /// Resolves `requested` target if given, else `default_target`, else first discovered target.
    pub fn active_target(&self, requested: Option<&str>) -> Option<&ProjectTarget> {
        if let Some(t) = requested.and_then(|r| self.target_named(r)) {
            return Some(t);
        }
        if let Some(t) = self.default_target.as_deref().and_then(|d| self.target_named(d)) {
            return Some(t);
        }
        self.targets.first()
    }

    /// Routes an opened source or header file `path` to its owning discovered target.
    pub fn target_for_file(&self, path: &Path) -> Option<&ProjectTarget> {
        if self.targets.is_empty() {
            return None;
        }
        let canon = path.canonicalize().unwrap_or_else(|_| path.to_path_buf());
        let r = rel(&canon, &self.root);
        // 1. Subtree match for isolated DV testbenches (`dv/dma_tb/...` -> `dv:dma_tb`).
        let mut best_subtree: Option<(&ProjectTarget, usize)> = None;
        for t in &self.targets {
            if let Some(sub) = &t.subtree_rel {
                if (r == *sub || r.starts_with(&format!("{sub}/")))
                    && best_subtree.is_none_or(|(_, len)| sub.len() > len)
                {
                    best_subtree = Some((t, sub.len()));
                }
            }
        }
        if let Some((t, _)) = best_subtree {
            return Some(t);
        }
        // 2. Exact source membership: prefer narrowest target (e.g. `rtl` for pure RTL files,
        //    or the unique `dv:*` target owning a TB top file).
        let matching: Vec<&ProjectTarget> =
            self.targets.iter().filter(|t| t.sources_rel.iter().any(|s| s == &r)).collect();
        if matching.len() == 1 {
            return Some(matching[0]);
        }
        if let Some(rtl_t) = matching.iter().copied().find(|t| t.kind == "rtl") {
            return Some(rtl_t);
        }
        matching.first().copied().or_else(|| self.active_target(None))
    }

    /// Builds resolved compiler arguments for a single [`ProjectTarget`].
    pub fn compile_args_for_target(&self, target: &ProjectTarget) -> Vec<String> {
        let mut out = Vec::new();
        for inc in &target.include_dirs_rel {
            out.push(format!("+incdir+{}", self.resolve_path(inc).display()));
        }
        for def in &target.defines {
            out.push(format!("+define+{def}"));
        }
        for fl in &target.filelists_rel {
            out.extend(["-F".to_string(), self.resolve_path(fl).display().to_string()]);
        }
        for src in &target.sources_rel {
            out.push(self.resolve_path(src).display().to_string());
        }
        out
    }

    /// Renders a simulator-compatible `.f` filelist for a specific [`ProjectTarget`].
    /// `rel_prefix` is `""` for root-level `.f` files or `"../../"` for `.svlang/generated/<slug>.f`
    /// so `-F .svlang/generated/<slug>.f` resolves cleanly in VCS, Xcelium, Verilator, Slang, and svlang.
    pub fn render_target_filelist(&self, target: &ProjectTarget, extra_defines: &[String], rel_prefix: &str) -> String {
        let prefix_rel = |p: &str| -> String {
            if rel_prefix.is_empty() || p.starts_with('$') || p.starts_with('/') || Path::new(p).is_absolute() {
                p.to_string()
            } else if p == "." {
                rel_prefix.trim_end_matches('/').to_string()
            } else {
                format!("{rel_prefix}{p}")
            }
        };
        let mut o = format!(
            "// Auto-generated by svlang — target `{}` ({}) — compatible with VCS, Xcelium, Verilator, Slang & InFormal\n",
            target.name, target.kind
        );
        if let Some(top) = &target.top {
            o.push_str(&format!("// Top: {top}\n"));
        }
        o.push_str(&format!("// {}\n\n", self.uvm_note));
        if !target.include_dirs_rel.is_empty() {
            for inc in &target.include_dirs_rel {
                o.push_str(&format!("+incdir+{}\n", prefix_rel(inc)));
            }
            o.push('\n');
        }
        let mut all_defs = target.defines.clone();
        for d in extra_defines {
            let trimmed = d.trim();
            if !trimmed.is_empty() && !all_defs.iter().any(|x| x == trimmed) {
                all_defs.push(trimmed.to_string());
            }
        }
        if !all_defs.is_empty() {
            for def in &all_defs {
                o.push_str(&format!("+define+{def}\n"));
            }
            o.push('\n');
        }
        for fl in &target.filelists_rel {
            o.push_str(&format!("-F {}\n", prefix_rel(fl)));
        }
        for s in &target.sources_rel {
            o.push_str(&format!("{}\n", prefix_rel(s)));
        }
        o
    }

    /// Renders `.svlang/generated/scan.json` capturing discovered targets, package DAG,
    /// top modules, UVM tests, and RDL/IP-XACT/SDC/UPF collaterals.
    pub fn render_scan_json(&self) -> String {
        let mut o = String::from("{\n  \"generator\": \"svlang\",\n");
        o.push_str(&format!("  \"sv_files\": {},\n", self.sv_files));
        o.push_str(&format!("  \"uvm_note\": {},\n", json_escape(&self.uvm_note)));
        o.push_str(&format!("  \"top_modules\": {},\n", json_str_array(&self.top_modules, "  ")));
        o.push_str(&format!("  \"uvm_tests\": {},\n", json_str_array(&self.uvm_tests, "  ")));
        o.push_str("  \"collaterals\": {\n");
        o.push_str(&format!("    \"rdl\": {},\n", json_str_array(&self.rdl_files_rel, "    ")));
        o.push_str(&format!("    \"ipxact\": {},\n", json_str_array(&self.ipxact_files_rel, "    ")));
        o.push_str(&format!("    \"sdc\": {},\n", json_str_array(&self.sdc_files_rel, "    ")));
        o.push_str(&format!("    \"upf\": {}\n", json_str_array(&self.upf_files_rel, "    ")));
        o.push_str("  },\n");
        o.push_str("  \"targets\": [\n");
        for (idx, t) in self.targets.iter().enumerate() {
            let comma = if idx + 1 < self.targets.len() { "," } else { "" };
            let top_json = t.top.as_deref().map(json_escape).unwrap_or_else(|| "null".into());
            let gen_fl = format!(".svlang/generated/{}.f", t.slug);
            o.push_str(&format!(
                "    {{ \"name\": {}, \"kind\": {}, \"top\": {top_json}, \"preset\": {}, \"generated_filelist\": {}, \"sources\": {} }}{comma}\n",
                json_escape(&t.name),
                json_escape(&t.kind),
                json_escape(&t.preset),
                json_escape(&gen_fl),
                t.sources_rel.len()
            ));
        }
        o.push_str("  ]\n}\n");
        o
    }

    /// Materializes the unified `.svlang/` project layout:
    /// - `.svlang/generated/<target>.f` per discovered RTL / DV / FPV target
    /// - `.svlang/generated/scan.json` machine-readable auto-scan inventory
    /// - `.svlang/project.json` locked (`"auto_discover": false`) multi-target manifest
    pub fn materialize_svlang_dir(
        &self,
        naming: &[NamingChoice],
        preset: Option<&str>,
        extra_defines: &[String],
    ) -> Result<Vec<PathBuf>, String> {
        let dot_dir = self.root.join(".svlang");
        let gen_dir = dot_dir.join("generated");
        std::fs::create_dir_all(&gen_dir).map_err(|e| format!("{}: {e}", gen_dir.display()))?;
        let mut created = Vec::new();

        let use_generated_fls = self.filelists_rel.is_empty();
        if use_generated_fls {
            if self.targets.is_empty() {
                let fallback_fl = gen_dir.join("project.f");
                let fallback_target = ProjectTarget {
                    name: "default".into(),
                    slug: "project".into(),
                    kind: "dv".into(),
                    top: self.top_modules.first().cloned(),
                    preset: preset.unwrap_or("default").into(),
                    filelists_rel: Vec::new(),
                    sources_rel: self.sources_rel.clone(),
                    include_dirs_rel: self.include_dirs_rel.clone(),
                    defines: self.defines.clone(),
                    subtree_rel: None,
                };
                let txt = self.render_target_filelist(&fallback_target, extra_defines, "../../");
                std::fs::write(&fallback_fl, txt).map_err(|e| format!("{}: {e}", fallback_fl.display()))?;
                created.push(fallback_fl);
            } else {
                for t in &self.targets {
                    let fl_path = gen_dir.join(format!("{}.f", t.slug));
                    let txt = self.render_target_filelist(t, extra_defines, "../../");
                    std::fs::write(&fl_path, txt).map_err(|e| format!("{}: {e}", fl_path.display()))?;
                    created.push(fl_path);
                }
            }
        }

        let scan_path = gen_dir.join("scan.json");
        std::fs::write(&scan_path, self.render_scan_json()).map_err(|e| format!("{}: {e}", scan_path.display()))?;
        created.push(scan_path);

        let proj_path = dot_dir.join("project.json");
        let proj_json = super::render_project_json(self, naming, preset, use_generated_fls, extra_defines);
        std::fs::write(&proj_path, proj_json).map_err(|e| format!("{}: {e}", proj_path.display()))?;
        created.push(proj_path);

        Ok(created)
    }

    /// Renders a clean, simulator-compatible `.f` filelist (`svlang.f`) relative to `self.root`.
    pub fn render_filelist(&self, extra_defines: &[String]) -> String {
        let mut o =
            String::from("// Auto-generated by svlang — compatible with VCS, Xcelium, Verilator, Slang & InFormal\n");
        o.push_str(&format!("// {}\n\n", self.uvm_note));
        if !self.include_dirs_rel.is_empty() {
            for inc in &self.include_dirs_rel {
                o.push_str(&format!("+incdir+{inc}\n"));
            }
            o.push('\n');
        }
        let mut all_defs = self.defines.clone();
        for d in extra_defines {
            let trimmed = d.trim();
            if !trimmed.is_empty() && !all_defs.iter().any(|x| x == trimmed) {
                all_defs.push(trimmed.to_string());
            }
        }
        if !all_defs.is_empty() {
            for def in &all_defs {
                o.push_str(&format!("+define+{def}\n"));
            }
            o.push('\n');
        }
        if !self.filelists_rel.is_empty() {
            for fl in &self.filelists_rel {
                o.push_str(&format!("-F {fl}\n"));
            }
            for s in &self.sources_rel {
                o.push_str(&format!("{s}\n"));
            }
        } else {
            for s in &self.sources_rel {
                o.push_str(&format!("{s}\n"));
            }
        }
        o
    }
}
