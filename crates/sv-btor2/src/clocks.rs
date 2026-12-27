//! Clock domain validation, declared square-wave generation, and computed-clock
//! edge detection for Btor2 transition systems.
//!
//! # Architecture & Invariants
//!
//! - When every clocked element (registers, memory write ports, sampled-value
//!   functions, clocked checks) uses the same clock signal and edge polarity,
//!   [`Writer::check_clocks`] returns an empty wave table and each model step
//!   represents one active edge (`steps_per_cycle == 1`).
//! - When multiple clocks or both edges of one clock are present, each primary
//!   clock input receives a [`Wave`] constrained by a shared modulo-LCM phase
//!   counter (`<prefix>_clock_phase`). The LCM period is capped at
//!   [`crate::MAX_CLOCK_CYCLE`] via [`waves_lcm`].
//! - Clocks computed inside the design (gated or divided clocks) are sampled
//!   every model step via a 1-step previous-value state (`<prefix>_clk_<n>`),
//!   detecting edges between step `t-1` and step `t`.
//! - [`Writer::value_before`] caches previous-step registers by `(node_id, zero)`
//!   so zero-initialized check history and uninitialized `$past` history on the
//!   same node never alias.

use sv_netlist::{ClockSpec, Edge, ValueId, ValueKind};
use sv_semantic::{Loc, SampledKind};

use crate::{rejected, unsupported, Fail, Writer, MAX_CLOCK_CYCLE};

/// A clock that the model drives as a square wave over model steps.
pub(crate) struct Wave {
    pub(crate) signal: ValueId,
    pub(crate) half_period: u32,
    pub(crate) phase: u32,
    /// Btor2 nodes: the clock's level in this step, and whether the step ends in its
    /// rising or its falling edge.
    pub(crate) level: u32,
    pub(crate) rise: u32,
    pub(crate) fall: u32,
}

/// Computes the least common multiple of all declared clock periods (`2 * half_period`),
/// rejecting periods whose repeat cycle exceeds [`MAX_CLOCK_CYCLE`].
pub(crate) fn waves_lcm(waves: &[Wave]) -> Result<u64, Fail> {
    let mut cycle: u64 = 1;
    for w in waves {
        let p = 2 * u64::from(w.half_period);
        let (mut a, mut b) = (cycle, p);
        while b != 0 {
            (a, b) = (b, a % b);
        }
        cycle = cycle / a * p;
        if cycle > MAX_CLOCK_CYCLE {
            return unsupported(format!(
                "clocks whose waves repeat only after more than {MAX_CLOCK_CYCLE} model steps"
            ));
        }
    }
    Ok(cycle)
}

