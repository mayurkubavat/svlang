//! RTL-DAT-007 (FourStateToTwoStateAssign): Flags synthesizable RTL assignments
//! and module port connections that assign a 4-state signal or expression to a
//! 2-state target (`bit`, `int`, `byte`, `shortint`, `longint`), silently
//! converting unknown `X`/`Z` bits to `0`.

use std::collections::HashSet;

use svlang::semantic::oracle::TypeOracle;
use svlang::syntax::{NodeId, SyntaxKind::*};
use svlang::{PortDir, SymbolKind};

use crate::expr_types::{expr_types, ETy};
use crate::support::class_items::{call_name, kids, op, user_code};
use crate::support::procedural::is_stmt;
use crate::support::sema_facts::ast_ok;
use crate::syntax::Cst;
use crate::{Severity, Sink};

const ASSIGN_OPS: &[&str] = &["=", "<=", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "<<=", ">>=", "<<<=", ">>>="];

/// System functions whose IEEE 1800 return type is `integer` (4-state) even
/// though they evaluate purely structural/elaboration-time integer properties
/// and never propagate runtime `X`/`Z` values.
const KNOWN_INT_SYSCALLS: &[&str] = &[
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
];

/// Returns `true` when `pb` is a synthesizable `always*` block (excluding
/// `initial`, `final`, and `#delay` clock-generator `always` blocks).
fn is_synth_always(c: &Cst, pb: NodeId) -> bool {
    let Some(kw) = c.first_tok(pb).map(|t| c.text_of(t)) else { return false };
    match kw {
        "always_comb" | "always_ff" | "always_latch" => true,
        "always" => {
            let Some(timed) = c.tree.children(pb).find(|&k| c.kind(k) == TimedStmt) else { return false };
            let Some(tc) = c.tree.child(timed, TimingControl) else { return false };
            let toks = c.tree.token_range(tc);
            toks.first().is_some_and(|&t| c.text_of(t) == "@") && !toks.iter().any(|&t| c.text_of(t) == "#")
        }
        _ => false,
    }
}

/// Returns `true` when `m` is a pure simulation/testbench module (contains a
/// class declaration, or has `initial`/`final` blocks with no synthesizable
/// RTL processes or continuous assignments).
pub(crate) fn is_sim_only_module(c: &Cst, m: NodeId) -> bool {
    let mut has_init = false;
    let mut has_synth = false;
    let mut stack: Vec<NodeId> = c.tree.children(m).collect();
    while let Some(n) = stack.pop() {
        match c.kind(n) {
            ClassDecl => return true,
            ModuleDecl | InterfaceDecl | ProgramDecl | CheckerDecl | FunctionDecl | TaskDecl => continue,
            ContinuousAssign => has_synth = true,
            ProceduralBlock => {
                if let Some(kw) = c.first_tok(n).map(|t| c.text_of(t)) {
                    if matches!(kw, "initial" | "final") {
                        has_init = true;
                    } else if is_synth_always(c, n) {
                        has_synth = true;
                    }
                }
            }
            GenerateRegion | GenerateBlock | IfStmt | CaseStmt | LoopStmt | SeqBlock => {
                stack.extend(c.tree.children(n));
            }
            _ => {}
        }
    }
    has_init && !has_synth
}

/// Checks whether `e` actually draws from a 4-state signal, literal with `x`/`z`,
/// or 4-state expression (ignoring `/` / `%` / `**` `force_four` promotion on
/// purely 2-state operands and structural syscalls like `$clog2`/`$bits`).
fn has_four_state_source(
    c: &Cst,
    types: &svlang::semantic::fx::FxMap<(usize, NodeId), ETy>,
    oracle: &TypeOracle,
    e: NodeId,
) -> bool {
    let e = c.strip(e);
    if oracle.eval(c.index(), e).is_some() {
        return false;
    }
    match c.kind(e) {
        Literal => svlang::semantic::expr_types::literal_type(&c.tree.bare_text(e))
            .is_some_and(|t| t.integral.is_some_and(|(_, _, f)| f)),
        CastExpr => {
            // An explicit cast to a 2-state type (e.g. `bit'(x)`, `int'(x)`)
            // resolves to `four_state == false` and is treated as an intentional conversion.
            let Some(ty) = types.get(&(c.index(), e)) else { return false };
            if !ty.integral.is_some_and(|(_, _, f)| f) {
                return false;
            }
            kids(c, e).get(1).is_some_and(|&inner| has_four_state_source(c, types, oracle, inner))
        }
        BinaryExpr => {
            let b_op = op(c, e);
            if matches!(b_op, "===" | "!==") {
                return false;
            }
            let ks = kids(c, e);
            ks.iter().any(|&k| has_four_state_source(c, types, oracle, k))
        }
        PrefixExpr | PostfixExpr => kids(c, e).iter().any(|&k| has_four_state_source(c, types, oracle, k)),
        CondExpr => {
            let ks = kids(c, e);
            ks.get(1).is_some_and(|&k| has_four_state_source(c, types, oracle, k))
                || ks.get(2).is_some_and(|&k| has_four_state_source(c, types, oracle, k))
        }
        ConcatExpr => kids(c, e).iter().any(|&k| has_four_state_source(c, types, oracle, k)),
        CallExpr => {
            if let Some(nm) = call_name(c, e) {
                if KNOWN_INT_SYSCALLS.contains(&nm) {
                    return false;
                }
                if matches!(nm, "$signed" | "$unsigned") {
                    return crate::expr_types::call_args(c, e)
                        .into_iter()
                        .any(|a| has_four_state_source(c, types, oracle, a));
                }
            }
            types.get(&(c.index(), e)).is_some_and(|t| t.integral.is_some_and(|(_, _, f)| f))
        }
        _ => types.get(&(c.index(), e)).is_some_and(|t| t.integral.is_some_and(|(_, _, f)| f)),
    }
}

