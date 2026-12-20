//! `svlang tia`: Two-Level Test Impact Analysis (Btor2 semantic early cutoff + elaborated COI).
//!
//!     svlang tia --changed FILE [--changed FILE ...] [--base-file OLD:NEW ...]
//!                [--base-dir DIR] [--json] [--] <compile options>
//!
//! Level 1 (Elaborated Structural COI): maps every `--changed` source file to the modules,
//! interfaces, and packages declared in it, then walks the elaborated instance hierarchy
//! upward to enclosing parents and top modules to report impacted definitions, instances,
//! tops, and unaffected modules.
//!
//! Level 2 (Btor2 Semantic Early Cutoff): when `--base-file OLD:NEW` or `--base-dir DIR` is
//! supplied, lowers each changed module before and after the edit to canonical word-level Btor2
//! and compares normalized FNV-1a 64-bit hashes. Modules whose Btor2 transition system is
//! bit-identical (e.g. comment, formatting, or dead-code edits) are marked `cutoff_defs` and
//! pruned from the impacted cone.

use std::collections::{BTreeMap, BTreeSet};
use std::fmt::Write as _;
use std::path::{Path, PathBuf};
use std::process::ExitCode;

use svlang::netlist::{lower_trees, LowerConfig, LowerOutcome};
use svlang::syntax::{overlay, SyntaxKind, Tree};
use svlang::{Compilation, Driver};
use svlang_lint::json::quote_str;

const TIA_USAGE: &str = "\
usage: svlang tia --changed FILE [--changed FILE ...] [--base-file OLD:NEW ...]
                  [--base-dir DIR] [--json] [--] <compile arguments>

options:
  --changed FILE          mark FILE as edited (repeatable)
  --base-file OLD:NEW     compare Btor2 semantic hash of OLD against NEW for early cutoff (repeatable)
  --base-dir DIR          look up baseline copy of each --changed file by basename under DIR
  --json                  print the impact analysis report as JSON
  -h, --help              print this text
";

struct TiaOpts {
    changed: Vec<String>,
    base_pairs: Vec<(String, String)>,
    base_dir: Option<String>,
    json: bool,
    compile: Vec<String>,
}

/// Splits a `--base-file OLD:NEW` pair on the separator `:`, skipping any
/// leading Windows drive-letter prefix such as `C:\...`.
fn split_base_file_pair(pair: &str) -> Option<(&str, &str)> {
    let bytes = pair.as_bytes();
    let start = if bytes.len() >= 2 && bytes[0].is_ascii_alphabetic() && bytes[1] == b':' { 2 } else { 0 };
    let rel_idx = pair[start..].find(':')?;
    let split_idx = start + rel_idx;
    let old = &pair[..split_idx];
    let new = &pair[split_idx + 1..];
    if old.is_empty() || new.is_empty() {
        return None;
    }
    Some((old, new))
}

fn parse_args(raw: &[String]) -> Result<TiaOpts, Option<String>> {
    let mut o = TiaOpts { changed: vec![], base_pairs: vec![], base_dir: None, json: false, compile: vec![] };
    let mut it = raw.iter();
    while let Some(a) = it.next() {
        match a.as_str() {
            "--changed" => {
                let f = it.next().cloned().ok_or_else(|| Some("--changed needs a file path".into()))?;
                o.changed.push(f);
            }
            "--base-file" => {
                let pair = it.next().ok_or_else(|| Some("--base-file needs OLD:NEW".into()))?;
                let (old, new) = split_base_file_pair(pair)
                    .ok_or_else(|| Some(format!("--base-file expects OLD:NEW, got '{pair}'")))?;
                o.base_pairs.push((old.to_string(), new.to_string()));
            }
            "--base-dir" => {
                o.base_dir = Some(it.next().cloned().ok_or_else(|| Some("--base-dir needs a directory".into()))?);
            }
            "--json" => o.json = true,
            "--" => {
                o.compile.extend(it.cloned());
                break;
            }
            "-h" | "--help" => return Err(None),
            _ => o.compile.push(a.clone()),
        }
    }
    if o.changed.is_empty() {
        return Err(Some("at least one --changed FILE is required".into()));
    }
    if o.compile.is_empty() {
        return Err(Some("no compile arguments given".into()));
    }
    Ok(o)
}

