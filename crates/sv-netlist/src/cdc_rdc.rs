//! Multi-clock / reset domain analysis and CDC/RDC metastability-injection lowering.
//!
//! Identifies clock-domain crossings (CDC) and asynchronous reset-domain crossings (RDC) across
//! sequential [`crate::State`] elements in a [`Netlist`] and optionally injects symbolic
//! non-deterministic metastability multiplexers (`meta_sel ? prev_src : cur_src`) at crossing
//! boundaries for sound multi-clock formal verification.

use std::collections::{HashMap, HashSet};

use crate::ir::{
    AsyncReset, ClockSpec, FreeKind, NetOp, Netlist, StateId, UndrivenSlice, ValueId, ValueKind, ValueNode,
};

/// Dense identifier for a distinct [`ClockSpec`] domain in [`DomainAnalysis::clock_domains`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct ClockDomainId(pub u32);

/// Dense identifier for a distinct asynchronous reset domain in [`DomainAnalysis::reset_domains`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct ResetDomainId(pub u32);

/// Metadata for one clock domain discovered in a [`Netlist`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ClockDomainInfo {
    /// Dense domain ID.
    pub id: ClockDomainId,
    /// Clock signal and active edge polarity.
    pub clock: ClockSpec,
    /// Human-readable clock name (e.g. `"top.clk_a"`).
    pub name: String,
    /// Sequential registers belonging to this clock domain.
    pub states: Vec<StateId>,
}

/// Metadata for one asynchronous reset domain discovered in a [`Netlist`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ResetDomainInfo {
    /// Dense domain ID.
    pub id: ResetDomainId,
    /// Reset signal [`ValueId`].
    pub signal: ValueId,
    /// `true` for active-high async reset, `false` for active-low.
    pub active_high: bool,
    /// Human-readable reset signal name (e.g. `"top.rst_a_n"`).
    pub name: String,
    /// Sequential registers reset by this domain.
    pub states: Vec<StateId>,
}

/// Classification of a sequential domain crossing.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum CrossingKind {
    /// Source and destination registers have different clock domains.
    Cdc,
    /// Source register has an asynchronous reset not shared with the destination register.
    Rdc,
    /// Both clock domain and asynchronous reset domain differ across the crossing.
    CdcAndRdc,
}

/// A single source-register to destination-register CDC or RDC boundary crossing.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct DomainCrossing {
    /// Whether this boundary is CDC, RDC, or both.
    pub kind: CrossingKind,
    /// Source register ID.
    pub src_state: StateId,
    /// Source register hierarchical name.
    pub src_name: String,
    /// Source register clock.
    pub src_clock: Option<ClockSpec>,
    /// Source register asynchronous reset.
    pub src_reset: Option<AsyncReset>,
    /// Destination register ID.
    pub dst_state: StateId,
    /// Destination register hierarchical name.
    pub dst_name: String,
    /// Destination register clock.
    pub dst_clock: Option<ClockSpec>,
    /// Destination register asynchronous reset.
    pub dst_reset: Option<AsyncReset>,
    /// Bit width of the source register crossing the boundary.
    pub width: u32,
    /// `true` when `dst_state` is the first stage of a direct 2-FF synchronizer chain in its
    /// destination clock domain.
    pub is_synchronized: bool,
}

/// Result of [`Netlist::analyze_clock_reset_domains`].
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct DomainAnalysis {
    /// All distinct clock domains in declaration order.
    pub clock_domains: Vec<ClockDomainInfo>,
    /// All distinct asynchronous reset domains in declaration order.
    pub reset_domains: Vec<ResetDomainInfo>,
    /// All detected CDC and RDC sequential boundary crossings.
    pub crossings: Vec<DomainCrossing>,
}

impl DomainAnalysis {
    /// Returns the number of crossings that involve a clock-domain boundary (`Cdc` or `CdcAndRdc`).
    pub fn cdc_count(&self) -> usize {
        self.crossings.iter().filter(|c| matches!(c.kind, CrossingKind::Cdc | CrossingKind::CdcAndRdc)).count()
    }

