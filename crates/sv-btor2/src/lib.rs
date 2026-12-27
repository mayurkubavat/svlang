//! A svlang [`Netlist`] written as a [Btor2](https://github.com/Boolector/btor2tools)
//! word-level transition system for formal model checking.
//!
//! # Architecture & Dataflow
//!
//! ```text
//! sv_netlist::Netlist
//!        │  (optional) inject_cdc_rdc_metastability
//!        ▼
//! clocks::check_clocks  ──► clock waves & computed-clock partition
//!        │
//!        ▼
//! emit::run
//!   ├── pre-emit register init constants
//!   ├── clocks::clock_waves (phase counter + wave constraints)
//!   ├── emit::value + latches::latch + clocks::computed_register
//!   ├── registers, memories (canonical index widths), checks, liveness
//!   └── pending `next` transitions + optional trace `output` section
//!        │
//!        ▼
//! Model { btor2, notes, steps_per_cycle, x_sources, anyconst_states, abstraction_inputs }
//! ```
//!
//! # Modelling Contract
//!
//! - **Single-clock designs:** one model step equals one active clock edge.
//! - **Dual-edge / multi-clock designs:** with [`Options::both_edges`] or
//!   [`Options::clocks`], primary clock inputs are constrained to square waves
//!   driven by a shared phase counter; computed clocks (gated/divided) are
//!   sampled every model step via edge-detection states.
//! - **Latches:** transparent within a step over a held state preserving the
//!   RTL latch symbol name, with asynchronous reset taking priority over latch
//!   enable/hold; combinational loops through an open latch are rejected with
//!   [`Fail::Rejected`].
//! - **Four-state values:** X/Z constant bits and undriven slices become free
//!   inputs (tracked in [`Model::x_sources`]) unless [`Options::x_is_zero`] is
//!   set. Explicit 4-state `===`/`!==` is governed by [`Options::case_eq_mode`]
//!   (default [`CaseEqMode::Reject`]); `$isunknown` is governed by
//!   [`Options::isunknown_mode`] (default [`IsUnknownMode::Reject`], unless lowered first
//!   via `sv_netlist::lower_dual_rail`).
//! - **Properties:** immediate checks and compiled concurrent checks emit `bad`
//!   / `constraint` / `justice` / `fair` lines. Uncompiled concurrent assumptions
//!   are rejected with [`Fail::Unsupported`] so the model is never weakened.
//!
//! ```
//! use sv_netlist::{lower_trees, LowerConfig};
//!
//! let tree = sv_syntax::parse_source(
//!     "module cnt (input logic clk, rst, output logic [3:0] q);\n\
//!        always_ff @(posedge clk) if (rst) q <= 4'd0; else if (q != 4'd9) q <= q + 4'd1;\n\
//!        always @(posedge clk) in_range: assert (rst || q <= 4'd9);\n\
//!      endmodule\n",
//!     "cnt.sv",
//!     Default::default(),
//! );
//! let netlist = lower_trees(&[tree], &[], &[], &LowerConfig::default()).unwrap_netlist();
//! let model = sv_btor2::write(&netlist, &sv_btor2::Options::default()).unwrap();
//! assert!(model.btor2.lines().any(|l| l.ends_with(" cnt.in_range")));
//! ```

#![warn(missing_docs)]

mod clocks;
mod emit;
mod latches;

use std::collections::{HashMap, HashSet, VecDeque};

pub use sv_netlist::IsUnknownMode;
use sv_netlist::{FreeKind, Netlist, ValueId, ValueKind};
use sv_semantic::{BitState, CVal, Loc};

use clocks::{AsyncClockGroup, Wave, WaveStepMode};

/// Why a netlist could not be written.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum Fail {
    /// Not handled yet.
    Unsupported(String),
    /// Would need a guess about semantics: the design is rejected.
    Rejected(String),
}

/// One emitted Btor2 node representing an X source in [`XSourceManifest`].
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Btor2XSource {
    /// Emitted Btor2 node ID (`1`-based).
    pub node: u32,
    /// Exact emitted Btor2 symbol name.
    pub symbol: String,
    /// Bit width of the Btor2 node.
    pub width: u32,
}

/// Structured manifest of X sources emitted into [`Model::btor2`], letting downstream tools
/// identify uninitialized states, free constant-X inputs, and plain undriven inputs without
/// fragile name-pattern matching.
#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct XSourceManifest {
    /// Uninitialized Btor2 `state` nodes (registers and latches with no known `init`).
    pub uninit_states: Vec<Btor2XSource>,
    /// Free Btor2 `input` nodes synthesized for `x`/`z` bits in constants (`<prefix>_x_<n>`).
    pub x_const_inputs: Vec<Btor2XSource>,
    /// Free Btor2 `input` nodes synthesized for plain undriven slices (`<sig>_undriven`).
    pub undriven_inputs: Vec<Btor2XSource>,
}

