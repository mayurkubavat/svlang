//! Dual-rail X-care-set Sequential Equivalence Checking (SEC) miter builder and retiming
//! state-correspondence metadata.
//!
//! [`build_sec_miter`] composes a specification [`Netlist`] (`spec`) and an implementation
//! [`Netlist`] (`impl_nl`) into a single pure 2-state miter [`Netlist`] sharing primary inputs,
//! ready for word-level model checking (`sv-btor2`).
//!
//! Supported comparison semantics ([`SecComparisonMode`]):
//! - [`SecComparisonMode::XAsDontCare`]: 4-state care-set refinement — any bit where `spec` is
//!   unknown (`spec$u[i] == 1`) is masked as don't-care; on all care bits (`spec$u[i] == 0`),
//!   `impl` must be known (`impl$u[i] == 0`) and equal to `spec$v[i]`:
//!   `mismatch = (~spec$u) & (impl$u | (spec$v ^ impl$v))`.
//! - [`SecComparisonMode::StrictFourState`]: exact bit-for-bit 4-state dual-rail equality on both
//!   value and unknown rails: `mismatch = (spec$v ^ impl$v) | (spec$u ^ impl$u)`.
//! - [`SecComparisonMode::TwoState`]: 2-state value-plane equality (`spec == impl`).
//!
//! Retiming & pipeline latency alignment:
//! - When `impl_latency_offset > 0`, `spec` outputs are delayed through `impl_latency_offset`
//!   pipeline register stages (and symmetrically for `spec_latency_offset > 0`), with an automatic
//!   warmup shift-register gate masking output comparisons during the initial pipeline-fill cycles.

use std::collections::HashMap;

use sv_semantic::{CVal, ExprArena, Loc};

use crate::abstraction::AbstractionManifest;
use crate::dual_rail::{lower_dual_rail, DualRailConfig};
use crate::ir::{
    AsyncReset, Check, CheckKind, ClockSpec, Edge, MemId, MemWritePort, Memory, NetOp, Netlist, PortInput, PortOutput,
    SampledNode, State, StateId, TraceSignal, UndrivenSlice, ValueId, ValueKind, ValueNode, XSourceManifest,
};

/// Output comparison semantics for [`build_sec_miter`].
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Hash)]
pub enum SecComparisonMode {
    /// 4-state X-as-don't-care refinement: spec unknown bits (`spec$u == 1`) mask output mismatches,
    /// while spec known bits require impl to be known and match `spec$v`.
    #[default]
    XAsDontCare,
    /// Strict 4-state dual-rail equality: both `(v, u)` planes must match bit-for-bit.
    StrictFourState,
    /// Standard 2-state value-plane equality (`spec == impl`).
    TwoState,
}

/// Retiming state-correspondence entry pairing a specification state with an implementation state
/// and its relative cycle offset.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct RetimingStateMap {
    /// Hierarchical state name in the specification netlist (e.g. `"spec.stage1_q"`).
    pub spec_state: String,
    /// Hierarchical state name in the implementation netlist (e.g. `"impl.retimed_q"`).
    pub impl_state: String,
    /// Signed pipeline cycle offset (`impl_cycle - spec_cycle`, e.g. `+1` when impl is delayed by 1 cycle).
    pub latency_offset: i32,
    /// `true` when the correspondence spans a retiming boundary (non-zero offset or renamed register).
    pub across_retiming_boundary: bool,
}

/// Configuration for [`build_sec_miter`].
#[derive(Clone, Debug)]
pub struct SecMiterConfig {
    /// Comparison semantics (`XAsDontCare`, `StrictFourState`, or `TwoState`).
    pub mode: SecComparisonMode,
    /// Dual-rail configuration used when `mode` is 4-state (`XAsDontCare` or `StrictFourState`).
    pub dual_rail: DualRailConfig,
    /// Extra pipeline latency cycles in `impl_nl` relative to `spec` (delays `spec` outputs by this count).
    pub impl_latency_offset: u32,
    /// Extra pipeline latency cycles in `spec` relative to `impl_nl` (delays `impl_nl` outputs by this count).
    pub spec_latency_offset: u32,
    /// Explicit retiming state correspondence hints preserved in [`SecMiterResult::state_map`].
    pub state_correspondence: Vec<RetimingStateMap>,
    /// Optional primary clock input name used for latency-alignment shift registers and warmup gating.
    pub clock_input: Option<String>,
    /// Subset of output port names to compare (empty = compare all common outputs).
    pub outputs: Vec<String>,
    /// When `true` in 4-state modes, constrains primary input unknown rails (`<in>$u == 0`) via
    /// [`CheckKind::Assume`] so primary inputs are known 2-state values while internal X sources
    /// remain 4-state. Default: `false`.
    pub constrain_known_inputs: bool,
}

