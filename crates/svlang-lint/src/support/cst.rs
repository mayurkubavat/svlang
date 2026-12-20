//! Shared concrete syntax tree (CST) navigation, statement-part extraction,
//! literal decoding, and UVM report-guard helpers used across `support/*` and
//! syntax/mixed lint rules.
//!
//! Consolidating these primitives here eliminates per-module copies and keeps
//! predicates such as [`is_report_guard`] (including the `MatchExpr` check)
//! consistent across every rule family.

use svlang::syntax::{Child, NodeId, SyntaxKind};

use crate::syntax::Cst;

use SyntaxKind::*;

/// Direct child nodes of `n` in source order (tokens excluded).
pub(crate) fn kids(c: &Cst, n: NodeId) -> Vec<NodeId> {
    c.tree.children(n).collect()
}

/// `n` and every descendant node in pre-order (source order).
pub(crate) fn subtree(c: &Cst, n: NodeId) -> Vec<NodeId> {
    c.tree.subtree(n)
}

/// A declaration's name text as written (`c::f` for an out-of-block method),
/// or empty string if absent.
pub(crate) fn decl_name(c: &Cst, decl: NodeId) -> String {
    c.tree.child(decl, Name).map(|x| c.tree.bare_text(x)).unwrap_or_default()
}

/// A declaration's leaf name and its last token index.
pub(crate) fn decl_name_tok(c: &Cst, n: NodeId) -> Option<(String, u32)> {
    let name = c.tree.child(n, Name)?;
    let (_, last) = c.tree.token_bounds(name)?;
    Some((c.text_of(last).to_string(), last))
}

/// Unwraps any enclosing `ParenExpr` wrappers around `n`.
pub(crate) fn unparen(c: &Cst, mut n: NodeId) -> NodeId {
    while c.kind(n) == ParenExpr {
        match c.tree.children(n).next() {
            Some(x) => n = x,
            None => break,
        }
    }
    n
}

/// Returns `true` for statement syntax kinds (excluding `DataDecl`).
pub(crate) fn is_stmt_kind(k: SyntaxKind) -> bool {
    matches!(
        k,
        SeqBlock
            | ParBlock
            | IfStmt
            | CaseStmt
            | LoopStmt
            | DoWhileStmt
            | TimedStmt
            | WaitStmt
            | AssertStmt
            | EmptyStmt
            | ExprStmt
            | ReturnStmt
            | JumpStmt
            | DisableStmt
            | EventTrigger
            | ProcAssign
            | ConcurrentAssert
            | RandSequenceStmt
    )
}

/// Returns `true` for statement or local `DataDecl` syntax kinds inside a procedural block.
pub(crate) fn is_stmt_or_decl_kind(k: SyntaxKind) -> bool {
    is_stmt_kind(k) || k == DataDecl
}

/// Returns `true` when `n` is a statement node (not a declaration).
pub(crate) fn is_stmt(c: &Cst, n: NodeId) -> bool {
    is_stmt_kind(c.kind(n))
}

/// Extracts `(condition, then_branch, else_branch)` of an `IfStmt`.
pub(crate) fn if_parts(c: &Cst, n: NodeId) -> (Option<NodeId>, Option<NodeId>, Option<NodeId>) {
    let items = c.items(n);
    let cond = items.iter().copied().find(|&x| !is_stmt_or_decl_kind(c.kind(x)) && c.kind(x) != ElseClause);
    let then = items.iter().copied().find(|&x| is_stmt(c, x));
    let els = c
        .tree
        .child(n, ElseClause)
        .and_then(|e| c.items(e).into_iter().find(|&x| is_stmt(c, x)).or_else(|| c.tree.children(e).next()));
    (cond, then, els)
}

/// Extracts positional call arguments of `call` (preserving omitted slots as `None`).
pub(crate) fn call_args(c: &Cst, call: NodeId) -> Vec<Option<NodeId>> {
    let Some(list) = c.tree.child(call, ArgList) else { return Vec::new() };
    let mut out = vec![None];
    for k in c.kids(list) {
        match *k {
            Child::Token(t) if c.text_of(t) == "," => out.push(None),
            Child::Node(a) => {
                *out.last_mut().unwrap() = if c.kind(a) == Arg { c.tree.children(a).next() } else { Some(a) };
            }
            _ => {}
        }
    }
    if out.len() == 1 && out[0].is_none() {
        out.clear();
    }
    out
}