impl XSourceManifest {
    /// Returns `true` when the emitted Btor2 model has no uninitialized states, X-constant inputs,
    /// or plain undriven inputs.
    pub fn is_empty(&self) -> bool {
        self.uninit_states.is_empty() && self.x_const_inputs.is_empty() && self.undriven_inputs.is_empty()
    }
}

/// One emitted Btor2 node representing a formal abstraction cutpoint or black-box input.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Btor2AbstractionInput {
    /// Emitted Btor2 node ID (`1`-based).
    pub node: u32,
    /// Exact emitted Btor2 symbol name.
    pub symbol: String,
    /// Bit width of the Btor2 input node.
    pub width: u32,
}

/// The written model, and notes for the log.
#[derive(Debug, Clone)]
pub struct Model {
    /// The Btor2 text.
    pub btor2: String,
    /// What was left out or is worth telling the user (unchecked concurrent assertions, no assertions at all).
    pub notes: Vec<String>,
    /// Model steps in one cycle of the fastest clock the design uses:
    /// - `1` for a single-edge single-clock design, a pure `FreeAsync` design, or a
    ///   single-edge multi-clock design whose exact active-edge grid compresses to period `1`
    ///   for the fastest clock (when no clock is read as data).
    /// - `min(2 * half_period) / stride` for a single-edge multi-clock design whose active
    ///   edges align on a uniform stride `stride > 1` (skipping only dead half-cycle ticks
    ///   where zero clocks fire, when no clock is read as data).
    /// - Twice the fastest clock's [`Clock::half_period`] (`2` with [`Options::both_edges`] alone)
    ///   when half-cycle square-wave stepping is required (dual-edge, non-coincident unit-stride
    ///   edge offsets, computed clocks, or combinational reads of a clock level).
    ///
    /// A depth an engine reports is in model steps.
    pub steps_per_cycle: u32,
    /// Structured manifest of uninitialized states, X-constant inputs, and undriven inputs emitted in [`Self::btor2`].
    pub x_sources: XSourceManifest,
    /// Deterministic symbolic constant `state` nodes (`(* anyconst *)`, `next(s) == s`, no `init`)
    /// emitted in [`Self::btor2`], kept separate from genuine uninitialized 4-state RTL flops/latches.
    pub anyconst_states: Vec<Btor2XSource>,
    /// Free Btor2 `input` nodes corresponding to formal cutpoints, black-box outputs, and memory
    /// abstractions emitted in [`Self::btor2`].
    pub abstraction_inputs: Vec<Btor2AbstractionInput>,
}

impl Model {
    /// Returns the structured [`XSourceManifest`] for this Btor2 model.
    pub fn x_source_manifest(&self) -> &XSourceManifest {
        &self.x_sources
    }
}

/// Policy for lowering 4-state case equality (`===` / `!==`, [`sv_netlist::NetOp::CaseEq`] /
/// [`sv_netlist::NetOp::CaseNeq`]) into two-state Btor2.
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq, Hash)]
pub enum CaseEqMode {
    /// Reject any `===` / `!==` where either operand is 4-state (`four_state == true`),
    /// requiring `sv_netlist::lower_dual_rail` first (default, fail-closed library contract).
    #[default]
    Reject,
    /// Lower 4-state `===` / `!==` to 2-state `eq` / `neq` when neither operand statically
    /// contains `X` or `Z` constant bits (e.g. `disable iff (rst !== 1'b0)`, `a === b`).
    /// Comparisons against `X`/`Z` literals (e.g. `a === 4'bxxxx`, `a !== 1'bx`) still fail closed.
    TwoStateKnown,
    /// Lower known-operand and conditional-`'x` 4-state `===` / `!==` to 2-state `eq` / `neq`,
    /// and short-circuit comparisons where exactly one operand structurally guarantees a static
    /// `X`/`Z` constant bit to constant `0` (`===`) or `1` (`!==`) without emitting free
    /// `<prefix>_x_*` inputs. Comparisons where both operands structurally contain static `X`/`Z`
    /// bits still fail closed.
    TwoStateAll,
}

/// Initial value policy for registers and latches without a known initial value
/// (corresponding to formal `-non_resettable_regs 0|1|x`).
#[derive(Debug, Clone, Copy, Default, PartialEq, Eq, Hash)]
pub enum NonResettableInit {
    /// Leave uninitialized registers and unknown initializer bits unconstrained (`Init::Free`).
    #[default]
    Free,
    /// Initialize uninitialized registers and unknown initializer bits to `0`.
    Zero,
    /// Initialize uninitialized registers and unknown initializer bits to `1`.
    One,
}

