//! Hash-consed boolean guard DAG (`GuardPool`) and leaf value interning (`LeafTable`)
//! shared by the NFA builder, DFA subset construction, and netlist emission passes.
//!
//! # Invariants
//!
//! - Every guard node is structurally hashed in `GuardPool::intern` and respects a strict
//!   node budget (`MAX_GUARD_NODES`) so degenerate boolean formulas fail closed cleanly.
//! - `LeafTable` deduplicates `(ValueId, needs_four_state_neg)` leaves while tracking the
//!   minimum cycle offset for warm-start lookback computation.

use std::collections::HashMap;

use crate::ir::ValueId;
use crate::sva::too_large;

/// Symbolic variable in [`GuardPool`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub(crate) enum GVar {
    /// Start/injection signal into the sequence automaton at the current tick.
    Inject,
    /// Current-tick output of NFA state flip-flop `i`.
    NfaState(u16),
    /// Positive SVA truth of leaf `k` (`two_state(bool(val))`).
    PosLeaf(u16),
    /// Negative SVA truth of 4-state leaf `k` (`two_state(!bool(val))`, `0` on `'x`).
    NegLeaf(u16),
}

/// Hash-consed boolean formula node.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub(crate) enum Guard {
    False,
    True,
    Node(u32),
}

#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub(crate) enum GNode {
    Var(GVar),
    Not(u32),
    And(Guard, Guard),
    Or(Guard, Guard),
}

#[derive(Clone, Default)]
pub(crate) struct GuardPool {
    pub(crate) nodes: Vec<GNode>,
    intern: HashMap<GNode, u32>,
    work: u32,
}

impl GuardPool {
    pub(super) fn step(&mut self) -> Result<(), String> {
        self.work = self.work.saturating_add(1);
        if self.work > (1 << 22) {
            return Err(too_large());
        }
        Ok(())
    }

    pub(super) fn mk(&mut self, n: GNode) -> Result<Guard, String> {
        self.step()?;
        if let Some(&id) = self.intern.get(&n) {
            return Ok(Guard::Node(id));
        }
        if self.nodes.len() >= (1 << 16) {
            return Err(too_large());
        }
        let id = self.nodes.len() as u32;
        self.nodes.push(n);
        self.intern.insert(n, id);
        Ok(Guard::Node(id))
    }

    pub(crate) fn var(&mut self, v: GVar) -> Result<Guard, String> {
        self.mk(GNode::Var(v))
    }

    pub(super) fn not(&mut self, g: Guard) -> Result<Guard, String> {
        match g {
            Guard::False => Ok(Guard::True),
            Guard::True => Ok(Guard::False),
            Guard::Node(i) => {
                if let GNode::Not(inner) = self.nodes[i as usize] {
                    return Ok(Guard::Node(inner));
                }
                self.mk(GNode::Not(i))
            }
        }
    }

    pub(super) fn and(&mut self, a: Guard, b: Guard) -> Result<Guard, String> {
        match (a, b) {
            (Guard::False, _) | (_, Guard::False) => Ok(Guard::False),
            (Guard::True, x) | (x, Guard::True) => Ok(x),
            _ if a == b => Ok(a),
            _ => {
                let (x, y) = if self.ord_key(a) <= self.ord_key(b) { (a, b) } else { (b, a) };
                self.mk(GNode::And(x, y))
            }
        }
    }

    pub(super) fn or(&mut self, a: Guard, b: Guard) -> Result<Guard, String> {
        match (a, b) {
            (Guard::True, _) | (_, Guard::True) => Ok(Guard::True),
            (Guard::False, x) | (x, Guard::False) => Ok(x),
            _ if a == b => Ok(a),
            _ => {
                let (x, y) = if self.ord_key(a) <= self.ord_key(b) { (a, b) } else { (b, a) };
                self.mk(GNode::Or(x, y))
            }
        }
    }

    fn ord_key(&self, g: Guard) -> u32 {
        match g {
            Guard::False => 0,
            Guard::True => 1,
            Guard::Node(i) => i + 2,
        }
    }

    pub(super) fn eval(&self, root: Guard, inject: bool, nfa_mask: u64, pos_bits: u16, neg_bits: u16) -> bool {
        match root {
            Guard::False => false,
            Guard::True => true,
            Guard::Node(idx) => {
                let mut vals = vec![false; (idx as usize) + 1];
                for i in 0..=(idx as usize) {
                    vals[i] = match self.nodes[i] {
                        GNode::Var(GVar::Inject) => inject,
                        GNode::Var(GVar::NfaState(s)) => ((nfa_mask >> s) & 1) != 0,
                        GNode::Var(GVar::PosLeaf(k)) => ((pos_bits >> k) & 1) != 0,
                        GNode::Var(GVar::NegLeaf(k)) => ((neg_bits >> k) & 1) != 0,
                        GNode::Not(a) => !vals[a as usize],
                        GNode::And(a, b) => {
                            let va = match a {
                                Guard::False => false,
                                Guard::True => true,
                                Guard::Node(j) => vals[j as usize],
                            };
                            va && match b {
                                Guard::False => false,
                                Guard::True => true,
                                Guard::Node(j) => vals[j as usize],
                            }
                        }
                        GNode::Or(a, b) => {
                            let va = match a {
                                Guard::False => false,
                                Guard::True => true,
                                Guard::Node(j) => vals[j as usize],
                            };
                            va || match b {
                                Guard::False => false,
                                Guard::True => true,
                                Guard::Node(j) => vals[j as usize],
                            }
                        }
                    };
                }
                vals[idx as usize]
            }
        }
    }
}

/// Leaf table mapping `ExprId` (`ValueId`) to compact leaf indices.
#[derive(Clone, Default)]
pub(crate) struct LeafTable {
    pub(crate) exprs: Vec<(ValueId, bool)>,
    by_val: HashMap<ValueId, u16>,
    /// Minimum tick offset from attempt start at which each leaf index can be evaluated.
    pub(crate) min_offset: Vec<u32>,
}

impl LeafTable {
    pub(super) fn intern(&mut self, val: ValueId, needs_four_state_neg: bool, offset_lb: u32) -> Result<u16, String> {
        if let Some(&idx) = self.by_val.get(&val) {
            self.exprs[idx as usize].1 |= needs_four_state_neg;
            self.min_offset[idx as usize] = self.min_offset[idx as usize].min(offset_lb);
            return Ok(idx);
        }
        let idx = u16::try_from(self.exprs.len()).map_err(|_| too_large())?;
        self.exprs.push((val, needs_four_state_neg));
        self.min_offset.push(offset_lb);
        self.by_val.insert(val, idx);
        Ok(idx)
    }
}
