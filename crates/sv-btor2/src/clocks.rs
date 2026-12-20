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
use sv_semantic::SampledKind;

use crate::{rejected, unsupported, Btor2XSource, Fail, Writer, MAX_CLOCK_CYCLE};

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
        let mut uses: Vec<(ClockSpec, String)> = Vec::new();
        // Registers on a clock that is not a top-level input, when clocks are declared.
        let mut computed: Vec<usize> = Vec::new();
        let is_input = |v: ValueId| matches!(nl.value(v).kind, ValueKind::Input(_));
        for (i, s) in nl.states.iter().enumerate() {
            match s.clock {
                Some(c) if !self.opts.clocks.is_empty() && !is_input(c.signal) => computed.push(i),
                Some(c) => uses.push((c, s.name.clone())),
                // A latch has no clock: it is open or closed within a step.
                None if s.latch_enable.is_some() => {}
                None => return rejected(format!("register {} with no clock (not modelled)", s.name)),
            }
        }
        for m in &nl.memories {
            for p in &m.writes {
                match p.clock {
                    Some(c) => uses.push((c, m.name.clone())),
                    None => return rejected(format!("unclocked write to memory {} (not modelled)", m.name)),
                }
            }
        }
        // Sampled-value functions and checks on a computed clock, when clocks are declared.
        let mut others: Vec<ClockSpec> = Vec::new();
        let on_computed = |c: ClockSpec| !self.opts.clocks.is_empty() && !is_input(c.signal);
        for s in &nl.sampled {
            match s.clock {
                Some(c) if on_computed(c) => others.push(c),
                Some(c) => uses.push((c, "a sampled-value function".into())),
                None => {}
            }
        }
        for c in &nl.checks {
            match c.clock {
                Some(k) if on_computed(k) => others.push(k),
                Some(k) => uses.push((k, "an assertion".into())),
                None => {}
            }
        }
        // Everything on one edge of one clock, computed or not: one step is that edge.
        let all: Vec<ClockSpec> = uses
            .iter()
            .map(|(c, _)| *c)
            .chain(computed.iter().map(|&i| nl.states[i].clock.expect("a computed clock")))
            .chain(others.iter().copied())
            .collect();
        if all.iter().all(|c| *c == all[0]) {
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
        let (c0, n0) = match uses.first() {
            Some(u) => u,
            None => {
                let name = computed.first().map_or("an assertion".to_string(), |&i| nl.states[i].name.clone());
                first_computed = (all[0], name);
                &first_computed
            }
        };
        let one_clock = !reads_clocks && uses.iter().all(|(c, _)| c.signal == c0.signal);
        for (c, n) in &uses {
            if waves.iter().any(|w| w.signal == c.signal) {
                continue;
            }
            // The model drives the clock, so it has to be a signal nothing else drives.
            let ValueKind::Input(i) = nl.value(c.signal).kind else {
                return rejected(if one_clock {
                    format!("blocks clocked on different edges of a clock that is not a top-level input ({n0})")
                } else if self.opts.clocks.is_empty() {
                    format!(
                        "more than one clock ({n0}, {n}), and the clock of {n} is not a top-level input (no clock is declared, so a computed clock is not modelled)"
                    )
                } else {
                    format!(
                        "{n} is written on a clock computed in the design: registers, sampled-value functions and assertions are modelled on such a clock, memory writes are not"
                    )
                });
            };
            let name = &nl.inputs[i].name;
            let (half_period, phase) = match self.opts.clocks.iter().find(|k| &k.input == name) {
                Some(k) if k.half_period == 0 => {
                    return rejected(format!("clock {name} is declared with a half period of 0"));
                }
                Some(k) => (k.half_period, k.phase),
                None if one_clock && self.opts.both_edges => (1, 0),
                None if one_clock => {
                    let other = uses.iter().find(|(k, _)| k.edge != c0.edge).map_or("", |(_, n)| n.as_str());
                    return rejected(format!(
                        "blocks clocked on different edges ({n0}, {other}); every register steps on each model step"
                    ));
                }
                None if self.opts.clocks.is_empty() => {
                    let other = uses.iter().find(|(k, _)| k.signal != c0.signal).map_or("", |(_, n)| n.as_str());
                    return rejected(format!(
                        "more than one clock ({n0}, {other}); every register steps on each model step"
                    ));
                }
                None => {
                    return rejected(format!(
                        "more than one clock, and {name} (the clock of {n}) is not a declared clock"
                    ));
                }
            };
            waves.push(Wave { signal: c.signal, half_period, phase, level: 0, rise: 0, fall: 0 });
        }
        if nl.sampled.iter().any(|s| s.clock.is_none() && s.kind != SampledKind::Sampled) {
            return unsupported(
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
    /// between the previous step and this step. A state (`<prefix>_clk_<n>`) holds the
    /// previous step's clock level; no edge fires in step 0.
    pub(crate) fn computed_edge(&mut self, clock: ClockSpec) -> Result<u32, Fail> {
        // The clock's logic first, operands before users (it may be reached before it is
        // written).
        for v in self.cone(clock.signal) {
            self.value(v)?;
        }
        let now = self.value(clock.signal)?;
        let now = self.bool(now);
        let rising = clock.edge == Edge::Posedge;
        let was = match self.clock_before.get(&(now, rising)) {
            Some(&s) => s,
            None => {
                let k = self.clock_before.len();
                // An initial value is declared before its state, as the format asks.
                let quiet = self.konst(if rising { "1" } else { "0" }.into());
                let s = self.state(1, &format!("{}_clk_{k}", self.opts.name_prefix));
                let srt = self.sort(1);
                self.line(format!("init {srt} {s} {quiet}"));
                self.pending.push((srt, s, now));
                self.clock_before.insert((now, rising), s);
                s
            }
        };
        Ok(if rising {
            let low = self.un("not", was);
            self.bin("and", low, now)
        } else {
            let low = self.un("not", now);
            self.bin("and", was, low)
        })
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
    pub(crate) fn past_computed(&mut self, v: u32, gate: Option<u32>, depth: u32, edge: u32) -> u32 {
        let mut shift = edge;
        if let Some(g) = gate {
            let was = self.value_before(g, false);
            shift = self.bin("and", edge, was);
        }
        let mut below = self.value_before(v, false);
        let mut value = v;
        for d in 1..=depth {
            let key = (v, gate, edge, d);
            let (state, shown) = match self.history_computed.get(&key) {
                Some(&made) => made,
                None => {
                    let w = self.w(v);
                    let k = self.history.len() + self.history_computed.len();
                    let state = self.state(w, &format!("{}_past_{k}", self.opts.name_prefix));
                    let shown = self.ite(shift, below, state);
                    let srt = self.sort(w);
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
    /// state (`<prefix>_reg_<n>`) with a previous-step data state (`<prefix>_data_<n>`).
    pub(crate) fn computed_register(&mut self, sidx: usize) -> Result<u32, Fail> {
        let st = &self.nl.states[sidx];
        let (w, name) = (st.width, st.name.clone());
        let clock = st.clock.expect("a register has a clock");
        if !self.latch_open.insert(sidx) {
            return rejected(format!("register {name}: its clock is computed from its own value within a step"));
        }
        let n = self.computed_regs.len();
        let (before, before_sym) = self.state_named(w, &format!("{}_reg_{n}", self.opts.name_prefix));
        if let Some(init) = self.init_bits(st) {
            let c = self.konst(init);
            let srt = self.sort(w);
            self.line(format!("init {srt} {before} {c}"));
        } else {
            self.x_sources.uninit_states.push(Btor2XSource { node: before, symbol: before_sym, width: w });
        }
        let data = self.state(w, &format!("{}_data_{n}", self.opts.name_prefix));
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

    /// Returns the Btor2 node that is true in model steps ending in `clock`'s active edge,
    /// or `None` when every step is an active edge (single-clock single-edge design).
    pub(crate) fn fire(&mut self, clock: Option<ClockSpec>) -> Option<u32> {
        let c = clock?;
        let w = self.waves.iter().find(|w| w.signal == c.signal)?;
        Some(match c.edge {
            Edge::Posedge => w.rise,
            Edge::Negedge => w.fall,
        })
    }

    /// Gates `v` to the steps in which `clock` fires.
    pub(crate) fn on_edge(&mut self, clock: Option<ClockSpec>, v: u32) -> u32 {
        match self.fire(clock) {
            Some(f) => self.bin("and", f, v),
            None => v,
        }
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