/// How to write the model.
#[derive(Debug, Clone, PartialEq, Eq)]
#[non_exhaustive]
pub struct Options {
    /// After the model, write [`Options::trace_marker`] on a line of its own and then one
    /// `output` line per named combinational net, so a tool can show those nets in a
    /// counterexample. A tool that hands the model to an engine that rejects `output`
    /// lines cuts the text at the marker. Off by default.
    pub trace_outputs: bool,
    /// The comment line that starts the trace section (`"; trace-outputs"` by default).
    pub trace_marker: String,
    /// Prefix of the names this crate invents: `<prefix>_x_<n>` for the free input behind an
    /// X or Z constant bit and `<prefix>_past_<n>` for a history register (`"svlang"` by default).
    pub name_prefix: String,
    /// Write each cover as a `bad` line that is reached when the cover is hit, named like an
    /// assertion. Btor2 has no cover line, so a tool that sets this tells covers from
    /// assertions by name (see [`Netlist::checks`]). Off by default: covers are left out and
    /// [`Model::notes`] says how many.
    pub covers: bool,
    /// Accept a design that uses both edges of its one clock, with two model steps per clock
    /// cycle (see the crate documentation). Off by default: such a design is rejected. A
    /// design that uses one edge is written the same either way.
    pub both_edges: bool,
    /// The clocks of a design with more than one, each a top-level input with a waveform in
    /// model steps (see [`Clock`] and the crate documentation). Empty by default: a design
    /// with two clocks is rejected. A design whose registers, memory writes, histories and
    /// clocked checks all use one edge of one clock is written with one step per edge of
    /// that clock whatever is declared here.
    pub clocks: Vec<Clock>,
    /// Independent asynchronous clock groups modelled in `FreeAsync` CDC mode.
    ///
    /// Each inner `Vec<String>` lists top-level clock input names belonging to one
    /// synchronous group whose active edges are driven by a single free 1-bit primary input
    /// (`<prefix>_tick_<name>`). Distinct groups receive independent free tick inputs so a
    /// model checker explores arbitrary CDC interleavings at 1 step per edge. Empty by default.
    pub async_clock_groups: Vec<Vec<String>>,
    /// When `true` (default) and [`Self::async_clock_groups`] is active, emits a progress
    /// constraint (`tick_0 | tick_1 | ...`, including `<prefix>_tick_det` in mixed deterministic
    /// + `FreeAsync` mode) so at least one clock domain ticks on every model step.
    ///
    /// **Inter-edge soundness caveat:** if the design contains level-sensitive latches
    /// (`always_latch`) or combines unclocked checks with clocked assumptions, forcing a clock
    /// tick on every step would hide inter-edge behavior; in those designs `async_progress` is
    /// automatically disabled and a note is recorded in [`Model::notes`].
    pub async_progress: bool,
    /// A reset condition the model holds true for its first steps and false ever after
    /// ([`Reset`]). `None` by default: the design's reset is an input like any other.
    pub reset: Option<Reset>,
    /// Give every register and latch without a known initial value the value 0 in the first
    /// step. Two designs compared this way start from the same state even when they have no
    /// reset. Off by default (such a register starts free); `SVLANG_BTOR2_ZERO_INIT=1` turns it on.
    pub zero_init: bool,
    /// Initial value policy for registers and latches without a known initial value
    /// (`Free`, `Zero`, or `One`). Defaults to [`NonResettableInit::Free`]; when set to `Zero`
    /// or `One` it overrides [`Self::zero_init`].
    pub non_resettable_init: NonResettableInit,
    /// Lower X and Z bits of constants (`'x`, out-of-range array reads) as 0 instead of fresh
    /// free `<prefix>_x_<n>` inputs, matching synthesis refinement and zero-X lowering.
    /// Off by default; `SVLANG_BTOR2_X_IS_ZERO=1` turns it on.
    pub x_is_zero: bool,
    /// When `true`, automatically runs [`Netlist::inject_cdc_rdc_metastability`] on CDC and RDC
    /// crossings before emitting Btor2 so multi-clock crossing boundaries include symbolic
    /// non-deterministic metastability muxes. Off by default.
    pub metastability_injection: bool,
    /// Policy for lowering 4-state `===` / `!==` ([`sv_netlist::NetOp::CaseEq`] /
    /// [`sv_netlist::NetOp::CaseNeq`]). Defaults to [`CaseEqMode::Reject`].
    pub case_eq_mode: CaseEqMode,
    /// Policy for lowering 4-state `$isunknown(...)` ([`sv_netlist::NetOp::IsUnknown`]) in
    /// two-state Btor2. Defaults to [`IsUnknownMode::Reject`]; when left at `Reject` and
    /// legacy [`Self::isunknown_is_false`] is `true`, [`Self::effective_isunknown_mode`]
    /// returns [`IsUnknownMode::AlwaysFalse`].
    pub isunknown_mode: IsUnknownMode,
    /// Legacy alias for [`IsUnknownMode::AlwaysFalse`]: when `true` and
    /// [`Self::isunknown_mode`] is [`IsUnknownMode::Reject`], lowers every `$isunknown(...)`
    /// node to constant `1'b0`. Off by default.
    pub isunknown_is_false: bool,
    /// When `true`, registers with asynchronous reset (`always_ff @(posedge clk or posedge/negedge arst)`)
    /// apply their asynchronous reset transparently within the same model step (`out = ite(on, reset_val, state)`),
    /// matching physical asynchronous reset assertion without a 1-step delay. Backing state nodes
    /// are named `<name>$arst` and transparent outputs carry `<name>` in `trace_outputs`.
    /// Defaults to `false` for backward compatibility.
    pub transparent_async_reset: bool,
}

