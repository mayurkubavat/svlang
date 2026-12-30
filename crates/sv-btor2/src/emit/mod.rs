//! Btor2 line emitters, operator lowering, memory arrays, formal checks, and
//! the top-level emission driver (`Writer::run`).
//!
//! # Architecture & Invariants
//!
//! - Every Btor2 line receives a strictly increasing positive ID (`Writer::next`),
//!   and initial-value constants are pre-emitted before any `state` line so every
//!   `init <sort> <state> <const>` satisfies reference Btor2 parser ordering.
//! - Each non-blasted [`sv_netlist::Memory`] derives a single canonical index bit
//!   width across all read and write ports (`>= addr_bits(depth)` and `>= 1`),
//!   resizing every port address via zero-extension/slicing so Btor2 `read`/`write`
//!   sorts always match.
//! - [`sv_netlist::NetOp::CaseEq`]/[`sv_netlist::NetOp::CaseNeq`] on 4-state operands
//!   is governed by [`crate::Options::case_eq_mode`] (default [`crate::CaseEqMode::Reject`]);
//!   [`sv_netlist::NetOp::IsUnknown`] is governed by [`crate::Options::isunknown_mode`]
//!   (default [`crate::IsUnknownMode::Reject`]).
//! - Partial undriven slices compare against the parent signal's full declared
//!   width so `[3:0]` of an 8-bit signal is never mislabeled as the whole signal.

mod expr;
mod state;
mod sva;

use std::fmt::Write as _;

use sv_netlist::{ValueId, ValueKind};

use crate::{check_label, symbol, Fail, Writer};

