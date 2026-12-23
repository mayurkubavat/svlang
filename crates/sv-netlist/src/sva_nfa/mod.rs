//! Automaton-based SVA compiler (`[->m:n]`, `[=m:n]`, `##[m:$]`, `[*m:$]`, `strong(...)`,
//! and ranged `s_eventually`).
//!
//! # Architecture & Submodules
//!
//! ```text
//! BoundProperty (PropExpr / SeqExpr)
//!   ├── mod.rs    : automaton-need classification & capacity bounds
//!   ├── norm.rs   : negation normal form (`NormProp`), abort peeling, boolean reduction
//!   ├── guard.rs  : hash-consed boolean guard DAG (`GuardPool`) & leaf interning (`LeafTable`)
//!   ├── nfa.rs    : zero-loop Glushkov/Thompson sequence NFA builder (`SeqNfaBuilder`)
//!   ├── dfa.rs    : subset construction (`ConsequentDfa`), Shannon ROBDD synthesis, planning
//!   └── emit.rs   : netlist lowering of safety, liveness (witness / breakpoint), and covers
//! ```
//!
//! Bounded SVA properties without `[->]`/`[=]`/`$` are compiled by `Matcher` in [`crate::sva`].

pub(crate) mod dfa;
pub(crate) mod emit;
pub(crate) mod guard;
pub(crate) mod nfa;
pub(crate) mod norm;

pub(crate) use dfa::{plan_automaton, related_automaton_cover, AutomatonPlan};
pub(crate) use emit::{emit_automaton, emit_sticky_always_trigger};

use sv_semantic::{CycleBound, PropExpr, RepeatKind, SeqExpr};

use crate::sva::as_seq;
use norm::as_bool_formula;

/// Maximum NFA state flip-flops for an existential monitor (antecedent or `cover`).
pub(crate) const MAX_NFA_STATES: usize = 256;

/// Maximum NFA states in a universal consequent before subset construction (`u64` mask).
pub(super) const MAX_CONSEQUENT_NFA_STATES: usize = 64;

/// Maximum reachable active DFA states in a universal consequent.
pub(super) const MAX_DFA_STATES: usize = 64;

/// Maximum boolean variables in a consequent subset-construction truth table (`2^10 = 1024`).
pub(super) const MAX_DFA_VARS: usize = 10;

/// Returns `true` when `prop` requires the automaton compiler instead of bounded `Matcher`.
pub(crate) fn prop_needs_automaton(prop: &PropExpr) -> bool {
    match prop {
        PropExpr::Seq(s) | PropExpr::Weak(s) => seq_needs_automaton(s),
        PropExpr::Strong(s) => {
            // `strong(bounded_seq)` agrees with `bounded_seq` on infinite traces; unbounded needs liveness.
            seq_is_unbounded_len(s) || seq_needs_automaton(s)
        }
        PropExpr::Not(inner) => not_needs_automaton(inner),
        PropExpr::AcceptOn { .. } => true,
        PropExpr::FollowedBy { lhs, rhs, .. } => seq_needs_automaton(lhs) || fb_rhs_needs_automaton(rhs),
        PropExpr::OverlappedImplication { lhs, rhs } | PropExpr::NonOverlappedImplication { lhs, rhs } => {
            seq_needs_automaton(lhs) || rhs_needs_automaton(rhs)
        }
        PropExpr::Nexttime { prop: inner, .. } => prop_needs_automaton(inner),
        PropExpr::Eventually { strong, range, prop: inner } => {
            if !*strong {
                return false;
            }
            // Bare `s_eventually bool` (`[0:$]`) with bounded antecedent is handled by `plan_until`.
            if range.min == 0
                && range.max == CycleBound::Unbounded
                && matches!(as_seq(inner).as_deref(), Ok(SeqExpr::Bool(_)))
            {
                return false;
            }
            range.max == CycleBound::Unbounded || prop_needs_automaton(inner)
        }
        PropExpr::Always { range, prop: inner, .. } => {
            if range.max == CycleBound::Unbounded {
                matches!(**inner, PropExpr::Not(_)) && as_bool_formula(inner, false).is_ok()
            } else {
                prop_needs_automaton(inner)
            }
        }
        PropExpr::And(a, b) | PropExpr::Or(a, b) => prop_needs_automaton(a) || prop_needs_automaton(b),
        PropExpr::Implies(a, b) => prop_needs_automaton(a) || not_needs_automaton(a) || prop_needs_automaton(b),
        PropExpr::Iff(a, b) => {
            prop_needs_automaton(a) || not_needs_automaton(a) || prop_needs_automaton(b) || not_needs_automaton(b)
        }
        PropExpr::IfElse { then_prop, else_prop, .. } => {
            prop_needs_automaton(then_prop) || else_prop.as_deref().is_some_and(prop_needs_automaton)
        }
        PropExpr::Until { lhs, rhs, .. } => {
            let single_bool = |p: &PropExpr| matches!(as_seq(p).as_deref(), Ok(SeqExpr::Bool(_)));
            !(single_bool(lhs) && single_bool(rhs))
                && as_bool_formula(lhs, false).is_ok()
                && as_bool_formula(rhs, false).is_ok()
        }
        _ => false,
    }
}

