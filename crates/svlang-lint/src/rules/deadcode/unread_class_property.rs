//! SVL-DED-005 (UnreadClassProperty): Flags class properties that are assigned
//! or written to, but never read anywhere in the class (or externally for
//! public properties).

use std::collections::{HashMap, HashSet};

use crate::support::ast::{class_properties, is_ident, kids, last_tok, usage, Usage};
use crate::syntax::Cst;
use crate::{Severity, Sink};
use svlang::syntax::{NodeId, SyntaxKind};
use svlang_model::{Design, Visibility};
use SyntaxKind::*;

/// Extracts the bare type name (`pkg::uvm_analysis_imp#(int, scb)` -> `uvm_analysis_imp`).
fn base_type_name(ty: &str) -> &str {
    let s = ty.trim();
    let s = s.split('#').next().unwrap_or(s);
    let s = s.split('[').next().unwrap_or(s);
    let s = s.trim();
    s.rsplit("::").next().unwrap_or(s).trim()
}

const UVM_COMPONENT_BASES: &[&str] = &[
    "uvm_component",
    "uvm_test",
    "uvm_env",
    "uvm_agent",
    "uvm_driver",
    "uvm_monitor",
    "uvm_sequencer",
    "uvm_sequencer_base",
    "uvm_scoreboard",
    "uvm_subscriber",
    "uvm_reg_predictor",
];

/// Returns the bare base class name from `class Foo extends pkg::Bar #(T);`.
fn cst_base_class(c: &Cst, cls: NodeId) -> Option<String> {
    let ext = c.tree.child(cls, Header).and_then(|h| c.tree.child(h, Extends))?;
    let dt = c.tree.child(ext, DataType)?;
    Some(base_type_name(&c.tree.bare_text(dt)).to_string())
}

/// UVM child components and TLM port/export/imp/fifo handles are registered
/// with `this` parent and driven/connected externally by the UVM framework or
/// parent `uvm_env`/`uvm_agent`.
fn is_uvm_managed_handle(ty_base: &str, component_classes: &HashSet<String>) -> bool {
    if component_classes.contains(ty_base) || UVM_COMPONENT_BASES.contains(&ty_base) {
        return true;
    }
    ty_base.starts_with("uvm_")
        && (ty_base.starts_with("uvm_tlm_")
            || ty_base.contains("_port")
            || ty_base.contains("_export")
            || ty_base.contains("_imp")
            || ty_base.contains("_fifo")
            || ty_base.contains("_socket"))
}

/// Property visibility and bare type name for each declared property in `cls`.
fn prop_meta(c: &Cst, cls: NodeId) -> HashMap<String, (Visibility, String)> {
    let mut out = HashMap::new();
    for item in kids(c, cls) {
        if c.kind(item) != DataDecl {
            continue;
        }
        if c.toks(item).any(|t| matches!(c.text_of(t), "rand" | "randc")) {
            continue;
        }
        let vis = if c.toks(item).any(|t| c.text_of(t) == "local") {
            Visibility::Local
        } else if c.toks(item).any(|t| c.text_of(t) == "protected") {
            Visibility::Protected
        } else {
            Visibility::Public
        };
        let ty_base = c
            .tree
            .child(item, DataType)
            .map(|dt| base_type_name(&c.tree.bare_text(dt)).to_string())
            .unwrap_or_default();
        for d in kids(c, item) {
            if c.kind(d) != Declarator {
                continue;
            }
            let Some(name) = c.tree.child(d, Name) else { continue };
            let Some(t) = c.first_tok(name) else { continue };
            out.insert(c.text_of(t).to_string(), (vis, ty_base.clone()));
        }
    }
    out
}

/// Collects member reads inside the index expressions and intermediate
/// dereferences of an assignment LHS (`a.b[c.idx].d = v` reads `b`, `c.idx`,
/// not `.d`).
fn collect_lhs_member_reads(c: &Cst, lhs: NodeId, out: &mut HashSet<String>) {
    let k = kids(c, lhs);
    match c.kind(lhs) {
        SelectExpr => {
            if let Some(&base) = k.first() {
                collect_lhs_member_reads(c, base, out);
            }
            for &idx in k.iter().skip(1) {
                collect_external_member_reads(c, idx, out);
            }
        }
        MemberExpr => {
            if let Some(&base) = k.first() {
                collect_external_member_reads(c, base, out);
            }
        }
        ConcatExpr => {
            for x in k {
                collect_lhs_member_reads(c, x, out);
            }
        }
        _ => {}
    }
}