/// A reset that the model applies: `value` is true in each of the first `steps` model steps
/// and false in every step after them (two `constraint` lines over a step counter state,
/// `<prefix>_step`). A tool that proves properties "after reset" declares its reset this way,
/// and leaves the attempts of the reset steps out of its properties
/// (`PropertyOptions::skip_cycles` in `sv-netlist`).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct Reset {
    /// The condition "in reset", a value of the netlist (any bit set counts as true).
    pub value: ValueId,
    /// How many model steps it holds for, from the first.
    pub steps: u32,
}

/// A clock that the model drives: a top-level input held to a square wave.
///
/// One model step is one tick. The clock is low for `half_period` ticks, then high for
/// `half_period` ticks, and so on, with the whole wave moved `phase` ticks later (it runs as
/// if it had always been running, so with a phase the first ticks are the end of a period).
/// A clock with `half_period` 1 and `phase` 0 is low in the first step and toggles on every
/// step; one with `half_period` 2 is low for two steps, then high for two.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Clock {
    /// The input's name, as in [`Netlist::inputs`] (`"clk"`).
    pub input: String,
    /// Ticks the clock stays at one level (at least 1).
    pub half_period: u32,
    /// Ticks the wave is moved later.
    pub phase: u32,
}

impl Default for Options {
    fn default() -> Self {
        Self {
            trace_outputs: false,
            trace_marker: "; trace-outputs".into(),
            name_prefix: "svlang".into(),
            covers: false,
            both_edges: false,
            clocks: Vec::new(),
            async_clock_groups: Vec::new(),
            async_progress: true,
            reset: None,
            zero_init: std::env::var("SVLANG_BTOR2_ZERO_INIT").is_ok_and(|v| v == "1"),
            non_resettable_init: NonResettableInit::Free,
            x_is_zero: std::env::var("SVLANG_BTOR2_X_IS_ZERO").is_ok_and(|v| v == "1"),
            metastability_injection: false,
            case_eq_mode: CaseEqMode::Reject,
            isunknown_mode: IsUnknownMode::Reject,
            isunknown_is_false: false,
            transparent_async_reset: false,
        }
    }
}

impl Options {
    /// Effective initial value policy for non-resettable / uninitialized registers,
    /// combining [`Self::non_resettable_init`] with legacy [`Self::zero_init`].
    #[must_use]
    pub const fn effective_non_resettable_init(&self) -> NonResettableInit {
        match self.non_resettable_init {
            NonResettableInit::Free if self.zero_init => NonResettableInit::Zero,
            other => other,
        }
    }

    /// Effective `$isunknown` lowering policy, combining [`Self::isunknown_mode`] with
    /// legacy [`Self::isunknown_is_false`].
    #[must_use]
    pub const fn effective_isunknown_mode(&self) -> IsUnknownMode {
        match self.isunknown_mode {
            IsUnknownMode::Reject if self.isunknown_is_false => IsUnknownMode::AlwaysFalse,
            other => other,
        }
    }
}

/// Source `(file, line, column)` attached to a [`Fail`].
pub(crate) type FailLoc<'a> = (&'a str, u32, u32);

/// Splits an optional leading `<file>:<line>:<col>: ` and `[<hier>] ` prefix from a
/// [`Fail`] payload string, returning `(loc, hier_path, bare_message)`.
pub(crate) fn parse_fail_context(raw: &str) -> (Option<FailLoc<'_>>, Option<&str>, &str) {
    let mut rest = raw;
    let mut loc = None;
    if let Some((prefix, after)) = rest.split_once(": ") {
        if let Some((before_col, col_str)) = prefix.rsplit_once(':') {
            if let Some((file, line_str)) = before_col.rsplit_once(':') {
                if !file.is_empty()
                    && !line_str.is_empty()
                    && !col_str.is_empty()
                    && line_str.bytes().all(|b| b.is_ascii_digit())
                    && col_str.bytes().all(|b| b.is_ascii_digit())
                {
                    if let (Ok(line), Ok(col)) = (line_str.parse::<u32>(), col_str.parse::<u32>()) {
                        if line > 0 {
                            loc = Some((file, line, col));
                            rest = after;
                        }
                    }
                }
            }
        }
    }
    let mut hier = None;
    if rest.starts_with('[') {
        let mut depth = 0usize;
        let mut close_idx = None;
        for (idx, ch) in rest.char_indices() {
            match ch {
                '[' => depth += 1,
                ']' => {
                    depth -= 1;
                    if depth == 0 {
                        close_idx = Some(idx);
                        break;
                    }
                }
                _ => {}
            }
        }
        if let Some(end) = close_idx {
            if rest[end + 1..].starts_with(' ') {
                let candidate = &rest[1..end];
                if !candidate.is_empty() {
                    hier = Some(candidate);
                    rest = &rest[end + 2..];
                }
            }
        }
    }
    (loc, hier, rest)
}