fn not_needs_automaton(p: &PropExpr) -> bool {
    match p {
        PropExpr::Seq(s) | PropExpr::Weak(s) | PropExpr::Strong(s) => seq_needs_automaton(s),
        PropExpr::Not(inner) => not_needs_automaton(inner),
        PropExpr::AcceptOn { .. } | PropExpr::Until { .. } => true,
        PropExpr::And(a, b) | PropExpr::Or(a, b) => not_needs_automaton(a) || not_needs_automaton(b),
        PropExpr::Implies(a, b) => not_needs_automaton(a) || prop_needs_automaton(a) || not_needs_automaton(b),
        PropExpr::Iff(a, b) => {
            prop_needs_automaton(a) || not_needs_automaton(a) || prop_needs_automaton(b) || not_needs_automaton(b)
        }
        PropExpr::IfElse { then_prop, else_prop, .. } => {
            not_needs_automaton(then_prop) || else_prop.as_deref().is_some_and(not_needs_automaton)
        }
        PropExpr::OverlappedImplication { lhs, rhs }
        | PropExpr::NonOverlappedImplication { lhs, rhs }
        | PropExpr::FollowedBy { lhs, rhs, .. } => seq_needs_automaton(lhs) || not_needs_automaton(rhs),
        PropExpr::Nexttime { prop: inner, .. } => not_needs_automaton(inner),
        PropExpr::Eventually { range, prop: inner, .. } | PropExpr::Always { range, prop: inner, .. } => {
            range.max == CycleBound::Unbounded || not_needs_automaton(inner)
        }
        _ => false,
    }
}

fn fb_rhs_needs_automaton(rhs: &PropExpr) -> bool {
    match rhs {
        PropExpr::Until { .. } => true,
        PropExpr::Eventually { strong: true, range, .. } if range.max == CycleBound::Unbounded => true,
        _ => prop_needs_automaton(rhs),
    }
}

fn rhs_needs_automaton(rhs: &PropExpr) -> bool {
    if matches!(rhs, PropExpr::Until { .. }) {
        return false;
    }
    prop_needs_automaton(rhs)
}

pub(super) fn seq_needs_automaton(s: &SeqExpr) -> bool {
    match s {
        SeqExpr::Bool(_) => false,
        SeqExpr::Delay { range, lhs, rhs } => {
            range.max == CycleBound::Unbounded
                || lhs.as_deref().is_some_and(seq_needs_automaton)
                || seq_needs_automaton(rhs)
        }
        SeqExpr::Fusion(a, b)
        | SeqExpr::Or(a, b)
        | SeqExpr::And(a, b)
        | SeqExpr::Intersect(a, b)
        | SeqExpr::Within(a, b) => seq_needs_automaton(a) || seq_needs_automaton(b),
        SeqExpr::Repeat { kind, range, seq } => {
            matches!(kind, RepeatKind::Goto | RepeatKind::NonConsecutive)
                || range.max == CycleBound::Unbounded
                || seq_needs_automaton(seq)
        }
        SeqExpr::Throughout { seq, .. }
        | SeqExpr::FirstMatch(seq)
        | SeqExpr::MatchItems { seq, .. }
        | SeqExpr::Clocked { seq, .. } => seq_needs_automaton(seq),
    }
}

fn seq_is_unbounded_len(s: &SeqExpr) -> bool {
    seq_needs_automaton(s)
}
