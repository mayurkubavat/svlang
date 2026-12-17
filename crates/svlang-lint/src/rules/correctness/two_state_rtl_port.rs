//! RTL-DAT-009 (TwoStateRtlPort): Flags synthesizable RTL module ports declared
//! with 2-state integral types (`bit`, `int`, `byte`, `shortint`, `longint`, or
//! typedefs/enums/packed structs resolving to 2-state integral types), which
//! silently coerce unknown `X`/`Z` values to `0` at module boundaries.

use svlang::semantic::oracle::TypeOracle;
use svlang::syntax::{NodeId, SyntaxKind::*};

use super::four_state_to_two_state_assign::is_sim_only_module;
use crate::support::class_items::{declarators, own, user_code};
use crate::support::sema_facts::ast_ok;
use crate::syntax::Cst;
use crate::{Severity, Sink};

const NET_TYPES: &[&str] =
    &["wire", "tri", "tri0", "tri1", "wand", "triand", "wor", "trior", "trireg", "uwire", "supply0", "supply1"];

fn emit_two_state_port(c: &Cst, s: &mut Sink, port_name: &str, type_text: &str, dir: &str, tok: u32) {
    if c.tree.tokens[tok as usize].from_macro {
        return;
    }
    s.add(
        "RTL-DAT-009",
        "TwoStateRtlPort",
        Severity::Warning,
        format!(
            "RTL module {} port '{}' has 2-state type '{}' (IEEE 1800 § 6.11). Connecting 4-state signals to a 2-state port silently coerces 'x'/'z' to '0' at the module boundary, hiding upstream X-propagation bugs. Use a 4-state type such as 'logic'.",
            dir, port_name, type_text,
        ),
        c.loc(tok),
    );
}

fn check_module_ports(c: &Cst, oracle: &TypeOracle, m: NodeId, s: &mut Sink) {
    // 1. ANSI ports inside `ModuleDecl -> Header -> PortList`.
    let port_list =
        c.tree.child(m, Header).and_then(|h| c.tree.child(h, PortList)).or_else(|| c.tree.child(m, PortList));
    if let Some(pl) = port_list {
        let mut cur_dir: Option<&str> = None;
        let mut cur_dt: Option<NodeId> = None;
        for p in c.tree.children(pl).filter(|&k| c.kind(k) == Port) {
            let toks = own(c, p);
            let dir_tok = toks.iter().copied().find(|t| matches!(*t, "input" | "output" | "inout" | "ref"));
            let has_net_or_iface = toks.iter().any(|t| *t == "interface" || NET_TYPES.contains(t));
            let dt = c.tree.child(p, DataType);
            if let Some(d) = dir_tok {
                cur_dir = Some(d);
                cur_dt = dt;
            } else if dt.is_some() {
                cur_dt = dt;
            } else if has_net_or_iface {
                cur_dt = None;
            }
            let Some(dir) = cur_dir else { continue };
            if dir == "ref" {
                continue;
            }
            let Some(dt_node) = cur_dt else { continue };
            if c.first_tok(dt_node).is_some_and(|t| c.tree.tokens[t as usize].from_macro) {
                continue;
            }
            let ty = oracle.data_type(c.index(), dt_node);
            if !ty.integral.is_some_and(|(_, _, four)| !four) {
                continue;
            }
            let dcls = declarators(c, p);
            if dcls.is_empty() {
                if let Some(tok) = c.first_tok(p) {
                    emit_two_state_port(c, s, "", &ty.text, dir, tok);
                }
            } else {
                for (_, pname, ptok) in dcls {
                    emit_two_state_port(c, s, &pname, &ty.text, dir, ptok);
                }
            }
        }
    }

    // 2. Non-ANSI port declarations directly inside the module body (`input bit a;`).
    for decl in c.tree.children(m).filter(|&k| c.kind(k) == DataDecl) {
        let toks = own(c, decl);
        let Some(dir) = toks.iter().copied().find(|t| matches!(*t, "input" | "output" | "inout")) else {
            continue;
        };
        let Some(dt_node) = c.tree.child(decl, DataType) else { continue };
        if c.first_tok(dt_node).is_some_and(|t| c.tree.tokens[t as usize].from_macro) {
            continue;
        }
        let ty = oracle.data_type(c.index(), dt_node);
        if !ty.integral.is_some_and(|(_, _, four)| !four) {
            continue;
        }
        for (_, pname, ptok) in declarators(c, decl) {
            emit_two_state_port(c, s, &pname, &ty.text, dir, ptok);
        }
    }
}

pub(crate) fn two_state_rtl_port(c: &Cst, s: &mut Sink) {
    let mods: Vec<NodeId> = c
        .nodes(ModuleDecl)
        .into_iter()
        .filter(|&m| user_code(c, m) && ast_ok(c, m) && !is_sim_only_module(c, m))
        .collect();
    if mods.is_empty() {
        return;
    }
    let oracle = TypeOracle::new(c.all);
    for m in mods {
        check_module_ports(c, &oracle, m, s);
    }
}