fn check_assign_pair(
    c: &Cst,
    types: &svlang::semantic::fx::FxMap<(usize, NodeId), ETy>,
    oracle: &TypeOracle,
    assign_node: NodeId,
    lhs: NodeId,
    rhs: NodeId,
    s: &mut Sink,
) {
    let Some(op_tok) = c.keyword(assign_node) else { return };
    if c.tree.tokens[op_tok as usize].from_macro {
        return;
    }
    let Some(lhs_ty) = types.get(&(c.index(), lhs)) else { return };
    if !lhs_ty.integral.is_some_and(|(_, _, four)| !four) {
        return;
    }
    if oracle.eval(c.index(), rhs).is_some() {
        return;
    }
    let Some(rhs_ty) = types.get(&(c.index(), rhs)) else { return };
    if !rhs_ty.integral.is_some_and(|(_, _, four)| four) {
        return;
    }
    if !has_four_state_source(c, types, oracle, rhs) {
        return;
    }
    let Some(at) = c.first_tok(assign_node) else { return };
    if c.tree.tokens[at as usize].from_macro {
        return;
    }
    s.add(
        "RTL-DAT-007",
        "FourStateToTwoStateAssign",
        Severity::Warning,
        format!(
            "Assigning 4-state expression ({}) to 2-state target '{}' ({}) in synthesizable RTL silently converts 'x'/'z' bits to '0' (IEEE 1800 § 6.11), introducing X-optimism. Declare the target with a 4-state type (such as 'logic') or use an explicit 2-state cast if intentional.",
            rhs_ty.text,
            c.tree.bare_text(lhs),
            lhs_ty.text,
        ),
        c.loc(at),
    );
}

fn walk_rtl_stmt(
    c: &Cst,
    types: &svlang::semantic::fx::FxMap<(usize, NodeId), ETy>,
    oracle: &TypeOracle,
    node: NodeId,
    s: &mut Sink,
) {
    match c.kind(node) {
        ClassDecl | FunctionDecl | TaskDecl | AssertStmt | ConcurrentAssert | CovergroupDecl | ModuleDecl
        | InterfaceDecl | ProgramDecl | CheckerDecl => return,
        LoopStmt => {
            // Only inspect the loop body statement; skip `for (int i = 0; ...; i++)` headers.
            if let Some(body) = c.tree.children(node).filter(|&k| is_stmt(c.kind(k))).last() {
                walk_rtl_stmt(c, types, oracle, body, s);
            }
            return;
        }
        BinaryExpr => {
            let b_op = op(c, node);
            let is_assign = if b_op == "<=" {
                c.parent(node).is_some_and(|p| c.kind(p) == ExprStmt)
            } else {
                ASSIGN_OPS.contains(&b_op)
            };
            if is_assign {
                let ks = kids(c, node);
                if let [lhs, rhs] = ks[..] {
                    check_assign_pair(c, types, oracle, node, lhs, rhs, s);
                }
                return;
            }
        }
        _ => {}
    }
    for ch in c.tree.children(node) {
        walk_rtl_stmt(c, types, oracle, ch, s);
    }
}

fn walk_module_items(
    c: &Cst,
    types: &svlang::semantic::fx::FxMap<(usize, NodeId), ETy>,
    oracle: &TypeOracle,
    node: NodeId,
    s: &mut Sink,
) {
    for ch in c.tree.children(node) {
        match c.kind(ch) {
            ModuleDecl | InterfaceDecl | ProgramDecl | ClassDecl | CheckerDecl | FunctionDecl | TaskDecl
            | CovergroupDecl => continue,
            ContinuousAssign => {
                for b in kids(c, ch) {
                    if c.kind(b) == BinaryExpr && op(c, b) == "=" {
                        let ks = kids(c, b);
                        if let [lhs, rhs] = ks[..] {
                            check_assign_pair(c, types, oracle, b, lhs, rhs, s);
                        }
                    }
                }
            }
            ProceduralBlock => {
                if is_synth_always(c, ch) {
                    walk_rtl_stmt(c, types, oracle, ch, s);
                }
            }
            GenerateRegion | GenerateBlock | IfStmt | CaseStmt | LoopStmt | SeqBlock => {
                walk_module_items(c, types, oracle, ch, s);
            }
            _ => {}
        }
    }
}

