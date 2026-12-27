//! Clock domain validation, cycle-granularity multi-clock stepping, `FreeAsync`
//! asynchronous CDC clock groups, declared square-wave generation, and
//! computed-clock edge detection for Btor2 transition systems.
//!
//! # Architecture & Invariants
//!
//! - When every clocked element (registers, memory write ports, sampled-value
//!   functions, clocked checks) uses the same clock signal and edge polarity
//!   (and no `FreeAsync` group applies), [`Writer::check_clocks`] returns empty
//!   wave/async tables and each model step represents one active edge
//!   (`steps_per_cycle == 1`).
//! - **Exact stride-`S` single-edge grid compression:** when every deterministic
//!   clock uses a single edge polarity (no `AnyEdge`, no computed clocks, and no
//!   combinational/data read of any clock signal), active edges of clock `i` occur
//!   at `HalfCycle` ticks `t = edge_offset_i + k * (2 * half_period_i)`. Whenever
//!   the largest stride `S = gcd(gcd_i(2 * half_period_i), gcd_i(|edge_offset_i - edge_offset_0|))`
//!   satisfies `S > 1`, all clocks share the residue `r = edge_offset_0 % S` and
//!   every tick `t % S != r` is dead (zero clocks fire). Compressing onto the exact
//!   grid `t = r + k * S` gives period `P_i = (2 * half_period_i) / S` and firing
//!   offset `off_i = (edge_offset_i - r) / S`, preserving bit-for-bit edge
//!   equivalence with `HalfCycle` while skipping dead half-cycle ticks (and
//!   collapsing to zero phase counter / zero `ite` mux when `lcm == 1`).
//! - **`FreeAsync` CDC clock groups:** each active group in
//!   [`crate::Options::async_clock_groups`] receives an independent free 1-bit
//!   tick input (`<prefix>_tick_<name>`). When both deterministic clocks and
//!   `FreeAsync` groups are active, the deterministic group also receives a free
//!   1-bit `<prefix>_tick_det` input gating its phase counter and firing nodes so
//!   deterministic stepping never caps `FreeAsync` clock frequency. Progress
//!   (`tick_0 | tick_1 | ...`) is emitted unless disabled or auto-disabled for
//!   inter-edge latch / unclocked-check safety, and per-domain `fair` constraints
//!   are emitted when liveness properties are present. Combinational reads of a
//!   `FreeAsync` clock signal, `AnyEdge`, mixed posedge/negedge, or conflicting
//!   deterministic schedules inside one async group fail closed with
//!   [`Fail::Unsupported`].
//! - **Half-cycle square-wave fallback:** when dual-edge clocking, non-zero
//!   relative phase, computed clocks, or combinational clock-level reads are
//!   present, each primary clock input receives a [`WaveStepMode::HalfCycle`]
//!   square wave constrained by a shared modulo-LCM phase counter
//!   (`<prefix>_clock_phase`), capped at [`crate::MAX_CLOCK_CYCLE`] via [`waves_lcm`].
//! - Clocks computed inside the design (gated or divided clocks) are sampled
//!   every model step via a 1-step previous-value state (`<prefix>_clk_<n>`),
//!   detecting edges between step `t-1` and step `t`.
//! - [`Writer::value_before`] caches previous-step registers by `(node_id, zero)`
//!   so zero-initialized check history and uninitialized `$past` history on the
//!   same node never alias.

use std::collections::HashMap;

use sv_netlist::{CheckKind, ClockSpec, Edge, ValueId, ValueKind};
use sv_semantic::{Loc, SampledKind};

use crate::{rejected, unsupported, Fail, Writer, MAX_CLOCK_CYCLE};

/// How a deterministic clock wave steps across model steps.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub(crate) enum WaveStepMode {
    /// Full half-cycle square-wave model: period is `2 * half_period` ticks,
    /// the primary input is constrained to the wave level, and rising/falling
    /// edges fire on distinct ticks.
    HalfCycle,
    /// Exact stride-`S` compressed single-edge model: each model step `k` maps to
    /// `HalfCycle` tick `t = r + k * S` (skipping only dead ticks where zero clocks
    /// fire). Active edge fires iff `k % period == offset` (or unconditionally when
    /// `period == 1`), and no primary-input level constraint is emitted.
    FullPeriod { period: u32, offset: u32 },
}

