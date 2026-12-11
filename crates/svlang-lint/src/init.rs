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

fn walk(dir: &Path, sv: &mut Vec<PathBuf>, lists: &mut Vec<PathBuf>) {
    let Ok(rd) = std::fs::read_dir(dir) else { return };
    let mut entries: Vec<PathBuf> = rd.flatten().map(|e| e.path()).collect();
    entries.sort();
    for p in entries {
        if sv.len() >= MAX_FILES {
            return;
        }
        if p.is_dir() {
            if !p.file_name().is_some_and(|n| skip_dir(&n.to_string_lossy())) {
                walk(&p, sv, lists);
            }
            continue;
        }
        match p.extension().and_then(|e| e.to_str()) {
            Some("sv" | "svh" | "v" | "vh" | "svi" | "svp") => sv.push(p),
            Some("f" | "F" | "vc") => lists.push(p),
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
#[derive(Default)]
struct UnitSummary {
    packages: Vec<String>,
    imports: Vec<String>,
    modules: Vec<String>,
    instantiated_modules: Vec<String>,
    uvm_tests: Vec<String>,
    has_interface: bool,
    has_design_unit: bool,
    declares_uvm_base: bool,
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
            "program" | "checker" | "primitive" | "config" => {
                s.has_design_unit = true;
            }
            "class" => {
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
    let (mut sv, mut lists) = (Vec::new(), Vec::new());
    walk(&root, &mut sv, &mut lists);
    d.sv_files = sv.len();
    d.all_filelists_rel = lists.iter().map(|f| rel(f, &root)).collect();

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
        d.sources_rel.push(uvm_pkg);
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
        for f in ordered {
            d.sources_rel.push(rel(&f, &root));
        }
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
    pub fn infer_naming_for_discovery(&self) -> Vec<NamingChoice> {
        svlang_model::load_with_trees(&self.compile_args())
            .ok()
            .map(|(design, _)| {
                let lib = self.library_rel.first().map(|l| self.resolve_path(l));
                infer_naming(&design, lib.as_deref())
            })
            .unwrap_or_default()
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
}