    /// Returns the number of crossings that involve a reset-domain boundary (`Rdc` or `CdcAndRdc`).
    pub fn rdc_count(&self) -> usize {
        self.crossings.iter().filter(|c| matches!(c.kind, CrossingKind::Rdc | CrossingKind::CdcAndRdc)).count()
    }
}

/// Configuration for [`Netlist::inject_cdc_rdc_metastability`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct MetastabilityConfig {
    /// Inject symbolic metastability muxes on clock-domain crossings (default: `true`).
    pub inject_cdc: bool,
    /// Inject symbolic metastability muxes on reset-domain crossings (default: `true`).
    pub inject_rdc: bool,
    /// Destination register names (full or top-relative) excluded from metastability injection.
    pub exclude_states: Vec<String>,
}

impl Default for MetastabilityConfig {
    fn default() -> Self {
        Self { inject_cdc: true, inject_rdc: true, exclude_states: Vec::new() }
    }
}

/// Record of one metastability multiplexer injected on a CDC/RDC crossing.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct InjectedMetastability {
    /// The domain crossing where metastability was injected.
    pub crossing: DomainCrossing,
    /// Fresh 1-bit non-deterministic [`FreeKind::AnySeq`] selector input in [`Netlist::values`].
    pub select_input: ValueId,
    /// Hierarchical name of the selector input (`"<dst>._meta_sel_<k>"`).
    pub select_name: String,
    /// The injected [`NetOp::Mux`] (`meta_sel ? prev_src : cur_src`) value in [`Netlist::values`].
    pub mux_value: ValueId,
    /// Shadow register holding the previous value of `crossing.src_state` in `dst`'s clock domain.
    pub prev_state: StateId,
}

/// Report returned by [`Netlist::inject_cdc_rdc_metastability`].
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct MetastabilityInjectionReport {
    /// All injected metastability muxes in order.
    pub injected: Vec<InjectedMetastability>,
}

fn value_label(nl: &Netlist, id: ValueId) -> String {
    let v = nl.value(id);
    if let ValueKind::Input(i) = v.kind {
        return format!("{}.{}", nl.top, nl.inputs[i].name);
    }
    v.name.clone().unwrap_or_else(|| format!("v{}", id.0))
}

fn is_cut_state(nl: &Netlist, name: &str) -> bool {
    nl.undriven.iter().any(|u| u.free == FreeKind::Cut && u.signal == name)
}

fn collect_fanin_states(nl: &Netlist, root: ValueId) -> Vec<StateId> {
    let mut visited: HashSet<u32> = HashSet::new();
    let mut states: Vec<StateId> = Vec::new();
    let mut seen_states: HashSet<StateId> = HashSet::new();
    let mut stack = vec![root];
    while let Some(vid) = stack.pop() {
        if !visited.insert(vid.0) {
            continue;
        }
        match &nl.value(vid).kind {
            ValueKind::StateOut(sid) => {
                if seen_states.insert(*sid) {
                    states.push(*sid);
                }
            }
            ValueKind::Op { args, .. } => {
                for &a in args.iter().rev() {
                    stack.push(a);
                }
            }
            ValueKind::MemRead { addr, .. } => {
                stack.push(*addr);
            }
            ValueKind::Sampled(si) => {
                let sn = &nl.sampled[*si];
                stack.push(sn.expr);
                if let Some(g) = sn.gate {
                    stack.push(g);
                }
            }
            ValueKind::ClockEdge(clk) => {
                stack.push(clk.signal);
                if let Some(iff) = clk.iff {
                    stack.push(iff);
                }
            }
            ValueKind::Input(_) | ValueKind::Const(_) | ValueKind::Undriven(_) => {}
        }
    }
    states.sort_by_key(|s| s.0);
    states
}