/// A clock that the model drives deterministically over model steps.
pub(crate) struct Wave {
    pub(crate) signal: ValueId,
    pub(crate) half_period: u32,
    pub(crate) phase: u32,
    pub(crate) mode: WaveStepMode,
    /// Btor2 nodes: the clock's level in this step (used in [`WaveStepMode::HalfCycle`]),
    /// and whether the step ends in its rising or its falling edge.
    pub(crate) level: u32,
    pub(crate) rise: u32,
    pub(crate) fall: u32,
}

/// One independent `FreeAsync` clock group whose active edges are driven by a free
/// 1-bit primary input `<prefix>_tick_<name>`.
pub(crate) struct AsyncClockGroup {
    /// Representative name (first active clock input in the group).
    pub(crate) name: String,
    /// Active top-level clock input [`ValueId`]s belonging to this synchronous group.
    pub(crate) signals: Vec<ValueId>,
    /// Emitted 1-bit Btor2 `input` node `<prefix>_tick_<name>`.
    pub(crate) tick: u32,
}

/// Validated clock lowering plan produced by [`Writer::check_clocks`].
#[derive(Default)]
pub(crate) struct ClockPlan {
    pub(crate) waves: Vec<Wave>,
    pub(crate) async_groups: Vec<AsyncClockGroup>,
    pub(crate) computed: Vec<usize>,
    pub(crate) reads_clocks: bool,
}

fn gcd_u64(mut a: u64, mut b: u64) -> u64 {
    while b != 0 {
        (a, b) = (b, a % b);
    }
    a
}