impl Default for SecMiterConfig {
    fn default() -> Self {
        Self {
            mode: SecComparisonMode::XAsDontCare,
            dual_rail: DualRailConfig::default(),
            impl_latency_offset: 0,
            spec_latency_offset: 0,
            state_correspondence: Vec::new(),
            clock_input: None,
            outputs: Vec::new(),
            constrain_known_inputs: false,
        }
    }
}

/// Output of [`build_sec_miter`].
#[derive(Clone, Debug)]
pub struct SecMiterResult {
    /// Combined pure 2-state SEC miter [`Netlist`] with per-output (`sec.eq_<port>`) and combined
    /// (`sec.equiv`) [`CheckKind::Assert`] checks.
    pub miter: Netlist,
    /// Comparison mode used to construct the miter.
    pub mode: SecComparisonMode,
    /// Logical output port names compared in the miter.
    pub compared_outputs: Vec<String>,
    /// Combined explicit and auto-matched retiming state-correspondence entries.
    pub state_map: Vec<RetimingStateMap>,
    /// Number of initial warmup cycles during which output equivalence checks are masked.
    pub warmup_cycles: u32,
}

/// Builds a Sequential Equivalence Checking (SEC) miter [`Netlist`] comparing `spec` against
/// `impl_nl` under `cfg`.
///
/// # Errors
///
/// Returns `Err` if compared outputs are missing or have mismatched bit widths, if shared primary
/// inputs have incompatible widths, or if a non-zero latency offset is requested without a clock.
pub fn build_sec_miter(spec: &Netlist, impl_nl: &Netlist, cfg: &SecMiterConfig) -> Result<SecMiterResult, String> {
    let four_state_mode = matches!(cfg.mode, SecComparisonMode::XAsDontCare | SecComparisonMode::StrictFourState);

    let (spec_work, impl_work) = if four_state_mode {
        let dr_cfg = DualRailConfig { branch_mode: cfg.dual_rail.branch_mode, preserve_two_state: false };
        (lower_dual_rail(spec, &dr_cfg), lower_dual_rail(impl_nl, &dr_cfg))
    } else {
        (spec.clone(), impl_nl.clone())
    };

    // Determine logical output names to compare.
    let target_outputs: Vec<String> = if !cfg.outputs.is_empty() {
        cfg.outputs.clone()
    } else {
        let impl_names: std::collections::HashSet<&str> = impl_nl.outputs.iter().map(|o| o.name.as_str()).collect();
        spec.outputs.iter().filter(|o| impl_names.contains(o.name.as_str())).map(|o| o.name.clone()).collect()
    };
    if target_outputs.is_empty() {
        return Err("no common output ports found between spec and impl netlists".into());
    }
    for name in &target_outputs {
        let Some(so) = spec.outputs.iter().find(|o| &o.name == name) else {
            return Err(format!("output '{name}' not found in spec netlist '{}'", spec.top));
        };
        let Some(io) = impl_nl.outputs.iter().find(|o| &o.name == name) else {
            return Err(format!("output '{name}' not found in impl netlist '{}'", impl_nl.top));
        };
        if so.width != io.width {
            return Err(format!(
                "output '{name}' width mismatch: spec has {} bits, impl has {} bits",
                so.width, io.width
            ));
        }
    }

    let mut miter = Netlist {
        top: "sec".into(),
        files: vec![String::new()],
        values: Vec::new(),
        inputs: Vec::new(),
        outputs: Vec::new(),
        states: Vec::new(),
        memories: Vec::new(),
        sampled: Vec::new(),
        checks: Vec::new(),
        undriven: Vec::new(),
        traces: Vec::new(),
        tristate_buses: Vec::new(),
        sva_arena: ExprArena::new(),
        properties: Vec::new(),
        prop_expr_values: Vec::new(),
        prop_expr_values_clocked: Vec::new(),
        property_enables: Vec::new(),
        table_words: Vec::new(),
        property_names: Vec::new(),
        property_checks: Vec::new(),
        liveness: Vec::new(),
        property_liveness: Vec::new(),
        symbol_values: Vec::new(),
        branch_muxes: Vec::new(),
        x_sources: XSourceManifest::default(),
        abstractions: AbstractionManifest::default(),
    };

    // Build shared primary inputs from the union of `spec_work.inputs` and `impl_work.inputs`.
    let mut input_map: HashMap<String, ValueId> = HashMap::new();
    for inp in spec_work.inputs.iter().chain(&impl_work.inputs) {
        if let Some(&existing_vid) = input_map.get(&inp.name) {
            if miter.value(existing_vid).width != inp.width {
                return Err(format!(
                    "primary input '{}' width mismatch: {} vs {}",
                    inp.name,
                    miter.value(existing_vid).width,
                    inp.width
                ));
            }
            continue;
        }
        let pi = miter.inputs.len();
        let vid = ValueId(miter.values.len() as u32);
        miter.values.push(ValueNode {
            id: vid,
            width: inp.width,
            signed: inp.signed,
            four_state: false,
            kind: ValueKind::Input(pi),
            name: Some(format!("sec.{}", inp.name)),
            loc: Loc::default(),
        });
        miter.inputs.push(PortInput {
            name: inp.name.clone(),
            width: inp.width,
            signed: inp.signed,
            four_state: false,
            value: vid,
            loc: Loc::default(),
        });
        input_map.insert(inp.name.clone(), vid);
    }

    if four_state_mode && cfg.constrain_known_inputs {
        let one = miter.push_const(CVal::new(1, false, 1), false, Loc::default());
        for inp in miter.inputs.clone() {
            if inp.name.ends_with("$u") {
                let zero = miter.push_const(CVal::new(inp.width, false, 0), false, Loc::default());
                let known = miter.push_op(NetOp::Eq, vec![inp.value, zero], 1, false, false, Loc::default());
                miter.checks.push(Check {
                    kind: CheckKind::Assume,
                    label: Some(format!("sec.known_in_{}", inp.name.trim_end_matches("$u"))),
                    immediate: true,
                    enable: one,
                    expr: known,
                    clock: None,
                    loc: Loc::default(),
                });
            }
        }
    }

    let spec_out_map = embed_netlist(&mut miter, &spec_work, "spec", &input_map);
    let impl_out_map = embed_netlist(&mut miter, &impl_work, "impl", &input_map);

    // Resolve clock for latency-alignment shift registers and warmup gating.
    let warmup_cycles = cfg.impl_latency_offset.max(cfg.spec_latency_offset);
    let align_clock = resolve_miter_clock(&miter, cfg, &input_map);
    if warmup_cycles > 0 && align_clock.is_none() {
        return Err("non-zero SEC latency offset requires a clock signal in the netlist".into());
    }

    // Build warmup enable gate (`1` once `warmup_cycles` clock edges have elapsed).
    let mut compare_enable = miter.push_const(CVal::new(1, false, 1), false, Loc::default());
    if let (Some(clk), true) = (align_clock, warmup_cycles > 0) {
        let mut stage_in = compare_enable;
        for step in 0..warmup_cycles {
            let (sid, out_val) = miter.alloc_state_out(crate::abstraction::StateSpec {
                name: format!("sec._warmup_{step}"),
                width: 1,
                signed: false,
                four_state: false,
                clock: Some(clk),
                init: Some(CVal::new(1, false, 0)),
                loc: Loc::default(),
            });
            miter.states[sid.0 as usize].next = stage_in;
            stage_in = out_val;
        }
        compare_enable = stage_in;
    }

    let delay_val = |m: &mut Netlist, mut v: ValueId, stages: u32, prefix: &str, clk: Option<ClockSpec>| -> ValueId {
        let Some(clk) = clk else { return v };
        let node = m.value(v).clone();
        for s in 0..stages {
            let (sid, out_val) = m.alloc_state_out(crate::abstraction::StateSpec {
                name: format!("sec._delay_{prefix}_{s}"),
                width: node.width,
                signed: node.signed,
                four_state: false,
                clock: Some(clk),
                init: Some(CVal::new(node.width, node.signed, 0)),
                loc: Loc::default(),
            });
            m.states[sid.0 as usize].next = v;
            v = out_val;
        }
        v
    };

    let mut per_port_eqs = Vec::with_capacity(target_outputs.len());
    for port in &target_outputs {
        let eq_1b = if four_state_mode {
            let v_name = format!("{port}$v");
            let u_name = format!("{port}$u");
            let mut sv = spec_out_map[&v_name];
            let mut su = spec_out_map[&u_name];
            let mut iv = impl_out_map[&v_name];
            let mut iu = impl_out_map[&u_name];
            if cfg.impl_latency_offset > 0 {
                sv = delay_val(&mut miter, sv, cfg.impl_latency_offset, &format!("spec_{port}_v"), align_clock);
                su = delay_val(&mut miter, su, cfg.impl_latency_offset, &format!("spec_{port}_u"), align_clock);
            }
            if cfg.spec_latency_offset > 0 {
                iv = delay_val(&mut miter, iv, cfg.spec_latency_offset, &format!("impl_{port}_v"), align_clock);
                iu = delay_val(&mut miter, iu, cfg.spec_latency_offset, &format!("impl_{port}_u"), align_clock);
            }
            let w = miter.value(sv).width;
            let mismatch_vec = match cfg.mode {
                SecComparisonMode::XAsDontCare => {
                    // `mismatch = (~spec$u) & (impl$u | (spec$v ^ impl$v))`
                    let care_mask = miter.push_op(NetOp::Not, vec![su], w, false, false, Loc::default());
                    let val_diff = miter.push_op(NetOp::Xor, vec![sv, iv], w, false, false, Loc::default());
                    let impl_bad = miter.push_op(NetOp::Or, vec![iu, val_diff], w, false, false, Loc::default());
                    miter.push_op(NetOp::And, vec![care_mask, impl_bad], w, false, false, Loc::default())
                }
                SecComparisonMode::StrictFourState => {
                    // `mismatch = (spec$v ^ impl$v) | (spec$u ^ impl$u)`
                    let v_diff = miter.push_op(NetOp::Xor, vec![sv, iv], w, false, false, Loc::default());
                    let u_diff = miter.push_op(NetOp::Xor, vec![su, iu], w, false, false, Loc::default());
                    miter.push_op(NetOp::Or, vec![v_diff, u_diff], w, false, false, Loc::default())
                }
                SecComparisonMode::TwoState => unreachable!(),
            };
            let zero = miter.push_const(CVal::new(w, false, 0), false, Loc::default());
            miter.push_op(NetOp::Eq, vec![mismatch_vec, zero], 1, false, false, Loc::default())
        } else {
            let mut sv = spec_out_map[port];
            let mut iv = impl_out_map[port];
            if cfg.impl_latency_offset > 0 {
                sv = delay_val(&mut miter, sv, cfg.impl_latency_offset, &format!("spec_{port}"), align_clock);
            }
            if cfg.spec_latency_offset > 0 {
                iv = delay_val(&mut miter, iv, cfg.spec_latency_offset, &format!("impl_{port}"), align_clock);
            }
            miter.push_op(NetOp::Eq, vec![sv, iv], 1, false, false, Loc::default())
        };

        miter.outputs.push(PortOutput {
            name: format!("eq_{port}"),
            width: 1,
            signed: false,
            four_state: false,
            value: eq_1b,
            loc: Loc::default(),
        });
        miter.checks.push(Check {
            kind: CheckKind::Assert,
            label: Some(format!("sec.eq_{port}")),
            immediate: true,
            enable: compare_enable,
            expr: eq_1b,
            clock: None,
            loc: Loc::default(),
        });
        per_port_eqs.push(eq_1b);
    }

    let mut all_eq = per_port_eqs[0];
    for &eq in &per_port_eqs[1..] {
        all_eq = miter.push_op(NetOp::And, vec![all_eq, eq], 1, false, false, Loc::default());
    }
    miter.outputs.push(PortOutput {
        name: "equiv".into(),
        width: 1,
        signed: false,
        four_state: false,
        value: all_eq,
        loc: Loc::default(),
    });
    miter.checks.push(Check {
        kind: CheckKind::Assert,
        label: Some("sec.equiv".into()),
        immediate: true,
        enable: compare_enable,
        expr: all_eq,
        clock: None,
        loc: Loc::default(),
    });

    // Build retiming state-correspondence table from explicit mappings + auto-matched same-relative-name states.
    let mut state_map = cfg.state_correspondence.clone();
    let default_offset = (cfg.impl_latency_offset as i32) - (cfg.spec_latency_offset as i32);
    let strip_top =
        |top: &str, name: &str| -> String { name.strip_prefix(&format!("{top}.")).unwrap_or(name).to_string() };
    let explicit_spec: std::collections::HashSet<String> = state_map.iter().map(|m| m.spec_state.clone()).collect();
    for s_st in &spec.states {
        if explicit_spec.contains(&s_st.name) {
            continue;
        }
        let s_rel = strip_top(&spec.top, &s_st.name);
        if let Some(i_st) = impl_nl.states.iter().find(|ist| strip_top(&impl_nl.top, &ist.name) == s_rel) {
            state_map.push(RetimingStateMap {
                spec_state: s_st.name.clone(),
                impl_state: i_st.name.clone(),
                latency_offset: default_offset,
                across_retiming_boundary: default_offset != 0,
            });
        }
    }

    // In `TwoState` mode, equate matched uninitialized (`init == None`) or identically
    // partial-X-initialized (`init == Some(c)` with `!c.known()`) spec/impl state pairs at
    // cycle 0 when `latency_offset == 0` and `s_st.clock == i_st.clock`. Group pairs by
    // `(pair_clk, s_rst_key, i_rst_key)` and attach a matching `AsyncReset` clearing
    // `first_step` to `0` whenever either side's async reset is active, so each pair's
    // cycle-0 assumption deasserts immediately on its own clock edge or async reset
    // (avoiding vacuous multi-clock or async-reset assumptions while preserving
    // `"sec._first_step"` when there is a single group).
    if cfg.mode == SecComparisonMode::TwoState {
        type RstKey = Option<(ValueId, bool)>;
        type GroupKey = (ClockSpec, RstKey, RstKey);
        type UninitPair = (ValueId, ValueId, String);
        let mut groups: Vec<(GroupKey, Vec<UninitPair>)> = Vec::new();
        for entry in &state_map {
            if entry.latency_offset != 0 {
                continue;
            }
            let spec_name = format!("spec.{}", entry.spec_state);
            let impl_name = format!("impl.{}", entry.impl_state);
            let Some(s_st) = miter.states.iter().find(|s| s.name == spec_name) else {
                continue;
            };
            let Some(i_st) = miter.states.iter().find(|s| s.name == impl_name) else {
                continue;
            };
            let Some(pair_clk) = s_st.clock else {
                continue;
            };
            if i_st.clock != Some(pair_clk) || s_st.width != i_st.width {
                continue;
            }
            let same_uninit_or_partial_x = match (&s_st.init, &i_st.init) {
                (None, None) => true,
                (Some(sc), Some(ic)) => sc == ic && !sc.known(),
                _ => false,
            };
            if same_uninit_or_partial_x {
                let s_rst_key = s_st.async_reset.map(|r| (r.signal, r.active_high));
                let i_rst_key = i_st.async_reset.map(|r| (r.signal, r.active_high));
                let gkey = (pair_clk, s_rst_key, i_rst_key);
                let rel = strip_top(&spec.top, &entry.spec_state);
                if let Some((_, pairs)) = groups.iter_mut().find(|(k, _)| *k == gkey) {
                    pairs.push((s_st.out, i_st.out, rel));
                } else {
                    groups.push((gkey, vec![(s_st.out, i_st.out, rel)]));
                }
            }
        }
        if !groups.is_empty() {
            let single_group = groups.len() == 1;
            let zero = miter.push_const(CVal::new(1, false, 0), false, Loc::default());
            for (gidx, ((pair_clk, s_rst_key, i_rst_key), pairs)) in groups.into_iter().enumerate() {
                let latch_name =
                    if single_group { "sec._first_step".into() } else { format!("sec._first_step_{gidx}") };
                let (sid, first_step) = miter.alloc_state_out(crate::abstraction::StateSpec {
                    name: latch_name,
                    width: 1,
                    signed: false,
                    four_state: false,
                    clock: Some(pair_clk),
                    init: Some(CVal::new(1, false, 1)),
                    loc: Loc::default(),
                });
                let first_step_arst = match (s_rst_key, i_rst_key) {
                    (None, None) => None,
                    (Some((sig, ah)), None) | (None, Some((sig, ah))) => {
                        Some(AsyncReset { signal: sig, active_high: ah, value: zero })
                    }
                    (Some((s_sig, s_ah)), Some((i_sig, i_ah))) if s_sig == i_sig && s_ah == i_ah => {
                        Some(AsyncReset { signal: s_sig, active_high: s_ah, value: zero })
                    }
                    (Some((s_sig, s_ah)), Some((i_sig, i_ah))) => {
                        let s_hi = if s_ah {
                            s_sig
                        } else {
                            miter.push_op(NetOp::LogNot, vec![s_sig], 1, false, false, Loc::default())
                        };
                        let i_hi = if i_ah {
                            i_sig
                        } else {
                            miter.push_op(NetOp::LogNot, vec![i_sig], 1, false, false, Loc::default())
                        };
                        let both_hi = miter.push_op(NetOp::LogOr, vec![s_hi, i_hi], 1, false, false, Loc::default());
                        Some(AsyncReset { signal: both_hi, active_high: true, value: zero })
                    }
                };
                miter.states[sid.0 as usize].next = zero;
                miter.states[sid.0 as usize].async_reset = first_step_arst;
                for (spec_out, impl_out, rel) in pairs {
                    let eq = miter.push_op(NetOp::Eq, vec![spec_out, impl_out], 1, false, false, Loc::default());
                    miter.checks.push(Check {
                        kind: CheckKind::Assume,
                        label: Some(format!("sec.init_eq_{rel}")),
                        immediate: true,
                        enable: first_step,
                        expr: eq,
                        clock: None,
                        loc: Loc::default(),
                    });
                }
            }
        }
    }

    miter.toposort();

    Ok(SecMiterResult { miter, mode: cfg.mode, compared_outputs: target_outputs, state_map, warmup_cycles })
}