impl Netlist {
    /// Analyzes clock domains, asynchronous reset domains, and CDC/RDC sequential boundary
    /// crossings across all clocked registers in this netlist.
    pub fn analyze_clock_reset_domains(&self) -> DomainAnalysis {
        let mut analysis = DomainAnalysis::default();
        let mut clk_index: HashMap<ClockSpec, usize> = HashMap::new();
        let mut rst_index: HashMap<(ValueId, bool), usize> = HashMap::new();

        for st in &self.states {
            if is_cut_state(self, &st.name) || st.name.contains("._meta_prev_") {
                continue;
            }
            if let Some(clk) = st.clock {
                let idx = *clk_index.entry(clk).or_insert_with(|| {
                    let id = ClockDomainId(analysis.clock_domains.len() as u32);
                    analysis.clock_domains.push(ClockDomainInfo {
                        id,
                        clock: clk,
                        name: value_label(self, clk.signal),
                        states: Vec::new(),
                    });
                    id.0 as usize
                });
                analysis.clock_domains[idx].states.push(st.id);
            }
            if let Some(ar) = st.async_reset {
                let key = (ar.signal, ar.active_high);
                let idx = *rst_index.entry(key).or_insert_with(|| {
                    let id = ResetDomainId(analysis.reset_domains.len() as u32);
                    analysis.reset_domains.push(ResetDomainInfo {
                        id,
                        signal: ar.signal,
                        active_high: ar.active_high,
                        name: value_label(self, ar.signal),
                        states: Vec::new(),
                    });
                    id.0 as usize
                });
                analysis.reset_domains[idx].states.push(st.id);
            }
        }

        for dst_st in &self.states {
            if is_cut_state(self, &dst_st.name) || dst_st.name.contains("._meta_prev_") {
                continue;
            }
            let Some(dst_clk) = dst_st.clock else { continue };
            let fanin = collect_fanin_states(self, dst_st.next);
            for src_id in fanin {
                if src_id == dst_st.id {
                    continue;
                }
                let src_st = &self.states[src_id.0 as usize];
                if is_cut_state(self, &src_st.name) || src_st.name.contains("._meta_prev_") {
                    continue;
                }
                let Some(src_clk) = src_st.clock else { continue };
                let is_cdc = src_clk != dst_clk;
                let is_rdc = match (src_st.async_reset, dst_st.async_reset) {
                    (Some(_), None) => true,
                    (Some(sr), Some(dr)) => sr.signal != dr.signal || sr.active_high != dr.active_high,
                    (None, _) => false,
                };
                if !is_cdc && !is_rdc {
                    continue;
                }
                let kind = match (is_cdc, is_rdc) {
                    (true, true) => CrossingKind::CdcAndRdc,
                    (true, false) => CrossingKind::Cdc,
                    (false, true) => CrossingKind::Rdc,
                    (false, false) => continue,
                };
                // Structural 2-FF synchronizer recognition: direct capture `dst_st.next == src_st.out`
                // followed by a second flip-flop in the same destination clock domain capturing `dst_st.out`.
                let is_synchronized = dst_st.next == src_st.out
                    && self.states.iter().any(|stage2| {
                        stage2.id != dst_st.id && stage2.clock == Some(dst_clk) && stage2.next == dst_st.out
                    });
                analysis.crossings.push(DomainCrossing {
                    kind,
                    src_state: src_st.id,
                    src_name: src_st.name.clone(),
                    src_clock: Some(src_clk),
                    src_reset: src_st.async_reset,
                    dst_state: dst_st.id,
                    dst_name: dst_st.name.clone(),
                    dst_clock: Some(dst_clk),
                    dst_reset: dst_st.async_reset,
                    width: src_st.width,
                    is_synchronized,
                });
            }
        }
        analysis
    }