/// Computes the least common multiple of all declared deterministic clock periods,
/// rejecting periods whose repeat cycle exceeds [`MAX_CLOCK_CYCLE`].
pub(crate) fn waves_lcm(waves: &[Wave]) -> Result<u64, Fail> {
    let mut cycle: u64 = 1;
    for w in waves {
        let p = match w.mode {
            WaveStepMode::HalfCycle => 2 * u64::from(w.half_period),
            WaveStepMode::FullPeriod { period, .. } => u64::from(period),
        };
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
    /// Checks whether primary clock input `clk` is read as a data value (not merely as
    /// a clock sensitivity signal) anywhere in the netlist, returning `(loc, hier)` of the
    /// first data-read site when found.
    pub(crate) fn clock_data_read_site(&self, clk: ValueId) -> Option<(Loc, Option<String>)> {
        let nl = self.nl;
        for v in &nl.values {
            match &v.kind {
                ValueKind::Op { args, .. } if args.contains(&clk) => {
                    return Some((v.loc, self.resolve_hier_for_value(v.id)));
                }
                ValueKind::MemRead { addr, .. } if *addr == clk => {
                    return Some((v.loc, self.resolve_hier_for_value(v.id)));
                }
                ValueKind::Sampled(si) => {
                    let s = &nl.sampled[*si];
                    if s.expr == clk || s.gate == Some(clk) || s.clock.and_then(|c| c.iff) == Some(clk) {
                        return Some((s.loc, self.resolve_hier_for_value(v.id)));
                    }
                }
                ValueKind::ClockEdge(c) if c.iff == Some(clk) => {
                    return Some((v.loc, self.resolve_hier_for_value(v.id)));
                }
                _ => {}
            }
        }
        for o in &nl.outputs {
            if o.value == clk {
                return Some((o.loc, Some(format!("{}.{}", nl.top, o.name))));
            }
        }
        for st in &nl.states {
            if self.cut(&st.name) {
                continue;
            }
            if st.next == clk
                || st.latch_enable == Some(clk)
                || st.async_reset.is_some_and(|ar| ar.signal == clk || ar.value == clk)
                || st.clock.and_then(|c| c.iff) == Some(clk)
            {
                return Some((st.loc, Some(st.name.clone())));
            }
        }
        for m in &nl.memories {
            for wp in &m.writes {
                if wp.addr == clk || wp.data == clk || wp.enable == clk || wp.clock.and_then(|c| c.iff) == Some(clk) {
                    let loc = if wp.loc.line > 0 { wp.loc } else { m.loc };
                    return Some((loc, Some(m.name.clone())));
                }
            }
        }
        for c in &nl.checks {
            if c.enable == clk || c.expr == clk || c.clock.and_then(|k| k.iff) == Some(clk) {
                return Some((c.loc, c.label.clone()));
            }
        }
        for l in &nl.liveness {
            if l.signal == clk || l.clock.iff == Some(clk) {
                return Some((l.loc, l.label.clone()));
            }
        }
        if let Some(r) = self.opts.reset {
            if r.value == clk {
                return Some((nl.value(clk).loc, self.resolve_hier_for_value(clk)));
            }
        }
        None
    }

    /// Returns `true` when the netlist requires inter-edge steps (between active clock edges)
    /// to preserve sound semantics for level-sensitive latches or unclocked checks paired with
    /// clocked assumptions.
    pub(crate) fn needs_inter_edge_steps(&self) -> bool {
        let has_latch = self.nl.states.iter().any(|s| s.latch_enable.is_some());
        let has_unclocked_with_clocked_assume = self.nl.checks.iter().any(|c| c.clock.is_none())
            && self.nl.checks.iter().any(|c| c.clock.is_some() && matches!(c.kind, CheckKind::Assume));
        has_latch || has_unclocked_with_clocked_assume
    }

    /// Validates every clocked element in the netlist and determines the deterministic clock
    /// waves and `FreeAsync` clock groups to drive.
    pub(crate) fn check_clocks(&self) -> Result<ClockPlan, Fail> {
        let nl = self.nl;
        let mut async_group_of_name: HashMap<&str, usize> = HashMap::new();
        for (gidx, group) in self.opts.async_clock_groups.iter().enumerate() {
            for name in group {
                if let Some(prev_gidx) = async_group_of_name.insert(name.as_str(), gidx) {
                    if prev_gidx == gidx {
                        return rejected(format!(
                            "clock {name} appears more than once in the same async_clock_groups entry"
                        ));
                    }
                    return rejected(format!("clock {name} appears in more than one async_clock_groups entry"));
                }
            }
        }
        // Fail closed on any combinational/data read (including gated/computed clocks) of any
        // top-level input declared in `async_clock_groups`, even if that clock does not appear
        // directly in `uses` or also overlaps `options.clocks`.
        if !async_group_of_name.is_empty() {
            for p in &nl.inputs {
                if async_group_of_name.contains_key(p.name.as_str()) {
                    if let Some((rloc, rhier)) = self.clock_data_read_site(p.value) {
                        return self.unsupported_at(
                            rloc,
                            rhier.as_deref(),
                            format!(
                                "asynchronous clock {} is read combinationally as data, which is not supported in FreeAsync mode",
                                p.name
                            ),
                        );
                    }
                }
            }
        }

        let mut uses: Vec<(ClockSpec, String, Loc)> = Vec::new();
        // Registers on a clock that is not a top-level input, when deterministic clocks are declared.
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
        // Sampled-value functions and checks on a computed clock, when deterministic clocks are declared.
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
        let all: Vec<ClockSpec> = uses
            .iter()
            .map(|(c, _, _)| *c)
            .chain(computed.iter().map(|&i| nl.states[i].clock.expect("a computed clock")))
            .chain(others.iter().copied())
            .collect();
        let any_async = all.iter().any(|c| {
            matches!(
                nl.value(c.signal).kind,
                ValueKind::Input(i) if async_group_of_name.contains_key(nl.inputs[i].name.as_str())
            )
        });
        // Everything on one edge (not `AnyEdge`) of one non-computed deterministic clock: one step is that edge.
        let single_edge = all.is_empty()
            || (!any_async
                && computed.is_empty()
                && others.is_empty()
                && all.iter().all(|c| c.signal == all[0].signal && c.edge == all[0].edge && c.edge != Edge::AnyEdge));
        if single_edge {
            return Ok(ClockPlan::default());
        }

        // Validate every active `FreeAsync` clock first so combinational clock-level data reads
        // (including derived computed clocks), conflicting deterministic schedules inside one
        // async group, and unsupported dual-edge uses report clean diagnostics regardless of
        // item order.
        #[derive(Default)]
        struct GroupMembers {
            rep: Option<String>,
            members: Vec<(String, ValueId)>,
        }
        let mut group_signals: Vec<GroupMembers> =
            (0..self.opts.async_clock_groups.len()).map(|_| GroupMembers::default()).collect();
        let mut group_edge: Vec<Option<Edge>> = vec![None; self.opts.async_clock_groups.len()];
        for (c, n, uloc) in &uses {
            let ValueKind::Input(i) = nl.value(c.signal).kind else {
                continue;
            };
            let name = nl.inputs[i].name.as_str();
            let Some(&gidx) = async_group_of_name.get(name) else {
                continue;
            };
            if c.edge == Edge::AnyEdge {
                return self.unsupported_at(
                    *uloc,
                    Some(n.as_str()),
                    format!("asynchronous clock {name} does not support dual-edge (`edge`) clocking in FreeAsync mode"),
                );
            }
            if let Some(prev) = group_edge[gidx] {
                if prev != c.edge {
                    return self.unsupported_at(
                        *uloc,
                        Some(n.as_str()),
                        format!(
                            "asynchronous clock group containing {name} cannot mix posedge and negedge in FreeAsync mode"
                        ),
                    );
                }
            } else {
                group_edge[gidx] = Some(c.edge);
            }
            if let Some((rloc, rhier)) = self.clock_data_read_site(c.signal) {
                return self.unsupported_at(
                    rloc,
                    rhier.as_deref(),
                    format!(
                        "asynchronous clock {name} is read combinationally as data, which is not supported in FreeAsync mode"
                    ),
                );
            }
            let entry = &mut group_signals[gidx];
            if entry.rep.is_none() {
                entry.rep = Some(name.to_string());
            }
            if !entry.members.iter().any(|(_, v)| *v == c.signal) {
                entry.members.push((name.to_string(), c.signal));
            }
        }
        // Validate any overlapping `options.clocks` entries for active `async_clock_groups` clocks:
        // always reject `half_period == 0`, and reject multi-clock groups whose clocks declare
        // conflicting deterministic `(half_period, phase)` schedules instead of silently collapsing
        // them into 1:1 lockstep.
        for g in &group_signals {
            if g.members.is_empty() {
                continue;
            }
            let mut declared_specs: Vec<(&str, Option<(u32, u32)>)> = Vec::with_capacity(g.members.len());
            for (cname, _) in &g.members {
                let spec = match self.opts.clocks.iter().find(|k| &k.input == cname) {
                    Some(k) if k.half_period == 0 => {
                        return rejected(format!("clock {cname} is declared with a half period of 0"));
                    }
                    Some(k) => Some((k.half_period, k.phase)),
                    None => None,
                };
                declared_specs.push((cname.as_str(), spec));
            }
            if declared_specs.len() >= 2 {
                let mut first_spec: Option<(&str, (u32, u32))> = None;
                let mut has_undeclared = false;
                for &(cname, spec) in &declared_specs {
                    match spec {
                        Some(sp) => {
                            if let Some((first_name, first_sp)) = first_spec {
                                if sp != first_sp {
                                    return unsupported(format!(
                                        "clocks {first_name} and {cname} in the same async_clock_groups entry have different deterministic schedules in options.clocks"
                                    ));
                                }
                            } else {
                                first_spec = Some((cname, sp));
                            }
                        }
                        None => has_undeclared = true,
                    }
                }
                if let Some((first_name, first_sp)) = first_spec {
                    if has_undeclared && first_sp != (1, 0) {
                        return unsupported(format!(
                            "clock {first_name} in an async_clock_groups entry declares a non-default deterministic schedule in options.clocks while sibling group clocks are undeclared"
                        ));
                    }
                }
            }
        }
        let async_groups: Vec<AsyncClockGroup> = group_signals
            .into_iter()
            .filter_map(|g| {
                g.rep.map(|name| AsyncClockGroup {
                    name,
                    signals: g.members.into_iter().map(|(_, v)| v).collect(),
                    tick: 0,
                })
            })
            .collect();

        let reads_clocks = !computed.is_empty() || !others.is_empty();
        let mut waves: Vec<Wave> = Vec::new();
        if reads_clocks {
            // A computed clock is read in every model step, so the steps have to be those
            // of the declared deterministic clocks: all of those the design has are driven.
            for k in &self.opts.clocks {
                if async_group_of_name.contains_key(k.input.as_str()) {
                    continue;
                }
                if k.half_period == 0 {
                    return rejected(format!("clock {} is declared with a half period of 0", k.input));
                }
                if let Some(p) = nl.inputs.iter().find(|p| p.name == k.input) {
                    waves.push(Wave {
                        signal: p.value,
                        half_period: k.half_period,
                        phase: k.phase,
                        mode: WaveStepMode::HalfCycle,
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
        let one_clock = !reads_clocks && !any_async && uses.iter().all(|(c, _, _)| c.signal == c0.signal);
        for (c, n, uloc) in &uses {
            if async_groups.iter().any(|g| g.signals.contains(&c.signal)) || waves.iter().any(|w| w.signal == c.signal)
            {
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
                None if self.opts.clocks.is_empty() && !any_async => {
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
            waves.push(Wave {
                signal: c.signal,
                half_period,
                phase,
                mode: WaveStepMode::HalfCycle,
                level: 0,
                rise: 0,
                fall: 0,
            });
        }
        if let Some(s) = nl.sampled.iter().find(|s| s.clock.is_none() && s.kind != SampledKind::Sampled) {
            let hier = self.resolve_hier_for_value(s.out);
            return self.unsupported_at(
                s.loc,
                hier.as_deref(),
                "a sampled-value function with no clock in a design on both clock edges or several clocks",
            );
        }

        // Exact stride-`S` grid compression for deterministic clocks when each clock uses a
        // single edge polarity (no `AnyEdge`, no computed clocks, no data reads of any
        // deterministic clock signal, and no inter-edge latches or unclocked checks with clocked
        // assumptions). Active edges of clock `i` occur on `HalfCycle` ticks
        // `t = edge_offset_i + k * (2 * half_period_i)`. Skipping only dead ticks where zero
        // clocks fire yields bit-for-bit edge equivalence with `HalfCycle`.
        if !waves.is_empty() && computed.is_empty() && others.is_empty() && !self.needs_inter_edge_steps() {
            let mut per_wave_edge: Vec<Option<Edge>> = vec![None; waves.len()];
            let mut all_single_edge_per_clock = true;
            for (c, _, _) in &uses {
                let Some(widx) = waves.iter().position(|w| w.signal == c.signal) else {
                    continue;
                };
                if c.edge == Edge::AnyEdge {
                    all_single_edge_per_clock = false;
                    break;
                }
                match per_wave_edge[widx] {
                    None => per_wave_edge[widx] = Some(c.edge),
                    Some(prev) if prev != c.edge => {
                        all_single_edge_per_clock = false;
                        break;
                    }
                    Some(_) => {}
                }
            }
            let all_used = per_wave_edge.iter().all(Option::is_some);
            let no_det_data_reads = waves.iter().all(|w| self.clock_data_read_site(w.signal).is_none());
            if all_single_edge_per_clock && all_used && no_det_data_reads {
                let schedule: Vec<(u64, u64)> = waves
                    .iter()
                    .zip(per_wave_edge.iter())
                    .map(|(w, edge_opt)| {
                        let half = u64::from(w.half_period);
                        let full_period = 2 * half;
                        let edge_base = match edge_opt.expect("checked all_used") {
                            Edge::Posedge => half - 1,
                            Edge::Negedge => full_period - 1,
                            Edge::AnyEdge => unreachable!(),
                        };
                        let edge_offset = (u64::from(w.phase) + edge_base) % full_period;
                        (full_period, edge_offset)
                    })
                    .collect();
                let p_gcd = schedule.iter().fold(0u64, |acc, &(fp, _)| gcd_u64(acc, fp));
                let off0 = schedule[0].1;
                let diff_gcd = schedule.iter().fold(0u64, |acc, &(_, off)| gcd_u64(acc, off.abs_diff(off0)));
                let stride = gcd_u64(p_gcd, diff_gcd);
                if stride > 1 {
                    let rem = off0 % stride;
                    for (w, &(fp, off)) in waves.iter_mut().zip(schedule.iter()) {
                        let period = (fp / stride) as u32;
                        let offset = ((off - rem) / stride) as u32;
                        w.mode = WaveStepMode::FullPeriod { period, offset };
                    }
                    if async_groups.is_empty()
                        && waves.iter().all(|w| matches!(w.mode, WaveStepMode::FullPeriod { period: 1, .. }))
                    {
                        // Every deterministic clock fires together on every compressed step:
                        // zero phase counter, zero `ite` muxes, `steps_per_cycle == 1`.
                        return Ok(ClockPlan::default());
                    }
                }
            }
        }

        waves_lcm(&waves)?;
        Ok(ClockPlan { waves, async_groups, computed, reads_clocks })
    }

    /// Returns `true` for a clock computed in the design, in a model that reads such clocks.
    pub(crate) fn is_computed(&self, clock: Option<ClockSpec>) -> bool {
        self.reads_clocks
            && clock.is_some_and(|c| {
                !self.waves.iter().any(|w| w.signal == c.signal)
                    && !self.async_groups.iter().any(|g| g.signals.contains(&c.signal))
            })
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
    /// 2-state default or [`crate::Options::zero_init`]). History advances strictly on `edge`
    /// (matching [`Self::computed_register`]) so gated/computed clocks stay synchronized with
    /// their clocked registers across reset steps.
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
    /// state preserving the RTL state symbol name (or `<name>$arst` under
    /// [`crate::Options::transparent_async_reset`]) with a previous-step pipeline helper state
    /// (`<prefix>_clkdata_<n>`).
    pub(crate) fn computed_register(&mut self, sidx: usize) -> Result<u32, Fail> {
        let st = &self.nl.states[sidx];
        let (w, name, loc, async_reset) = (st.width, st.name.clone(), st.loc, st.async_reset);
        let clock = st.clock.expect("a register has a clock");
        if !self.latch_open.insert(sidx) {
            return self.rejected_at(
                loc,
                Some(&name),
                if self.opts.transparent_async_reset && async_reset.is_some() {
                    format!(
                        "register {name}: its clock or asynchronous reset is computed from its own value within a step"
                    )
                } else {
                    format!("register {name}: its clock is computed from its own value within a step")
                },
            );
        }
        let transparent_arst = self.opts.transparent_async_reset && async_reset.is_some();
        let n = self.computed_regs.len();
        let state_name = if transparent_arst { format!("{name}$arst") } else { name };
        let (before, before_sym) = self.state_named(w, &state_name);
        self.emit_state_init(sidx, before, before_sym);
        let data = self.state(w, &format!("{}_clkdata_{n}", self.opts.name_prefix));
        let edge = self.computed_edge(clock)?;
        let mut value = self.ite(edge, data, before);
        if transparent_arst {
            let r = async_reset.expect("checked Some");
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
            value = self.ite(on, val, value);
        }
        self.computed_regs.push((sidx, before, data, value));
        self.latch_open.remove(&sidx);
        Ok(value)
    }

    /// Emits free tick inputs (plus optional progress constraint) for `FreeAsync` clock groups
    /// and the shared modulo-LCM clock-phase counter (`<prefix>_clock_phase`) for deterministic
    /// clock waves.
    pub(crate) fn clock_waves(&mut self) {
        if !self.async_groups.is_empty() {
            if !self.waves.is_empty() {
                let name = format!("{}_tick_det", self.opts.name_prefix);
                let dt = self.input(1, &name);
                self.det_tick = Some(dt);
            }
            for i in 0..self.async_groups.len() {
                let name = format!("{}_tick_{}", self.opts.name_prefix, self.async_groups[i].name);
                let tick = self.input(1, &name);
                self.async_groups[i].tick = tick;
            }
            if self.opts.async_progress {
                if self.needs_inter_edge_steps() {
                    self.notes.push(
                        "async_progress constraint automatically disabled to preserve inter-edge semantics for latches or unclocked checks with clocked assumptions"
                            .into(),
                    );
                } else {
                    let mut any = self.det_tick.unwrap_or(self.async_groups[0].tick);
                    let start = usize::from(self.det_tick.is_none());
                    for i in start..self.async_groups.len() {
                        let t = self.async_groups[i].tick;
                        any = self.bin("or", any, t);
                    }
                    let cname = format!("{}_async_progress", self.opts.name_prefix);
                    self.constraint(any, Some(&cname));
                }
            }
            self.notes.push(format!(
                "the design has {} asynchronous clock domain(s) driven by free tick inputs",
                self.async_groups.len()
            ));
        }
        if self.waves.is_empty() {
            return;
        }
        let cycle = waves_lcm(&self.waves).expect("check_clocks already verified wave LCM");
        if cycle == 1 {
            // All deterministic clocks fire together on every deterministic tick
            // (e.g. mixed aligned deterministic + FreeAsync).
            return;
        }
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
        let stepped = self.ite(at_last, zero, up);
        let next = match self.det_tick {
            Some(dt) => self.ite(dt, stepped, tick),
            None => stepped,
        };
        self.pending.push((srt, tick, next));
        for i in 0..self.waves.len() {
            match self.waves[i].mode {
                WaveStepMode::HalfCycle => {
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
                WaveStepMode::FullPeriod { period: 1, .. } => {
                    // Fires unconditionally on every deterministic tick (`fire` returns `det_tick`).
                    (self.waves[i].level, self.waves[i].rise, self.waves[i].fall) = (0, 0, 0);
                }
                WaveStepMode::FullPeriod { period, offset } => {
                    let period_u64 = u64::from(period);
                    let at = if period_u64 == cycle {
                        tick
                    } else {
                        let p = self.num(tw, period_u64);
                        self.bin("urem", tick, p)
                    };
                    let off_node = self.num(tw, u64::from(offset));
                    let fire = self.cmp("eq", at, off_node);
                    (self.waves[i].level, self.waves[i].rise, self.waves[i].fall) = (0, fire, fire);
                }
            }
        }
        let all_full_period = self.waves.iter().all(|w| matches!(w.mode, WaveStepMode::FullPeriod { .. }));
        if !self.computed.is_empty() {
            self.notes.push(format!(
                "{} register(s) are on clocks computed in the design: such a clock is read once in every model step",
                self.computed.len()
            ));
        }
        if all_full_period {
            let fastest = self
                .waves
                .iter()
                .map(|w| match w.mode {
                    WaveStepMode::FullPeriod { period, .. } => period,
                    WaveStepMode::HalfCycle => 2 * w.half_period,
                })
                .min()
                .unwrap_or(1);
            self.notes.push(format!(
                "the design has {} clocks: full-period stepping with {} model step(s) per fastest clock cycle",
                self.waves.len(),
                fastest
            ));
        } else {
            let fastest = self.waves.iter().map(|w| w.half_period).min().unwrap_or(1);
            self.notes.push(if self.waves.len() == 1 {
                "the design uses both edges of its clock: one model step is half a clock cycle, the clock starts low"
                    .into()
            } else {
                format!(
                    "the design has {} clocks: one model step is 1/{} of the fastest clock's cycle",
                    self.waves.len(),
                    2 * fastest
                )
            });
        }
    }

    /// Returns the Btor2 node that is true in model steps ending in `clock`'s active edge
    /// (including `FreeAsync`, `FullPeriod`, `HalfCycle`, `AnyEdge`, and optional `iff` gating),
    /// or `None` when every step is an active ungated edge.
    pub(crate) fn fire(&mut self, clock: Option<ClockSpec>) -> Result<Option<u32>, Fail> {
        let Some(c) = clock else { return Ok(None) };
        let base = if let Some(g) = self.async_groups.iter().find(|g| g.signals.contains(&c.signal)) {
            Some(g.tick)
        } else if let Some(w) = self.waves.iter().find(|w| w.signal == c.signal) {
            let wave_fire = match w.mode {
                WaveStepMode::FullPeriod { period: 1, .. } => None,
                WaveStepMode::FullPeriod { .. } => Some(w.rise),
                WaveStepMode::HalfCycle => {
                    let (rise, fall) = (w.rise, w.fall);
                    Some(match c.edge {
                        Edge::Posedge => rise,
                        Edge::Negedge => fall,
                        Edge::AnyEdge => self.bin("or", rise, fall),
                    })
                }
            };
            match (self.det_tick, wave_fire) {
                (Some(dt), Some(wf)) => Some(self.bin("and", dt, wf)),
                (Some(dt), None) => Some(dt),
                (None, wf) => wf,
            }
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