#[derive(Debug, Default)]
pub(crate) struct TiaReport {
    pub changed_files: Vec<String>,
    pub changed_defs: Vec<String>,
    pub cutoff_defs: Vec<String>,
    pub impacted_defs: Vec<String>,
    pub impacted_instances: Vec<String>,
    pub impacted_tops: Vec<String>,
    pub unaffected_defs: Vec<String>,
    pub btor2_hashes: BTreeMap<String, String>,
}

fn fnv1a64(bytes: &[u8]) -> u64 {
    let mut h: u64 = 0xcbf2_9ce4_8422_2325;
    for &b in bytes {
        h ^= u64::from(b);
        h = h.wrapping_mul(0x0100_0000_01b3);
    }
    h
}

/// Canonical FNV-1a hash of the non-comment lines of a module's Btor2 transition system.
fn module_btor2_hash(trees: &[Tree], top: &str, params: &[(String, String)]) -> Option<String> {
    let nl = match lower_trees(trees, &[top.to_string()], params, &LowerConfig::default()) {
        LowerOutcome::Lowered(nl) => nl,
        LowerOutcome::Unsupported(_) | LowerOutcome::Error(_) => return None,
    };
    let mut opts = svlang::btor2::Options::default();
    opts.both_edges = true;
    opts.trace_outputs = true;
    let model = svlang::btor2::write(&nl, &opts).ok()?;
    let mut canon = String::with_capacity(model.btor2.len());
    for line in model.btor2.lines() {
        let trimmed = line.split(';').next().unwrap_or("").trim();
        if !trimmed.is_empty() {
            canon.push_str(trimmed);
            canon.push('\n');
        }
    }
    Some(format!("{:016x}", fnv1a64(canon.as_bytes())))
}

/// Lexically normalizes a path string for exact comparison without hitting the
/// filesystem, converting backslashes to `/` and collapsing `.` and `..`
/// (preserving leading `..` on relative paths).
fn normalize_path_str(raw: &str) -> String {
    let unified = raw.replace('\\', "/");
    let abs = unified.starts_with('/');
    let mut parts: Vec<&str> = Vec::new();
    for seg in unified.split('/') {
        match seg {
            "" | "." => {}
            ".." => match parts.last() {
                Some(&"..") => parts.push(".."),
                Some(_) => {
                    parts.pop();
                }
                None if abs => {}
                None => parts.push(".."),
            },
            s => parts.push(s),
        }
    }
    if abs {
        format!("/{}", parts.join("/"))
    } else {
        parts.join("/")
    }
}

fn file_matches(tree_path: &str, changed: &str) -> bool {
    if tree_path == changed {
        return true;
    }
    if normalize_path_str(tree_path) == normalize_path_str(changed) {
        return true;
    }
    let tp = Path::new(tree_path);
    let cp = Path::new(changed);
    if let (Ok(tc), Ok(cc)) = (tp.canonicalize(), cp.canonicalize()) {
        return tc == cc;
    }
    false
}

/// RAII guard that removes any temporary preprocessor overlays installed while
/// compiling a baseline snapshot.
struct OverlayGuard(Vec<PathBuf>);

impl Drop for OverlayGuard {
    fn drop(&mut self) {
        for p in &self.0 {
            overlay::clear(p);
        }
    }
}

fn decl_name(tree: &Tree, nid: svlang::syntax::NodeId) -> Option<String> {
    if let Some(name_n) = tree.child(nid, SyntaxKind::Name) {
        let nm = tree.bare_text(name_n);
        if !nm.is_empty() {
            return Some(nm);
        }
    }
    if let Some(hdr) = tree.child(nid, SyntaxKind::Header) {
        if let Some(name_n) = tree.child(hdr, SyntaxKind::Name) {
            let nm = tree.bare_text(name_n);
            if !nm.is_empty() {
                return Some(nm);
            }
        }
    }
    None
}

fn decl_file(tree: &Tree, nid: svlang::syntax::NodeId) -> String {
    if let Some((first, _)) = tree.token_bounds(nid) {
        let fid = tree.tokens[first as usize].origin.file as usize;
        if let Some(path) = tree.files.get(fid) {
            return path.to_string_lossy().into_owned();
        }
    }
    tree.files.first().map(|p| p.to_string_lossy().into_owned()).unwrap_or_default()
}

