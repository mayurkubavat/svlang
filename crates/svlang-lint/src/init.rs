//! `--init`: sets up a project folder as svlang-lint's ProjectInit does. It
//! finds the SystemVerilog sources (top-level files nothing `includes, or
//! readable `.f` file lists nothing else names), the include folders the
//! includes need, and the UVM library (in the tree, else `$UVM_HOME`); it
//! learns the naming conventions the UVM classes follow where most of them
//! do not follow the defaults; and it writes `.svlang-lint/config.py` (the
//! caller then writes a first baseline with it).

use std::collections::{BTreeMap, BTreeSet};
use std::path::{Path, PathBuf};

use svlang_model::Design;

const MAX_FILES: usize = 50_000;

/// An auto-discovered or generated build/verification target (`rtl`, `dv`, `dv:<tb>`, `fpv`).
#[derive(Clone, Default, Debug, PartialEq, Eq)]
pub struct ProjectTarget {
    pub name: String,
    pub slug: String,
    pub kind: String,
    pub top: Option<String>,
    pub preset: String,
    pub filelists_rel: Vec<String>,
    pub sources_rel: Vec<String>,
    pub include_dirs_rel: Vec<String>,
    pub defines: Vec<String>,
    pub subtree_rel: Option<String>,
}

/// What `--init` (and zero-config `AutoProject`) found. The `*_rel` lists are
/// relative to `root` (or start with `$UVM_HOME`) and go into the config.
#[derive(Clone, Default, Debug)]
pub struct Discovery {
    pub root: PathBuf,
    pub sources_rel: Vec<String>,
    pub filelists_rel: Vec<String>,
    pub include_dirs_rel: Vec<String>,
    pub defines: Vec<String>,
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
    pub sv_files: usize,
}

/// A naming target most of the code does not follow by default.
#[derive(Clone, Debug)]
pub struct NamingChoice {
    pub target: String,
    /// The learnt pattern; empty when the target is turned off.
    pub pattern: String,
    pub disable: bool,
    pub evidence: String,
}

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

fn looks_like_ipxact_xml(p: &Path) -> bool {
    use std::io::Read;
    let Ok(mut f) = std::fs::File::open(p) else { return false };
    let mut buf = [0u8; 4096];
    let n = f.read(&mut buf).unwrap_or(0);
    let head = String::from_utf8_lossy(&buf[..n]);
    head.contains("<ipxact:")
        || head.contains("<spirit:")
        || head.contains("xmlns:ipxact")
        || head.contains("xmlns:spirit")
        || (head.contains("<component") && head.contains("<memoryMaps"))
}