/// Formats optional source location and hierarchical context onto a [`Fail`] payload.
pub(crate) fn format_fail_context(loc: Option<(&str, u32, u32)>, hier: Option<&str>, msg: &str) -> String {
    let mut out = String::new();
    if let Some((file, line, col)) = loc {
        use std::fmt::Write as _;
        let _ = write!(out, "{file}:{line}:{col}: ");
    }
    if let Some(h) = hier.filter(|h| !h.is_empty()) {
        use std::fmt::Write as _;
        let _ = write!(out, "[{h}] ");
    }
    out.push_str(msg);
    out
}

impl Fail {
    fn raw_text(&self) -> &str {
        match self {
            Fail::Unsupported(e) | Fail::Rejected(e) => e.as_str(),
        }
    }

    /// Source `(file, line, column)` attached to this failure, if available.
    pub fn loc(&self) -> Option<(&str, u32, u32)> {
        parse_fail_context(self.raw_text()).0
    }

    /// Hierarchical instance or signal path attached to this failure, if available.
    pub fn hier_path(&self) -> Option<&str> {
        parse_fail_context(self.raw_text()).1
    }

    /// The underlying failure message without leading source location or hierarchy prefix.
    pub fn message(&self) -> &str {
        parse_fail_context(self.raw_text()).2
    }
}

impl std::fmt::Display for Fail {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        let (tag, raw) = match self {
            Fail::Unsupported(e) => ("not supported yet", e.as_str()),
            Fail::Rejected(e) => ("not modelled", e.as_str()),
        };
        let (loc, hier, msg) = parse_fail_context(raw);
        if let Some((file, line, col)) = loc {
            write!(f, "{file}:{line}:{col}: ")?;
        }
        if let Some(h) = hier {
            write!(f, "[{h}] ")?;
        }
        write!(f, "{tag}: {msg}")
    }
}

impl std::error::Error for Fail {}

/// Writes `nl` as Btor2.
///
/// # Errors
///
/// [`Fail`] when the netlist uses something the model cannot express exactly, such as
/// two clocks without declared waveforms, an uncompiled concurrent assumption, or an
/// unlowered 4-state operator.
pub fn write(nl: &Netlist, options: &Options) -> Result<Model, Fail> {
    let owned_nl;
    let effective_nl = if options.metastability_injection {
        let mut cloned = nl.clone();
        let _ = cloned.inject_cdc_rdc_metastability(&sv_netlist::MetastabilityConfig::default());
        owned_nl = cloned;
        &owned_nl
    } else {
        nl
    };
    let mut w = Writer::new(effective_nl, options);
    if options.metastability_injection {
        let count = effective_nl.undriven.iter().filter(|u| u.signal.contains("._meta_sel_")).count();
        if count > 0 {
            w.notes.push(format!("injected {count} symbolic CDC/RDC metastability mux(es)"));
        }
    }
    let plan = w.check_clocks()?;
    w.waves = plan.waves;
    w.async_groups = plan.async_groups;
    w.reads_clocks = plan.reads_clocks;
    w.computed = plan.computed.into_iter().collect();
    w.run(options.trace_outputs)?;
    let steps_per_cycle = w
        .waves
        .iter()
        .map(|c| match c.mode {
            WaveStepMode::HalfCycle => 2 * c.half_period,
            WaveStepMode::FullPeriod { period, .. } => period,
        })
        .min()
        .unwrap_or(1);
    Ok(Model {
        btor2: w.text,
        notes: w.notes,
        steps_per_cycle,
        x_sources: w.x_sources,
        anyconst_states: w.anyconst_states,
        abstraction_inputs: w.abstraction_inputs,
    })
}

/// Longest run of model steps after which the declared clocks' waves may repeat.
pub const MAX_CLOCK_CYCLE: u64 = 1 << 16;

/// History on a computed clock: `(value, gate, edge, depth, zero_init)`.
pub(crate) type HistoryKey = (u32, Option<u32>, u32, u32, bool);