struct TreeDefs {
    mods: Vec<(String, String)>,
    pkgs: Vec<(String, String)>,
}

fn defs_in_tree(tree: &Tree) -> TreeDefs {
    let mut mods = Vec::new();
    let mut pkgs = Vec::new();
    for nid in tree.preorder() {
        let kind = tree.kind(nid);
        if matches!(kind, SyntaxKind::ModuleDecl | SyntaxKind::InterfaceDecl | SyntaxKind::ProgramDecl) {
            if let Some(nm) = decl_name(tree, nid) {
                mods.push((nm, decl_file(tree, nid)));
            }
        } else if kind == SyntaxKind::PackageDecl {
            if let Some(nm) = decl_name(tree, nid) {
                pkgs.push((nm, decl_file(tree, nid)));
            }
        }
    }
    TreeDefs { mods, pkgs }
}

fn resolve_base_path(opts: &TiaOpts, changed_path: &str) -> Option<String> {
    for (old, new) in &opts.base_pairs {
        if file_matches(new, changed_path) {
            return Some(old.clone());
        }
    }
    if let Some(dir) = &opts.base_dir {
        if let Some(fname) = Path::new(changed_path).file_name() {
            let cand = Path::new(dir).join(fname);
            if cand.is_file() {
                return Some(cand.to_string_lossy().into_owned());
            }
        }
    }
    None
}

fn analyze(comp: &Compilation, opts: &TiaOpts) -> TiaReport {
    let trees = comp.trees();
    let elab = comp.elaborate().design;
    let mut all_defs: BTreeSet<String> = BTreeSet::new();
    let mut changed_mods: BTreeSet<String> = BTreeSet::new();
    let mut changed_pkgs: BTreeSet<String> = BTreeSet::new();
    let mut mod_to_changed_file: BTreeMap<String, (String, String)> = BTreeMap::new();

    for tree in trees {
        let defs = defs_in_tree(tree);
        for (m, mfile) in defs.mods {
            all_defs.insert(m.clone());
            if let Some(matched) = opts.changed.iter().find(|c| file_matches(&mfile, c)) {
                changed_mods.insert(m.clone());
                mod_to_changed_file.insert(m, (matched.clone(), mfile));
            }
        }
        for (p, pfile) in defs.pkgs {
            if opts.changed.iter().any(|c| file_matches(&pfile, c)) {
                changed_pkgs.insert(p);
            }
        }
    }

    // Level 2: Btor2 semantic early cutoff for changed modules with a baseline file.
    let mut cutoff_defs: BTreeSet<String> = BTreeSet::new();
    let mut btor2_hashes: BTreeMap<String, String> = BTreeMap::new();
    let mut base_comp_cache: BTreeMap<(String, String), Option<Compilation>> = BTreeMap::new();

    for m in &changed_mods {
        let cur_hash = module_btor2_hash(trees, m, comp.params());
        if let Some(h) = &cur_hash {
            btor2_hashes.insert(m.clone(), h.clone());
        }
        let Some((cfile, mfile)) = mod_to_changed_file.get(m) else { continue };
        let Some(base_path) = resolve_base_path(opts, cfile) else { continue };
        let cache_key = (mfile.clone(), base_path.clone());
        let base_comp = base_comp_cache.entry(cache_key).or_insert_with(|| {
            // Apply the baseline text via the preprocessor overlay so direct args,
            // `-f`/`-F` filelists, `-v` libraries, and `` `include `` files all
            // resolve to the baseline contents cleanly.
            let base_text = std::fs::read_to_string(&base_path).ok()?;
            let mut overlaid = Vec::new();
            let cpath = PathBuf::from(cfile);
            overlay::set(&cpath, &base_text);
            overlaid.push(cpath);
            if mfile != cfile {
                let mpath = PathBuf::from(mfile);
                overlay::set(&mpath, &base_text);
                overlaid.push(mpath);
            }
            let _guard = OverlayGuard(overlaid);
            let mut bd = Driver::new();
            bd.add_args(&opts.compile).ok()?;
            bd.compile().ok()
        });
        if let Some(bc) = base_comp.as_ref() {
            if let (Some(ch), Some(bh)) = (&cur_hash, module_btor2_hash(bc.trees(), m, bc.params())) {
                if *ch == bh {
                    cutoff_defs.insert(m.clone());
                }
            }
        }
    }

    // Active (non-cutoff) changed definitions.
    let active_changed: BTreeSet<String> = changed_mods.difference(&cutoff_defs).cloned().collect();

    // Level 1: Elaborated structural COI over the instance hierarchy + package imports.
    let mut impacted_inst_ids: BTreeSet<u32> = BTreeSet::new();
    for (idx, inst) in elab.instances.iter().enumerate() {
        let direct = active_changed.contains(&inst.definition);
        let imports_changed_pkg = inst.imports.iter().any(|(_, pkg, _)| changed_pkgs.contains(pkg));
        if direct || imports_changed_pkg {
            impacted_inst_ids.insert(idx as u32);
            // Walk upward to all enclosing parents / tops.
            let mut p = inst.parent;
            while let Some(pid) = p {
                impacted_inst_ids.insert(pid.0);
                p = elab.instances[pid.0 as usize].parent;
            }
        }
    }

    let mut impacted_defs: BTreeSet<String> = active_changed.clone();
    let mut impacted_instances: BTreeSet<String> = BTreeSet::new();
    let mut impacted_tops: BTreeSet<String> = BTreeSet::new();
    for id in &impacted_inst_ids {
        let inst = &elab.instances[*id as usize];
        impacted_defs.insert(inst.definition.clone());
        impacted_instances.insert(inst.path.clone());
        if inst.parent.is_none() {
            impacted_tops.insert(inst.definition.clone());
        }
    }
    let unaffected_defs: Vec<String> = all_defs.difference(&impacted_defs).cloned().collect();

    TiaReport {
        changed_files: opts.changed.clone(),
        changed_defs: changed_mods.into_iter().collect(),
        cutoff_defs: cutoff_defs.into_iter().collect(),
        impacted_defs: impacted_defs.into_iter().collect(),
        impacted_instances: impacted_instances.into_iter().collect(),
        impacted_tops: impacted_tops.into_iter().collect(),
        unaffected_defs,
        btor2_hashes,
    }
}

