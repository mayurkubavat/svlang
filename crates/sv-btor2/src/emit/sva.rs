//! Sampled-value history (`$past`/`$rose`/`$fell`/`$stable`/`$changed`), cone liveness,
//! formal safety checks, reset constraints, and liveness/fairness emission.

use std::fmt::Write as _;

use sv_netlist::{CheckKind, ClockSpec, Netlist, State, ValueId, ValueKind};
use sv_semantic::{PropKind, SampledKind};

use crate::{check_label, symbol, Fail, NonResettableInit, Writer};

/// Returns `true` for synthetic monitor states synthesized by SVA or formal coverage compilation
/// (never part of the user RTL datapath).
fn is_sva_monitor_state(st: &State) -> bool {
    st.name.rsplit_once('.').is_some_and(|(_, leaf)| leaf.starts_with("_sva_") || leaf.starts_with("_cov_post_reset_"))
}

fn mark_val(id: ValueId, visited: &mut [bool], stack: &mut Vec<ValueId>) {
    let idx = id.0 as usize;
    if idx < visited.len() && !visited[idx] {
        visited[idx] = true;
        stack.push(id);
    }
}

fn mark_clk(c: ClockSpec, visited: &mut [bool], stack: &mut Vec<ValueId>) {
    mark_val(c.signal, visited, stack);
    if let Some(iff) = c.iff {
        mark_val(iff, visited, stack);
    }
}

fn mark_state(st: &State, visited: &mut [bool], stack: &mut Vec<ValueId>) {
    mark_val(st.out, visited, stack);
    mark_val(st.next, visited, stack);
    if let Some(c) = st.clock {
        mark_clk(c, visited, stack);
    }
    if let Some(en) = st.latch_enable {
        mark_val(en, visited, stack);
    }
    if let Some(ar) = &st.async_reset {
        mark_val(ar.signal, visited, stack);
        mark_val(ar.value, visited, stack);
    }
}

fn mark_mem_writes(
    nl: &Netlist,
    midx: usize,
    marked_mems: &mut [bool],
    visited: &mut [bool],
    stack: &mut Vec<ValueId>,
) {
    if midx < marked_mems.len() && !marked_mems[midx] {
        marked_mems[midx] = true;
        for wp in &nl.memories[midx].writes {
            mark_val(wp.addr, visited, stack);
            mark_val(wp.data, visited, stack);
            mark_val(wp.enable, visited, stack);
            if let Some(c) = wp.clock {
                mark_clk(c, visited, stack);
            }
        }
    }
}

fn mark_node_cone(nl: &Netlist, id: ValueId, visited: &mut [bool], stack: &mut Vec<ValueId>) -> Option<usize> {
    nl.for_each_value_operand(id, true, |op| mark_val(op, visited, stack));
    match nl.value(id).kind {
        ValueKind::MemRead { mem, .. } => Some(mem.0 as usize),
        _ => None,
    }
}