/// Stateful emitter that translates a [`Netlist`] into Btor2 text.
pub(crate) struct Writer<'n> {
    pub(crate) nl: &'n Netlist,
    pub(crate) opts: &'n Options,
    pub(crate) text: String,
    pub(crate) next: u32,
    pub(crate) sorts: HashMap<u32, u32>,
    pub(crate) array_sorts: HashMap<(u32, u32), u32>,
    pub(crate) consts: HashMap<(u32, String), u32>,
    /// Btor2 node of each netlist value.
    pub(crate) node: Vec<Option<u32>>,
    pub(crate) width: HashMap<u32, u32>,
    /// History registers: `(value node, gate node, depth, zero_init)` -> state.
    pub(crate) history: HashMap<(u32, Option<u32>, u32, bool), u32>,
    /// `next` lines to write last (sort, state, value).
    pub(crate) pending: Vec<(u32, u32, u32)>,
    /// Btor2 array state of each non-blasted memory: `(state_node, array_sort, index_width)`.
    pub(crate) mems: HashMap<u32, (u32, u32, u32)>,
    pub(crate) notes: Vec<String>,
    /// The clocks the model drives deterministically. Empty for a single-edge single-clock
    /// design, an aligned single-step multi-clock design, or a pure `FreeAsync` design.
    pub(crate) waves: Vec<Wave>,
    /// Independent `FreeAsync` asynchronous clock groups, each driven by a free 1-bit tick input.
    pub(crate) async_groups: Vec<AsyncClockGroup>,
    /// Free 1-bit `<prefix>_tick_det` input gating the deterministic clock group whenever both
    /// deterministic `waves` and `async_groups` are active simultaneously (so deterministic
    /// stepping never caps `FreeAsync` clock frequencies).
    pub(crate) det_tick: Option<u32>,
    /// The design has registers, sampled-value functions or checks on a clock computed in
    /// it: such a clock is read in every model step.
    pub(crate) reads_clocks: bool,
    /// Previous-step state for a node, keyed by `(node_id, zero_init)`.
    pub(crate) before: HashMap<(u32, bool), u32>,
    /// History on a computed clock: `(value, gate, edge, depth, zero_init)` -> `(state, shown)`.
    pub(crate) history_computed: HashMap<HistoryKey, (u32, u32)>,
    /// Registers on a clock computed in the design (indices into the netlist's states).
    pub(crate) computed: HashSet<usize>,
    /// Each such register written: `(state_idx, before_state, data_state, value_node)`.
    pub(crate) computed_regs: Vec<(usize, u32, u32, u32)>,
    /// Registers lowered with transparent same-step async reset: `(state_idx, raw_state, on_node, val_node)`.
    pub(crate) transparent_arst_regs: Vec<(usize, u32, u32, u32)>,
    /// Previous-step state for a computed clock, keyed by `(clock_node, rising)`.
    pub(crate) clock_before: HashMap<(u32, bool), u32>,
    /// Latches or computed-clock registers currently open (for combinational-loop detection).
    pub(crate) latch_open: HashSet<usize>,
    /// Lazily allocated 1-bit `<prefix>_init_step` state (`init 1`, `next 0`) for cycle-0 constraints.
    pub(crate) init_step: Option<u32>,
    /// Lazily allocated 1-bit `ult(<prefix>_step, r.steps)` node shared by the reset constraint
    /// and sampled-value history capture when [`Options::reset`] has `steps > 0`.
    pub(crate) reset_early: Option<u32>,
    /// Cached `or(fire, reset_early)` nodes keyed by clock-firing Btor2 node ID.
    pub(crate) fire_or_early: HashMap<u32, u32>,
    /// Per-[`ValueId`] mask (`true` iff reachable from SVA checks/liveness/monitor states and
    /// NOT feeding any RTL datapath, output, RTL state, memory write, or reset condition).
    pub(crate) sva_only_isunknown: Vec<bool>,
    /// Count of SVA-only `$isunknown()` nodes lowered to `1'b0` under [`IsUnknownMode::SvaTwoStateKnown`].
    pub(crate) sva_isunknown_lowered: usize,
    pub(crate) names: HashMap<String, u32>,
    /// Free inputs made for X and Z constant bits so far.
    pub(crate) unknowns: u32,
    /// Emitted symbol name per Btor2 node ID (for states and inputs).
    pub(crate) node_symbols: HashMap<u32, String>,
    /// Structured manifest of emitted X sources.
    pub(crate) x_sources: XSourceManifest,
    /// Deterministic `(* anyconst *)` symbolic constant states.
    pub(crate) anyconst_states: Vec<Btor2XSource>,
    /// Emitted formal abstraction cutpoint / black-box inputs.
    pub(crate) abstraction_inputs: Vec<Btor2AbstractionInput>,
}

pub(crate) fn unsupported<T>(s: impl Into<String>) -> Result<T, Fail> {
    Err(Fail::Unsupported(s.into()))
}

pub(crate) fn rejected<T>(s: impl Into<String>) -> Result<T, Fail> {
    Err(Fail::Rejected(s.into()))
}

/// Returns the hierarchical label of check `c`, if present.
pub(crate) fn check_label(c: &sv_netlist::Check) -> Option<&str> {
    c.label.as_deref()
}

/// Sanitizes `s` into a whitespace-free Btor2 symbol.
pub(crate) fn symbol(s: &str) -> String {
    s.chars().map(|c| if c.is_whitespace() { '_' } else { c }).collect()
}