/// Returns `true` when `name` is one of the UVM report-verbosity / action query calls.
pub(crate) fn is_report_query(name: &str) -> bool {
    matches!(name, "uvm_report_enabled" | "get_report_verbosity_level" | "get_report_action" | "uvm_get_report_object")
}

/// Returns `true` when `cond` is a UVM report guard condition (`if (uvm_report_enabled(...))`),
/// rejecting `matches` pattern conditions and conditions with non-report side calls.
pub(crate) fn is_report_guard_cond(c: &Cst, cond: NodeId) -> bool {
    if c.kind(cond) == MatchExpr {
        return false;
    }
    let mut report = false;
    let mut other = false;
    for x in subtree(c, cond) {
        let is_call = c.kind(x) == CallExpr
            || (c.kind(x) == NameExpr
                && c.toks(x).next().is_some_and(|t| c.text_of(t).starts_with('$'))
                && !c.parent(x).is_some_and(|p| c.kind(p) == CallExpr));
        if !is_call {
            continue;
        }
        let name =
            if c.kind(x) == CallExpr { c.callee_name(x) } else { c.toks(x).next().map(|t| c.text_of(t)).unwrap_or("") };
        if is_report_query(name) {
            report = true;
        } else if !crate::support::class_index::is_report_id_part(name) {
            other = true;
        }
    }
    report && !other
}

/// Returns `true` when `n` is an `IfStmt` whose condition only queries UVM reporting.
pub(crate) fn is_report_guard(c: &Cst, n: NodeId) -> bool {
    if c.kind(n) != IfStmt {
        return false;
    }
    let (Some(cond), _, _) = if_parts(c, n) else {
        return false;
    };
    is_report_guard_cond(c, cond)
}

/// Decodes a SystemVerilog string literal node (unwrapping parentheses and
/// translating standard escape sequences `\n`, `\t`, `\\`, `\"`, `\v`, `\f`, `\a`).
pub(crate) fn string_value(c: &Cst, n: NodeId) -> Option<String> {
    let n = unparen(c, n);
    if c.kind(n) != Literal {
        return None;
    }
    let (a, b) = c.tree.token_bounds(n)?;
    if a != b {
        return None;
    }
    let raw = c.text_of(a);
    let inner = raw.strip_prefix('"')?.strip_suffix('"')?;
    let mut out = String::new();
    let mut it = inner.chars();
    while let Some(ch) = it.next() {
        if ch != '\\' {
            out.push(ch);
            continue;
        }
        match it.next() {
            Some('n') => out.push('\n'),
            Some('t') => out.push('\t'),
            Some('\\') => out.push('\\'),
            Some('"') => out.push('"'),
            Some('v') => out.push('\x0b'),
            Some('f') => out.push('\x0c'),
            Some('a') => out.push('\x07'),
            Some(o) => {
                out.push('\\');
                out.push(o);
            }
            None => out.push('\\'),
        }
    }
    Some(out)
}

/// Parses an unsigned SystemVerilog integer literal string (`300`, `'d300`, `12'h12c`).
pub(crate) fn int_value_str(raw: &str) -> Option<u128> {
    let text: String = raw.chars().filter(|c| *c != '_' && !c.is_whitespace()).collect();
    let digits = match text.find('\'') {
        None => return text.parse().ok(),
        Some(i) => &text[i + 1..],
    };
    let digits = digits.trim_start_matches(['s', 'S']);
    let (radix, rest) = match digits.chars().next()? {
        'd' | 'D' => (10, &digits[1..]),
        'h' | 'H' => (16, &digits[1..]),
        'o' | 'O' => (8, &digits[1..]),
        'b' | 'B' => (2, &digits[1..]),
        _ => return None,
    };
    u128::from_str_radix(rest, radix).ok()
}

/// Parses an unsigned SystemVerilog integer literal CST node (`300`, `'d300`, `12'h12c`).
pub(crate) fn int_value(c: &Cst, n: NodeId) -> Option<u128> {
    if c.kind(n) != Literal {
        return None;
    }
    let toks = c.tree.token_range(n);
    let text: String = toks.iter().map(|&t| c.text_of(t)).collect();
    int_value_str(&text)
}