fn format_json_list(items: &[String]) -> String {
    let quoted: Vec<String> = items.iter().map(|s| quote_str(s)).collect();
    format!("[{}]", quoted.join(","))
}

fn render_json(r: &TiaReport) -> String {
    let hashes: Vec<String> =
        r.btor2_hashes.iter().map(|(k, v)| format!("{}:{}", quote_str(k), quote_str(v))).collect();
    format!(
        "{{\"changed_files\":{},\"changed_defs\":{},\"cutoff_defs\":{},\"impacted_defs\":{},\"impacted_instances\":{},\"impacted_tops\":{},\"unaffected_defs\":{},\"btor2_hashes\":{{{}}}}}\n",
        format_json_list(&r.changed_files),
        format_json_list(&r.changed_defs),
        format_json_list(&r.cutoff_defs),
        format_json_list(&r.impacted_defs),
        format_json_list(&r.impacted_instances),
        format_json_list(&r.impacted_tops),
        format_json_list(&r.unaffected_defs),
        hashes.join(","),
    )
}

fn render_text(r: &TiaReport) -> String {
    let mut out = String::new();
    let _ = writeln!(out, "changed_files:      {}", r.changed_files.join(", "));
    let _ = writeln!(out, "changed_defs:       {}", r.changed_defs.join(", "));
    if !r.cutoff_defs.is_empty() {
        let _ = writeln!(out, "btor2_cutoff_defs:  {}", r.cutoff_defs.join(", "));
    }
    let _ = writeln!(out, "impacted_defs:      {}", r.impacted_defs.join(", "));
    let _ = writeln!(out, "impacted_tops:      {}", r.impacted_tops.join(", "));
    let _ = writeln!(out, "impacted_instances: {}", r.impacted_instances.join(", "));
    let _ = writeln!(out, "unaffected_defs:    {}", r.unaffected_defs.join(", "));
    out
}