fn resolve_miter_clock(
    miter: &Netlist,
    cfg: &SecMiterConfig,
    input_map: &HashMap<String, ValueId>,
) -> Option<ClockSpec> {
    if let Some(ref clk_name) = cfg.clock_input {
        if let Some(&v) = input_map.get(clk_name).or_else(|| input_map.get(&format!("{clk_name}$v"))) {
            return Some(ClockSpec::simple(v, Edge::Posedge));
        }
    }
    miter.states.iter().find_map(|s| s.clock)
}

fn embed_netlist(
    dst: &mut Netlist,
    src: &Netlist,
    prefix: &str,
    shared_inputs: &HashMap<String, ValueId>,
) -> HashMap<String, ValueId> {
    let mut val_map: Vec<ValueId> = vec![ValueId(0); src.values.len()];
    let mut state_map: Vec<StateId> = Vec::with_capacity(src.states.len());
    let mut mem_map: Vec<MemId> = Vec::with_capacity(src.memories.len());
    let mut sampled_map: Vec<usize> = Vec::with_capacity(src.sampled.len());

    // Pass 0: pre-allocate states and memories.
    for st in &src.states {
        let sid = StateId(dst.states.len() as u32);
        let out_vid = ValueId(dst.values.len() as u32);
        let name = format!("{prefix}.{}", st.name);
        dst.values.push(ValueNode {
            id: out_vid,
            width: st.width,
            signed: st.signed,
            four_state: false,
            kind: ValueKind::StateOut(sid),
            name: Some(name.clone()),
            loc: Loc::default(),
        });
        dst.states.push(State {
            id: sid,
            name,
            width: st.width,
            signed: st.signed,
            four_state: false,
            clock: None,
            async_reset: None,
            latch_enable: None,
            model_step: st.model_step,
            init: st.init.clone(),
            next: out_vid,
            out: out_vid,
            loc: Loc::default(),
        });
        state_map.push(sid);
        val_map[st.out.0 as usize] = out_vid;
    }

    for mem in &src.memories {
        let mid = MemId(dst.memories.len() as u32);
        dst.memories.push(Memory {
            id: mid,
            name: format!("{prefix}.{}", mem.name),
            width: mem.width,
            depth: mem.depth,
            lo_idx: mem.lo_idx,
            hi_idx: mem.hi_idx,
            signed: mem.signed,
            four_state: false,
            init: mem.init.clone(),
            default_init: mem.default_init.clone(),
            writes: Vec::new(),
            loc: Loc::default(),
        });
        mem_map.push(mid);
    }

    // Pre-allocate sampled nodes so deferred `$past` cycles work.
    for sn in &src.sampled {
        let new_si = dst.sampled.len();
        let node = src.value(sn.out);
        let out_vid = ValueId(dst.values.len() as u32);
        dst.values.push(ValueNode {
            id: out_vid,
            width: node.width,
            signed: node.signed,
            four_state: false,
            kind: ValueKind::Sampled(new_si),
            name: node.name.as_ref().map(|n| format!("{prefix}.{n}")),
            loc: Loc::default(),
        });
        dst.sampled.push(SampledNode {
            kind: sn.kind,
            expr: out_vid,
            depth: sn.depth,
            clock: None,
            gate: None,
            out: out_vid,
            loc: Loc::default(),
        });
        sampled_map.push(new_si);
        val_map[sn.out.0 as usize] = out_vid;
    }

    // Pass 1: embed all values in topological order.
    for (idx, vn) in src.values.iter().enumerate() {
        let mapped = match &vn.kind {
            ValueKind::Input(pi) => shared_inputs[&src.inputs[*pi].name],
            ValueKind::StateOut(_) | ValueKind::Sampled(_) => val_map[idx],
            ValueKind::Const(c) => {
                let id = ValueId(dst.values.len() as u32);
                dst.values.push(ValueNode {
                    id,
                    width: vn.width,
                    signed: vn.signed,
                    four_state: false,
                    kind: ValueKind::Const(c.clone()),
                    name: None,
                    loc: Loc::default(),
                });
                id
            }
            ValueKind::Undriven(ui) => {
                let u = &src.undriven[*ui];
                let new_ui = dst.undriven.len();
                let id = ValueId(dst.values.len() as u32);
                let sig = format!("{prefix}.{}", u.signal);
                dst.values.push(ValueNode {
                    id,
                    width: vn.width,
                    signed: vn.signed,
                    four_state: false,
                    kind: ValueKind::Undriven(new_ui),
                    name: Some(sig.clone()),
                    loc: Loc::default(),
                });
                dst.undriven.push(UndrivenSlice {
                    signal: sig,
                    hi: u.hi,
                    lo: u.lo,
                    value: id,
                    loc: Loc::default(),
                    free: u.free,
                });
                id
            }
            ValueKind::MemRead { mem, addr } => {
                let id = ValueId(dst.values.len() as u32);
                dst.values.push(ValueNode {
                    id,
                    width: vn.width,
                    signed: vn.signed,
                    four_state: false,
                    kind: ValueKind::MemRead { mem: mem_map[mem.0 as usize], addr: val_map[addr.0 as usize] },
                    name: vn.name.as_ref().map(|n| format!("{prefix}.{n}")),
                    loc: Loc::default(),
                });
                id
            }
            ValueKind::Op { op, args } => {
                let new_args = args.iter().map(|a| val_map[a.0 as usize]).collect();
                let id = ValueId(dst.values.len() as u32);
                dst.values.push(ValueNode {
                    id,
                    width: vn.width,
                    signed: vn.signed,
                    four_state: false,
                    kind: ValueKind::Op { op: op.clone(), args: new_args },
                    name: vn.name.as_ref().map(|n| format!("{prefix}.{n}")),
                    loc: Loc::default(),
                });
                id
            }
            ValueKind::ClockEdge(clk) => {
                let mapped_clk = ClockSpec {
                    signal: val_map[clk.signal.0 as usize],
                    edge: clk.edge,
                    iff: clk.iff.map(|i| val_map[i.0 as usize]),
                };
                let id = ValueId(dst.values.len() as u32);
                dst.values.push(ValueNode {
                    id,
                    width: 1,
                    signed: false,
                    four_state: false,
                    kind: ValueKind::ClockEdge(mapped_clk),
                    name: vn.name.as_ref().map(|n| format!("{prefix}.{n}")),
                    loc: Loc::default(),
                });
                id
            }
        };
        val_map[idx] = mapped;
    }

    // Pass 2: wire sequential edges.
    for (idx, st) in src.states.iter().enumerate() {
        let sid = state_map[idx];
        let dst_st = &mut dst.states[sid.0 as usize];
        dst_st.clock = st.clock.map(|c| ClockSpec {
            signal: val_map[c.signal.0 as usize],
            edge: c.edge,
            iff: c.iff.map(|i| val_map[i.0 as usize]),
        });
        dst_st.async_reset = st.async_reset.map(|ar| AsyncReset {
            signal: val_map[ar.signal.0 as usize],
            active_high: ar.active_high,
            value: val_map[ar.value.0 as usize],
        });
        dst_st.latch_enable = st.latch_enable.map(|e| val_map[e.0 as usize]);
        dst_st.next = val_map[st.next.0 as usize];
    }

    for (idx, mem) in src.memories.iter().enumerate() {
        let mid = mem_map[idx];
        dst.memories[mid.0 as usize].writes = mem
            .writes
            .iter()
            .map(|wp| MemWritePort {
                clock: wp.clock.map(|c| ClockSpec {
                    signal: val_map[c.signal.0 as usize],
                    edge: c.edge,
                    iff: c.iff.map(|i| val_map[i.0 as usize]),
                }),
                addr: val_map[wp.addr.0 as usize],
                data: val_map[wp.data.0 as usize],
                enable: val_map[wp.enable.0 as usize],
                loc: Loc::default(),
            })
            .collect();
    }

    for (idx, sn) in src.sampled.iter().enumerate() {
        let new_si = sampled_map[idx];
        dst.sampled[new_si].expr = val_map[sn.expr.0 as usize];
        dst.sampled[new_si].clock = sn.clock.map(|c| ClockSpec {
            signal: val_map[c.signal.0 as usize],
            edge: c.edge,
            iff: c.iff.map(|i| val_map[i.0 as usize]),
        });
        dst.sampled[new_si].gate = sn.gate.map(|g| val_map[g.0 as usize]);
    }

    for tr in &src.traces {
        dst.traces.push(TraceSignal {
            name: format!("{prefix}.{}", tr.name),
            width: tr.width,
            signed: tr.signed,
            four_state: false,
            value: val_map[tr.value.0 as usize],
            loc: Loc::default(),
        });
    }

    src.outputs.iter().map(|o| (o.name.clone(), val_map[o.value.0 as usize])).collect()
}