impl Writer<'_> {
    // ---- history

    /// `$past(v, depth)` gated by `gate`: a chain of `depth` registers that
    /// shift on every step the gate is on. Initializes to `0` iff `zero_init` is `true`.
    fn past(&mut self, v: u32, gate: Option<u32>, depth: u32, zero_init: bool) -> u32 {
        let mut cur = v;
        for d in 1..=depth {
            let key = (v, gate, d, zero_init);
            let s = match self.history.get(&key) {
                Some(&s) => s,
                None => {
                    let w = self.w(v);
                    let k = self.history.len() + self.history_computed.len();
                    let z = zero_init.then(|| self.num(w, 0));
                    let s = self.state(w, &format!("{}_past_{k}", self.opts.name_prefix));
                    let srt = self.sort(w);
                    if let Some(z) = z {
                        self.line(format!("init {srt} {s} {z}"));
                    }
                    let nxt = match gate {
                        Some(g) => self.ite(g, cur, s),
                        None => cur,
                    };
                    self.pending.push((srt, s, nxt));
                    self.history.insert(key, s);
                    s
                }
            };
            cur = s;
        }
        cur
    }

    fn past_with_clock(
        &mut self,
        v: u32,
        gate: Option<u32>,
        depth: u32,
        computed_edge: Option<u32>,
        zero_init: bool,
    ) -> u32 {
        match computed_edge {
            Some(edge) => self.past_computed(v, gate, depth, edge, zero_init),
            None => self.past(v, gate, depth, zero_init),
        }
    }

    /// Lowers a sampled-value function (`$past`, `$rose`, `$fell`, `$stable`, `$changed`, `$sampled`).
    pub(super) fn sampled(&mut self, i: usize) -> Result<u32, Fail> {
        let s = &self.nl.sampled[i];
        let (kind, depth, gate_id, expr, clock) = (s.kind, s.depth, s.gate, s.expr, s.clock);
        let zero_init =
            !self.nl.value(expr).four_state || self.opts.effective_non_resettable_init() == NonResettableInit::Zero;
        let v = self.value(expr)?;
        let gate = match gate_id {
            Some(g) => {
                let g = self.value(g)?;
                Some(self.bool(g))
            }
            None => None,
        };
        let (gate, computed_edge) = if self.is_computed(clock) {
            let edge = self.computed_edge(clock.expect("a computed clock"))?;
            (gate, Some(edge))
        } else {
            // On both edges, multi-clock waves, FreeAsync, or `iff`-gated clocks, history moves at
            // this function's own clock edge. When `Options::reset` holds reset active for the first
            // `r.steps` steps (`early == 1`), treat reset steps as active capture steps even when the
            // domain's clock edge does not fire on that step so post-reset `$past`/`$stable`/`$rose`/
            // `$fell` observe the cycle-0 reset value instead of stale `0`/free initial state.
            // An explicit IEEE 1800-2023 §16.9.3 gating expression (`$past(x, n, en)`) is still
            // respected via `(fire | early) & gate`.
            let clk_fire = self.fire(clock)?.map(|f| self.or_reset_early(f));
            let gate = match (clk_fire, gate) {
                (Some(f), Some(g)) => Some(self.bin("and", f, g)),
                (Some(f), None) => Some(f),
                (None, g) => g,
            };
            (gate, None)
        };
        Ok(match kind {
            SampledKind::Sampled => v,
            SampledKind::Past => self.past_with_clock(v, gate, depth.max(1), computed_edge, zero_init),
            SampledKind::Rose | SampledKind::Fell => {
                let b = self.slice_lsb(v);
                let p = self.past_with_clock(b, gate, 1, computed_edge, zero_init);
                let (now, before) =
                    if kind == SampledKind::Rose { (b, self.un("not", p)) } else { (self.un("not", b), p) };
                self.bin("and", now, before)
            }
            SampledKind::Stable | SampledKind::Changed => {
                let p = self.past_with_clock(v, gate, 1, computed_edge, zero_init);
                let name = if kind == SampledKind::Stable { "eq" } else { "neq" };
                self.cmp(name, v, p)
            }
        })
    }

    fn slice_lsb(&mut self, v: u32) -> u32 {
        if self.w(v) == 1 {
            v
        } else {
            self.slice(v, 0, 0)
        }
    }

    // ---- cone liveness

    /// Computes the mask of netlist [`ValueId`]s reachable from active Btor2 roots
    /// (primary/undriven inputs, outputs, non-cut states, emitted checks, liveness,
    /// reset, read memories' write ports, and traces when `trace_outputs` is enabled),
    /// and populates [`Writer::sva_only_isunknown`] distinguishing SVA-only cones from RTL
    /// datapath cones. Dead/unobserved value nodes and operands of short-circuited
    /// `CaseEq`/`CaseNeq` or folded `IsUnknown` nodes are excluded so they do not eagerly
    /// fail or emit spurious free X inputs.
    pub(super) fn live_values(&mut self, trace_outputs: bool) -> Vec<bool> {
        let nl = self.nl;
        let n = nl.values.len();

        // Pass 1: classify RTL-datapath reachability vs SVA-only reachability.
        let mut rtl_live = vec![false; n];
        let mut sva_live = vec![false; n];
        let mut trace_live = vec![false; n];
        let mut rtl_stack: Vec<ValueId> = Vec::new();
        let mut sva_stack: Vec<ValueId> = Vec::new();
        let mut trace_stack: Vec<ValueId> = Vec::new();
        let mut marked_mems = vec![false; nl.memories.len()];

        for o in &nl.outputs {
            mark_val(o.value, &mut rtl_live, &mut rtl_stack);
        }
        for st in &nl.states {
            if self.cut(&st.name) {
                continue;
            }
            if is_sva_monitor_state(st) {
                mark_state(st, &mut sva_live, &mut sva_stack);
            } else {
                mark_state(st, &mut rtl_live, &mut rtl_stack);
            }
        }
        if let Some(r) = self.opts.reset {
            mark_val(r.value, &mut rtl_live, &mut rtl_stack);
        }
        for c in &nl.checks {
            mark_val(c.enable, &mut sva_live, &mut sva_stack);
            mark_val(c.expr, &mut sva_live, &mut sva_stack);
            if let Some(clk) = c.clock {
                mark_clk(clk, &mut sva_live, &mut sva_stack);
            }
        }
        for l in &nl.liveness {
            mark_val(l.signal, &mut sva_live, &mut sva_stack);
            mark_clk(l.clock, &mut sva_live, &mut sva_stack);
        }
        if trace_outputs {
            for t in &nl.traces {
                mark_val(t.value, &mut trace_live, &mut trace_stack);
            }
        }

        loop {
            let mut progressed = false;
            while let Some(id) = rtl_stack.pop() {
                progressed = true;
                if self.is_folded_case_eq(id) {
                    continue;
                }
                if let Some(midx) = mark_node_cone(nl, id, &mut rtl_live, &mut rtl_stack) {
                    mark_mem_writes(nl, midx, &mut marked_mems, &mut rtl_live, &mut rtl_stack);
                }
            }
            for (visited, stack) in [(&mut sva_live, &mut sva_stack), (&mut trace_live, &mut trace_stack)] {
                while let Some(id) = stack.pop() {
                    progressed = true;
                    if self.is_folded_case_eq(id) {
                        continue;
                    }
                    if let Some(midx) = mark_node_cone(nl, id, visited, stack) {
                        mark_mem_writes(nl, midx, &mut marked_mems, &mut rtl_live, &mut rtl_stack);
                    }
                }
            }
            if !progressed {
                break;
            }
        }

        self.sva_only_isunknown = (0..n).map(|i| !rtl_live[i] && sva_live[i]).collect();

        // Pass 2: exact emission liveness, skipping operands of folded `CaseEq`/`CaseNeq`
        // and folded `IsUnknown` nodes so they do not emit spurious free X inputs.
        let mut live = vec![false; n];
        let mut live_mems = vec![false; nl.memories.len()];
        let mut stack: Vec<ValueId> = Vec::new();

        for (i, v) in nl.values.iter().enumerate() {
            if matches!(v.kind, ValueKind::Input(_) | ValueKind::Undriven(_)) {
                mark_val(ValueId(i as u32), &mut live, &mut stack);
            }
        }
        for o in &nl.outputs {
            mark_val(o.value, &mut live, &mut stack);
        }
        for st in &nl.states {
            if self.cut(&st.name) {
                continue;
            }
            mark_state(st, &mut live, &mut stack);
        }
        for c in &nl.checks {
            if c.kind == CheckKind::Cover && !self.opts.covers {
                continue;
            }
            mark_val(c.enable, &mut live, &mut stack);
            mark_val(c.expr, &mut live, &mut stack);
            if let Some(clk) = c.clock {
                mark_clk(clk, &mut live, &mut stack);
            }
        }
        for l in &nl.liveness {
            mark_val(l.signal, &mut live, &mut stack);
            mark_clk(l.clock, &mut live, &mut stack);
        }
        if let Some(r) = self.opts.reset {
            mark_val(r.value, &mut live, &mut stack);
        }
        if trace_outputs {
            for t in &nl.traces {
                mark_val(t.value, &mut live, &mut stack);
            }
        }

        while let Some(id) = stack.pop() {
            if self.is_folded_case_eq(id) || self.is_folded_isunknown(id) {
                continue;
            }
            if let Some(midx) = mark_node_cone(nl, id, &mut live, &mut stack) {
                mark_mem_writes(nl, midx, &mut live_mems, &mut live, &mut stack);
            }
        }

        live
    }

    // ---- properties, checks, reset, liveness

    /// Rejects uncompiled concurrent assumptions and records a note for any uncompiled
    /// concurrent assertions or covers.
    pub(super) fn check_uncompiled_properties(&mut self) -> Result<(), Fail> {
        let nl = self.nl;
        // Concurrent properties are written through the checks Netlist::compile_properties
        // made for them; the rest are left out, which is only safe for assertions and covers.
        let left_out: Vec<(usize, &sv_semantic::BoundProperty)> = nl
            .properties
            .iter()
            .enumerate()
            .filter(|(i, _)| {
                nl.property_checks.get(*i).copied().flatten().is_none()
                    && nl.property_liveness.get(*i).copied().flatten().is_none()
            })
            .collect();
        if !left_out.is_empty() {
            if let Some((idx, prop)) =
                left_out.iter().find(|(_, p)| matches!(p.kind, PropKind::Assume | PropKind::Restrict))
            {
                let hier = nl.property_names.get(*idx).map(String::as_str);
                return self.unsupported_at(
                    prop.loc,
                    hier,
                    "concurrent assumptions in the RTL (assume or restrict property) that are not compiled to checks: leaving them out would make the model weaker than the design says",
                );
            }
            self.notes.push(format!(
                "{} concurrent assertion(s) or cover(s) in the RTL are not written (see Netlist::compile_properties)",
                left_out.len()
            ));
        }
        Ok(())
    }

    /// Emits `bad` and `constraint` lines for immediate and compiled concurrent checks,
    /// returning `(bads_emitted, covers_left_out)`.
    pub(super) fn emit_checks(&mut self) -> Result<(usize, usize), Fail> {
        let nl = self.nl;
        let mut bads = 0;
        let mut covers_left_out = 0;
        for c in &nl.checks {
            if c.kind == CheckKind::Cover && !self.opts.covers {
                covers_left_out += 1;
                continue;
            }
            let en = self.value(c.enable)?;
            let en = self.bool(en);
            let ex = self.value(c.expr)?;
            let ex = self.bool(ex);
            if self.is_computed(c.clock) {
                // On a computed clock the edge is seen one step late, so the check is on
                // what the edge sampled: whether it failed (or was hit) in the step before.
                let edge = self.computed_edge(c.clock.expect("a computed clock"))?;
                let cover = c.kind == CheckKind::Cover;
                let then = if cover { ex } else { self.un("not", ex) };
                let then = self.bin("and", en, then);
                let was = self.value_before(then, true);
                let at_edge = self.bin("and", edge, was);
                if c.kind == CheckKind::Assume {
                    let ok = self.un("not", at_edge);
                    self.constraint(ok, check_label(c));
                } else {
                    self.bad(at_edge, c);
                    bads += usize::from(!cover);
                }
                continue;
            }
            // On both edges, a clocked check is looked at only at its own clock edge.
            let en = self.on_edge(c.clock, en)?;
            match c.kind {
                CheckKind::Assert => {
                    let nex = self.un("not", ex);
                    let bad = self.bin("and", en, nex);
                    self.bad(bad, c);
                    bads += 1;
                }
                CheckKind::Assume => {
                    let nen = self.un("not", en);
                    let ok = self.bin("or", nen, ex);
                    self.constraint(ok, check_label(c));
                }
                CheckKind::Cover if self.opts.covers => {
                    let hit = self.bin("and", en, ex);
                    self.bad(hit, c);
                }
                CheckKind::Cover => covers_left_out += 1,
            }
        }
        Ok((bads, covers_left_out))
    }

    /// Emits the model-level reset constraint (`Options::reset`), if configured.
    pub(super) fn emit_reset_constraint(&mut self) -> Result<(), Fail> {
        if let Some(r) = self.opts.reset {
            let on = self.value(r.value)?;
            let on = self.bool(on);
            let off = self.un("not", on);
            let name = format!("{}_reset", self.opts.name_prefix);
            if let Some(early) = self.reset_early() {
                let held = self.ite(early, on, off);
                self.constraint(held, Some(&name));
            } else {
                self.constraint(off, Some(&name));
            }
        }
        Ok(())
    }

    /// Emits `fair` and `justice` lines for liveness obligations and async clock fairness.
    pub(super) fn emit_liveness(&mut self, bads: &mut usize) -> Result<(), Fail> {
        let nl = self.nl;
        // Liveness: a `justice` line that a trace hitting it infinitely often witnesses, or
        // a `fair` line that every such trace has to hit infinitely often.
        if !nl.liveness.is_empty() && !self.async_groups.is_empty() {
            if let Some(dt) = self.det_tick {
                let fname = symbol(&format!("{}_async_fair_det", self.opts.name_prefix));
                self.line(format!("fair {dt} {fname}"));
            }
            for i in 0..self.async_groups.len() {
                let tick = self.async_groups[i].tick;
                let fname = symbol(&format!("{}_async_fair_{}", self.opts.name_prefix, self.async_groups[i].name));
                self.line(format!("fair {tick} {fname}"));
            }
        }
        for l in &nl.liveness {
            let v = self.value(l.signal)?;
            let mut v = self.bool(v);
            if l.assume {
                if !l.raw_step {
                    if self.is_computed(Some(l.clock)) {
                        let edge = self.computed_edge(l.clock)?;
                        let was = self.value_before(v, false);
                        v = self.bin("and", edge, was);
                    } else if let Some(f) = self.fire(Some(l.clock))? {
                        v = self.bin("and", f, v);
                    }
                }
                let mut body = format!("fair {v}");
                if let Some(name) = &l.label {
                    write!(body, " {}", symbol(name)).unwrap();
                }
                self.line(body);
            } else {
                let mut body = format!("justice 1 {v}");
                if let Some(name) = &l.label {
                    write!(body, " {}", symbol(name)).unwrap();
                }
                self.line(body);
                *bads += 1;
            }
        }
        Ok(())
    }
}