    /// Injects symbolic non-deterministic metastability multiplexers (`meta_sel ? prev_src : cur_src`)
    /// at qualifying CDC/RDC crossing boundaries so downstream model checkers (such as `sv-btor2`)
    /// explore both the previous and newly transitioning values on every crossing cycle.
    ///
    /// Same-domain consumers of each source register are unaffected; only the crossing destination
    /// register's next-state cone receives the metastability-injected value.
    pub fn inject_cdc_rdc_metastability(&mut self, cfg: &MetastabilityConfig) -> MetastabilityInjectionReport {
        let analysis = self.analyze_clock_reset_domains();
        let mut pending: Vec<(DomainCrossing, String, String, StateId)> = Vec::new();
        let mut idx = 0usize;

        for crossing in analysis.crossings {
            let want = match crossing.kind {
                CrossingKind::Cdc => cfg.inject_cdc,
                CrossingKind::Rdc => cfg.inject_rdc,
                CrossingKind::CdcAndRdc => cfg.inject_cdc || cfg.inject_rdc,
            };
            if !want {
                continue;
            }
            if cfg
                .exclude_states
                .iter()
                .any(|ex| ex == &crossing.dst_name || format!("{}.{ex}", self.top) == crossing.dst_name)
            {
                continue;
            }

            let src_st = self.states[crossing.src_state.0 as usize].clone();
            let dst_st = self.states[crossing.dst_state.0 as usize].clone();
            let Some(dst_clk) = dst_st.clock else { continue };

            // Allocate shadow register holding the previous sampled value of `src_st.out` in `dst`'s clock domain.
            let prev_name = format!("{}._meta_prev_{idx}", dst_st.name);
            let (prev_sid, prev_out) = self.alloc_state_out(crate::abstraction::StateSpec {
                name: prev_name,
                width: src_st.width,
                signed: src_st.signed,
                four_state: src_st.four_state,
                clock: Some(dst_clk),
                init: src_st.init.clone(),
                loc: dst_st.loc,
            });
            self.states[prev_sid.0 as usize].next = src_st.out;

            // Allocate 1-bit non-deterministic `AnySeq` selector input.
            let sel_name = format!("{}._meta_sel_{idx}", dst_st.name);
            let uid = self.undriven.len();
            let sel_vid = ValueId(self.values.len() as u32);
            self.values.push(ValueNode {
                id: sel_vid,
                width: 1,
                signed: false,
                four_state: false,
                kind: ValueKind::Undriven(uid),
                name: Some(sel_name.clone()),
                loc: dst_st.loc,
            });
            self.undriven.push(UndrivenSlice {
                signal: sel_name.clone(),
                hi: 0,
                lo: 0,
                value: sel_vid,
                loc: dst_st.loc,
                free: FreeKind::AnySeq,
            });

            // Build `meta_sel ? prev_out : src_st.out`.
            let mux_name = format!("{}._meta_mux_{idx}", dst_st.name);
            let mux_vid = ValueId(self.values.len() as u32);
            self.values.push(ValueNode {
                id: mux_vid,
                width: src_st.width,
                signed: src_st.signed,
                four_state: src_st.four_state,
                kind: ValueKind::Op { op: NetOp::Mux, args: vec![sel_vid, prev_out, src_st.out] },
                name: Some(mux_name.clone()),
                loc: dst_st.loc,
            });

            // Rewrite only `dst_st.next`'s combinational cone so same-domain readers of `src_st.out` stay clean.
            let cur_next = self.states[crossing.dst_state.0 as usize].next;
            let mut memo = HashMap::new();
            let new_next = self.clone_cone_subst(cur_next, src_st.out, mux_vid, &mut memo);
            self.states[crossing.dst_state.0 as usize].next = new_next;

            pending.push((crossing, sel_name, mux_name, prev_sid));
            idx += 1;
        }

        if pending.is_empty() {
            return MetastabilityInjectionReport::default();
        }
        self.toposort();

        let mut report = MetastabilityInjectionReport::default();
        for (crossing, sel_name, mux_name, prev_state) in pending {
            let select_input =
                self.undriven.iter().find(|u| u.signal == sel_name).map(|u| u.value).unwrap_or(ValueId(0));
            let mux_value = self
                .values
                .iter()
                .find(|v| v.name.as_deref() == Some(mux_name.as_str()))
                .map(|v| v.id)
                .unwrap_or(ValueId(0));
            report.injected.push(InjectedMetastability {
                crossing,
                select_input,
                select_name: sel_name,
                mux_value,
                prev_state,
            });
        }
        report
    }