impl Writer<'_> {
    // ---- Btor2 lines

    pub(crate) fn line(&mut self, body: String) -> u32 {
        let id = self.next;
        self.next += 1;
        writeln!(self.text, "{id} {body}").unwrap();
        id
    }

    pub(crate) fn sort(&mut self, w: u32) -> u32 {
        if let Some(&s) = self.sorts.get(&w) {
            return s;
        }
        let s = self.line(format!("sort bitvec {w}"));
        self.sorts.insert(w, s);
        s
    }

    pub(super) fn array_sort(&mut self, iw: u32, ew: u32) -> u32 {
        if let Some(&s) = self.array_sorts.get(&(iw, ew)) {
            return s;
        }
        let (i, e) = (self.sort(iw), self.sort(ew));
        let s = self.line(format!("sort array {i} {e}"));
        self.array_sorts.insert((iw, ew), s);
        s
    }

    /// Generates a unique Btor2 symbol based on `name`.
    pub(super) fn unique(&mut self, name: &str) -> String {
        let base = symbol(name);
        let n = self.names.entry(base.clone()).or_insert(0);
        *n += 1;
        if *n == 1 {
            base
        } else {
            format!("{base}#{}", *n - 1)
        }
    }

    pub(crate) fn op(&mut self, name: &str, w: u32, args: &[u32], extra: &str) -> u32 {
        let s = self.sort(w);
        let mut body = format!("{name} {s}");
        for a in args {
            write!(body, " {a}").unwrap();
        }
        if !extra.is_empty() {
            write!(body, " {extra}").unwrap();
        }
        let id = self.line(body);
        self.width.insert(id, w);
        id
    }

    pub(super) fn input_named(&mut self, w: u32, name: &str) -> (u32, String) {
        let name = self.unique(name);
        let id = self.op("input", w, &[], &name);
        self.node_symbols.insert(id, name.clone());
        (id, name)
    }

    pub(crate) fn input(&mut self, w: u32, name: &str) -> u32 {
        self.input_named(w, name).0
    }

    pub(crate) fn state_named(&mut self, w: u32, name: &str) -> (u32, String) {
        let name = self.unique(name);
        let id = self.op("state", w, &[], &name);
        self.node_symbols.insert(id, name.clone());
        (id, name)
    }

    pub(crate) fn state(&mut self, w: u32, name: &str) -> u32 {
        self.state_named(w, name).0
    }

    pub(crate) fn konst(&mut self, bits: String) -> u32 {
        let w = bits.len() as u32;
        if let Some(&c) = self.consts.get(&(w, bits.clone())) {
            return c;
        }
        let c = self.op("const", w, &[], &bits);
        self.consts.insert((w, bits), c);
        c
    }

    pub(crate) fn num(&mut self, w: u32, v: u64) -> u32 {
        let b: String = (0..w).rev().map(|i| if i < 64 && (v >> i) & 1 == 1 { '1' } else { '0' }).collect();
        self.konst(b)
    }

    pub(crate) fn w(&self, n: u32) -> u32 {
        self.width[&n]
    }

    pub(crate) fn un(&mut self, name: &str, a: u32) -> u32 {
        let w = self.w(a);
        self.op(name, w, &[a], "")
    }

    pub(crate) fn bin(&mut self, name: &str, a: u32, b: u32) -> u32 {
        let w = self.w(a);
        self.op(name, w, &[a, b], "")
    }

    pub(crate) fn cmp(&mut self, name: &str, a: u32, b: u32) -> u32 {
        self.op(name, 1, &[a, b], "")
    }

    pub(super) fn slice(&mut self, a: u32, hi: u32, lo: u32) -> u32 {
        self.op("slice", hi - lo + 1, &[a], &format!("{hi} {lo}"))
    }

    pub(super) fn uext(&mut self, a: u32, w: u32) -> u32 {
        let aw = self.w(a);
        if aw == w {
            return a;
        }
        self.op("uext", w, &[a], &(w - aw).to_string())
    }

    pub(crate) fn ite(&mut self, c: u32, t: u32, e: u32) -> u32 {
        let w = self.w(t);
        self.op("ite", w, &[c, t, e], "")
    }

    /// Emits a `bad` line for check `c`, carrying its full hierarchical name when present.
    pub(super) fn bad(&mut self, cond: u32, c: &sv_netlist::Check) {
        let mut body = format!("bad {cond}");
        if let Some(l) = check_label(c) {
            write!(body, " {}", symbol(l)).unwrap();
        }
        self.line(body);
    }

    /// Emits a `constraint` line, optionally named for attribution.
    pub(crate) fn constraint(&mut self, cond: u32, name: Option<&str>) {
        let mut body = format!("constraint {cond}");
        if let Some(n) = name {
            write!(body, " {}", symbol(n)).unwrap();
        }
        self.line(body);
    }

    // ---- driver

    /// Runs the full Btor2 emission sequence: init constants, clock waves, DAG values,
    /// concurrent property check, registers, computed-clock registers, memory write ports,
    /// formal checks, reset constraint, liveness/fairness, `next` lines, and optional traces.
    pub(crate) fn run(&mut self, trace_outputs: bool) -> Result<(), Fail> {
        let nl = self.nl;
        // The format wants an initial value declared before the state it initialises
        // (the reference parser refuses the other order), and a register can be
        // reached from logic long before its own turn below. So the constants go first.
        for st in &nl.states {
            if let Some(init) = self.init_bits(st) {
                self.konst(init);
            }
        }
        self.clock_waves();
        let live = self.live_values(trace_outputs);
        // Live values in netlist order (topological), so names come out in
        // declaration order without eagerly failing on dead/unobserved nodes.
        for (i, &is_live) in live.iter().enumerate() {
            if !is_live {
                continue;
            }
            self.value(ValueId(i as u32))?;
        }
        self.check_uncompiled_properties()?;
        self.emit_registers()?;
        self.emit_memory_writes()?;
        let (mut bads, covers_left_out) = self.emit_checks()?;
        self.emit_reset_constraint()?;
        self.emit_liveness(&mut bads)?;
        if self.sva_isunknown_lowered > 0 {
            self.notes.push(format!(
                "{} $isunknown() call(s) in SVA properties lowered as 1'b0 in 2-state mode",
                self.sva_isunknown_lowered
            ));
        }
        if covers_left_out > 0 {
            self.notes.push(format!("{covers_left_out} cover(s) in the RTL are not written (see Options::covers)"));
        }
        // `next` lines last; history registers may still be added while
        // lowering them, so loop by index.
        let mut i = 0;
        while i < self.pending.len() {
            let (srt, s, n) = self.pending[i];
            self.line(format!("next {srt} {s} {n}"));
            i += 1;
        }
        if bads == 0 {
            self.notes.push("the design has no assertions".into());
        }
        if trace_outputs {
            self.emit_trace_outputs()?;
        }
        Ok(())
    }

    fn emit_trace_outputs(&mut self) -> Result<(), Fail> {
        let nl = self.nl;
        self.text.push_str(&self.opts.trace_marker);
        self.text.push('\n');
        let mut named: Vec<(String, ValueId)> = Vec::new();
        for t in &nl.traces {
            match nl.value(t.value).kind {
                ValueKind::Input(_) => {}
                // A register is a named state already; a latch, computed-clock flop, or
                // transparent async-reset flop's value is combinational over its backing state.
                ValueKind::StateOut(s)
                    if nl.states[s.0 as usize].latch_enable.is_none()
                        && !self.computed.contains(&(s.0 as usize))
                        && !(self.opts.transparent_async_reset && nl.states[s.0 as usize].async_reset.is_some()) => {}
                _ => named.push((t.name.clone(), t.value)),
            }
        }
        named.sort();
        named.dedup_by(|a, b| a.0 == b.0);
        for (name, v) in named {
            let n = self.value(v)?;
            let name = symbol(&name);
            self.line(format!("output {n} {name}"));
        }
        Ok(())
    }
}