/// Evaluates the bit-vector SEC mismatch mask for 16-bit dual-rail `(v, u)` values using the
/// exact algebraic equations lowered by [`build_sec_miter`]:
/// - [`SecComparisonMode::XAsDontCare`]: `(~spec_u) & (impl_u | (spec_v ^ impl_v))`
/// - [`SecComparisonMode::StrictFourState`]: `(spec_v ^ impl_v) | (spec_u ^ impl_u)`
/// - [`SecComparisonMode::TwoState`]: `spec_v ^ impl_v`
#[inline]
pub const fn eval_sec_mismatch_u16(mode: SecComparisonMode, spec_v: u16, spec_u: u16, impl_v: u16, impl_u: u16) -> u16 {
    match mode {
        SecComparisonMode::XAsDontCare => (!spec_u) & (impl_u | (spec_v ^ impl_v)),
        SecComparisonMode::StrictFourState => (spec_v ^ impl_v) | (spec_u ^ impl_u),
        SecComparisonMode::TwoState => spec_v ^ impl_v,
    }
}

#[cfg(kani)]
mod kani_proofs {
    use super::*;

    /// Proves that `SecComparisonMode::XAsDontCare` masks every bit where `spec_u[i] == 1`
    /// and flags a mismatch on any care bit (`spec_u[i] == 0`) where `impl_u[i] == 1` or
    /// `spec_v[i] != impl_v[i]`, for all 16-bit symbolic `(spec_v, spec_u, impl_v, impl_u)`.
    #[kani::proof]
    #[kani::unwind(17)]
    fn kani_sec_x_as_dont_care_soundness() {
        let spec_v: u16 = kani::any();
        let spec_u: u16 = kani::any();
        let impl_v: u16 = kani::any();
        let impl_u: u16 = kani::any();

        let mismatch = eval_sec_mismatch_u16(SecComparisonMode::XAsDontCare, spec_v, spec_u, impl_v, impl_u);

        let mut i = 0u32;
        while i < 16 {
            let su = (spec_u >> i) & 1;
            let sv = (spec_v >> i) & 1;
            let iu = (impl_u >> i) & 1;
            let iv = (impl_v >> i) & 1;
            let mm = (mismatch >> i) & 1;
            if su == 1 {
                // Spec X/Z is always don't-care: mismatch bit MUST be 0 regardless of impl.
                assert_eq!(mm, 0);
            } else {
                // Spec known bit: impl must be known and equal to spec_v.
                let expected = u16::from(iu == 1 || sv != iv);
                assert_eq!(mm, expected);
            }
            i += 1;
        }

        // When both sides are 2-state known (`u == 0`), XAsDontCare coincides with TwoState.
        if spec_u == 0 && impl_u == 0 {
            assert_eq!(mismatch, eval_sec_mismatch_u16(SecComparisonMode::TwoState, spec_v, spec_u, impl_v, impl_u));
        }
    }