fn check_port_connections(c: &Cst, s: &mut Sink) {
    let elab = crate::shared::elaboration(c);
    let design = &elab.design;
    if design.instances.is_empty() {
        return;
    }
    // Map module definition name -> whether it is a simulation-only module in this CST.
    let mut sim_only_mods: HashSet<String> = HashSet::new();
    for m in c.nodes(ModuleDecl) {
        if let Some(nm) = c.tree.child(m, Name) {
            if is_sim_only_module(c, m) {
                sim_only_mods.insert(c.tree.bare_text(nm));
            }
        }
    }
    let mut seen: HashSet<(u32, u32, u32, String)> = HashSet::new();
    for inst in &design.instances {
        let Some(parent_id) = inst.parent else { continue };
        if inst.is_checker || inst.is_interface || inst.port_conns.is_empty() {
            continue;
        }
        let parent_inst = &design.instances[parent_id.0 as usize];
        if parent_inst.is_interface || parent_inst.is_checker || sim_only_mods.contains(&parent_inst.definition) {
            continue;
        }
        for conn in &inst.port_conns {
            let Some((expr_tree, expr_node)) = conn.expr else { continue };
            if expr_tree != c.index() || !user_code(c, expr_node) {
                continue;
            }
            let Some(tok) = c.first_tok(expr_node) else { continue };
            if c.tree.tokens[tok as usize].from_macro {
                continue;
            }
            let loc = c.loc(tok);
            if loc.expansion.is_some() {
                continue;
            }
            let raw_txt = c.tree.bare_text(expr_node);
            if svlang::semantic::expr_types::is_unbased_unsized_tok(raw_txt.trim())
                && !raw_txt.trim().chars().any(|ch| matches!(ch, 'x' | 'X' | 'z' | 'Z'))
            {
                continue;
            }
            let port_sid = match &conn.port_name {
                Some(pname) => inst.ports.iter().copied().find(|&sid| design.symbols[sid.0 as usize].name == *pname),
                None => inst.ports.get(conn.arg_index).copied(),
            };
            let Some(port_sid) = port_sid else { continue };
            let formal_sym = &design.symbols[port_sid.0 as usize];
            let SymbolKind::Port { dir, .. } = formal_sym.kind else { continue };
            if !formal_sym.ty.is_packed() {
                continue;
            }
            let mut arena = svlang::ExprArena::new();
            let mut binder =
                svlang::ExprBinder::new(c.all, design, parent_id, &conn.scope_prefix, &conn.gen_consts, &mut arena);
            let Some(bound_id) = binder.bind_self(expr_tree, expr_node) else { continue };
            let bound = arena.get(bound_id);
            if !bound.ty.is_packed() {
                continue;
            }
            if bound.cval.as_ref().is_some_and(|cv| cv.known()) {
                continue;
            }
            let formal_four = formal_sym.ty.is_four_state();
            let actual_four = bound.ty.is_four_state();
            let msg = match dir {
                PortDir::Input if !formal_four && actual_four => Some(format!(
                    "Connecting 4-state expression '{}' to 2-state input port '{}' of instance '{}' ({}) silently converts 'x'/'z' bits to '0' (IEEE 1800 § 6.11), introducing X-optimism.",
                    raw_txt.trim(),
                    formal_sym.name,
                    inst.name,
                    inst.definition,
                )),
                PortDir::Output if formal_four && !actual_four => Some(format!(
                    "Connecting 4-state output port '{}' of instance '{}' ({}) to 2-state target '{}' silently converts 'x'/'z' bits to '0' (IEEE 1800 § 6.11), introducing X-optimism.",
                    formal_sym.name,
                    inst.name,
                    inst.definition,
                    raw_txt.trim(),
                )),
                PortDir::Inout if formal_four != actual_four => Some(format!(
                    "Connecting mixed 4-state/2-state signal '{}' to inout port '{}' of instance '{}' ({}) silently coerces 'x'/'z' bits to '0' (IEEE 1800 § 6.11), introducing X-optimism.",
                    raw_txt.trim(),
                    formal_sym.name,
                    inst.name,
                    inst.definition,
                )),
                _ => None,
            };
            if let Some(msg) = msg {
                if seen.insert((loc.file, loc.line, loc.column, formal_sym.name.clone())) {
                    s.add("RTL-DAT-007", "FourStateToTwoStateAssign", Severity::Warning, msg, loc);
                }
            }
        }
    }
}

pub(crate) fn four_state_to_two_state_assign(c: &Cst, s: &mut Sink) {
    let mods: Vec<NodeId> = c
        .nodes(ModuleDecl)
        .into_iter()
        .filter(|&m| user_code(c, m) && ast_ok(c, m) && !is_sim_only_module(c, m))
        .collect();
    if mods.is_empty() {
        return;
    }
    let types = expr_types(c);
    let oracle = TypeOracle::new(c.all);
    for m in mods {
        walk_module_items(c, &types, &oracle, m, s);
    }
    check_port_connections(c, s);
}