/// Formats `c` as an MSB-first binary string of length `w`, mapping X and Z bits to `0`.
pub(crate) fn bits(c: &CVal, w: u32) -> String {
    (0..w)
        .rev()
        .map(|i| match c.bit_state(i) {
            BitState::One => '1',
            _ => '0',
        })
        .collect()
}

/// Formats `c` as an MSB-first binary string of length `w`, mapping X and Z bits to `1`.
pub(crate) fn bits_x_as_one(c: &CVal, w: u32) -> String {
    (0..w)
        .rev()
        .map(|i| match c.bit_state(i) {
            BitState::Zero => '0',
            _ => '1',
        })
        .collect()
}

impl<'n> Writer<'n> {
    /// Resolves `loc` against [`Netlist::files`], honoring macro expansion locations
    /// identically to `NetBuilder::file_of`.
    pub(crate) fn resolve_loc(&self, loc: Loc) -> Option<(&str, u32, u32)> {
        let (file_idx, line, col) = match loc.expansion {
            Some((ef, eline)) if eline > 0 => (ef, eline, 0),
            Some((ef, _)) => (ef, loc.line, loc.column),
            None => (loc.file, loc.line, loc.column),
        };
        if line == 0 {
            return None;
        }
        let file = self.nl.files.get(file_idx as usize).map(String::as_str).unwrap_or("");
        if file.is_empty() {
            return None;
        }
        Some((file, line, col))
    }

    /// Resolves the nearest hierarchical signal, state, memory, check, liveness, or output
    /// name consuming `start`. Invoked lazily on error paths only (zero happy-path overhead).
    pub(crate) fn resolve_hier_for_value(&self, start: ValueId) -> Option<String> {
        let nl = self.nl;
        let v = nl.value(start);
        if let Some(n) = &v.name {
            if !n.is_empty() {
                return Some(n.clone());
            }
        }
        match &v.kind {
            ValueKind::StateOut(s) => return Some(nl.states[s.0 as usize].name.clone()),
            ValueKind::Input(i) => return Some(format!("{}.{}", nl.top, nl.inputs[*i].name)),
            ValueKind::Undriven(i) => return Some(nl.undriven[*i].signal.clone()),
            ValueKind::MemRead { mem, .. } => return Some(nl.memories[mem.0 as usize].name.clone()),
            _ => {}
        }

        // Map ValueId -> preferred hierarchical name across all named netlist consumers,
        // preferring the deepest hierarchical path (most `.` separators) so sub-instance
        // signals win over top-level port aliases sharing the same ValueId.
        let mut direct: HashMap<u32, String> = HashMap::new();
        let insert_hier = |map: &mut HashMap<u32, String>, id: u32, name: &str| {
            if name.is_empty() {
                return;
            }
            let replace = match map.get(&id) {
                None => true,
                Some(prev) => name.bytes().filter(|&b| b == b'.').count() > prev.bytes().filter(|&b| b == b'.').count(),
            };
            if replace {
                map.insert(id, name.to_string());
            }
        };
        for t in &nl.traces {
            insert_hier(&mut direct, t.value.0, &t.name);
        }
        for st in &nl.states {
            insert_hier(&mut direct, st.out.0, &st.name);
            insert_hier(&mut direct, st.next.0, &st.name);
            if let Some(en) = st.latch_enable {
                insert_hier(&mut direct, en.0, &st.name);
            }
            if let Some(ar) = &st.async_reset {
                insert_hier(&mut direct, ar.signal.0, &st.name);
                insert_hier(&mut direct, ar.value.0, &st.name);
            }
            if let Some(c) = st.clock {
                insert_hier(&mut direct, c.signal.0, &st.name);
                if let Some(iff) = c.iff {
                    insert_hier(&mut direct, iff.0, &st.name);
                }
            }
        }
        for c in &nl.checks {
            if let Some(lbl) = &c.label {
                insert_hier(&mut direct, c.expr.0, lbl);
                insert_hier(&mut direct, c.enable.0, lbl);
                if let Some(clk) = c.clock {
                    insert_hier(&mut direct, clk.signal.0, lbl);
                    if let Some(iff) = clk.iff {
                        insert_hier(&mut direct, iff.0, lbl);
                    }
                }
            }
        }
        for l in &nl.liveness {
            if let Some(lbl) = &l.label {
                insert_hier(&mut direct, l.signal.0, lbl);
                insert_hier(&mut direct, l.clock.signal.0, lbl);
                if let Some(iff) = l.clock.iff {
                    insert_hier(&mut direct, iff.0, lbl);
                }
            }
        }
        for m in &nl.memories {
            for wp in &m.writes {
                insert_hier(&mut direct, wp.data.0, &m.name);
                insert_hier(&mut direct, wp.addr.0, &m.name);
                insert_hier(&mut direct, wp.enable.0, &m.name);
                if let Some(clk) = wp.clock {
                    insert_hier(&mut direct, clk.signal.0, &m.name);
                    if let Some(iff) = clk.iff {
                        insert_hier(&mut direct, iff.0, &m.name);
                    }
                }
            }
        }
        for o in &nl.outputs {
            let full = format!("{}.{}", nl.top, o.name);
            insert_hier(&mut direct, o.value.0, &full);
        }

        if let Some(name) = direct.get(&start.0) {
            return Some(name.clone());
        }

        // Build reverse-use adjacency only when BFS is actually needed.
        let mut consumers: Vec<Vec<ValueId>> = vec![Vec::new(); nl.values.len()];
        let mut add_edge = |src: ValueId, dst: ValueId| {
            let idx = src.0 as usize;
            if idx < consumers.len() {
                consumers[idx].push(dst);
            }
        };
        for (i, vn) in nl.values.iter().enumerate() {
            let dst = ValueId(i as u32);
            match &vn.kind {
                ValueKind::Op { args, .. } => {
                    for &a in args {
                        add_edge(a, dst);
                    }
                }
                ValueKind::MemRead { addr, .. } => add_edge(*addr, dst),
                ValueKind::Sampled(si) => {
                    let s = &nl.sampled[*si];
                    add_edge(s.expr, dst);
                    if let Some(g) = s.gate {
                        add_edge(g, dst);
                    }
                    if let Some(c) = s.clock {
                        add_edge(c.signal, dst);
                        if let Some(iff) = c.iff {
                            add_edge(iff, dst);
                        }
                    }
                }
                ValueKind::ClockEdge(c) => {
                    add_edge(c.signal, dst);
                    if let Some(iff) = c.iff {
                        add_edge(iff, dst);
                    }
                }
                _ => {}
            }
        }

        let mut visited: HashSet<u32> = HashSet::new();
        let mut queue: VecDeque<ValueId> = VecDeque::new();
        visited.insert(start.0);
        queue.push_back(start);
        while let Some(cur) = queue.pop_front() {
            if let Some(name) = direct.get(&cur.0) {
                return Some(name.clone());
            }
            if let Some(n) = &nl.value(cur).name {
                if !n.is_empty() {
                    return Some(n.clone());
                }
            }
            if let Some(nexts) = consumers.get(cur.0 as usize) {
                for &nxt in nexts {
                    if visited.insert(nxt.0) {
                        queue.push_back(nxt);
                    }
                }
            }
        }
        None
    }