/// Collects member names read via `obj.prop` (excluding `this.prop` /
/// `super.prop` and pure assignment LHS targets) across a CST.
fn collect_external_member_reads(c: &Cst, n: NodeId, out: &mut HashSet<String>) {
    let k = kids(c, n);
    match c.kind(n) {
        BinaryExpr => {
            let op = c.toks(n).next().map(|t| c.text_of(t)).unwrap_or("");
            if op == "=" && k.len() == 2 {
                collect_lhs_member_reads(c, k[0], out);
                collect_external_member_reads(c, k[1], out);
                return;
            }
        }
        PrefixExpr | PostfixExpr => {
            let op = c.toks(n).next().map(|t| c.text_of(t)).unwrap_or("");
            if matches!(op, "++" | "--") && c.parent(n).is_some_and(|p| c.kind(p) == ExprStmt) {
                if let Some(&operand) = k.first() {
                    collect_lhs_member_reads(c, operand, out);
                }
                return;
            }
        }
        MemberExpr => {
            let self_recv = k.first().is_some_and(|&b| {
                c.kind(b) == NameExpr && c.first_tok(b).is_some_and(|t| matches!(c.text_of(t), "this" | "super"))
            });
            if !self_recv {
                if let Some(t) = last_tok(c, n).filter(|&t| is_ident(c, t)) {
                    out.insert(c.text_of(t).to_string());
                }
            }
        }
        _ => {}
    }
    for x in k {
        collect_external_member_reads(c, x, out);
    }
}

pub(crate) fn unread_property(d: &Design, csts: &[Cst], s: &mut Sink) {
    let mut component_classes: HashSet<String> = d
        .classes()
        .iter()
        .filter(|c| c.uvm.is_component())
        .flat_map(|c| {
            let bare = c.name.rsplit("::").next().unwrap_or(&c.name);
            [c.name.clone(), bare.to_string()]
        })
        .collect();
    // Also recognize classes extending standard UVM component bases when
    // `uvm_pkg.sv` is not compiled on the command line (e.g., standalone `-I`).
    let mut cst_parents: Vec<(String, String)> = Vec::new();
    for c in csts {
        for cls in c.nodes(ClassDecl) {
            let Some(name) = c.tree.child(cls, Name) else { continue };
            let Some(base) = cst_base_class(c, cls) else { continue };
            cst_parents.push((c.tree.bare_text(name), base));
        }
    }
    let mut changed = true;
    while changed {
        changed = false;
        for (cls_name, base) in &cst_parents {
            if !component_classes.contains(cls_name)
                && (UVM_COMPONENT_BASES.contains(&base.as_str()) || component_classes.contains(base))
            {
                component_classes.insert(cls_name.clone());
                changed = true;
            }
        }
    }

    // Collect external `.prop` reads across all linted files.
    let mut external_reads: HashSet<String> = HashSet::new();
    for c in csts {
        collect_external_member_reads(c, c.tree.root, &mut external_reads);
    }

    // Collect out-of-line (`extern`) method bodies per class name.
    let mut extern_usage: HashMap<String, Usage> = HashMap::new();
    for c in csts {
        for kind in [FunctionDecl, TaskDecl] {
            for f in c.nodes(kind) {
                if c.parent(f).is_some_and(|p| c.kind(p) == ClassDecl) {
                    continue;
                }
                let Some(nm) = c.tree.child(f, Name) else { continue };
                let full = c.tree.bare_text(nm);
                let parts: Vec<&str> = full.split("::").collect();
                if parts.len() >= 2 {
                    let cls_name = parts[parts.len() - 2].to_string();
                    let u = extern_usage.entry(cls_name).or_default();
                    usage(c, f, false, u);
                }
            }
        }
    }

    // Per-class read sets, so subclasses reading inherited `protected`/public properties count.
    let mut class_reads: HashMap<String, HashSet<String>> = HashMap::new();
    let mut collected = Vec::new();
    for (ci, c) in csts.iter().enumerate() {
        for cls in c.nodes(ClassDecl) {
            let Some(name) = c.tree.child(cls, Name) else { continue };
            let class = c.tree.bare_text(name);
            let (props, mut u) = class_properties(c, cls, false);
            if let Some(eu) = extern_usage.get(&class) {
                u.written.extend(eu.written.iter().cloned());
                u.read.extend(eu.read.iter().cloned());
            }
            class_reads.entry(class.clone()).or_default().extend(u.read.iter().cloned());
            let meta = prop_meta(c, cls);
            collected.push((ci, class, props, u, meta));
        }
    }

    // Map base class name -> derived class names via the semantic model.
    let mut derived_by_base: HashMap<&str, Vec<&str>> = HashMap::new();
    for sub in d.classes() {
        for anc in d.ancestors(sub.id) {
            derived_by_base.entry(anc.name.as_str()).or_default().push(sub.name.as_str());
        }
    }

    for (ci, class, props, u, meta) in collected {
        let c = &csts[ci];
        let subs = derived_by_base.get(class.as_str());
        for (p, t, _) in props {
            if !u.written.contains(&p) || u.read.contains(&p) {
                continue;
            }
            let (vis, ty_base) = meta.get(&p).map(|(v, ty)| (*v, ty.as_str())).unwrap_or((Visibility::Public, ""));
            if is_uvm_managed_handle(ty_base, &component_classes) {
                continue;
            }
            if vis == Visibility::Public && external_reads.contains(&p) {
                continue;
            }
            if vis != Visibility::Local
                && subs.is_some_and(|ds| ds.iter().any(|dn| class_reads.get(*dn).is_some_and(|r| r.contains(&p))))
            {
                continue;
            }
            s.add(
                "SVL-DED-005",
                "UnreadClassProperty",
                Severity::Info,
                format!(
                    "Class property '{p}' is assigned or updated, but its value is never read in class '{class}'. Unread properties waste heap memory and indicate dead instrumentation or redundant state."
                ),
                c.loc(t),
            );
        }
    }
}