    /// Clones the combinational cone rooted at `root`, substituting `target` with `replacement`
    /// using an explicit heap work-stack so arbitrarily deep cones never overflow the stack.
    fn clone_cone_subst(
        &mut self,
        root: ValueId,
        target: ValueId,
        replacement: ValueId,
        memo: &mut HashMap<ValueId, ValueId>,
    ) -> ValueId {
        if root == target {
            return replacement;
        }
        if let Some(&cached) = memo.get(&root) {
            return cached;
        }
        let mut stack: Vec<(ValueId, bool)> = vec![(root, false)];
        while let Some((cur, post)) = stack.pop() {
            if cur == target || memo.contains_key(&cur) {
                continue;
            }
            if !post {
                stack.push((cur, true));
                match &self.values[cur.0 as usize].kind {
                    ValueKind::Op { args, .. } => {
                        for &a in args.iter().rev() {
                            if a != target && !memo.contains_key(&a) {
                                stack.push((a, false));
                            }
                        }
                    }
                    ValueKind::MemRead { addr, .. } => {
                        let a = *addr;
                        if a != target && !memo.contains_key(&a) {
                            stack.push((a, false));
                        }
                    }
                    _ => {}
                }
            } else {
                let node = self.values[cur.0 as usize].clone();
                let new_id = match node.kind {
                    ValueKind::Op { op, args } => {
                        let mut changed = false;
                        let mut new_args = Vec::with_capacity(args.len());
                        for a in args {
                            let na = if a == target { replacement } else { memo.get(&a).copied().unwrap_or(a) };
                            if na != a {
                                changed = true;
                            }
                            new_args.push(na);
                        }
                        if !changed {
                            cur
                        } else {
                            let id = ValueId(self.values.len() as u32);
                            self.values.push(ValueNode {
                                id,
                                width: node.width,
                                signed: node.signed,
                                four_state: node.four_state,
                                kind: ValueKind::Op { op, args: new_args },
                                name: None,
                                loc: node.loc,
                            });
                            id
                        }
                    }
                    ValueKind::MemRead { mem, addr } => {
                        let na = if addr == target { replacement } else { memo.get(&addr).copied().unwrap_or(addr) };
                        if na == addr {
                            cur
                        } else {
                            let id = ValueId(self.values.len() as u32);
                            self.values.push(ValueNode {
                                id,
                                width: node.width,
                                signed: node.signed,
                                four_state: node.four_state,
                                kind: ValueKind::MemRead { mem, addr: na },
                                name: None,
                                loc: node.loc,
                            });
                            id
                        }
                    }
                    _ => cur,
                };
                memo.insert(cur, new_id);
            }
        }
        memo.get(&root).copied().unwrap_or(root)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::{lower_trees, LowerConfig};
    use sv_semantic::{CVal, Loc};

    #[test]
    fn clone_cone_subst_handles_deep_cone_iteratively() {
        let src = "\
module deep(input logic clk1, clk2, input logic d, output logic q2);
    logic q1;
    always_ff @(posedge clk1) q1 <= d;
    always_ff @(posedge clk2) q2 <= q1;
endmodule
";
        let tree = sv_syntax::parse_source(src, "deep.sv", Default::default());
        let mut nl = lower_trees(&[tree], &[], &[], &LowerConfig::default()).unwrap_netlist();
        // Build a 6,000-node combinational NOT chain between q1 and q2.next to exercise iterative cloning.
        let q1_out = nl.states.iter().find(|s| s.name.ends_with(".q1")).unwrap().out;
        let q2_idx = nl.states.iter().position(|s| s.name.ends_with(".q2")).unwrap();
        let mut cur = q1_out;
        let one = nl.push_const(CVal::new(1, false, 1), false, Loc::default());
        for _ in 0..6000 {
            cur = nl.push_op(NetOp::Xor, vec![cur, one], 1, false, false, Loc::default());
        }
        nl.states[q2_idx].next = cur;
        nl.toposort();

        let report = nl.inject_cdc_rdc_metastability(&MetastabilityConfig::default());
        assert_eq!(report.injected.len(), 1);
    }
}