/// Executes the `svlang tia` subcommand for Two-Level Test Impact Analysis.
pub fn run(args: &[String]) -> ExitCode {
    let opts = match parse_args(args) {
        Ok(o) => o,
        Err(None) => {
            print!("{TIA_USAGE}");
            return ExitCode::SUCCESS;
        }
        Err(Some(msg)) => {
            eprintln!("svlang tia: {msg}");
            eprint!("{TIA_USAGE}");
            return ExitCode::from(2);
        }
    };
    let mut d = Driver::new();
    if let Err(e) = d.add_args(&opts.compile) {
        eprintln!("svlang tia: {e}");
        return ExitCode::from(2);
    }
    let comp = match d.compile() {
        Ok(c) => c,
        Err(e) => {
            eprintln!("svlang tia: {e}");
            return ExitCode::from(2);
        }
    };
    let report = analyze(&comp, &opts);
    if opts.json {
        print!("{}", render_json(&report));
    } else {
        print!("{}", render_text(&report));
    }
    ExitCode::SUCCESS
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::time::{SystemTime, UNIX_EPOCH};

    fn unique_tmp_dir(tag: &str) -> std::path::PathBuf {
        let nanos = SystemTime::now().duration_since(UNIX_EPOCH).unwrap().as_nanos();
        let dir = std::env::temp_dir().join(format!("svlang_tia_{tag}_{nanos}"));
        std::fs::create_dir_all(&dir).unwrap();
        dir
    }

    #[test]
    fn tia_coi_and_btor2_early_cutoff() {
        let dir = unique_tmp_dir("cutoff");
        let base_dir = dir.join("base");
        let cur_dir = dir.join("cur");
        std::fs::create_dir_all(&base_dir).unwrap();
        std::fs::create_dir_all(&cur_dir).unwrap();

        let leaf_a_old = "module leaf_a(input logic [3:0] a, output logic [3:0] y); assign y = a + 4'd1; endmodule\n";
        let leaf_a_comment_only =
            "// formatting & comment-only edit\nmodule leaf_a(input logic [3:0] a, output logic [3:0] y);\n  assign y = a + 4'd1;\nendmodule\n";
        let leaf_a_real_edit =
            "module leaf_a(input logic [3:0] a, output logic [3:0] y); assign y = a + 4'd2; endmodule\n";
        let leaf_b = "module leaf_b(input logic [3:0] b, output logic [3:0] y); assign y = ~b; endmodule\n";
        let top_sv = "\
module top(input logic [3:0] a, input logic [3:0] b, output logic [3:0] ya, output logic [3:0] yb);
  leaf_a u_a(.a(a), .y(ya));
  leaf_b u_b(.b(b), .y(yb));
endmodule
";

        std::fs::write(base_dir.join("leaf_a.sv"), leaf_a_old).unwrap();
        std::fs::write(cur_dir.join("leaf_a.sv"), leaf_a_comment_only).unwrap();
        std::fs::write(cur_dir.join("leaf_b.sv"), leaf_b).unwrap();
        std::fs::write(cur_dir.join("top.sv"), top_sv).unwrap();

        // 1. Comment-only edit: Level-2 Btor2 early cutoff prunes leaf_a and top completely!
        let compile_args: Vec<String> = ["leaf_a.sv", "leaf_b.sv", "top.sv"]
            .into_iter()
            .map(|f| cur_dir.join(f).to_string_lossy().into_owned())
            .collect();
        let mut d = Driver::new();
        d.add_args(&compile_args).unwrap();
        let comp = d.compile().unwrap();
        let opts = TiaOpts {
            changed: vec![cur_dir.join("leaf_a.sv").to_string_lossy().into_owned()],
            base_pairs: vec![],
            base_dir: Some(base_dir.to_string_lossy().into_owned()),
            json: true,
            compile: compile_args.clone(),
        };
        let rep = analyze(&comp, &opts);
        assert_eq!(rep.cutoff_defs, vec!["leaf_a"]);
        assert!(
            rep.impacted_defs.is_empty(),
            "expected 0 impacted defs on comment-only edit, got {:?}",
            rep.impacted_defs
        );

        // 2. Real semantic edit: leaf_a & top impacted, leaf_b unaffected!
        std::fs::write(cur_dir.join("leaf_a.sv"), leaf_a_real_edit).unwrap();
        let mut d2 = Driver::new();
        d2.add_args(&compile_args).unwrap();
        let comp2 = d2.compile().unwrap();
        let rep2 = analyze(&comp2, &opts);
        assert!(rep2.cutoff_defs.is_empty());
        assert!(rep2.impacted_defs.contains(&"leaf_a".to_string()));
        assert!(rep2.impacted_defs.contains(&"top".to_string()));
        assert_eq!(rep2.unaffected_defs, vec!["leaf_b"]);

        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn tia_filelist_early_cutoff_uses_baseline_content() {
        let dir = unique_tmp_dir("filelist_cutoff");
        let base_dir = dir.join("base");
        let cur_dir = dir.join("cur");
        std::fs::create_dir_all(&base_dir).unwrap();
        std::fs::create_dir_all(&cur_dir).unwrap();

        let old_sv = "module leaf_a(input logic [3:0] a, output logic [3:0] y); assign y = a + 4'd1; endmodule\n";
        let comment_sv = "// harmless comment\nmodule leaf_a(input logic [3:0] a, output logic [3:0] y); assign y = a + 4'd1; endmodule\n";
        let semantic_sv = "module leaf_a(input logic [3:0] a, output logic [3:0] y); assign y = a + 4'd3; endmodule\n";
        let top_sv = "module top(input logic [3:0] a, output logic [3:0] y); leaf_a u0(.a(a), .y(y)); endmodule\n";

        let base_leaf = base_dir.join("leaf_a.sv");
        let cur_leaf = cur_dir.join("leaf_a.sv");
        let cur_top = cur_dir.join("top.sv");
        let flist = cur_dir.join("design.f");

        std::fs::write(&base_leaf, old_sv).unwrap();
        std::fs::write(&cur_leaf, semantic_sv).unwrap();
        std::fs::write(&cur_top, top_sv).unwrap();
        std::fs::write(&flist, format!("{}\n{}\n", cur_leaf.display(), cur_top.display())).unwrap();

        let compile_args = vec!["-f".to_string(), flist.to_string_lossy().into_owned()];
        let opts = TiaOpts {
            changed: vec![cur_leaf.to_string_lossy().into_owned()],
            base_pairs: vec![(base_leaf.to_string_lossy().into_owned(), cur_leaf.to_string_lossy().into_owned())],
            base_dir: None,
            json: true,
            compile: compile_args.clone(),
        };

        // Semantic edit referenced via `-f design.f` MUST NOT falsely cut off!
        let mut d = Driver::new();
        d.add_args(&compile_args).unwrap();
        let comp = d.compile().unwrap();
        let rep = analyze(&comp, &opts);
        assert!(rep.cutoff_defs.is_empty(), "semantic edit inside -f filelist must not cut off: {rep:?}");
        assert!(rep.impacted_defs.contains(&"leaf_a".to_string()));
        assert!(rep.impacted_defs.contains(&"top".to_string()));

        // Comment-only edit referenced via `-f design.f` MUST cut off!
        std::fs::write(&cur_leaf, comment_sv).unwrap();
        let mut d2 = Driver::new();
        d2.add_args(&compile_args).unwrap();
        let comp2 = d2.compile().unwrap();
        let rep2 = analyze(&comp2, &opts);
        assert_eq!(rep2.cutoff_defs, vec!["leaf_a"]);
        assert!(rep2.impacted_defs.is_empty());

        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn file_matches_does_not_collide_distinct_paths_with_same_basename() {
        assert!(!file_matches("ip_a/rtl/fifo.sv", "ip_b/rtl/fifo.sv"));
        assert!(file_matches("./ip_a/rtl/../rtl/fifo.sv", "ip_a/rtl/fifo.sv"));
    }

    #[test]
    fn split_base_file_pair_handles_windows_drive_letters() {
        assert_eq!(split_base_file_pair(r"C:\old\a.sv:D:\new\a.sv"), Some((r"C:\old\a.sv", r"D:\new\a.sv")));
        assert_eq!(split_base_file_pair(r"C:\old\a.sv:new\a.sv"), Some((r"C:\old\a.sv", r"new\a.sv")));
        assert_eq!(split_base_file_pair(r"old/a.sv:D:\new\a.sv"), Some((r"old/a.sv", r"D:\new\a.sv")));
        assert_eq!(split_base_file_pair("old.sv:new.sv"), Some(("old.sv", "new.sv")));
        assert_eq!(split_base_file_pair(r"C:\only_one_path.sv"), None);
    }
}