    /// Proves that `SecComparisonMode::XAsDontCare` is a transitive refinement preorder across all
    /// 16-bit symbolic 4-state triples `(spec, mid, imp)`: if `mid` refines `spec` and `imp`
    /// refines `mid`, then `imp` refines `spec`.
    #[kani::proof]
    fn kani_sec_x_as_dont_care_refinement_transitivity() {
        let av: u16 = kani::any();
        let au: u16 = kani::any();
        let bv: u16 = kani::any();
        let bu: u16 = kani::any();
        let cv: u16 = kani::any();
        let cu: u16 = kani::any();

        let ab = eval_sec_mismatch_u16(SecComparisonMode::XAsDontCare, av, au, bv, bu);
        let bc = eval_sec_mismatch_u16(SecComparisonMode::XAsDontCare, bv, bu, cv, cu);
        if ab == 0 && bc == 0 {
            let ac = eval_sec_mismatch_u16(SecComparisonMode::XAsDontCare, av, au, cv, cu);
            assert_eq!(ac, 0);
        }
    }

    /// Proves that `SecComparisonMode::StrictFourState` catches ANY `val` or `xmask` difference
    /// across all 16-bit symbolic inputs, and strictly implies `XAsDontCare` equivalence.
    #[kani::proof]
    fn kani_sec_strict_four_state_soundness() {
        let spec_v: u16 = kani::any();
        let spec_u: u16 = kani::any();
        let impl_v: u16 = kani::any();
        let impl_u: u16 = kani::any();

        let strict = eval_sec_mismatch_u16(SecComparisonMode::StrictFourState, spec_v, spec_u, impl_v, impl_u);
        let xdc = eval_sec_mismatch_u16(SecComparisonMode::XAsDontCare, spec_v, spec_u, impl_v, impl_u);

        assert_eq!(strict == 0, spec_v == impl_v && spec_u == impl_u);
        if strict == 0 {
            assert_eq!(xdc, 0);
        }
        // Any difference in either plane MUST produce a non-zero strict mismatch.
        if spec_v != impl_v || spec_u != impl_u {
            assert_ne!(strict, 0);
        }
    }
}
