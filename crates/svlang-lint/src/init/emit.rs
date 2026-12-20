//! Project configuration renderers (`.svlang/project.json`,
//! `.svlang-lint/config.json`, `.svlang-lint/config.py`) and UVM house naming
//! inference.

use std::collections::BTreeMap;
use std::path::{Path, PathBuf};

use svlang_model::Design;

use super::{Discovery, NamingChoice};

pub(super) fn json_escape(s: &str) -> String {
    crate::json::quote_str(s)
}

pub(super) fn json_str_array(items: &[String], indent: &str) -> String {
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
pub(super) fn ending(n: &str) -> String {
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
