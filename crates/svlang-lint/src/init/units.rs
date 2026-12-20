//! Lightweight lexical summarization and topological compilation ordering for
//! discovered SystemVerilog source units.

use std::collections::{BTreeMap, BTreeSet};
use std::path::PathBuf;

/// The `` `include "x" `` names in `text` (comments skipped via `svlang::source::owners::includes`).
pub(super) fn includes(text: &str) -> Vec<String> {
    svlang::source::owners::includes(text).into_iter().map(|(n, _)| n).collect()
}

/// Lightweight lexical summary of a SystemVerilog file for topological compile ordering
/// and zero-config project discovery.
#[derive(Default, Clone)]
pub(super) struct UnitSummary {
    pub(super) packages: Vec<String>,
    pub(super) imports: Vec<String>,
    pub(super) modules: Vec<String>,
    pub(super) instantiated_modules: Vec<String>,
    pub(super) uvm_tests: Vec<String>,
    pub(super) has_interface: bool,
    pub(super) has_design_unit: bool,
    pub(super) declares_uvm_base: bool,
    pub(super) has_class: bool,
    pub(super) has_program: bool,
    pub(super) has_checker: bool,
    pub(super) has_bind: bool,
    pub(super) calls_run_test: bool,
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

pub(super) fn summarize_unit(raw_text: &str) -> UnitSummary {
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

/// Topologically orders `top_files` so defining `package`s precede importers,
/// followed by `$unit` class/typedef bundles, `interface`s, and `module`/`program`/`checker`s.
pub(super) fn order_top_sources(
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