    pub(crate) fn rejected_at<T>(&self, loc: Loc, hier: Option<&str>, msg: impl AsRef<str>) -> Result<T, Fail> {
        Err(Fail::Rejected(format_fail_context(self.resolve_loc(loc), hier, msg.as_ref())))
    }

    pub(crate) fn unsupported_at<T>(&self, loc: Loc, hier: Option<&str>, msg: impl AsRef<str>) -> Result<T, Fail> {
        Err(Fail::Unsupported(format_fail_context(self.resolve_loc(loc), hier, msg.as_ref())))
    }

    pub(crate) fn rejected_value<T>(&self, id: ValueId, msg: impl AsRef<str>) -> Result<T, Fail> {
        let loc = self.nl.value(id).loc;
        let hier = self.resolve_hier_for_value(id);
        self.rejected_at(loc, hier.as_deref(), msg)
    }

    pub(crate) fn unsupported_value<T>(&self, id: ValueId, msg: impl AsRef<str>) -> Result<T, Fail> {
        let loc = self.nl.value(id).loc;
        let hier = self.resolve_hier_for_value(id);
        self.unsupported_at(loc, hier.as_deref(), msg)
    }

    /// Returns `true` for a signal cut whole by a formal cut point.
    pub(crate) fn cut(&self, name: &str) -> bool {
        self.nl.undriven.iter().any(|u| u.free == FreeKind::Cut && u.signal == name)
    }

    pub(crate) fn new(nl: &'n Netlist, opts: &'n Options) -> Self {
        Writer {
            nl,
            opts,
            text: String::new(),
            next: 1,
            sorts: HashMap::new(),
            array_sorts: HashMap::new(),
            consts: HashMap::new(),
            node: vec![None; nl.values.len()],
            width: HashMap::new(),
            history: HashMap::new(),
            pending: Vec::new(),
            mems: HashMap::new(),
            notes: Vec::new(),
            waves: Vec::new(),
            async_groups: Vec::new(),
            det_tick: None,
            reads_clocks: false,
            before: HashMap::new(),
            history_computed: HashMap::new(),
            computed: Default::default(),
            computed_regs: Vec::new(),
            transparent_arst_regs: Vec::new(),
            clock_before: HashMap::new(),
            latch_open: Default::default(),
            init_step: None,
            reset_early: None,
            fire_or_early: HashMap::new(),
            sva_only_isunknown: Vec::new(),
            sva_isunknown_lowered: 0,
            names: HashMap::new(),
            unknowns: 0,
            node_symbols: HashMap::new(),
            x_sources: XSourceManifest::default(),
            anyconst_states: Vec::new(),
            abstraction_inputs: Vec::new(),
        }
    }
}
