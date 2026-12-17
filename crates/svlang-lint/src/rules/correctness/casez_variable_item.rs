//! RTL-DAT-008 (CasezVariableItem): Flags `casez` statements with non-constant
//! case-item expressions. Per IEEE 1800 § 12.5.1, `casez` treats `z` bits in
//! both the selector and case-item expressions as don't-care wildcards; a
//! dynamic case item containing `z` silently matches unintended branches.

use svlang::semantic::oracle::TypeOracle;
use svlang::syntax::{NodeId, SyntaxKind::*};

use crate::expr_types::expr_types;
use crate::support::class_items::{call_name, kids, user_code};
use crate::support::routine_bodies::case_parts;
use crate::support::slang_ast::{lookup, DeclKind};
use crate::syntax::{case_statements, Cst};
use crate::{Severity, Sink};

const CONST_SYSCALLS: &[&str] = &[
    "$clog2",
    "$bits",
    "$size",
    "$high",
    "$low",
    "$left",
    "$right",
    "$increment",
    "$dimensions",
    "$unpacked_dimensions",
    "$signed",
    "$unsigned",
];

fn is_pkg_const_or_enum(c: &Cst, pkg: &str, name: &str) -> bool {
    for tree in c.all {
        for n in tree.preorder() {
            if tree.kind(n) != PackageDecl {
                continue;
            }
            let Some(pnm) = tree.child(n, Name) else { continue };
            if tree.bare_text(pnm) != pkg {
                continue;
            }
            for ch in tree.children(n) {
                match tree.kind(ch) {
                    ParamDecl => {
                        for d in tree.children(ch).filter(|&x| tree.kind(x) == Declarator) {
                            if tree.child(d, Name).is_some_and(|x| tree.bare_text(x) == name) {
                                return true;
                            }
                        }
                    }
                    TypedefDecl => {
                        if let Some(dt) = tree.child(ch, DataType) {
                            if tree.node(dt).children.iter().any(|x| match *x {
                                svlang::syntax::Child::Token(t) => tree.tokens[t as usize].text.as_ref() == "enum",
                                _ => false,
                            }) {
                                for d in tree.children(dt).filter(|&x| tree.kind(x) == Declarator) {
                                    if tree.child(d, Name).is_some_and(|x| tree.bare_text(x) == name) {
                                        return true;
                                    }
                                }
                            }
                        }
                    }
                    _ => {}
                }
            }
        }
    }
    false
}

fn is_const_casez_item(
    c: &Cst,
    oracle: &TypeOracle,
    types: &svlang::semantic::fx::FxMap<(usize, NodeId), crate::expr_types::ETy>,
    e: NodeId,
) -> bool {
    let e = c.strip(e);
    if c.kind(e) == Literal {
        return true;
    }
    if oracle.eval(c.index(), e).is_some() {
        return true;
    }
    match c.kind(e) {
        ConcatExpr | BinaryExpr | PrefixExpr | CondExpr | SelectExpr => {
            let ks = kids(c, e);
            !ks.is_empty() && ks.iter().all(|&k| is_const_casez_item(c, oracle, types, k))
        }
        CastExpr => kids(c, e).get(1).is_some_and(|&inner| is_const_casez_item(c, oracle, types, inner)),
        CallExpr => {
            let Some(nm) = call_name(c, e) else { return false };
            if !CONST_SYSCALLS.contains(&nm) {
                return false;
            }
            crate::expr_types::call_args(c, e).into_iter().all(|a| is_const_casez_item(c, oracle, types, a))
        }
        NameExpr => {
            let name = c.tree.bare_text(e);
            if oracle.enum_member(c.index(), e, &name).is_some() {
                return true;
            }
            match lookup(c, e, &name) {
                Some(d) if d.kind == DeclKind::Parameter => true,
                Some(d) => {
                    // `genvar` declarations are compile-time constants.
                    c.parent(d.node).is_some_and(|p| c.tok(p, "genvar").is_some())
                }
                None => {
                    // Unresolved name (e.g., parameter from an unincluded package in a
                    // standalone single-file lint): do not false-positive when completely unknown.
                    types.get(&(c.index(), e)).is_none()
                }
            }
        }
        ScopedExpr => {
            let toks: Vec<&str> = c.tree.token_range(e).iter().map(|&t| c.text_of(t)).collect();
            match toks.as_slice() {
                [pkg, "::", name] => {
                    if is_pkg_const_or_enum(c, pkg, name) {
                        return true;
                    }
                    // Unresolved external package member: avoid false positives.
                    oracle.package_member(pkg, name).is_none()
                }
                _ => false,
            }
        }
        _ => false,
    }
}

pub(crate) fn casez_variable_item(c: &Cst, s: &mut Sink) {
    let casezs: Vec<(NodeId, u32)> = case_statements(c)
        .into_iter()
        .filter(|&(n, kw)| c.text_of(kw) == "casez" && !c.tree.tokens[kw as usize].from_macro && user_code(c, n))
        .collect();
    if casezs.is_empty() {
        return;
    }
    let oracle = TypeOracle::new(c.all);
    let types = expr_types(c);
    for (cs, _) in casezs {
        let parts = case_parts(c, cs);
        for (labels, _stmt, is_default) in parts.items {
            if is_default {
                continue;
            }
            for label in labels {
                let Some(at) = c.first_tok(label) else { continue };
                if c.tree.tokens[at as usize].from_macro {
                    continue;
                }
                if !is_const_casez_item(c, &oracle, &types, label) {
                    s.add(
                        "RTL-DAT-008",
                        "CasezVariableItem",
                        Severity::Warning,
                        format!(
                            "Non-constant case item '{}' in 'casez' statement. Per IEEE 1800 § 12.5.1, 'casez' treats 'z' bits in both the selector and case items as don't-care wildcards; a high-impedance ('z) signal in a variable case item silently matches unintended branches. Use constant wildcard patterns (e.g. 4'b1???) or replace with 'case' / 'case (...) inside'.",
                            c.tree.bare_text(label),
                        ),
                        c.loc(at),
                    );
                }
            }
        }
    }
}