fn walk(dir: &Path, sv: &mut Vec<PathBuf>, lists: &mut Vec<PathBuf>, cols: &mut CollateralsWalk) {
    let Ok(rd) = std::fs::read_dir(dir) else { return };
    let mut entries: Vec<PathBuf> = rd.flatten().map(|e| e.path()).collect();
    entries.sort();
    for p in entries {
        if sv.len() >= MAX_FILES {
            return;
        }
        if p.is_dir() {
            if !p.file_name().is_some_and(|n| skip_dir(&n.to_string_lossy())) {
                walk(&p, sv, lists, cols);
            }
            continue;
        }
        match p.extension().and_then(|e| e.to_str()) {
            Some("sv" | "svh" | "v" | "vh" | "svi" | "svp") => sv.push(p),
            Some("f" | "F" | "vc") => lists.push(p),
            Some("rdl" | "RDL") => cols.rdl.push(p),
            Some("ipxact") => cols.ipxact.push(p),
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

/// The `` `include "x" `` names in `text` (comments skipped via `svlang::source::owners::includes`).
fn includes(text: &str) -> Vec<String> {
    svlang::source::owners::includes(text).into_iter().map(|(n, _)| n).collect()
}

/// Lightweight lexical summary of a SystemVerilog file for topological compile ordering
/// and zero-config project discovery.
#[derive(Default, Clone)]
struct UnitSummary {
    packages: Vec<String>,
    imports: Vec<String>,
    modules: Vec<String>,
    instantiated_modules: Vec<String>,
    uvm_tests: Vec<String>,
    has_interface: bool,
    has_design_unit: bool,
    declares_uvm_base: bool,
    has_class: bool,
    has_program: bool,
    has_checker: bool,
    has_bind: bool,
    calls_run_test: bool,
}

fn strip_comments(text: &str) -> String {
    let mut out = String::with_capacity(text.len());
    let bytes = text.as_bytes();
    let mut i = 0;
    let mut in_str = false;
    while i < bytes.len() {
        if in_str {
            out.push(bytes[i] as char);
            if bytes[i] == b'\\' && i + 1 < bytes.len() {
                i += 1;
                out.push(bytes[i] as char);
            } else if bytes[i] == b'"' {
                in_str = false;
            }
            i += 1;
            continue;
        }
        if bytes[i] == b'"' {
            in_str = true;
            out.push('"');
            i += 1;
        } else if i + 1 < bytes.len() && bytes[i] == b'/' && bytes[i + 1] == b'/' {
            while i < bytes.len() && bytes[i] != b'\n' {
                i += 1;
            }
        } else if i + 1 < bytes.len() && bytes[i] == b'/' && bytes[i + 1] == b'*' {
            i += 2;
            while i + 1 < bytes.len() && !(bytes[i] == b'*' && bytes[i + 1] == b'/') {
                if bytes[i] == b'\n' {
                    out.push('\n');
                }
                i += 1;
            }
            i = (i + 2).min(bytes.len());
        } else {
            out.push(bytes[i] as char);
            i += 1;
        }
    }
    out
}

fn is_ident(s: &str) -> bool {
    let mut chars = s.chars();
    chars.next().is_some_and(|c| c.is_ascii_alphabetic() || c == '_')
        && chars.all(|c| c.is_ascii_alphanumeric() || c == '_' || c == '$')
}

/// Extracts `import pkg::*` / `pkg::item` package names from stripped SV source text.
pub fn extract_imported_packages(raw_text: &str) -> Vec<String> {
    let clean = strip_comments(raw_text);
    let mut out = Vec::new();
    let mut push = |p: &str| {
        if is_ident(p) && !matches!(p, "std" | "this" | "super" | "local") && !out.iter().any(|x| x == p) {
            out.push(p.to_string());
        }
    };
    for stmt in clean.split(';') {
        let t = stmt.trim_start();
        if let Some(rest) = t.strip_prefix("import") {
            if rest.starts_with([' ', '\t', '\r', '\n']) {
                for part in rest.trim().split(',') {
                    if let Some((pkg, _)) = part.split_once("::") {
                        push(pkg.trim());
                    }
                }
            }
        }
    }
    // Also catch direct `pkg_name::sym` references without an `import` clause.
    for (idx, _) in clean.match_indices("::") {
        let before = &clean[..idx];
        let start =
            before.rfind(|c: char| !(c.is_ascii_alphanumeric() || c == '_' || c == '$')).map(|i| i + 1).unwrap_or(0);
        let cand = &before[start..];
        // Skip parameterized `cls#(T)::type_id` (preceded by `)`).
        if !cand.is_empty() && cand.ends_with("_pkg") {
            push(cand);
        }
    }
    out
}

fn summarize_unit(raw_text: &str) -> UnitSummary {
    let clean = strip_comments(raw_text);
    let mut s = UnitSummary { imports: extract_imported_packages(&clean), ..UnitSummary::default() };
    let tokens: Vec<&str> = clean
        .split(|c: char| c.is_ascii_whitespace() || matches!(c, ';' | '(' | ')' | '#' | ',' | '{' | '}'))
        .filter(|w| !w.is_empty())
        .collect();
    let mut in_module = false;
    let mut i = 0;
    while i < tokens.len() {
        let w = tokens[i];
        match w {
            "package" => {
                s.has_design_unit = true;
                let next = tokens.get(i + 1).copied().unwrap_or("");
                let nm = if matches!(next, "automatic" | "static") {
                    tokens.get(i + 2).copied().unwrap_or("")
                } else {
                    next
                };
                if is_ident(nm) {
                    if nm == "uvm_pkg" {
                        s.declares_uvm_base = true;
                    }
                    s.packages.push(nm.to_string());
                }
            }
            "interface" => {
                let next = tokens.get(i + 1).copied().unwrap_or("");
                if next != "class" {
                    s.has_interface = true;
                    s.has_design_unit = true;
                }
            }
            "module" | "macromodule" => {
                s.has_design_unit = true;
                in_module = true;
                let next = tokens.get(i + 1).copied().unwrap_or("");
                let nm = if matches!(next, "automatic" | "static") {
                    tokens.get(i + 2).copied().unwrap_or("")
                } else {
                    next
                };
                if is_ident(nm) {
                    s.modules.push(nm.to_string());
                }
            }
            "endmodule" => {
                in_module = false;
            }
            "program" => {
                s.has_design_unit = true;
                s.has_program = true;
            }
            "checker" => {
                s.has_design_unit = true;
                s.has_checker = true;
            }
            "bind" => {
                s.has_bind = true;
            }
            "run_test" => {
                s.calls_run_test = true;
            }
            "primitive" | "config" => {
                s.has_design_unit = true;
            }
            "class" => {
                s.has_class = true;
                let mut k = i + 1;
                if matches!(tokens.get(k).copied(), Some("automatic" | "static")) {
                    k += 1;
                }
                if let Some(&cls_name) = tokens.get(k) {
                    if matches!(cls_name, "uvm_object" | "uvm_component") {
                        s.declares_uvm_base = true;
                    }
                    if is_ident(cls_name) {
                        for &ahead in tokens.iter().skip(k + 1).take(8) {
                            if ahead == "endclass" {
                                break;
                            }
                            if ahead == "uvm_test" || ahead.ends_with("::uvm_test") {
                                s.uvm_tests.push(cls_name.to_string());
                                break;
                            }
                        }
                    }
                }
            }
            _ => {}
        }
        i += 1;
    }
    // Lightweight module instantiation scan inside module lines (`child_mod u_inst (` or `child_mod #(...) u_inst (`).
    if in_module || !s.modules.is_empty() {
        const NON_INST_KW: &[&str] = &[
            "module",
            "macromodule",
            "endmodule",
            "interface",
            "endinterface",
            "package",
            "endpackage",
            "class",
            "endclass",
            "function",
            "endfunction",
            "task",
            "endtask",
            "begin",
            "end",
            "if",
            "else",
            "for",
            "foreach",
            "while",
            "repeat",
            "forever",
            "case",
            "casex",
            "casez",
            "endcase",
            "assign",
            "always",
            "always_ff",
            "always_comb",
            "always_latch",
            "initial",
            "final",
            "generate",
            "endgenerate",
            "logic",
            "bit",
            "byte",
            "shortint",
            "int",
            "longint",
            "integer",
            "time",
            "real",
            "shortreal",
            "realtime",
            "string",
            "void",
            "wire",
            "reg",
            "tri",
            "tri0",
            "tri1",
            "supply0",
            "supply1",
            "uwire",
            "wand",
            "wor",
            "input",
            "output",
            "inout",
            "ref",
            "parameter",
            "localparam",
            "typedef",
            "struct",
            "union",
            "enum",
            "import",
            "export",
            "genvar",
            "property",
            "sequence",
            "assert",
            "assume",
            "cover",
            "restrict",
            "clocking",
            "modport",
            "return",
            "disable",
            "fork",
            "join",
            "join_any",
            "join_none",
        ];
        for line in clean.lines() {
            let t = line.trim();
            if t.is_empty() || t.starts_with('`') || t.starts_with('.') {
                continue;
            }
            let first = t.split(|c: char| c.is_ascii_whitespace() || c == '#').next().unwrap_or("");
            if is_ident(first) && !NON_INST_KW.contains(&first) && (t.contains('(') || t.contains("#(")) {
                let after = t[first.len()..].trim_start();
                let inst_tok =
                    after.split(|c: char| c.is_ascii_whitespace() || matches!(c, '(' | '[')).next().unwrap_or("");
                if (after.starts_with("#(") || (is_ident(inst_tok) && !NON_INST_KW.contains(&inst_tok)))
                    && !s.instantiated_modules.iter().any(|m| m == first)
                {
                    s.instantiated_modules.push(first.to_string());
                }
            }
        }
    }
    s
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

/// Topologically orders `top_files` so defining `package`s precede importers,
/// followed by `$unit` class/typedef bundles, `interface`s, and `module`/`program`/`checker`s.
fn order_top_sources(
    top_files: &[PathBuf],
    summaries: &BTreeMap<PathBuf, UnitSummary>,
    pkg_to_file: &BTreeMap<String, PathBuf>,
) -> Vec<PathBuf> {
    let mut pkg_units: Vec<PathBuf> = Vec::new();
    let mut unit_bundles: Vec<PathBuf> = Vec::new();
    let mut iface_units: Vec<PathBuf> = Vec::new();
    let mut mod_units: Vec<PathBuf> = Vec::new();

    for f in top_files {
        let Some(sum) = summaries.get(f) else {
            mod_units.push(f.clone());
            continue;
        };
        if !sum.packages.is_empty() {
            pkg_units.push(f.clone());
        } else if !sum.has_design_unit {
            unit_bundles.push(f.clone());
        } else if sum.has_interface && sum.modules.is_empty() {
            iface_units.push(f.clone());
        } else {
            mod_units.push(f.clone());
        }
    }

    // DFS post-order over `pkg_units` preserving lexicographic order for independent packages.
    let pkg_set: BTreeSet<PathBuf> = pkg_units.iter().cloned().collect();
    let mut state: BTreeMap<PathBuf, u8> = BTreeMap::new(); // 0/absent = unvisited, 1 = visiting, 2 = done
    let mut ordered_pkgs: Vec<PathBuf> = Vec::with_capacity(pkg_units.len());

    fn visit(
        f: &PathBuf,
        pkg_set: &BTreeSet<PathBuf>,
        summaries: &BTreeMap<PathBuf, UnitSummary>,
        pkg_to_file: &BTreeMap<String, PathBuf>,
        state: &mut BTreeMap<PathBuf, u8>,
        out: &mut Vec<PathBuf>,
    ) {
        match state.get(f).copied().unwrap_or(0) {
            1 | 2 => return,
            _ => {}
        }
        state.insert(f.clone(), 1);
        if let Some(sum) = summaries.get(f) {
            for imp in &sum.imports {
                if let Some(dep_file) = pkg_to_file.get(imp) {
                    if dep_file != f && pkg_set.contains(dep_file) {
                        visit(dep_file, pkg_set, summaries, pkg_to_file, state, out);
                    }
                }
            }
        }
        state.insert(f.clone(), 2);
        out.push(f.clone());
    }

    for f in &pkg_units {
        visit(f, &pkg_set, summaries, pkg_to_file, &mut state, &mut ordered_pkgs);
    }

    let mut result = ordered_pkgs;
    result.extend(unit_bundles);
    result.extend(iface_units);
    result.extend(mod_units);
    result
}

/// Scans `root`; `cli_files`, when given, are the sources instead.
pub fn discover(root: &Path, cli_files: &[PathBuf]) -> Discovery {
    let root = root.canonicalize().unwrap_or_else(|_| root.to_path_buf());
    let mut d = Discovery { root: root.clone(), ..Discovery::default() };
    let (mut sv, mut lists, mut cols) = (Vec::new(), Vec::new(), CollateralsWalk::default());
    walk(&root, &mut sv, &mut lists, &mut cols);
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
        let proj_json = render_project_json(self, naming, preset, use_generated_fls, extra_defines);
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

fn json_escape(s: &str) -> String {
    crate::json::Json::Str(s.to_string()).to_string()
}

fn json_str_array(items: &[String], indent: &str) -> String {
    if items.is_empty() {
        return "[]".into();
    }
    let mut out = String::from("[\n");
    for (idx, item) in items.iter().enumerate() {
        let comma = if idx + 1 < items.len() { "," } else { "" };
        out.push_str(&format!("{indent}  {}{comma}\n", json_escape(item)));
    }
    out.push_str(indent);
    out.push(']');
    out
}

/// Renders a pure-Rust `.svlang-lint/config.json` (loads in <1 ms with zero Python runtime dependency).
/// When `filelists_override` is `Some(lists)` (e.g. `&["svlang.f"]`), compile inputs reference those
/// filelists instead of repeating individual `sources` and `include_dirs`.
pub fn render_config_json(
    d: &Discovery,
    naming: &[NamingChoice],
    preset: Option<&str>,
    filelists_override: Option<&[String]>,
) -> String {
    let preset_val = preset.map(str::trim).filter(|s| !s.is_empty()).unwrap_or("default");
    let mut o = String::from("{\n");
    o.push_str(&format!("  \"preset\": {},\n", json_escape(preset_val)));
    if let Some(fls) = filelists_override {
        o.push_str(&format!("  \"filelists\": {},\n", json_str_array(fls, "  ")));
        o.push_str("  \"defines\": [],\n");
    } else {
        if !d.filelists_rel.is_empty() {
            o.push_str(&format!("  \"filelists\": {},\n", json_str_array(&d.filelists_rel, "  ")));
        }
        o.push_str(&format!("  \"sources\": {},\n", json_str_array(&d.sources_rel, "  ")));
        o.push_str(&format!("  \"include_dirs\": {},\n", json_str_array(&d.include_dirs_rel, "  ")));
        o.push_str(&format!("  \"defines\": {},\n", json_str_array(&d.defines, "  ")));
    }
    o.push_str(&format!("  \"library_paths\": {}", json_str_array(&d.library_rel, "  ")));
    if !naming.is_empty() {
        o.push_str(",\n  \"naming\": {\n");
        for (idx, n) in naming.iter().enumerate() {
            let comma = if idx + 1 < naming.len() { "," } else { "" };
            if n.disable {
                o.push_str(&format!("    {}: {{ \"enabled\": false }}{comma}\n", json_escape(&n.target)));
            } else {
                o.push_str(&format!(
                    "    {}: {{ \"pattern\": {}, \"prefix\": \"\", \"suffix\": \"\" }}{comma}\n",
                    json_escape(&n.target),
                    json_escape(&n.pattern)
                ));
            }
        }
        o.push_str("  }");
    }
    o.push_str(",\n  \"waivers\": []\n}\n");
    o
}

/// Renders the unified `.svlang/project.json` manifest supporting pre-configured lock
/// (`"auto_discover": false`), multiple RTL/DV/FPV targets, hardware collaterals
/// (`rdl`, `ipxact`, `sdc`, `upf`), library paths, house naming, and waivers.
pub fn render_project_json(
    d: &Discovery,
    naming: &[NamingChoice],
    preset: Option<&str>,
    use_generated_filelists: bool,
    extra_defines: &[String],
) -> String {
    let explicit_preset = preset.map(str::trim).filter(|s| !s.is_empty());
    let top_preset = explicit_preset.unwrap_or("default");
    let mut o = String::from("{\n");
    o.push_str("  \"auto_discover\": false,\n");
    o.push_str(&format!("  \"preset\": {},\n", json_escape(top_preset)));
    if let Some(def_t) = &d.default_target {
        o.push_str(&format!("  \"default_target\": {},\n", json_escape(def_t)));
    }
    if !d.targets.is_empty() {
        o.push_str("  \"targets\": {\n");
        for (idx, t) in d.targets.iter().enumerate() {
            let comma = if idx + 1 < d.targets.len() { "," } else { "" };
            let t_preset = explicit_preset.unwrap_or(t.preset.as_str());
            o.push_str(&format!("    {}: {{\n", json_escape(&t.name)));
            o.push_str(&format!("      \"kind\": {},\n", json_escape(&t.kind)));
            if let Some(top) = &t.top {
                o.push_str(&format!("      \"top\": {},\n", json_escape(top)));
            }
            o.push_str(&format!("      \"preset\": {},\n", json_escape(t_preset)));
            if use_generated_filelists && t.filelists_rel.is_empty() {
                let gen_fl = vec![format!(".svlang/generated/{}.f", t.slug)];
                o.push_str(&format!("      \"filelists\": {}\n", json_str_array(&gen_fl, "      ")));
            } else if !t.filelists_rel.is_empty() {
                o.push_str(&format!("      \"filelists\": {}\n", json_str_array(&t.filelists_rel, "      ")));
            } else {
                o.push_str(&format!("      \"sources\": {},\n", json_str_array(&t.sources_rel, "      ")));
                o.push_str(&format!("      \"include_dirs\": {},\n", json_str_array(&t.include_dirs_rel, "      ")));
                let mut defs = t.defines.clone();
                for ed in extra_defines {
                    let tr = ed.trim();
                    if !tr.is_empty() && !defs.iter().any(|x| x == tr) {
                        defs.push(tr.to_string());
                    }
                }
                o.push_str(&format!("      \"defines\": {}\n", json_str_array(&defs, "      ")));
            }
            o.push_str(&format!("    }}{comma}\n"));
        }
        o.push_str("  },\n");
    } else if use_generated_filelists {
        let gen_fl = vec![".svlang/generated/project.f".to_string()];
        o.push_str(&format!("  \"filelists\": {},\n", json_str_array(&gen_fl, "  ")));
    } else {
        if !d.filelists_rel.is_empty() {
            o.push_str(&format!("  \"filelists\": {},\n", json_str_array(&d.filelists_rel, "  ")));
        }
        o.push_str(&format!("  \"sources\": {},\n", json_str_array(&d.sources_rel, "  ")));
        o.push_str(&format!("  \"include_dirs\": {},\n", json_str_array(&d.include_dirs_rel, "  ")));
        o.push_str(&format!("  \"defines\": {},\n", json_str_array(&d.defines, "  ")));
    }
    if !d.rdl_files_rel.is_empty()
        || !d.ipxact_files_rel.is_empty()
        || !d.sdc_files_rel.is_empty()
        || !d.upf_files_rel.is_empty()
    {
        o.push_str("  \"collaterals\": {\n");
        o.push_str(&format!("    \"rdl\": {},\n", json_str_array(&d.rdl_files_rel, "    ")));
        o.push_str(&format!("    \"ipxact\": {},\n", json_str_array(&d.ipxact_files_rel, "    ")));
        o.push_str(&format!("    \"sdc\": {},\n", json_str_array(&d.sdc_files_rel, "    ")));
        o.push_str(&format!("    \"upf\": {}\n", json_str_array(&d.upf_files_rel, "    ")));
        o.push_str("  },\n");
    }
    o.push_str(&format!("  \"library_paths\": {}", json_str_array(&d.library_rel, "  ")));
    if !naming.is_empty() {
        o.push_str(",\n  \"naming\": {\n");
        for (idx, n) in naming.iter().enumerate() {
            let comma = if idx + 1 < naming.len() { "," } else { "" };
            if n.disable {
                o.push_str(&format!("    {}: {{ \"enabled\": false }}{comma}\n", json_escape(&n.target)));
            } else {
                o.push_str(&format!(
                    "    {}: {{ \"pattern\": {}, \"prefix\": \"\", \"suffix\": \"\" }}{comma}\n",
                    json_escape(&n.target),
                    json_escape(&n.pattern)
                ));
            }
        }
        o.push_str("  }");
    }
    o.push_str(",\n  \"waivers\": []\n}\n");
    o
}

/// The ending a name's convention is judged by: from the last `_` for
/// snake_case, else the last capitalised word.
fn ending(n: &str) -> String {
    if let Some(u) = n.rfind('_').filter(|&u| u > 0) {
        return n[u..].to_string();
    }
    let b = n.as_bytes();
    let mut i = b.len();
    while i > 1 && !b[i - 1].is_ascii_uppercase() {
        i -= 1;
    }
    if i > 1 {
        n[i - 1..].to_string()
    } else {
        String::new()
    }
}

/// Infers house naming conventions for the UVM class kinds of the user
/// classes (outside `library_dir`), as svlang-lint's `inferNaming`.
pub fn infer_naming(design: &Design, library_dir: Option<&Path>) -> Vec<NamingChoice> {
    use crate::rules::style::configurable_naming_engine::{class_kind, convention};
    let mut names: BTreeMap<&'static str, Vec<&str>> = BTreeMap::new();
    for c in crate::support::uvm_classes::user_classes(design) {
        if let Some(lib) = library_dir {
            let f = crate::tbgraph::where_of(design.files(), c.loc).file;
            let f = Path::new(&f).canonicalize().unwrap_or_else(|_| PathBuf::from(&f));
            if f.starts_with(lib) {
                continue;
            }
        }
        if let Some(kind) = class_kind(design, c.id).filter(|k| k.starts_with("Uvm")) {
            names.entry(kind).or_default().push(&c.name);
        }
    }
    let mut out = Vec::new();
    for (kind, list) in names {
        if list.len() < 2 {
            continue;
        }
        let Some((default, _)) = convention(kind, "") else { continue };
        let pass = list.iter().filter(|n| convention(kind, n).is_some_and(|c| c.1)).count();
        // 80% already follow the default.
        if pass * 10 >= list.len() * 8 {
            continue;
        }
        let mut endings: BTreeMap<String, usize> = BTreeMap::new();
        for n in &list {
            *endings.entry(ending(n)).or_default() += 1;
        }
        let mut sorted: Vec<(String, usize)> = endings.into_iter().collect();
        sorted.sort_by_key(|e| std::cmp::Reverse(e.1));
        let (mut chosen, mut covered) = (Vec::new(), 0);
        for (e, n) in &sorted {
            if e.is_empty() || *n < 2 || chosen.len() == 3 {
                break;
            }
            chosen.push(e.clone());
            covered += n;
            if covered * 10 >= list.len() * 8 {
                break;
            }
        }
        let fits = !chosen.is_empty() && covered * 10 >= list.len() * 8;
        let mut c =
            NamingChoice { target: kind.to_string(), pattern: String::new(), disable: !fits, evidence: String::new() };
        if fits {
            c.pattern = format!("^[A-Za-z0-9_]*({})$", chosen.join("|"));
            c.evidence = format!("{covered} of {} classes end in {}", list.len(), chosen.join(" or "));
        } else {
            let top = sorted.first().map_or_else(|| "none".to_string(), |(e, n)| format!("{e} x{n}"));
            c.evidence = format!("no common ending across {} classes (top: {top})", list.len());
        }
        c.evidence.push_str(&format!("; {pass} follow the default {default}"));
        out.push(c);
    }
    out
}

fn py_list(items: &[String], indent: &str) -> String {
    if items.is_empty() {
        return "[]".into();
    }
    let mut out = String::from("[\n");
    for i in items {
        out.push_str(&format!("{indent}    \"{i}\",\n"));
    }
    out + indent + "]"
}

/// The `.svlang-lint/config.py` text.
pub fn render_config(d: &Discovery, naming: &[NamingChoice]) -> String {
    let mut o = String::from(
        r#""""svlang-lint project configuration, written by `svlang-lint --init`.

Paths are relative to the project root (the folder holding .svlang-lint/).
See docs/guide/project_config.md for every setting.
"""
from svlang_lint.config import ProjectConfig, RuleConfig, Waiver, Severity


class Project(ProjectConfig):
"#,
    );
    o.push_str(&format!("    # {}. {} SystemVerilog files scanned.\n", d.uvm_note, d.sv_files));
    if !d.filelists_rel.is_empty() {
        o.push_str(&format!("    filelists = {}\n", py_list(&d.filelists_rel, "    ")));
    }
    for f in &d.unused_filelists {
        o.push_str(&format!("    # Found {f}, but it did not load as a file list (simulator-only options?).\n"));
    }
    o.push_str(&format!("    sources = {}\n", py_list(&d.sources_rel, "    ")));
    o.push_str(&format!("    include_dirs = {}\n", py_list(&d.include_dirs_rel, "    ")));
    o.push_str("    defines = []\n\n");
    o.push_str("    # Third-party code: compiled so the testbench elaborates, never reported.\n");
    o.push_str(&format!("    library_paths = {}\n", py_list(&d.library_rel, "    ")));
    if !naming.is_empty() {
        o.push_str("\n    # Naming conventions learnt from the code (default kept where 80% already follow it).\n");
        o.push_str("    naming = {\n");
        for n in naming {
            o.push_str(&format!("        # {}\n", n.evidence));
            if n.disable {
                o.push_str(&format!("        \"{}\": {{\"enabled\": False}},\n", n.target));
            } else {
                o.push_str(&format!(
                    "        \"{}\": {{\"pattern\": r\"{}\", \"prefix\": \"\", \"suffix\": \"\"}},\n",
                    n.target, n.pattern
                ));
            }
        }
        o.push_str("    }\n");
    }
    o.push_str(
        r#"
    # The rule set: "default" finds bugs and methodology problems; "all" adds
    # style, maintainability and advisory rules. A rule configured below
    # runs whatever the preset.
    # preset = "all"

    # Per-rule settings, e.g.:
    # class MaxLineLength(RuleConfig):
    #     max_columns = 120

    waivers = [
        # Waiver("UVM-OBJ-002", path="tb/stress_seq.sv", line=142,
        #        reason="...", owner="you", expires="2027-06-30"),
    ]
"#,
    );
    o
}

#[cfg(test)]
mod tests {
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
}