impl Writer<'_> {
    /// Validates every clocked element in the netlist and determines the clock waves
    /// to drive. Returns `(waves, computed_register_indices, reads_clocks)`.
    pub(crate) fn check_clocks(&self) -> Result<(Vec<Wave>, Vec<usize>, bool), Fail> {
        let nl = self.nl;
        let mut uses: Vec<(ClockSpec, String, Loc)> = Vec::new();
        // Registers on a clock that is not a top-level input, when clocks are declared.
        let mut computed: Vec<usize> = Vec::new();
        let is_input = |v: ValueId| matches!(nl.value(v).kind, ValueKind::Input(_));
        for (i, s) in nl.states.iter().enumerate() {
            if s.model_step {
                continue;
            }
            match s.clock {
                Some(c) if !self.opts.clocks.is_empty() && !is_input(c.signal) => computed.push(i),
                Some(c) => uses.push((c, s.name.clone(), s.loc)),
                // A latch has no clock: it is open or closed within a step.
                None if s.latch_enable.is_some() => {}
                None => {
                    return self.rejected_at(
                        s.loc,
                        Some(&s.name),
                        format!("register {} with no clock (not modelled)", s.name),
                    );
                }
            }
        }
        for m in &nl.memories {
            for p in &m.writes {
                let wloc = if p.loc.line > 0 { p.loc } else { m.loc };
                match p.clock {
                    Some(c) => uses.push((c, m.name.clone(), wloc)),
                    None => {
                        return self.rejected_at(
                            wloc,
                            Some(&m.name),
                            format!("unclocked write to memory {} (not modelled)", m.name),
                        );
                    }
                }
            }
        }
        // Sampled-value functions and checks on a computed clock, when clocks are declared.
        let mut others: Vec<ClockSpec> = Vec::new();
        let on_computed = |c: ClockSpec| !self.opts.clocks.is_empty() && !is_input(c.signal);
        for s in &nl.sampled {
            match s.clock {
                Some(c) if on_computed(c) => others.push(c),
                Some(c) => uses.push((c, "a sampled-value function".into(), s.loc)),
                None => {}
            }
        }
        for c in &nl.checks {
            match c.clock {
                Some(k) if on_computed(k) => others.push(k),
                Some(k) => uses.push((k, c.label.clone().unwrap_or_else(|| "an assertion".into()), c.loc)),
                None => {}
            }
        }
        for l in &nl.liveness {
            if on_computed(l.clock) {
                others.push(l.clock);
            } else {
                uses.push((l.clock, l.label.clone().unwrap_or_else(|| "a liveness property".into()), l.loc));
            }
        }
        for v in &nl.values {
            if let ValueKind::ClockEdge(k) = v.kind {
                if on_computed(k) {
                    others.push(k);
                } else {
                    uses.push((k, "a multi-clock property".into(), v.loc));
                }
            }
        }
        // Everything on one edge (not `AnyEdge`) of one non-computed clock: one step is that edge.
        let all: Vec<ClockSpec> = uses
            .iter()
            .map(|(c, _, _)| *c)
            .chain(computed.iter().map(|&i| nl.states[i].clock.expect("a computed clock")))
            .chain(others.iter().copied())
            .collect();
        let single_edge = all.is_empty()
            || (computed.is_empty()
                && others.is_empty()
                && all.iter().all(|c| c.signal == all[0].signal && c.edge == all[0].edge && c.edge != Edge::AnyEdge));
        if single_edge {
            return Ok((Vec::new(), Vec::new(), false));
        }
        let reads_clocks = !computed.is_empty() || !others.is_empty();
        let mut waves: Vec<Wave> = Vec::new();
        if reads_clocks {
            // A computed clock is read in every model step, so the steps have to be those
            // of the declared clocks: all of those the design has are driven.
            for k in &self.opts.clocks {
                if k.half_period == 0 {
                    return rejected(format!("clock {} is declared with a half period of 0", k.input));
                }
                if let Some(p) = nl.inputs.iter().find(|p| p.name == k.input) {
                    waves.push(Wave {
                        signal: p.value,
                        half_period: k.half_period,
                        phase: k.phase,
                        level: 0,
                        rise: 0,
                        fall: 0,
                    });
                }
            }
        }
        let first_computed;
        let (c0, n0, loc0) = match uses.first() {
            Some(u) => u,
            None => {
                let (name, loc) = computed.first().map_or(("an assertion".to_string(), Loc::default()), |&i| {
                    (nl.states[i].name.clone(), nl.states[i].loc)
                });
                first_computed = (all[0], name, loc);
                &first_computed
            }
        };
        let one_clock = !reads_clocks && uses.iter().all(|(c, _, _)| c.signal == c0.signal);
        for (c, n, uloc) in &uses {
            if waves.iter().any(|w| w.signal == c.signal) {
                continue;
            }
            // The model drives the clock, so it has to be a signal nothing else drives.
            let ValueKind::Input(i) = nl.value(c.signal).kind else {
                let (loc, hier, msg) = if one_clock {
                    (
                        *loc0,
                        Some(n0.as_str()),
                        format!("blocks clocked on different edges of a clock that is not a top-level input ({n0})"),
                    )
                } else if self.opts.clocks.is_empty() {
                    (
                        *uloc,
                        Some(n.as_str()),
                        format!(
                            "more than one clock ({n0}, {n}), and the clock of {n} is not a top-level input (no clock is declared, so a computed clock is not modelled)"
                        ),
                    )
                } else {
                    (
                        *uloc,
                        Some(n.as_str()),
                        format!(
                            "{n} is written on a clock computed in the design: registers, sampled-value functions and assertions are modelled on such a clock, memory writes are not"
                        ),
                    )
                };
                return self.rejected_at(loc, hier, msg);
            };
            let name = &nl.inputs[i].name;
            let (half_period, phase) = match self.opts.clocks.iter().find(|k| &k.input == name) {
                Some(k) if k.half_period == 0 => {
                    return rejected(format!("clock {name} is declared with a half period of 0"));
                }
                Some(k) => (k.half_period, k.phase),
                None if one_clock && self.opts.both_edges => (1, 0),
                None if one_clock => {
                    let other = uses.iter().find(|(k, _, _)| k.edge != c0.edge);
                    let Some((_, other_n, other_loc)) = other else {
                        return self.rejected_at(
                            *loc0,
                            Some(n0.as_str()),
                            format!("{n0} is clocked on both edges (`edge`); every register steps on each model step"),
                        );
                    };
                    return self.rejected_at(
                        *other_loc,
                        Some(other_n.as_str()),
                        format!(
                            "blocks clocked on different edges ({n0}, {other_n}); every register steps on each model step"
                        ),
                    );
                }
                None if self.opts.clocks.is_empty() => {
                    let other = uses.iter().find(|(k, _, _)| k.signal != c0.signal);
                    let (other_n, other_loc) = other.map_or(("", *loc0), |(_, n, l)| (n.as_str(), *l));
                    return self.rejected_at(
                        other_loc,
                        (!other_n.is_empty()).then_some(other_n),
                        format!("more than one clock ({n0}, {other_n}); every register steps on each model step"),
                    );
                }
                None => {
                    return self.rejected_at(
                        *uloc,
                        Some(n.as_str()),
                        format!("more than one clock, and {name} (the clock of {n}) is not a declared clock"),
                    );
                }
            };
            waves.push(Wave { signal: c.signal, half_period, phase, level: 0, rise: 0, fall: 0 });
        }
        if let Some(s) = nl.sampled.iter().find(|s| s.clock.is_none() && s.kind != SampledKind::Sampled) {
            let hier = self.resolve_hier_for_value(s.out);
            return self.unsupported_at(
                s.loc,
                hier.as_deref(),
                "a sampled-value function with no clock in a design on both clock edges or several clocks",
            );
        }
        waves_lcm(&waves)?;
        Ok((waves, computed, reads_clocks))
    }

    /// Returns `true` for a clock computed in the design, in a model that reads such clocks.
    pub(crate) fn is_computed(&self, clock: Option<ClockSpec>) -> bool {
        self.reads_clocks && clock.is_some_and(|c| !self.waves.iter().any(|w| w.signal == c.signal))
    }

    /// Emits a 1-bit Btor2 node that is true when computed clock `clock` had its active edge
    /// between the previous step and this step (including `AnyEdge` and optional `iff` gating).
    /// A state (`<prefix>_clk_<n>`) holds the previous step's clock level; no edge fires in step 0.
    pub(crate) fn computed_edge(&mut self, clock: ClockSpec) -> Result<u32, Fail> {
        // The clock's logic first, operands before users (it may be reached before it is
        // written).
        for v in self.cone(clock.signal) {
            self.value(v)?;
        }
        let now = self.value(clock.signal)?;
        let now = self.bool(now);
        let get_was = |this: &mut Self, rising: bool| -> u32 {
            match this.clock_before.get(&(now, rising)) {
                Some(&s) => s,
                None => {
                    let k = this.clock_before.len();
                    // An initial value is declared before its state, as the format asks.
                    let quiet = this.konst(if rising { "1" } else { "0" }.into());
                    let s = this.state(1, &format!("{}_clk_{k}", this.opts.name_prefix));
                    let srt = this.sort(1);
                    this.line(format!("init {srt} {s} {quiet}"));
                    this.pending.push((srt, s, now));
                    this.clock_before.insert((now, rising), s);
                    s
                }
            }
        };
        let mut edge = match clock.edge {
            Edge::Posedge => {
                let was = get_was(self, true);
                let low = self.un("not", was);
                self.bin("and", low, now)
            }
            Edge::Negedge => {
                let was = get_was(self, false);
                let low = self.un("not", now);
                self.bin("and", was, low)
            }
            Edge::AnyEdge => {
                // Step 0: `was_r = 1, was_f = 0` -> `(!1 & now) | (0 & !now) = 0`.
                // Step t >= 1: `was_r = was_f = prev` -> `(!prev & now) | (prev & !now) = prev ^ now`.
                let was_r = get_was(self, true);
                let was_f = get_was(self, false);
                let low_was = self.un("not", was_r);
                let rise = self.bin("and", low_was, now);
                let low_now = self.un("not", now);
                let fall = self.bin("and", was_f, low_now);
                self.bin("or", rise, fall)
            }
        };
        if let Some(iff_id) = clock.iff {
            for v in self.cone(iff_id) {
                self.value(v)?;
            }
            let iff_n = self.value(iff_id)?;
            let iff_b = self.bool(iff_n);
            let iff_was = self.value_before(iff_b, false);
            edge = self.bin("and", edge, iff_was);
        }
        Ok(edge)
    }

    /// Returns a state holding node `v`'s value from the previous model step
    /// (`<prefix>_was_<n>`), initialized to `0` iff `zero` is `true`.
    pub(crate) fn value_before(&mut self, v: u32, zero: bool) -> u32 {
        if let Some(&s) = self.before.get(&(v, zero)) {
            return s;
        }
        let w = self.w(v);
        let z = zero.then(|| self.num(w, 0));
        let s = self.state(w, &format!("{}_was_{}", self.opts.name_prefix, self.before.len()));
        let srt = self.sort(w);
        if let Some(z) = z {
            self.line(format!("init {srt} {s} {z}"));
        }
        self.pending.push((srt, s, v));
        self.before.insert((v, zero), s);
        s
    }

    /// Lowers `$past(v, depth)` on a computed clock with edge `edge` and optional `gate`.
    /// Initializes history states to `0` iff `zero_init` is `true` (IEEE 1800-2023 §16.9.3
    /// 2-state default or [`crate::Options::zero_init`]).
    pub(crate) fn past_computed(&mut self, v: u32, gate: Option<u32>, depth: u32, edge: u32, zero_init: bool) -> u32 {
        let mut shift = edge;
        if let Some(g) = gate {
            let was = self.value_before(g, false);
            shift = self.bin("and", edge, was);
        }
        let mut below = self.value_before(v, false);
        let mut value = v;
        for d in 1..=depth {
            let key = (v, gate, edge, d, zero_init);
            let (state, shown) = match self.history_computed.get(&key) {
                Some(&made) => made,
                None => {
                    let w = self.w(v);
                    let k = self.history.len() + self.history_computed.len();
                    let z = zero_init.then(|| self.num(w, 0));
                    let state = self.state(w, &format!("{}_past_{k}", self.opts.name_prefix));
                    let srt = self.sort(w);
                    if let Some(z) = z {
                        self.line(format!("init {srt} {state} {z}"));
                    }
                    let shown = self.ite(shift, below, state);
                    self.pending.push((srt, state, shown));
                    self.history_computed.insert(key, (state, shown));
                    (state, shown)
                }
            };
            below = state;
            value = shown;
        }
        value
    }

    /// Lowers register `sidx` driven by a clock computed in the design, pairing a held-value
    /// state preserving the RTL state symbol name with a previous-step pipeline helper state
    /// (`<prefix>_clkdata_<n>`).
    pub(crate) fn computed_register(&mut self, sidx: usize) -> Result<u32, Fail> {
        let st = &self.nl.states[sidx];
        let (w, name, loc) = (st.width, st.name.clone(), st.loc);
        let clock = st.clock.expect("a register has a clock");
        if !self.latch_open.insert(sidx) {
            return self.rejected_at(
                loc,
                Some(&name),
                format!("register {name}: its clock is computed from its own value within a step"),
            );
        }
        let n = self.computed_regs.len();
        let (before, before_sym) = self.state_named(w, &name);
        self.emit_state_init(sidx, before, before_sym);
        let data = self.state(w, &format!("{}_clkdata_{n}", self.opts.name_prefix));
        let edge = self.computed_edge(clock)?;
        let value = self.ite(edge, data, before);
        self.computed_regs.push((sidx, before, data, value));
        self.latch_open.remove(&sidx);
        Ok(value)
    }

    /// Emits the shared modulo-LCM clock-phase counter (`<prefix>_clock_phase`) and computes
    /// each declared clock wave's level, rising-edge, and falling-edge Btor2 nodes.
    pub(crate) fn clock_waves(&mut self) {
        if self.waves.is_empty() {
            return;
        }
        let cycle = waves_lcm(&self.waves).expect("check_clocks already verified wave LCM");
        // Wide enough for the counter plus one period, so the sums below do not wrap.
        let bits_for = |n: u64| (64 - n.leading_zeros()).max(1);
        let tw = bits_for(cycle - 1);
        let zero = self.num(tw, 0);
        let tick = self.state(tw, &format!("{}_clock_phase", self.opts.name_prefix));
        let srt = self.sort(tw);
        self.line(format!("init {srt} {tick} {zero}"));
        let last = self.num(tw, cycle - 1);
        let at_last = self.cmp("eq", tick, last);
        let one = self.num(tw, 1);
        let up = self.bin("add", tick, one);
        let next = self.ite(at_last, zero, up);
        self.pending.push((srt, tick, next));
        for i in 0..self.waves.len() {
            let (half, phase) = (u64::from(self.waves[i].half_period), u64::from(self.waves[i].phase));
            let period = 2 * half;
            let shift = (period - phase % period) % period;
            // Where this clock is in its period: (tick + shift) mod period.
            let w = bits_for(cycle + period);
            let wide = if w == tw { tick } else { self.op("uext", w, &[tick], &(w - tw).to_string()) };
            let at = if shift == 0 && period == cycle {
                wide
            } else {
                let k = self.num(w, shift);
                let sum = self.bin("add", wide, k);
                let p = self.num(w, period);
                self.bin("urem", sum, p)
            };
            let h = self.num(w, half);
            let level = self.cmp("ugte", at, h);
            let before_rise = self.num(w, half - 1);
            let rise = self.cmp("eq", at, before_rise);
            let before_fall = self.num(w, period - 1);
            let fall = self.cmp("eq", at, before_fall);
            (self.waves[i].level, self.waves[i].rise, self.waves[i].fall) = (level, rise, fall);
        }
        let fastest = self.waves.iter().map(|w| w.half_period).min().unwrap_or(1);
        if !self.computed.is_empty() {
            self.notes.push(format!(
                "{} register(s) are on clocks computed in the design: such a clock is read once in every model step",
                self.computed.len()
            ));
        }
        self.notes.push(if self.waves.len() == 1 {
            "the design uses both edges of its clock: one model step is half a clock cycle, the clock starts low".into()
        } else {
            format!(
                "the design has {} clocks: one model step is 1/{} of the fastest clock's cycle",
                self.waves.len(),
                2 * fastest
            )
        });
    }

    /// Returns the Btor2 node that is true in model steps ending in `clock`'s active edge
    /// (including `AnyEdge` and optional `iff` gating), or `None` when every step is an active
    /// ungated edge (single-clock single-edge design).
    pub(crate) fn fire(&mut self, clock: Option<ClockSpec>) -> Result<Option<u32>, Fail> {
        let Some(c) = clock else { return Ok(None) };
        let base = if let Some(w) = self.waves.iter().find(|w| w.signal == c.signal) {
            let (rise, fall) = (w.rise, w.fall);
            Some(match c.edge {
                Edge::Posedge => rise,
                Edge::Negedge => fall,
                Edge::AnyEdge => self.bin("or", rise, fall),
            })
        } else {
            None
        };
        let Some(iff_id) = c.iff else {
            return Ok(base);
        };
        for v in self.cone(iff_id) {
            self.value(v)?;
        }
        let iff_n = self.value(iff_id)?;
        let iff_b = self.bool(iff_n);
        Ok(Some(match base {
            Some(b) => self.bin("and", b, iff_b),
            None => iff_b,
        }))
    }

    /// Emits a 1-bit Btor2 node evaluating to `1` on model steps where `clock` fires
    /// (supporting primary wave clocks, `AnyEdge`, and `iff` gating).
    /// Fails closed for computed clocks to prevent 1-step phase skew against primary `Wave` edges.
    pub(crate) fn clock_edge_node(&mut self, cur_id: ValueId, clock: ClockSpec) -> Result<u32, Fail> {
        if self.is_computed(Some(clock)) {
            return self.unsupported_value(
                cur_id,
                "multi-clock property referencing a computed clock is not yet supported in Btor2",
            );
        }
        match self.fire(Some(clock))? {
            Some(f) => Ok(f),
            None => Ok(self.num(1, 1)),
        }
    }

    /// Gates `v` to the steps in which `clock` fires.
    pub(crate) fn on_edge(&mut self, clock: Option<ClockSpec>, v: u32) -> Result<u32, Fail> {
        Ok(match self.fire(clock)? {
            Some(f) => self.bin("and", f, v),
            None => v,
        })
    }
}

#[cfg(test)]
mod tests {
    use crate::{Options, Writer};
    use sv_netlist::{lower_trees, LowerConfig};

    #[test]
    fn value_before_cache_distinguishes_zero_init_flag() {
        let tree = sv_syntax::parse_source("module m(input logic a); endmodule\n", "t.sv", Default::default());
        let nl = lower_trees(&[tree], &[], &[], &LowerConfig::default()).unwrap_netlist();
        let opts = Options::default();
        let mut w = Writer::new(&nl, &opts);
        let v = w.value(nl.inputs[0].value).unwrap();
        let s_uninit = w.value_before(v, false);
        let s_zero = w.value_before(v, true);
        assert_ne!(s_uninit, s_zero, "value_before(v, false) and value_before(v, true) must not alias");
        assert_eq!(w.value_before(v, false), s_uninit);
        assert_eq!(w.value_before(v, true), s_zero);
        assert!(w.text.contains(&format!("init 1 {s_zero}")), "zero-init state missing init line:\n{}", w.text);
        assert!(!w.text.contains(&format!("init 1 {s_uninit}")), "uninit state should not have init line:\n{}", w.text);
    }
}
