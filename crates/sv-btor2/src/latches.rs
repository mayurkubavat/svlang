//! Transparent latch lowering and combinational cone traversal for Btor2.
//!
//! # Architecture & Invariants
//!
//! - Each level-sensitive latch is modelled as a held state preserving its RTL
//!   state symbol name, combined with its combinational data expression:
//!   pass-through paths that preserve the latch's own output (`Mux` data arms,
//!   `Slice`, `Concat`, `CastFourState`) read the held state from the previous
//!   step, while any other self-reference triggers a combinational-loop
//!   rejection via `Writer::latch_open`.
//! - If a latch declares [`sv_netlist::State::async_reset`], an overriding
//!   priority mux (`reset ? val : latch_q`) is applied to both the transparent
//!   output and the held next-state so reset dominates latch enable/hold.
//! - [`Writer::cone`] computes an iterative topological order of un-lowered
//!   dependencies so deep combinational cones never overflow the call stack.

use std::collections::{HashMap, HashSet};

use sv_netlist::{NetOp, ValueId, ValueKind};

use crate::{Fail, Writer};

impl Writer<'_> {
    /// Lowers transparent latch `sidx` (whose netlist output is `out`), substituting
    /// pass-through references to `out` with its held previous-step state and applying
    /// any asynchronous reset mux with top priority.
    pub(crate) fn latch(&mut self, sidx: usize, out: ValueId) -> Result<u32, Fail> {
        let st = &self.nl.states[sidx];
        let (w, next, async_reset, name, loc) = (st.width, st.next, st.async_reset, st.name.clone(), st.loc);
        if !self.latch_open.insert(sidx) {
            return self.rejected_at(
                loc,
                Some(&name),
                format!(
                    "latch {name}: its value depends on itself within a step (a loop through the open latch, or latches that feed each other)"
                ),
            );
        }
        let (held, held_sym) = self.state_named(w, &name);
        self.emit_state_init(sidx, held, held_sym);
        let mut keeps = HashMap::new();
        // The data's logic first, operands before users, so that writing it does not recurse
        // as deep as the logic is (values are normally written in netlist order, but a
        // latch is reached before the logic that feeds it).
        for v in self.cone(next) {
            if v != out && !self.keeps(v, out, &mut keeps) {
                self.value(v)?;
            }
        }
        let mut q = self.latch_data(next, out, held, &mut keeps)?;
        if let Some(r) = async_reset {
            for v in self.cone(r.signal) {
                self.value(v)?;
            }
            for v in self.cone(r.value) {
                self.value(v)?;
            }
            let sig = self.value(r.signal)?;
            let sig = self.bool(sig);
            let on = if r.active_high { sig } else { self.un("not", sig) };
            let val = self.value(r.value)?;
            q = self.ite(on, val, q);
        }
        let srt = self.sort(w);
        self.pending.push((srt, held, q));
        self.latch_open.remove(&sidx);
        Ok(q)
    }

    /// Returns the un-lowered combinational fanin cone of `root` in bottom-up
    /// topological order, stopping at already-lowered values, registers, and latches.
    pub(crate) fn cone(&self, root: ValueId) -> Vec<ValueId> {
        let nl = self.nl;
        let mut order = Vec::new();
        let mut seen = HashSet::new();
        let mut stack = vec![(root, false)];
        while let Some((v, done)) = stack.pop() {
            if done {
                order.push(v);
                continue;
            }
            if self.node[v.0 as usize].is_some() || !seen.insert(v.0) {
                continue;
            }
            stack.push((v, true));
            match &nl.value(v).kind {
                ValueKind::Op { args, .. } => {
                    if !self.is_folded_case_eq(v) && !self.is_folded_isunknown(v) {
                        stack.extend(args.iter().map(|a| (*a, false)));
                    }
                }
                ValueKind::MemRead { addr, .. } => stack.push((*addr, false)),
                ValueKind::Sampled(i) => {
                    let s = &nl.sampled[*i];
                    stack.push((s.expr, false));
                    stack.extend(s.gate.map(|g| (g, false)));
                }
                ValueKind::ClockEdge(c) => {
                    stack.push((c.signal, false));
                    if let Some(iff) = c.iff {
                        stack.push((iff, false));
                    }
                }
                ValueKind::Input(_) | ValueKind::Const(_) | ValueKind::StateOut(_) | ValueKind::Undriven(_) => {}
            }
        }
        order
    }

    /// Returns `true` when `v` passes the latch output `out` through unchanged on some
    /// path: `out` itself, or a `Mux` data arm, `Slice`, `Concat`, or `CastFourState`
    /// of data that does.
    fn keeps(&self, v: ValueId, out: ValueId, memo: &mut HashMap<u32, bool>) -> bool {
        if v == out {
            return true;
        }
        if let Some(&k) = memo.get(&v.0) {
            return k;
        }
        let k = match &self.nl.value(v).kind {
            ValueKind::Op { op: NetOp::Mux, args } => args[1..].iter().any(|a| self.keeps(*a, out, memo)),
            ValueKind::Op { op: NetOp::Slice { .. } | NetOp::Concat | NetOp::CastFourState { .. }, args } => {
                args.iter().any(|a| self.keeps(*a, out, memo))
            }
            _ => false,
        };
        memo.insert(v.0, k);
        k
    }

    /// Lowers `v` in the data cone of a latch, substituting pass-through occurrences of
    /// `out` with `held`. Non-pass-through reads of `out` call [`Writer::value`], which
    /// re-enters [`Writer::latch`] and rejects the combinational loop.
    fn latch_data(&mut self, v: ValueId, out: ValueId, held: u32, memo: &mut HashMap<u32, bool>) -> Result<u32, Fail> {
        if v == out {
            return Ok(held);
        }
        if !self.keeps(v, out, memo) {
            return self.value(v);
        }
        let node = self.nl.value(v);
        let ValueKind::Op { op, args } = &node.kind else {
            return self.value(v);
        };
        let mut a = Vec::with_capacity(args.len());
        for (i, x) in args.iter().enumerate() {
            // A mux select is read, not passed through.
            let select = matches!(op, NetOp::Mux) && i == 0;
            a.push(if select { self.value(*x)? } else { self.latch_data(*x, out, held, memo)? });
        }
        self.netop(v, op, &a, args, node.width)
    }
}
