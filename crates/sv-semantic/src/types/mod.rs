//! Type strings as slang prints them (`Type::toString`), and the constant
//! evaluation they need: packed and unpacked bounds, parameter values of
//! class specializations and enum values.
//!
//! # Submodules
//!
//! - `eval`: constant expression evaluation, parameter lookup, and enum values.
//! - `format`: slang-compatible type, class specialization, enum, and struct stringification.
//! - `shape`: integral shapes, qualified type-path lookup, dimensions, and signal widths.
//! - `value`: formatted parameter, enum, time literal, and aggregate constant values.

mod eval;
mod format;
mod shape;
mod value;

use super::*;

pub(crate) use super::bigint::Int;
pub(crate) use sv_ir::cval::{binary, literal, range_len_u32, string_value, unary, MAX_ARRAY_ELEMS, MAX_BIT_WIDTH};
pub use sv_ir::cval::{BitState, CVal};

/// How deep constant evaluation may nest (expressions, calls), so a
/// constant defined by itself gives up.
pub(crate) const MAX_EVAL_DEPTH: usize = 200;

pub(crate) const INT_TYPES: [&str; 9] =
    ["bit", "logic", "reg", "int", "integer", "byte", "shortint", "longint", "time"];

pub(crate) fn int_width(k: &str) -> (u32, bool) {
    match k {
        "int" | "integer" => (32, true),
        "byte" => (8, true),
        "shortint" => (16, true),
        "longint" => (64, true),
        "time" => (64, false),
        _ => (1, false),
    }
}

impl<'t> Builder<'t> {
    /// Returns the text of every token leaf under `n`, in source order.
    pub(crate) fn toks_of(&self, n: NodeRef) -> Vec<&'t str> {
        let t = self.tree(n);
        match t.token_bounds(n.node) {
            Some((a, b)) if t.spans_known(n.node) => (a..=b).map(|i| &*t.tokens[i as usize].text).collect(),
            Some(_) => self.tokens(n).iter().map(|&i| self.text(n.tree, i)).collect(),
            None => Vec::new(),
        }
    }

    /// `pkg::cls::` for a scope (empty for the compilation unit).
    pub(crate) fn scope_path(&self, s: usize) -> String {
        let mut parts = Vec::new();
        let mut cur = Some(s);
        while let Some(c) = cur {
            match self.scopes[c].kind {
                ScopeKind::Unit => {}
                // slang names a design unit's members hierarchically: `m.t`.
                ScopeKind::Design => parts.push(format!("{}.", self.scopes[c].name)),
                _ => parts.push(format!("{}::", self.scopes[c].name)),
            }
            cur = self.scopes[c].parent;
        }
        parts.reverse();
        parts.concat()
    }

    /// The environment typedefs of class scope `s` are read in: the one
    /// given if it is that class's, else its representative.
    pub(crate) fn scope_env(&self, s: usize, env: &Env) -> Env {
        match self.scopes[s].kind {
            ScopeKind::Class(c) => {
                if env.is_empty() {
                    self.rep_env.get(&c).cloned().unwrap_or_default()
                } else {
                    env.clone()
                }
            }
            _ => Env::default(),
        }
    }

    /// Whether a data type is two-state (`bit`, `int` ... and enums of them).
    pub(crate) fn two_state(&self, dt: NodeRef) -> bool {
        let own = self.own_tokens(dt);
        match own.first().copied() {
            Some("bit" | "int" | "byte" | "shortint" | "longint") => true,
            Some("enum") => self.child(dt, DataType).is_none_or(|b| self.two_state(b)),
            _ => false,
        }
    }
}

/// Returns `true` when `k` is an expression CST node kind.
pub(crate) fn is_expr(k: SyntaxKind) -> bool {
    body_is_expr(k)
}

/// Evaluates a binary constant operator (`op`) on two [`CVal`] operands.
pub(crate) fn binary_op(op: &str, a: CVal, b: CVal) -> Option<CVal> {
    binary(op, a, b)
}

fn body_is_expr(k: SyntaxKind) -> bool {
    matches!(
        k,
        BinaryExpr
            | PrefixExpr
            | PostfixExpr
            | CondExpr
            | ParenExpr
            | Literal
            | NameExpr
            | ScopedExpr
            | MemberExpr
            | SelectExpr
            | CallExpr
            | ConcatExpr
            | AssignPattern
            | CastExpr
            | TypeExpr
    )
}
