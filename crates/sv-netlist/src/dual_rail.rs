//! Opt-in pure `Netlist -> Netlist` dual-rail `(v, u)` 4-state lowering pass.
//!
//! [`lower_dual_rail`] transforms any [`Netlist`] (including one lowered with
//! [`crate::LowerConfig::allow_four_state_ops`] = `true` containing `$isunknown`,
//! `===`, `!==`, `==?`, `!=?`, and `'x`/`'z` constants) into a pure **2-state**
//! [`Netlist`] whose values all have `four_state == false` and use only 2-state
//! [`NetOp`]s, so downstream 2-state backends such as `sv-btor2::write` can emit
//! sound 4-state / X-propagation models directly.
//!
//! # Dual-Rail Encoding
//!
//! Every 4-state value `x` of width `W` is encoded as a pair `(x$v, x$u)` of
//! `W`-bit 2-state vectors matching [`sv_semantic::CVal`]'s `(v, u)` planes:
//!
//! | Bit4 | `v` | `u` | Meaning |
//! |------|-----|-----|---------|
//! | `0`  | `0` | `0` | Known logic `0` |
//! | `1`  | `1` | `0` | Known logic `1` |
//! | `X`  | `0` | `1` | Unknown / contention |
//! | `Z`  | `1` | `1` | High-impedance |
//!
//! When [`DualRailConfig::preserve_two_state`] is `true` (default), values with
//! `four_state == false` remain single-rail with an implicit zero unknown plane
//! (`u == 0`).

use sv_semantic::fx::FxMap;
use sv_semantic::{CVal, Int, Loc, SampledKind};

use crate::ir::{
    AsyncReset, BranchMux, BranchOrigin, BranchXMode, Check, ClockSpec, FreeKind, Liveness, MemId, MemWritePort,
    Memory, NetOp, Netlist, PortInput, PortOutput, SampledNode, State, StateId, TraceSignal, TristateBus,
    UndrivenSlice, ValueId, ValueKind, ValueNode, XSourceManifest,
};

/// Configuration controlling [`lower_dual_rail`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct DualRailConfig {
    /// How procedural `if` / `case` branch merges (and ternary `Mux` under [`BranchXMode::XMerge`])
    /// handle unknown (`X`/`Z`) selectors.
    pub branch_mode: BranchXMode,
    /// When `true` (default), signals and values declared 2-state (`four_state == false`)
    /// stay single-rail with an implicit zero unknown plane (`u == 0`).
    /// When `false`, every signal gets an explicit `(v, u)` rail pair.
    pub preserve_two_state: bool,
}

impl Default for DualRailConfig {
    fn default() -> Self {
        Self { branch_mode: BranchXMode::IeeeOptimistic, preserve_two_state: true }
    }
}

/// Pair of 2-state [`ValueId`]s representing a `(v, u)` dual-rail value in the output netlist.
/// `u == None` means the unknown mask is statically all-zero (`0`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct Rail {
    v: ValueId,
    u: Option<ValueId>,
}

/// Lowers `nl` into an equivalent pure 2-state [`Netlist`] using dual-rail `(v, u)` encoding.
pub fn lower_dual_rail(nl: &Netlist, cfg: &DualRailConfig) -> Netlist {
    let ctx = Lowerer::new(nl, *cfg);
    ctx.run()
}

/// Pre-allocated `SampledKind::Past` (depth > 0) work item wired in Pass 2.
struct DeferredPast {
    orig_si: usize,
    sv_idx: usize,
    su: Option<(usize, bool)>,
}

struct Lowerer<'a> {
    src: &'a Netlist,
    cfg: DualRailConfig,
    out: Netlist,
    /// Map from original `ValueId.0` to lowered `Rail`.
    rails: Vec<Option<Rail>>,
    /// Map from original `StateId.0` to `(state_v, Option<state_u>)`.
    state_map: Vec<(StateId, Option<StateId>)>,
    /// Map from original `MemId.0` to `(mem_v, Option<mem_u>)`.
    mem_map: Vec<(MemId, Option<MemId>)>,
    /// Pre-allocated `SampledKind::Past` (depth > 0) entries wired in Pass 2.
    deferred_past: Vec<DeferredPast>,
    /// Fast lookup of procedural [`BranchMux`] metadata by original `ValueId`.
    branch_map: FxMap<u32, BranchMux>,
    /// Cached zero constants by `(width, signed)`.
    zero_cache: FxMap<(u32, bool), ValueId>,
    /// Cached all-ones constants by `width`.
    ones_cache: FxMap<u32, ValueId>,
}

impl<'a> Lowerer<'a> {
    fn new(src: &'a Netlist, cfg: DualRailConfig) -> Self {
        let mut branch_map = FxMap::default();
        for &bm in &src.branch_muxes {
            branch_map.insert(bm.value.0, bm);
        }
        let out = Netlist {
            top: src.top.clone(),
            files: src.files.clone(),
            values: Vec::with_capacity(src.values.len() * 2),
            inputs: Vec::new(),
            outputs: Vec::new(),
            states: Vec::new(),
            memories: Vec::new(),
            sampled: Vec::new(),
            checks: Vec::new(),
            undriven: Vec::new(),
            traces: Vec::new(),
            tristate_buses: Vec::new(),
            sva_arena: src.sva_arena.clone(),
            properties: src.properties.clone(),
            prop_expr_values: vec![None; src.prop_expr_values.len()],
            prop_expr_values_clocked: Vec::with_capacity(src.prop_expr_values_clocked.len()),
            property_enables: vec![None; src.property_enables.len()],
            table_words: Vec::new(),
            property_names: src.property_names.clone(),
            property_checks: src.property_checks.clone(),
            liveness: Vec::new(),
            property_liveness: src.property_liveness.clone(),
            symbol_values: Vec::with_capacity(src.symbol_values.len()),
            branch_muxes: Vec::new(),
            x_sources: XSourceManifest::default(),
            abstractions: crate::abstraction::AbstractionManifest::default(),
        };
        Self {
            src,
            cfg,
            out,
            rails: vec![None; src.values.len()],
            state_map: Vec::with_capacity(src.states.len()),
            mem_map: Vec::with_capacity(src.memories.len()),
            deferred_past: Vec::new(),
            branch_map,
            zero_cache: FxMap::default(),
            ones_cache: FxMap::default(),
        }
    }

    fn needs_dual(&self, four_state: bool) -> bool {
        four_state || !self.cfg.preserve_two_state
    }

    fn run(mut self) -> Netlist {
        // Pass 0: pre-allocate states, memories, and sequential `$past(depth > 0)` boundaries.
        self.prealloc_states();
        self.prealloc_memories();
        self.prealloc_past_sampled();

        // Pass 1: lower every value in source topological order.
        for i in 0..self.src.values.len() {
            if self.rails[i].is_some() {
                continue;
            }
            let r = self.lower_value(ValueId(i as u32));
            self.rails[i] = Some(r);
        }

        // Pass 2: wire up deferred sequential edges (states, memories, `$past`).
        self.finish_states();
        self.finish_memories();
        self.finish_past_sampled();

        // Pass 3: lower outputs, checks, liveness, traces, table_words, tristates, SVA refs, symbols.
        self.lower_outputs();
        self.lower_checks();
        self.lower_liveness();
        self.lower_traces();
        self.lower_tristates();
        self.lower_sva_and_symbols();

        // Pass 4: topologically sort, compact dead temporaries, and refresh `x_sources`.
        self.out.toposort();
        self.out
    }

    // ---- output graph helpers (pure 2-state)

    fn push_value(&mut self, width: u32, signed: bool, kind: ValueKind, name: Option<String>, loc: Loc) -> ValueId {
        let id = ValueId(self.out.values.len() as u32);
        self.out.values.push(ValueNode { id, width, signed, four_state: false, kind, name, loc });
        id
    }

    fn const_cval(&self, id: ValueId) -> Option<&CVal> {
        match &self.out.values[id.0 as usize].kind {
            ValueKind::Const(c) => Some(c),
            _ => None,
        }
    }

    fn val_width(&self, id: ValueId) -> u32 {
        self.out.values[id.0 as usize].width
    }

    fn push_const(&mut self, cv: CVal, loc: Loc) -> ValueId {
        let w = cv.w.max(1);
        let s = cv.s;
        let clean = CVal::new(w, s, cv.bits_v());
        self.push_value(w, s, ValueKind::Const(clean), None, loc)
    }

    fn zero(&mut self, w: u32, signed: bool, loc: Loc) -> ValueId {
        if let Some(&id) = self.zero_cache.get(&(w, signed)) {
            return id;
        }
        let id = self.push_const(CVal::new(w, signed, 0), loc);
        self.zero_cache.insert((w, signed), id);
        id
    }

    fn ones(&mut self, w: u32, loc: Loc) -> ValueId {
        if let Some(&id) = self.ones_cache.get(&w) {
            return id;
        }
        let id = self.push_const(CVal::new(w, false, Int::from(-1)), loc);
        self.ones_cache.insert(w, id);
        id
    }

    fn is_const_zero(&self, id: ValueId) -> bool {
        self.const_cval(id).is_some_and(|c| c.bits_v().is_zero())
    }

    fn is_const_ones(&self, id: ValueId) -> bool {
        let w = self.val_width(id);
        self.const_cval(id).is_some_and(|c| c.bits_v() == Int::from(-1).trunc(w, false))
    }

    fn u_val(&mut self, r: Rail, w: u32, loc: Loc) -> ValueId {
        r.u.unwrap_or_else(|| self.zero(w, false, loc))
    }

    fn norm_u(&self, u: ValueId) -> Option<ValueId> {
        if self.is_const_zero(u) {
            None
        } else {
            Some(u)
        }
    }

    fn op(&mut self, op: NetOp, args: Vec<ValueId>, w: u32, signed: bool, loc: Loc) -> ValueId {
        self.push_value(w, signed, ValueKind::Op { op, args }, None, loc)
    }

    fn not(&mut self, a: ValueId, loc: Loc) -> ValueId {
        let w = self.val_width(a);
        if let Some(c) = self.const_cval(a).cloned() {
            return self.push_const(CVal::new(w, false, c.bits_v().not()), loc);
        }
        self.op(NetOp::Not, vec![a], w, false, loc)
    }

    fn and(&mut self, a: ValueId, b: ValueId, loc: Loc) -> ValueId {
        let w = self.val_width(a);
        if a == b {
            return a;
        }
        if self.is_const_zero(a) || self.is_const_zero(b) {
            return self.zero(w, false, loc);
        }
        if self.is_const_ones(a) {
            return b;
        }
        if self.is_const_ones(b) {
            return a;
        }
        if let (Some(ca), Some(cb)) = (self.const_cval(a).cloned(), self.const_cval(b).cloned()) {
            return self.push_const(CVal::new(w, false, ca.bits_v().and(&cb.bits_v())), loc);
        }
        self.op(NetOp::And, vec![a, b], w, false, loc)
    }

    fn or(&mut self, a: ValueId, b: ValueId, loc: Loc) -> ValueId {
        let w = self.val_width(a);
        if a == b {
            return a;
        }
        if self.is_const_ones(a) || self.is_const_ones(b) {
            return self.ones(w, loc);
        }
        if self.is_const_zero(a) {
            return b;
        }
        if self.is_const_zero(b) {
            return a;
        }
        if let (Some(ca), Some(cb)) = (self.const_cval(a).cloned(), self.const_cval(b).cloned()) {
            return self.push_const(CVal::new(w, false, ca.bits_v().or(&cb.bits_v())), loc);
        }
        self.op(NetOp::Or, vec![a, b], w, false, loc)
    }

    fn xor(&mut self, a: ValueId, b: ValueId, loc: Loc) -> ValueId {
        let w = self.val_width(a);
        if a == b {
            return self.zero(w, false, loc);
        }
        if self.is_const_zero(a) {
            return b;
        }
        if self.is_const_zero(b) {
            return a;
        }
        if let (Some(ca), Some(cb)) = (self.const_cval(a).cloned(), self.const_cval(b).cloned()) {
            return self.push_const(CVal::new(w, false, ca.bits_v().xor(&cb.bits_v())), loc);
        }
        self.op(NetOp::Xor, vec![a, b], w, false, loc)
    }

    fn eq2(&mut self, a: ValueId, b: ValueId, loc: Loc) -> ValueId {
        if a == b {
            return self.ones(1, loc);
        }
        if let (Some(ca), Some(cb)) = (self.const_cval(a).cloned(), self.const_cval(b).cloned()) {
            return self.push_const(CVal::new(1, false, i128::from(ca.bits_v() == cb.bits_v())), loc);
        }
        self.op(NetOp::Eq, vec![a, b], 1, false, loc)
    }

    fn red_or(&mut self, a: ValueId, loc: Loc) -> ValueId {
        if self.val_width(a) == 1 {
            return a;
        }
        if let Some(c) = self.const_cval(a).cloned() {
            return self.push_const(CVal::new(1, false, i128::from(!c.bits_v().is_zero())), loc);
        }
        self.op(NetOp::RedOr, vec![a], 1, false, loc)
    }

    fn mux2(&mut self, c: ValueId, t: ValueId, e: ValueId, w: u32, signed: bool, loc: Loc) -> ValueId {
        if t == e {
            return t;
        }
        if self.is_const_ones(c) {
            return t;
        }
        if self.is_const_zero(c) {
            return e;
        }
        self.op(NetOp::Mux, vec![c, t, e], w, signed, loc)
    }

    fn slice2(&mut self, a: ValueId, hi: u32, lo: u32, signed: bool, loc: Loc) -> ValueId {
        let aw = self.val_width(a);
        let rw = hi - lo + 1;
        if lo == 0 && hi + 1 == aw && self.out.values[a.0 as usize].signed == signed {
            return a;
        }
        self.op(NetOp::Slice { hi, lo }, vec![a], rw, signed, loc)
    }

    fn rail(&self, id: ValueId) -> Rail {
        self.rails[id.0 as usize].expect("topological order guarantees operand lowered")
    }

    fn any_unk(&mut self, r: Rail, loc: Loc) -> Option<ValueId> {
        let u = r.u?;
        let any = self.red_or(u, loc);
        self.norm_u(any)
    }

    /// 1-bit 4-state booleanization (`|x`):
    /// - `v = 1, u = 0` when any bit is a known `1`
    /// - `v = 0, u = 1` when no bit is a known `1` and at least one bit is `X`/`Z`
    /// - `v = 0, u = 0` when all bits are known `0`
    fn bool4(&mut self, r: Rail, loc: Loc) -> Rail {
        let w = self.val_width(r.v);
        match r.u {
            None => Rail { v: self.red_or(r.v, loc), u: None },
            Some(u) => {
                let not_u = self.not(u, loc);
                let known_ones = self.and(r.v, not_u, loc);
                let any_one = self.red_or(known_ones, loc);
                let any_u = self.red_or(u, loc);
                let not_one = self.not(any_one, loc);
                let res_u = self.and(not_one, any_u, loc);
                let _ = w;
                Rail { v: any_one, u: self.norm_u(res_u) }
            }
        }
    }

    /// 1-bit 2-state condition that is `1` iff `r` is known truthy (at least one known `1` bit).
    fn known_true_1b(&mut self, r: Rail, loc: Loc) -> ValueId {
        self.bool4(r, loc).v
    }

    fn map_clock(&mut self, c: ClockSpec, loc: Loc) -> ClockSpec {
        let sig = self.rail(c.signal).v;
        let iff = c.iff.map(|i| self.known_true_1b(self.rail(i), loc));
        ClockSpec { signal: sig, edge: c.edge, iff }
    }

    // ---- Pass 0: pre-allocation

    fn prealloc_states(&mut self) {
        for st in &self.src.states {
            let w = st.width;
            let dual = self.needs_dual(st.four_state);
            let dummy = ValueId(0);
            let sv_id = StateId(self.out.states.len() as u32);
            let v_name = if dual { format!("{}$v", st.name) } else { st.name.clone() };
            let out_v = self.push_value(w, st.signed, ValueKind::StateOut(sv_id), Some(v_name.clone()), st.loc);
            let init_v = match (&st.init, st.four_state && dual) {
                (Some(cv), _) => Some(CVal::new(w, st.signed, cv.bits_v())),
                (None, true) => Some(CVal::new(w, st.signed, 0)),
                (None, false) => None,
            };
            self.out.states.push(State {
                id: sv_id,
                name: v_name,
                width: w,
                signed: st.signed,
                four_state: false,
                clock: None,
                async_reset: None,
                latch_enable: None,
                model_step: st.model_step,
                init: init_v,
                next: dummy,
                out: out_v,
                loc: st.loc,
            });
            let (su_opt, out_u_opt) = if dual {
                let su_id = StateId(self.out.states.len() as u32);
                let u_name = format!("{}$u", st.name);
                let out_u = self.push_value(w, false, ValueKind::StateOut(su_id), Some(u_name.clone()), st.loc);
                let init_u = match &st.init {
                    Some(cv) => Some(CVal::new(w, false, cv.u.trunc(w, false))),
                    None if st.four_state => Some(CVal::new(w, false, Int::from(-1))),
                    None => Some(CVal::new(w, false, 0)),
                };
                self.out.states.push(State {
                    id: su_id,
                    name: u_name,
                    width: w,
                    signed: false,
                    four_state: false,
                    clock: None,
                    async_reset: None,
                    latch_enable: None,
                    model_step: st.model_step,
                    init: init_u,
                    next: dummy,
                    out: out_u,
                    loc: st.loc,
                });
                (Some(su_id), Some(out_u))
            } else {
                (None, None)
            };
            self.state_map.push((sv_id, su_opt));
            self.rails[st.out.0 as usize] = Some(Rail { v: out_v, u: out_u_opt });
        }
    }

    fn prealloc_memories(&mut self) {
        for mem in &self.src.memories {
            let dual = self.needs_dual(mem.four_state);
            let mv_id = MemId(self.out.memories.len() as u32);
            let v_name = if dual { format!("{}$v", mem.name) } else { mem.name.clone() };
            let init_v = mem.init.iter().map(|(i, c)| (*i, CVal::new(mem.width, mem.signed, c.bits_v()))).collect();
            let default_init_v = match (&mem.default_init, mem.four_state && dual) {
                (Some(cv), _) => Some(CVal::new(mem.width, mem.signed, cv.bits_v())),
                (None, true) => Some(CVal::new(mem.width, mem.signed, 0)),
                (None, false) => None,
            };
            self.out.memories.push(Memory {
                id: mv_id,
                name: v_name,
                width: mem.width,
                depth: mem.depth,
                lo_idx: mem.lo_idx,
                hi_idx: mem.hi_idx,
                signed: mem.signed,
                four_state: false,
                init: init_v,
                default_init: default_init_v,
                writes: Vec::new(),
                loc: mem.loc,
            });
            let mu_opt = if dual {
                let mu_id = MemId(self.out.memories.len() as u32);
                let u_name = format!("{}$u", mem.name);
                let init_u = mem
                    .init
                    .iter()
                    .map(|(i, c)| (*i, CVal::new(mem.width, false, c.u.trunc(mem.width, false))))
                    .collect();
                let default_init_u = match &mem.default_init {
                    Some(cv) => Some(CVal::new(mem.width, false, cv.u.trunc(mem.width, false))),
                    None if mem.four_state => Some(CVal::new(mem.width, false, Int::from(-1))),
                    None => Some(CVal::new(mem.width, false, 0)),
                };
                self.out.memories.push(Memory {
                    id: mu_id,
                    name: u_name,
                    width: mem.width,
                    depth: mem.depth,
                    lo_idx: mem.lo_idx,
                    hi_idx: mem.hi_idx,
                    signed: false,
                    four_state: false,
                    init: init_u,
                    default_init: default_init_u,
                    writes: Vec::new(),
                    loc: mem.loc,
                });
                Some(mu_id)
            } else {
                None
            };
            self.mem_map.push((mv_id, mu_opt));
        }
    }

    fn prealloc_past_sampled(&mut self) {
        for (si, sn) in self.src.sampled.iter().enumerate() {
            if sn.kind != SampledKind::Past || sn.depth == 0 {
                continue;
            }
            let vn = self.src.value(sn.out);
            let w = vn.width;
            let four = vn.four_state;
            let dual = self.needs_dual(four);
            let dummy = ValueId(0);

            let sv_idx = self.out.sampled.len();
            let out_v = self.push_value(w, vn.signed, ValueKind::Sampled(sv_idx), vn.name.clone(), sn.loc);
            self.out.sampled.push(SampledNode {
                kind: SampledKind::Past,
                expr: dummy,
                depth: sn.depth,
                clock: None,
                gate: None,
                out: out_v,
                loc: sn.loc,
            });

            let (su_opt, out_u_opt) = if dual {
                let su_idx = self.out.sampled.len();
                let u_name = vn.name.as_ref().map(|n| format!("{n}$u"));
                let raw_u = self.push_value(
                    w,
                    false,
                    ValueKind::Sampled(su_idx),
                    if four { None } else { u_name.clone() },
                    sn.loc,
                );
                self.out.sampled.push(SampledNode {
                    kind: SampledKind::Past,
                    expr: dummy,
                    depth: sn.depth,
                    clock: None,
                    gate: None,
                    out: raw_u,
                    loc: sn.loc,
                });
                // For 4-state `$past`, IEEE 1800-2023 §16.9.3 initializes history to `'x` (`v=0, u=all_1`).
                // Since 2-state `SampledKind::Past` initializes to `0`, invert the `$u` rail across the
                // shift register (`~past(~u)`) so pre-history reads `~0 = all_1` and post-history reads `u`.
                let out_u = if four {
                    let inv = self.not(raw_u, sn.loc);
                    self.out.values[inv.0 as usize].name = u_name;
                    inv
                } else {
                    raw_u
                };
                (Some((su_idx, four)), Some(out_u))
            } else {
                (None, None)
            };
            self.deferred_past.push(DeferredPast { orig_si: si, sv_idx, su: su_opt });
            self.rails[sn.out.0 as usize] = Some(Rail { v: out_v, u: out_u_opt });
        }
    }

    // ---- Pass 1: value lowering

    fn lower_value(&mut self, orig_id: ValueId) -> Rail {
        let vn = self.src.value(orig_id);
        let (w, s, four, loc) = (vn.width, vn.signed, vn.four_state, vn.loc);
        match &vn.kind {
            ValueKind::Input(pi) => {
                let inp = &self.src.inputs[*pi];
                let dual = self.needs_dual(inp.four_state);
                let v_idx = self.out.inputs.len();
                let v_name = if dual { format!("{}$v", inp.name) } else { inp.name.clone() };
                let v_val = self.push_value(w, s, ValueKind::Input(v_idx), Some(v_name.clone()), loc);
                self.out.inputs.push(PortInput {
                    name: v_name,
                    width: w,
                    signed: s,
                    four_state: false,
                    value: v_val,
                    loc: inp.loc,
                });
                let u_opt = if dual {
                    let u_idx = self.out.inputs.len();
                    let u_name = format!("{}$u", inp.name);
                    let u_val = self.push_value(w, false, ValueKind::Input(u_idx), Some(u_name.clone()), loc);
                    self.out.inputs.push(PortInput {
                        name: u_name,
                        width: w,
                        signed: false,
                        four_state: false,
                        value: u_val,
                        loc: inp.loc,
                    });
                    Some(u_val)
                } else {
                    None
                };
                Rail { v: v_val, u: u_opt }
            }
            ValueKind::Const(cv) => {
                let v_cv = CVal::new(w, s, cv.bits_v());
                let v_val = self.push_const(v_cv, loc);
                let u_int = cv.u.trunc(w, false);
                let u_opt = if u_int.is_zero() { None } else { Some(self.push_const(CVal::new(w, false, u_int), loc)) };
                Rail { v: v_val, u: u_opt }
            }
            ValueKind::StateOut(_) => unreachable!("pre-allocated in Pass 0"),
            ValueKind::Undriven(ui) => {
                let u_slice = &self.src.undriven[*ui];
                let dual = self.needs_dual(four);
                let v_idx = self.out.undriven.len();
                let v_sig = if dual { format!("{}$v", u_slice.signal) } else { u_slice.signal.clone() };
                let v_val = self.push_value(w, s, ValueKind::Undriven(v_idx), vn.name.clone(), loc);
                self.out.undriven.push(UndrivenSlice {
                    signal: v_sig,
                    hi: u_slice.hi,
                    lo: u_slice.lo,
                    value: v_val,
                    loc: u_slice.loc,
                    free: u_slice.free,
                });
                let u_opt = if !dual {
                    None
                } else if u_slice.free == FreeKind::Undriven {
                    // Plain undriven 4-state signal is guaranteed unknown (`X` or `Z`: `u == all_1`).
                    Some(self.ones(w, loc))
                } else {
                    let u_idx = self.out.undriven.len();
                    let u_sig = format!("{}$u", u_slice.signal);
                    let u_val = self.push_value(w, false, ValueKind::Undriven(u_idx), None, loc);
                    self.out.undriven.push(UndrivenSlice {
                        signal: u_sig,
                        hi: u_slice.hi,
                        lo: u_slice.lo,
                        value: u_val,
                        loc: u_slice.loc,
                        free: u_slice.free,
                    });
                    Some(u_val)
                };
                Rail { v: v_val, u: u_opt }
            }
            ValueKind::MemRead { mem, addr } => {
                let (mv, mu_opt) = self.mem_map[mem.0 as usize];
                let ar = self.rail(*addr);
                let rd_v = self.push_value(w, s, ValueKind::MemRead { mem: mv, addr: ar.v }, None, loc);
                let rd_u =
                    mu_opt.map(|mu| self.push_value(w, false, ValueKind::MemRead { mem: mu, addr: ar.v }, None, loc));
                if let Some(au) = self.any_unk(ar, loc) {
                    let z = self.zero(w, s, loc);
                    let ones = self.ones(w, loc);
                    let out_v = self.mux2(au, z, rd_v, w, s, loc);
                    let base_u = rd_u.unwrap_or_else(|| self.zero(w, false, loc));
                    let out_u = self.mux2(au, ones, base_u, w, false, loc);
                    Rail { v: out_v, u: self.norm_u(out_u) }
                } else {
                    Rail { v: rd_v, u: rd_u }
                }
            }
            ValueKind::Sampled(si) => self.lower_sampled(*si, orig_id),
            ValueKind::ClockEdge(clk) => {
                let mapped = self.map_clock(*clk, loc);
                let v = self.push_value(1, false, ValueKind::ClockEdge(mapped), vn.name.clone(), loc);
                Rail { v, u: None }
            }
            ValueKind::Op { op, args } => self.lower_op(orig_id, op, args, (w, s, four), loc),
        }
    }

    fn lower_sampled(&mut self, si: usize, _orig_id: ValueId) -> Rail {
        let sn = &self.src.sampled[si];
        let er = self.rail(sn.expr);
        let clk = sn.clock.map(|c| self.map_clock(c, sn.loc));
        let gate = sn.gate.map(|g| self.known_true_1b(self.rail(g), sn.loc));
        let loc = sn.loc;
        let ew = self.val_width(er.v);
        let expr_four = self.src.value(sn.expr).four_state;
        match sn.kind {
            SampledKind::Sampled => er,
            SampledKind::Past => {
                // Only `depth == 0` reaches here (`depth > 0` was pre-allocated).
                er
            }
            SampledKind::Rose | SampledKind::Fell => {
                if er.u.is_none() && !expr_four {
                    let idx = self.out.sampled.len();
                    let out = self.push_value(1, false, ValueKind::Sampled(idx), None, loc);
                    self.out.sampled.push(SampledNode {
                        kind: sn.kind,
                        expr: er.v,
                        depth: 1,
                        clock: clk,
                        gate,
                        out,
                        loc,
                    });
                    return Rail { v: out, u: None };
                }
                let eu = self.u_val(er, ew, loc);
                let lsb_v = self.slice2(er.v, 0, 0, false, loc);
                let lsb_u = self.slice2(eu, 0, 0, false, loc);
                let pv_idx = self.out.sampled.len();
                let pv = self.push_value(1, false, ValueKind::Sampled(pv_idx), None, loc);
                self.out.sampled.push(SampledNode {
                    kind: SampledKind::Past,
                    expr: lsb_v,
                    depth: 1,
                    clock: clk,
                    gate,
                    out: pv,
                    loc,
                });
                let pu_in = if expr_four { self.not(lsb_u, loc) } else { lsb_u };
                let pu_idx = self.out.sampled.len();
                let raw_pu = self.push_value(1, false, ValueKind::Sampled(pu_idx), None, loc);
                self.out.sampled.push(SampledNode {
                    kind: SampledKind::Past,
                    expr: pu_in,
                    depth: 1,
                    clock: clk,
                    gate,
                    out: raw_pu,
                    loc,
                });
                let pu = if expr_four { self.not(raw_pu, loc) } else { raw_pu };
                let not_lu = self.not(lsb_u, loc);
                let not_pu = self.not(pu, loc);
                let res = if sn.kind == SampledKind::Rose {
                    let now_is_1 = self.and(lsb_v, not_lu, loc);
                    let past_is_1 = self.and(pv, not_pu, loc);
                    let not_past_1 = self.not(past_is_1, loc);
                    self.and(not_past_1, now_is_1, loc)
                } else {
                    let not_lv = self.not(lsb_v, loc);
                    let not_pv = self.not(pv, loc);
                    let now_is_0 = self.and(not_lv, not_lu, loc);
                    let past_is_0 = self.and(not_pv, not_pu, loc);
                    let not_past_0 = self.not(past_is_0, loc);
                    self.and(not_past_0, now_is_0, loc)
                };
                Rail { v: res, u: None }
            }
            SampledKind::Stable | SampledKind::Changed => {
                if er.u.is_none() && !expr_four {
                    let idx = self.out.sampled.len();
                    let out = self.push_value(1, false, ValueKind::Sampled(idx), None, loc);
                    self.out.sampled.push(SampledNode {
                        kind: sn.kind,
                        expr: er.v,
                        depth: 1,
                        clock: clk,
                        gate,
                        out,
                        loc,
                    });
                    return Rail { v: out, u: None };
                }
                let eu = self.u_val(er, ew, loc);
                let pv_idx = self.out.sampled.len();
                let pv = self.push_value(ew, false, ValueKind::Sampled(pv_idx), None, loc);
                self.out.sampled.push(SampledNode {
                    kind: SampledKind::Past,
                    expr: er.v,
                    depth: 1,
                    clock: clk,
                    gate,
                    out: pv,
                    loc,
                });
                let pu_in = if expr_four { self.not(eu, loc) } else { eu };
                let pu_idx = self.out.sampled.len();
                let raw_pu = self.push_value(ew, false, ValueKind::Sampled(pu_idx), None, loc);
                self.out.sampled.push(SampledNode {
                    kind: SampledKind::Past,
                    expr: pu_in,
                    depth: 1,
                    clock: clk,
                    gate,
                    out: raw_pu,
                    loc,
                });
                let pu = if expr_four { self.not(raw_pu, loc) } else { raw_pu };
                let eq_v = self.eq2(er.v, pv, loc);
                let eq_u = self.eq2(eu, pu, loc);
                let stable = self.and(eq_v, eq_u, loc);
                let res = if sn.kind == SampledKind::Stable { stable } else { self.not(stable, loc) };
                Rail { v: res, u: None }
            }
        }
    }

    /// Lowers one [`NetOp`] node to its exact dual-rail `(v, u)` circuit over 2-state ops.
    fn lower_op(&mut self, orig_id: ValueId, op: &NetOp, args: &[ValueId], shape: (u32, bool, bool), loc: Loc) -> Rail {
        let (w, s, four) = shape;
        match op {
            // ---- Explicit 4-state operators (always lowered to pure 2-state NetOps)
            NetOp::IsUnknown => {
                let a = self.rail(args[0]);
                let res = self.any_unk(a, loc).unwrap_or_else(|| self.zero(1, false, loc));
                Rail { v: res, u: None }
            }
            NetOp::CaseEq | NetOp::CaseNeq => {
                let a = self.rail(args[0]);
                let b = self.rail(args[1]);
                let eq_v = self.eq2(a.v, b.v, loc);
                let eq_u = match (a.u, b.u) {
                    (None, None) => self.ones(1, loc),
                    (Some(au), None) => {
                        let any = self.red_or(au, loc);
                        self.not(any, loc)
                    }
                    (None, Some(bu)) => {
                        let any = self.red_or(bu, loc);
                        self.not(any, loc)
                    }
                    (Some(au), Some(bu)) => self.eq2(au, bu, loc),
                };
                let same = self.and(eq_v, eq_u, loc);
                let res = if matches!(op, NetOp::CaseEq) { same } else { self.not(same, loc) };
                Rail { v: res, u: None }
            }
            NetOp::WildEq { rhs } | NetOp::WildNeq { rhs } => {
                let a = self.rail(args[0]);
                let aw = self.val_width(a.v);
                let mask_int = rhs.u.not().trunc(aw, false);
                let is_eq = matches!(op, NetOp::WildEq { .. });
                if mask_int.is_zero() {
                    return Rail { v: if is_eq { self.ones(1, loc) } else { self.zero(1, false, loc) }, u: None };
                }
                let rhs_v_int = rhs.bits_v().and(&mask_int);
                let mask_c = self.push_const(CVal::new(aw, false, mask_int), loc);
                let rhs_vc = self.push_const(CVal::new(aw, false, rhs_v_int), loc);
                match a.u {
                    None => {
                        let masked = self.and(a.v, mask_c, loc);
                        let eq = self.eq2(masked, rhs_vc, loc);
                        let res = if is_eq { eq } else { self.not(eq, loc) };
                        Rail { v: res, u: None }
                    }
                    Some(au) => {
                        let not_au = self.not(au, loc);
                        let nonwild_known = self.and(mask_c, not_au, loc);
                        let diff_bits = self.xor(a.v, rhs_vc, loc);
                        let diff_known = self.and(diff_bits, nonwild_known, loc);
                        let any_diff = self.red_or(diff_known, loc);
                        let unk_nonwild_bits = self.and(au, mask_c, loc);
                        let lhs_unk = self.red_or(unk_nonwild_bits, loc);
                        let not_diff = self.not(any_diff, loc);
                        let res_u = self.and(not_diff, lhs_unk, loc);
                        let res_v = if is_eq {
                            let not_unk = self.not(lhs_unk, loc);
                            self.and(not_diff, not_unk, loc)
                        } else {
                            any_diff
                        };
                        Rail { v: res_v, u: self.norm_u(res_u) }
                    }
                }
            }
            NetOp::CastFourState { four_state } => {
                let a = self.rail(args[0]);
                if *four_state {
                    a
                } else {
                    match a.u {
                        None => Rail { v: a.v, u: None },
                        Some(au) => {
                            let not_u = self.not(au, loc);
                            let clean_v = self.and(a.v, not_u, loc);
                            Rail { v: clean_v, u: None }
                        }
                    }
                }
            }

            // ---- Bitwise operators (exact IEEE 1800-2023 §11.4.10 word-parallel)
            NetOp::Not => {
                let a = self.rail(args[0]);
                match a.u {
                    None => Rail { v: self.not(a.v, loc), u: None },
                    Some(au) => {
                        let nv = self.not(a.v, loc);
                        let nu = self.not(au, loc);
                        let rv = self.and(nv, nu, loc);
                        Rail { v: rv, u: Some(au) }
                    }
                }
            }
            NetOp::And => {
                let a = self.rail(args[0]);
                let b = self.rail(args[1]);
                self.bitwise_and4(a, b, w, loc)
            }
            NetOp::Or => {
                let a = self.rail(args[0]);
                let b = self.rail(args[1]);
                self.bitwise_or4(a, b, w, loc)
            }
            NetOp::Xor | NetOp::Xnor => {
                let a = self.rail(args[0]);
                let b = self.rail(args[1]);
                let raw = if matches!(op, NetOp::Xor) {
                    self.xor(a.v, b.v, loc)
                } else {
                    self.op(NetOp::Xnor, vec![a.v, b.v], w, s, loc)
                };
                match (a.u, b.u) {
                    (None, None) => Rail { v: raw, u: None },
                    _ => {
                        let au = self.u_val(a, w, loc);
                        let bu = self.u_val(b, w, loc);
                        let ru = self.or(au, bu, loc);
                        let not_ru = self.not(ru, loc);
                        let rv = self.and(raw, not_ru, loc);
                        Rail { v: rv, u: self.norm_u(ru) }
                    }
                }
            }

            // ---- Reduction operators
            NetOp::RedAnd => {
                let a = self.rail(args[0]);
                match a.u {
                    None => Rail { v: self.op(NetOp::RedAnd, vec![a.v], 1, false, loc), u: None },
                    Some(au) => {
                        let nav = self.not(a.v, loc);
                        let nau = self.not(au, loc);
                        let known_zeros = self.and(nav, nau, loc);
                        let any_zero = self.red_or(known_zeros, loc);
                        let any_u = self.red_or(au, loc);
                        let not_zero = self.not(any_zero, loc);
                        let not_u = self.not(any_u, loc);
                        let rv = self.and(not_zero, not_u, loc);
                        let ru = self.and(not_zero, any_u, loc);
                        Rail { v: rv, u: self.norm_u(ru) }
                    }
                }
            }
            NetOp::RedOr => {
                let a = self.rail(args[0]);
                self.bool4(a, loc)
            }
            NetOp::RedXor => {
                let a = self.rail(args[0]);
                let parity = self.op(NetOp::RedXor, vec![a.v], 1, false, loc);
                match self.any_unk(a, loc) {
                    None => Rail { v: parity, u: None },
                    Some(any_u) => {
                        let not_u = self.not(any_u, loc);
                        let rv = self.and(parity, not_u, loc);
                        Rail { v: rv, u: Some(any_u) }
                    }
                }
            }

            // ---- Logical operators (1-bit)
            NetOp::LogNot => {
                let a = self.bool4(self.rail(args[0]), loc);
                match a.u {
                    None => Rail { v: self.not(a.v, loc), u: None },
                    Some(au) => {
                        let nv = self.not(a.v, loc);
                        let nu = self.not(au, loc);
                        let rv = self.and(nv, nu, loc);
                        Rail { v: rv, u: Some(au) }
                    }
                }
            }
            NetOp::LogAnd => {
                let a = self.bool4(self.rail(args[0]), loc);
                let b = self.bool4(self.rail(args[1]), loc);
                self.bitwise_and4(a, b, 1, loc)
            }
            NetOp::LogOr => {
                let a = self.bool4(self.rail(args[0]), loc);
                let b = self.bool4(self.rail(args[1]), loc);
                self.bitwise_or4(a, b, 1, loc)
            }

            // ---- Arithmetic operators (any X/Z bit -> all_x)
            NetOp::Neg => {
                let a = self.rail(args[0]);
                let raw = self.op(NetOp::Neg, vec![a.v], w, s, loc);
                match self.any_unk(a, loc) {
                    None => Rail { v: raw, u: None },
                    Some(any_u) => self.gate_all_x(any_u, raw, w, s, loc),
                }
            }
            NetOp::Add | NetOp::Sub | NetOp::Mul => {
                let a = self.rail(args[0]);
                let b = self.rail(args[1]);
                let raw = self.op(op.clone(), vec![a.v, b.v], w, s, loc);
                match self.either_unk(a, b, loc) {
                    None => Rail { v: raw, u: None },
                    Some(any_u) => self.gate_all_x(any_u, raw, w, s, loc),
                }
            }
            NetOp::Pow => {
                let a = self.rail(args[0]);
                let b = self.rail(args[1]);
                match self.either_unk(a, b, loc) {
                    None => Rail { v: self.op(NetOp::Pow, vec![a.v, b.v], w, s, loc), u: None },
                    Some(any_u) if self.is_const_ones(any_u) => {
                        Rail { v: self.zero(w, s, loc), u: Some(self.ones(w, loc)) }
                    }
                    Some(any_u) => {
                        let raw = self.op(NetOp::Pow, vec![a.v, b.v], w, s, loc);
                        self.gate_all_x(any_u, raw, w, s, loc)
                    }
                }
            }
            NetOp::UDiv | NetOp::SDiv | NetOp::UMod | NetOp::SMod => {
                let a = self.rail(args[0]);
                let b = self.rail(args[1]);
                let raw = self.op(op.clone(), vec![a.v, b.v], w, s, loc);
                let any_u = self.either_unk(a, b, loc);
                if !four && self.cfg.preserve_two_state && any_u.is_none() {
                    return Rail { v: raw, u: None };
                }
                let z = self.zero(w, false, loc);
                let div_zero = self.eq2(b.v, z, loc);
                let fail_x = match any_u {
                    None => div_zero,
                    Some(u) => self.or(u, div_zero, loc),
                };
                self.gate_all_x(fail_x, raw, w, s, loc)
            }

            // ---- Shifts (unknown shift amount -> all_x; known shift amount shifts both planes
            // and canonicalizes Z -> X per IEEE 1800-2023 §11.4.10)
            NetOp::Shl | NetOp::LShr | NetOp::AShr => {
                let a = self.rail(args[0]);
                let b = self.rail(args[1]);
                let sh_v_raw = self.op(op.clone(), vec![a.v, b.v], w, s, loc);
                let sh_u = a.u.map(|au| self.op(op.clone(), vec![au, b.v], w, false, loc));
                let sh_v = match sh_u {
                    None => sh_v_raw,
                    Some(su) => {
                        let not_su = self.not(su, loc);
                        self.and(sh_v_raw, not_su, loc)
                    }
                };
                match self.any_unk(b, loc) {
                    None => Rail { v: sh_v, u: sh_u.and_then(|u| self.norm_u(u)) },
                    Some(b_unk) => {
                        let z = self.zero(w, s, loc);
                        let ones = self.ones(w, loc);
                        let rv = self.mux2(b_unk, z, sh_v, w, s, loc);
                        let base_u = sh_u.unwrap_or_else(|| self.zero(w, false, loc));
                        let ru = self.mux2(b_unk, ones, base_u, w, false, loc);
                        Rail { v: rv, u: self.norm_u(ru) }
                    }
                }
            }

            // ---- Logical equality (IEEE 1800-2023 §11.4.5):
            // A known bit mismatch (`~au & ~bu & (av ^ bv) != 0`) unambiguously resolves
            // `==` to `1'b0` and `!=` to `1'b1`; otherwise any X/Z bit makes the result `1'bx`.
            NetOp::Eq | NetOp::Neq => {
                let a = self.rail(args[0]);
                let b = self.rail(args[1]);
                if a.u.is_none() && b.u.is_none() {
                    let cmp = self.op(op.clone(), vec![a.v, b.v], 1, false, loc);
                    Rail { v: cmp, u: None }
                } else {
                    let aw = self.val_width(a.v);
                    let au = self.u_val(a, aw, loc);
                    let bu = self.u_val(b, aw, loc);
                    let unk_mask = self.or(au, bu, loc);
                    let both_known = self.not(unk_mask, loc);
                    let diff_bits = self.xor(a.v, b.v, loc);
                    let known_diff_bits = self.and(diff_bits, both_known, loc);
                    let zero = self.zero(aw, false, loc);
                    let has_known_diff = self.op(NetOp::Neq, vec![known_diff_bits, zero], 1, false, loc);
                    let any_u = self.op(NetOp::Neq, vec![unk_mask, zero], 1, false, loc);
                    let no_known_diff = self.not(has_known_diff, loc);
                    let ru = self.and(any_u, no_known_diff, loc);
                    let rv = if matches!(op, NetOp::Eq) {
                        let any_diff_or_unk = self.or(any_u, has_known_diff, loc);
                        self.not(any_diff_or_unk, loc)
                    } else {
                        has_known_diff
                    };
                    Rail { v: rv, u: self.norm_u(ru) }
                }
            }

            // ---- Relational comparisons (IEEE 1800-2023 §11.4.4: any X/Z bit -> 1'bx)
            NetOp::ULt | NetOp::SLt | NetOp::ULe | NetOp::SLe => {
                let a = self.rail(args[0]);
                let b = self.rail(args[1]);
                let cmp = self.op(op.clone(), vec![a.v, b.v], 1, false, loc);
                match self.either_unk(a, b, loc) {
                    None => Rail { v: cmp, u: None },
                    Some(any_u) => {
                        let not_u = self.not(any_u, loc);
                        let rv = self.and(cmp, not_u, loc);
                        Rail { v: rv, u: Some(any_u) }
                    }
                }
            }

            // ---- Mux (distinguishing ternary `Mux` vs procedural `BranchMux`)
            NetOp::Mux => self.lower_mux(orig_id, [args[0], args[1], args[2]], (w, s), loc),

            // ---- Structural vector ops (preserve `(v, u)` bit-for-bit, including `Z`)
            NetOp::Concat => {
                let parts: Vec<Rail> = args.iter().map(|&id| self.rail(id)).collect();
                let v_args: Vec<ValueId> = parts.iter().map(|r| r.v).collect();
                let rv = self.op(NetOp::Concat, v_args, w, s, loc);
                let any_u = parts.iter().any(|r| r.u.is_some());
                let ru = if any_u {
                    let u_args: Vec<ValueId> = parts
                        .iter()
                        .map(|&r| {
                            let pw = self.val_width(r.v);
                            self.u_val(r, pw, loc)
                        })
                        .collect();
                    Some(self.op(NetOp::Concat, u_args, w, false, loc))
                } else {
                    None
                };
                Rail { v: rv, u: ru.and_then(|u| self.norm_u(u)) }
            }
            NetOp::Slice { hi, lo } => {
                let a = self.rail(args[0]);
                let rv = self.slice2(a.v, *hi, *lo, s, loc);
                let ru = a.u.map(|au| self.slice2(au, *hi, *lo, false, loc)).and_then(|u| self.norm_u(u));
                Rail { v: rv, u: ru }
            }
            NetOp::ZeroExt { width } => {
                let a = self.rail(args[0]);
                let rv = self.op(NetOp::ZeroExt { width: *width }, vec![a.v], *width, s, loc);
                let ru =
                    a.u.map(|au| self.op(NetOp::ZeroExt { width: *width }, vec![au], *width, false, loc))
                        .and_then(|u| self.norm_u(u));
                Rail { v: rv, u: ru }
            }
            NetOp::SignExt { width } => {
                let a = self.rail(args[0]);
                let rv = self.op(NetOp::SignExt { width: *width }, vec![a.v], *width, s, loc);
                let ru =
                    a.u.map(|au| self.op(NetOp::SignExt { width: *width }, vec![au], *width, false, loc))
                        .and_then(|u| self.norm_u(u));
                Rail { v: rv, u: ru }
            }

            // ---- Bit-counting system functions (2-state outputs; only known `1` bits count)
            NetOp::CountOnes | NetOp::OneHot | NetOp::OneHot0 => {
                let a = self.rail(args[0]);
                let known_ones = match a.u {
                    None => a.v,
                    Some(au) => {
                        let nu = self.not(au, loc);
                        self.and(a.v, nu, loc)
                    }
                };
                let rv = self.op(op.clone(), vec![known_ones], w, s, loc);
                Rail { v: rv, u: None }
            }
        }
    }

    fn bitwise_and4(&mut self, a: Rail, b: Rail, w: u32, loc: Loc) -> Rail {
        if a.u.is_none() && b.u.is_none() {
            return Rail { v: self.and(a.v, b.v, loc), u: None };
        }
        let au = self.u_val(a, w, loc);
        let bu = self.u_val(b, w, loc);
        let nau = self.not(au, loc);
        let nbu = self.not(bu, loc);
        let nav = self.not(a.v, loc);
        let nbv = self.not(b.v, loc);
        let a0 = self.and(nav, nau, loc);
        let b0 = self.and(nbv, nbu, loc);
        let a1 = self.and(a.v, nau, loc);
        let b1 = self.and(b.v, nbu, loc);
        let known_zero = self.or(a0, b0, loc);
        let known_one = self.and(a1, b1, loc);
        let known_any = self.or(known_zero, known_one, loc);
        let ru = self.not(known_any, loc);
        Rail { v: known_one, u: self.norm_u(ru) }
    }

    fn bitwise_or4(&mut self, a: Rail, b: Rail, w: u32, loc: Loc) -> Rail {
        if a.u.is_none() && b.u.is_none() {
            return Rail { v: self.or(a.v, b.v, loc), u: None };
        }
        let au = self.u_val(a, w, loc);
        let bu = self.u_val(b, w, loc);
        let nau = self.not(au, loc);
        let nbu = self.not(bu, loc);
        let nav = self.not(a.v, loc);
        let nbv = self.not(b.v, loc);
        let a0 = self.and(nav, nau, loc);
        let b0 = self.and(nbv, nbu, loc);
        let a1 = self.and(a.v, nau, loc);
        let b1 = self.and(b.v, nbu, loc);
        let known_one = self.or(a1, b1, loc);
        let known_zero = self.and(a0, b0, loc);
        let known_any = self.or(known_one, known_zero, loc);
        let ru = self.not(known_any, loc);
        Rail { v: known_one, u: self.norm_u(ru) }
    }

    fn either_unk(&mut self, a: Rail, b: Rail, loc: Loc) -> Option<ValueId> {
        match (self.any_unk(a, loc), self.any_unk(b, loc)) {
            (None, None) => None,
            (Some(x), None) | (None, Some(x)) => Some(x),
            (Some(x), Some(y)) => {
                let both = self.or(x, y, loc);
                self.norm_u(both)
            }
        }
    }

    fn gate_all_x(&mut self, is_x: ValueId, raw_v: ValueId, w: u32, s: bool, loc: Loc) -> Rail {
        let z = self.zero(w, s, loc);
        let ones = self.ones(w, loc);
        let zu = self.zero(w, false, loc);
        let rv = self.mux2(is_x, z, raw_v, w, s, loc);
        let ru = self.mux2(is_x, ones, zu, w, false, loc);
        Rail { v: rv, u: self.norm_u(ru) }
    }

    /// Evaluates a `case` arm match condition under `TMerge` / `XMerge` X-propagation,
    /// re-interpreting exact `CaseEq` (emitted by `proc.rs` under default `allow_four_state_ops`)
    /// using partial-known-bit matching (definite `0` when any known bit disagrees, `X` when
    /// compatible on all known bits with at least one unknown bit, `1` when all bits known equal).
    fn lower_case_branch_cond(&mut self, orig_cond: ValueId, loc: Loc) -> Rail {
        match &self.src.value(orig_cond).kind {
            ValueKind::Op { op: NetOp::CaseEq, args } if args.len() == 2 => {
                let a = self.rail(args[0]);
                let b = self.rail(args[1]);
                self.case_partial_eq(a, b, loc)
            }
            ValueKind::Op { op: NetOp::LogOr, args } if args.len() == 2 => {
                let l = self.lower_case_branch_cond(args[0], loc);
                let r = self.lower_case_branch_cond(args[1], loc);
                self.bitwise_or4(l, r, 1, loc)
            }
            _ => self.bool4(self.rail(orig_cond), loc),
        }
    }

    fn case_partial_eq(&mut self, a: Rail, b: Rail, loc: Loc) -> Rail {
        let w = self.val_width(a.v);
        if a.u.is_none() && b.u.is_none() {
            return Rail { v: self.eq2(a.v, b.v, loc), u: None };
        }
        let au = self.u_val(a, w, loc);
        let bu = self.u_val(b, w, loc);
        let any_unk_bits = self.or(au, bu, loc);
        let known_both = self.not(any_unk_bits, loc);
        let diff = self.xor(a.v, b.v, loc);
        let diff_known = self.and(diff, known_both, loc);
        let any_diff = self.red_or(diff_known, loc);
        let any_unk = self.red_or(any_unk_bits, loc);
        let not_diff = self.not(any_diff, loc);
        let not_unk = self.not(any_unk, loc);
        let rv = self.and(not_diff, not_unk, loc);
        let ru = self.and(not_diff, any_unk, loc);
        Rail { v: rv, u: self.norm_u(ru) }
    }

    /// Lowers a ternary or procedural `BranchMux` according to [`DualRailConfig::branch_mode`].
    fn lower_mux(&mut self, orig_id: ValueId, args: [ValueId; 3], shape: (u32, bool), loc: Loc) -> Rail {
        let [c_orig, t_orig, e_orig] = args;
        let (w, s) = shape;
        let branch_info = self.branch_map.get(&orig_id.0).copied();
        let c = match branch_info {
            Some(bm) if bm.origin == BranchOrigin::Case && self.cfg.branch_mode != BranchXMode::IeeeOptimistic => {
                self.lower_case_branch_cond(c_orig, loc)
            }
            _ => self.bool4(self.rail(c_orig), loc),
        };
        let t = self.rail(t_orig);
        let e = self.rail(e_orig);

        let eff_mode = match branch_info {
            Some(_) => self.cfg.branch_mode,
            // Ternary `c ? t : e`: IEEE 1800-2023 §11.4.11 bitwise T-merge under
            // `IeeeOptimistic` / `TMerge`, conservative X-merge under `XMerge`.
            None => match self.cfg.branch_mode {
                BranchXMode::XMerge => BranchXMode::XMerge,
                BranchXMode::IeeeOptimistic | BranchXMode::TMerge => BranchXMode::TMerge,
            },
        };

        let sel_v = self.mux2(c.v, t.v, e.v, w, s, loc);
        let sel_u = if t.u.is_none() && e.u.is_none() {
            None
        } else {
            let tu = self.u_val(t, w, loc);
            let eu = self.u_val(e, w, loc);
            let mu = self.mux2(c.v, tu, eu, w, false, loc);
            self.norm_u(mu)
        };

        let Some(cu) = c.u else {
            return Rail { v: sel_v, u: sel_u };
        };

        match eff_mode {
            BranchXMode::IeeeOptimistic => {
                // `c.v` is already `known_one`: unknown selector evaluates as false (`else` branch).
                Rail { v: sel_v, u: sel_u }
            }
            BranchXMode::TMerge => {
                // Bitwise T-merge: `0/0 -> 0`, `1/1 -> 1`, else canonical `X = (0, 1)`.
                let tu = self.u_val(t, w, loc);
                let eu = self.u_val(e, w, loc);
                let u_or = self.or(tu, eu, loc);
                let diff = self.xor(t.v, e.v, loc);
                let tm_u = self.or(u_or, diff, loc);
                let not_tmu = self.not(tm_u, loc);
                let tm_v = self.and(t.v, not_tmu, loc);
                let rv = self.mux2(cu, tm_v, sel_v, w, s, loc);
                let base_u = sel_u.unwrap_or_else(|| self.zero(w, false, loc));
                let ru = self.mux2(cu, tm_u, base_u, w, false, loc);
                Rail { v: rv, u: self.norm_u(ru) }
            }
            BranchXMode::XMerge => {
                let z = self.zero(w, s, loc);
                let ones = self.ones(w, loc);
                let rv = self.mux2(cu, z, sel_v, w, s, loc);
                let base_u = sel_u.unwrap_or_else(|| self.zero(w, false, loc));
                let ru = self.mux2(cu, ones, base_u, w, false, loc);
                Rail { v: rv, u: self.norm_u(ru) }
            }
        }
    }

    // ---- Pass 2: finish deferred sequential links

    fn finish_states(&mut self) {
        for (idx, st) in self.src.states.iter().enumerate() {
            let (sv_id, su_opt) = self.state_map[idx];
            let clk = st.clock.map(|c| self.map_clock(c, st.loc));
            let le = st.latch_enable.map(|e| self.known_true_1b(self.rail(e), st.loc));
            let next_r = self.rail(st.next);
            let next_u = self.u_val(next_r, st.width, st.loc);

            let next_v = if su_opt.is_none() { self.coerce_two_state(next_r, st.loc) } else { next_r.v };
            let (ar_v, ar_u) = match st.async_reset {
                None => (None, None),
                Some(ar) => {
                    let sig_r = self.rail(ar.signal);
                    let val_r = self.rail(ar.value);
                    let (rst_sig, active_high) = match sig_r.u {
                        None => (sig_r.v, ar.active_high),
                        Some(su) => {
                            let not_su = self.not(su, st.loc);
                            let active = if ar.active_high {
                                self.and(sig_r.v, not_su, st.loc)
                            } else {
                                let nv = self.not(sig_r.v, st.loc);
                                self.and(nv, not_su, st.loc)
                            };
                            (active, true)
                        }
                    };
                    let val_v = if su_opt.is_none() { self.coerce_two_state(val_r, st.loc) } else { val_r.v };
                    let val_u = self.u_val(val_r, st.width, st.loc);
                    (
                        Some(AsyncReset { signal: rst_sig, active_high, value: val_v }),
                        Some(AsyncReset { signal: rst_sig, active_high, value: val_u }),
                    )
                }
            };

            {
                let sv = &mut self.out.states[sv_id.0 as usize];
                sv.clock = clk;
                sv.async_reset = ar_v;
                sv.latch_enable = le;
                sv.next = next_v;
            }
            if let Some(su_id) = su_opt {
                let su = &mut self.out.states[su_id.0 as usize];
                su.clock = clk;
                su.async_reset = ar_u;
                su.latch_enable = le;
                su.next = next_u;
            }
        }
    }

    /// Coerces a dual-rail value `(v, u)` to a 2-state value by masking `v & !u` so `Z = (1, 1)`
    /// converts to `0` per IEEE 1800-2023 §6.22.4 (matching `CastFourState { four_state: false }`).
    fn coerce_two_state(&mut self, r: Rail, loc: Loc) -> ValueId {
        match r.u {
            None => r.v,
            Some(nu) => {
                let not_u = self.not(nu, loc);
                self.and(r.v, not_u, loc)
            }
        }
    }

    fn finish_memories(&mut self) {
        for (idx, mem) in self.src.memories.iter().enumerate() {
            let (mv_id, mu_opt) = self.mem_map[idx];
            let mut v_writes = Vec::with_capacity(mem.writes.len());
            let mut u_writes = Vec::with_capacity(mem.writes.len());
            for wp in &mem.writes {
                let clk = wp.clock.map(|c| self.map_clock(c, wp.loc));
                let ar = self.rail(wp.addr);
                let dr = self.rail(wp.data);
                let en_known = self.known_true_1b(self.rail(wp.enable), wp.loc);
                let eff_en = match self.any_unk(ar, wp.loc) {
                    None => en_known,
                    Some(au) => {
                        let not_au = self.not(au, wp.loc);
                        self.and(en_known, not_au, wp.loc)
                    }
                };
                let data_v = if mu_opt.is_none() { self.coerce_two_state(dr, wp.loc) } else { dr.v };
                v_writes.push(MemWritePort { clock: clk, addr: ar.v, data: data_v, enable: eff_en, loc: wp.loc });
                if mu_opt.is_some() {
                    let du = self.u_val(dr, mem.width, wp.loc);
                    u_writes.push(MemWritePort { clock: clk, addr: ar.v, data: du, enable: eff_en, loc: wp.loc });
                }
            }
            self.out.memories[mv_id.0 as usize].writes = v_writes;
            if let Some(mu_id) = mu_opt {
                self.out.memories[mu_id.0 as usize].writes = u_writes;
            }
        }
    }

    fn finish_past_sampled(&mut self) {
        let items = std::mem::take(&mut self.deferred_past);
        for DeferredPast { orig_si, sv_idx, su: su_opt } in items {
            let sn = &self.src.sampled[orig_si];
            let er = self.rail(sn.expr);
            let ew = self.val_width(er.v);
            let clk = sn.clock.map(|c| self.map_clock(c, sn.loc));
            let gate = sn.gate.map(|g| self.known_true_1b(self.rail(g), sn.loc));
            self.out.sampled[sv_idx].expr = if su_opt.is_none() { self.coerce_two_state(er, sn.loc) } else { er.v };
            self.out.sampled[sv_idx].clock = clk;
            self.out.sampled[sv_idx].gate = gate;
            if let Some((su_idx, invert_u)) = su_opt {
                let eu = self.u_val(er, ew, sn.loc);
                self.out.sampled[su_idx].expr = if invert_u { self.not(eu, sn.loc) } else { eu };
                self.out.sampled[su_idx].clock = clk;
                self.out.sampled[su_idx].gate = gate;
            }
        }
    }

    // ---- Pass 3: top-level tables

    fn lower_outputs(&mut self) {
        for o in &self.src.outputs {
            let r = self.rail(o.value);
            if !self.needs_dual(o.four_state) {
                let val_v = self.coerce_two_state(r, o.loc);
                self.out.outputs.push(PortOutput {
                    name: o.name.clone(),
                    width: o.width,
                    signed: o.signed,
                    four_state: false,
                    value: val_v,
                    loc: o.loc,
                });
            } else {
                let uv = self.u_val(r, o.width, o.loc);
                self.out.outputs.push(PortOutput {
                    name: format!("{}$v", o.name),
                    width: o.width,
                    signed: o.signed,
                    four_state: false,
                    value: r.v,
                    loc: o.loc,
                });
                self.out.outputs.push(PortOutput {
                    name: format!("{}$u", o.name),
                    width: o.width,
                    signed: false,
                    four_state: false,
                    value: uv,
                    loc: o.loc,
                });
            }
        }
    }

    fn lower_checks(&mut self) {
        for c in &self.src.checks {
            let en = self.known_true_1b(self.rail(c.enable), c.loc);
            let ex = self.known_true_1b(self.rail(c.expr), c.loc);
            let clk = c.clock.map(|k| self.map_clock(k, c.loc));
            self.out.checks.push(Check {
                kind: c.kind,
                label: c.label.clone(),
                immediate: c.immediate,
                enable: en,
                expr: ex,
                clock: clk,
                loc: c.loc,
            });
        }
    }

    fn lower_liveness(&mut self) {
        for l in &self.src.liveness {
            let sig = self.known_true_1b(self.rail(l.signal), l.loc);
            let clk = self.map_clock(l.clock, l.loc);
            self.out.liveness.push(Liveness {
                label: l.label.clone(),
                assume: l.assume,
                signal: sig,
                clock: clk,
                raw_step: l.raw_step,
                loc: l.loc,
            });
        }
    }

    fn lower_trace_list(&mut self, list: &[TraceSignal]) -> Vec<TraceSignal> {
        let mut out = Vec::with_capacity(list.len());
        for tr in list {
            let r = self.rail(tr.value);
            if !self.needs_dual(tr.four_state) {
                let val_v = self.coerce_two_state(r, tr.loc);
                out.push(TraceSignal {
                    name: tr.name.clone(),
                    width: tr.width,
                    signed: tr.signed,
                    four_state: false,
                    value: val_v,
                    loc: tr.loc,
                });
            } else {
                let uv = self.u_val(r, tr.width, tr.loc);
                out.push(TraceSignal {
                    name: format!("{}$v", tr.name),
                    width: tr.width,
                    signed: tr.signed,
                    four_state: false,
                    value: r.v,
                    loc: tr.loc,
                });
                out.push(TraceSignal {
                    name: format!("{}$u", tr.name),
                    width: tr.width,
                    signed: false,
                    four_state: false,
                    value: uv,
                    loc: tr.loc,
                });
            }
        }
        out
    }

    fn lower_traces(&mut self) {
        self.out.traces = self.lower_trace_list(&self.src.traces);
        self.out.table_words = self.lower_trace_list(&self.src.table_words);
    }

    fn lower_tristates(&mut self) {
        for i in 0..self.src.tristate_buses.len() {
            let tb = &self.src.tristate_buses[i];
            let signal = tb.signal.clone();
            let (full_width, hi, lo, has_pull, is_top_inout, loc) =
                (tb.full_width, tb.hi, tb.lo, tb.has_pull, tb.is_top_inout, tb.loc);
            let any_en_r = self.rail(tb.any_enable);
            let conf_r = tb.conflict.map(|c| self.rail(c));
            let any_enable = self.coerce_two_state(any_en_r, loc);
            let conflict = conf_r.map(|r| self.coerce_two_state(r, loc));
            self.out.tristate_buses.push(TristateBus {
                signal,
                full_width,
                hi,
                lo,
                any_enable,
                conflict,
                has_pull,
                is_top_inout,
                loc,
            });
        }
    }

    fn lower_sva_and_symbols(&mut self) {
        for i in 0..self.src.prop_expr_values.len() {
            self.out.prop_expr_values[i] = self.src.prop_expr_values[i].map(|v| {
                let r = self.rail(v);
                self.coerce_two_state(r, Loc::default())
            });
        }
        for &(eid, clk_opt, v) in &self.src.prop_expr_values_clocked {
            let clk_m = clk_opt.map(|c| self.map_clock(c, Loc::default()));
            let r = self.rail(v);
            let vm = self.coerce_two_state(r, Loc::default());
            self.out.prop_expr_values_clocked.push((eid, clk_m, vm));
        }
        for i in 0..self.src.property_enables.len() {
            self.out.property_enables[i] = self.src.property_enables[i].map(|v| {
                let r = self.rail(v);
                self.known_true_1b(r, Loc::default())
            });
        }
        for &(sym, val) in &self.src.symbol_values {
            self.out.symbol_values.push((sym, self.rail(val).v));
        }
    }
}

/// Pure word-parallel 16-bit dual-rail bitwise NOT matching `Lowerer::lower_op` (`NetOp::Not`).
#[inline]
pub const fn dual_rail_not_u16(av: u16, au: u16) -> (u16, u16) {
    ((!av) & (!au), au)
}

/// Pure word-parallel 16-bit dual-rail bitwise AND matching `Lowerer::bitwise_and4`.
#[inline]
pub const fn dual_rail_and_u16(av: u16, au: u16, bv: u16, bu: u16) -> (u16, u16) {
    let a0 = (!av) & (!au);
    let b0 = (!bv) & (!bu);
    let a1 = av & (!au);
    let b1 = bv & (!bu);
    let known_zero = a0 | b0;
    let known_one = a1 & b1;
    let known_any = known_zero | known_one;
    (known_one, !known_any)
}

/// Pure word-parallel 16-bit dual-rail bitwise OR matching `Lowerer::bitwise_or4`.
#[inline]
pub const fn dual_rail_or_u16(av: u16, au: u16, bv: u16, bu: u16) -> (u16, u16) {
    let a0 = (!av) & (!au);
    let b0 = (!bv) & (!bu);
    let a1 = av & (!au);
    let b1 = bv & (!bu);
    let known_one = a1 | b1;
    let known_zero = a0 & b0;
    let known_any = known_one | known_zero;
    (known_one, !known_any)
}

/// Pure word-parallel 16-bit dual-rail bitwise XOR matching `Lowerer::lower_op` (`NetOp::Xor`).
#[inline]
pub const fn dual_rail_xor_u16(av: u16, au: u16, bv: u16, bu: u16) -> (u16, u16) {
    let ru = au | bu;
    let rv = (av ^ bv) & (!ru);
    (rv, ru)
}

/// Pure word-parallel 16-bit dual-rail branch mux matching `Lowerer::lower_mux` under
/// [`BranchXMode::IeeeOptimistic`], [`BranchXMode::TMerge`], and [`BranchXMode::XMerge`].
#[inline]
pub const fn dual_rail_mux_u16(
    cv: bool,
    cu: bool,
    tv: u16,
    tu: u16,
    ev: u16,
    eu: u16,
    mode: BranchXMode,
) -> (u16, u16) {
    // IEEE 4-state condition bool4: known truthy iff cv && !cu.
    let known_true = cv && !cu;
    let sel_v = if known_true { tv } else { ev };
    let sel_u = if known_true { tu } else { eu };
    if !cu {
        return (sel_v, sel_u);
    }
    match mode {
        BranchXMode::IeeeOptimistic => (sel_v, sel_u),
        BranchXMode::TMerge => {
            let tm_u = tu | eu | (tv ^ ev);
            let tm_v = tv & (!tm_u);
            (tm_v, tm_u)
        }
        BranchXMode::XMerge => (0, u16::MAX),
    }
}

#[cfg(kani)]
mod kani_proofs {
    use super::*;
    use crate::sec_miter::{eval_sec_mismatch_u16, SecComparisonMode};

    /// Proves bit-accurate IEEE 1800-2023 §11.4.10 4-state algebraic soundness for
    /// `dual_rail_not_u16`, `dual_rail_and_u16`, `dual_rail_or_u16`, and `dual_rail_xor_u16`
    /// across all symbolic 16-bit `(av, au, bv, bu)`:
    /// - Known `0` dominates AND (`0 & X == 0`, `0 & Z == 0`)
    /// - Known `1` dominates OR (`1 | X == 1`, `1 | Z == 1`)
    /// - Output unknown bits are always canonical `X = (0, 1)` (`rv & ru == 0`)
    /// - Exact De Morgan duality holds (`~(a & b) == (~a) | (~b)` and `~(a | b) == (~a) & (~b)`).
    #[kani::proof]
    #[kani::unwind(17)]
    fn kani_dual_rail_bitwise_ieee_soundness() {
        let av: u16 = kani::any();
        let au: u16 = kani::any();
        let bv: u16 = kani::any();
        let bu: u16 = kani::any();

        let (nv, nu) = dual_rail_not_u16(av, au);
        let (and_v, and_u) = dual_rail_and_u16(av, au, bv, bu);
        let (or_v, or_u) = dual_rail_or_u16(av, au, bv, bu);
        let (xor_v, xor_u) = dual_rail_xor_u16(av, au, bv, bu);

        // All bitwise outputs emit canonical X = (0, 1) (never Z = (1, 1)).
        assert_eq!(nv & nu, 0);
        assert_eq!(and_v & and_u, 0);
        assert_eq!(or_v & or_u, 0);
        assert_eq!(xor_v & xor_u, 0);

        // Exact De Morgan laws over 4-state dual-rail algebra.
        let (na_v, na_u) = dual_rail_not_u16(av, au);
        let (nb_v, nb_u) = dual_rail_not_u16(bv, bu);
        assert_eq!(dual_rail_not_u16(and_v, and_u), dual_rail_or_u16(na_v, na_u, nb_v, nb_u));
        assert_eq!(dual_rail_not_u16(or_v, or_u), dual_rail_and_u16(na_v, na_u, nb_v, nb_u));

        // Per-bit IEEE 1800-2023 truth-table check across all 16 bit lanes.
        let mut i = 0u32;
        while i < 16 {
            let a_is_0 = ((av >> i) & 1) == 0 && ((au >> i) & 1) == 0;
            let a_is_1 = ((av >> i) & 1) == 1 && ((au >> i) & 1) == 0;
            let b_is_0 = ((bv >> i) & 1) == 0 && ((bu >> i) & 1) == 0;
            let b_is_1 = ((bv >> i) & 1) == 1 && ((bu >> i) & 1) == 0;

            let av_o = (and_v >> i) & 1;
            let au_o = (and_u >> i) & 1;
            if a_is_0 || b_is_0 {
                assert_eq!((av_o, au_o), (0, 0));
            } else if a_is_1 && b_is_1 {
                assert_eq!((av_o, au_o), (1, 0));
            } else {
                assert_eq!((av_o, au_o), (0, 1));
            }

            let ov_o = (or_v >> i) & 1;
            let ou_o = (or_u >> i) & 1;
            if a_is_1 || b_is_1 {
                assert_eq!((ov_o, ou_o), (1, 0));
            } else if a_is_0 && b_is_0 {
                assert_eq!((ov_o, ou_o), (0, 0));
            } else {
                assert_eq!((ov_o, ou_o), (0, 1));
            }

            let xv_o = (xor_v >> i) & 1;
            let xu_o = (xor_u >> i) & 1;
            if (a_is_0 || a_is_1) && (b_is_0 || b_is_1) {
                assert_eq!(xu_o, 0);
                assert_eq!(xv_o, u16::from(a_is_1 != b_is_1));
            } else {
                assert_eq!((xv_o, xu_o), (0, 1));
            }
            i += 1;
        }
    }

    /// Proves branch X-propagation refinement ordering (`XMerge <= TMerge <= IeeeOptimistic`)
    /// under `SecComparisonMode::XAsDontCare` and exact known-selector agreement across all
    /// symbolic 16-bit branch operands.
    #[kani::proof]
    fn kani_dual_rail_mux_branch_x_refinement_lattice() {
        let cv: bool = kani::any();
        let cu: bool = kani::any();
        let tv_raw: u16 = kani::any();
        let tu: u16 = kani::any();
        let ev_raw: u16 = kani::any();
        let eu: u16 = kani::any();
        // Canonical 4-state branch operands (`v & u == 0`).
        let tv = tv_raw & !tu;
        let ev = ev_raw & !eu;

        let (opt_v, opt_u) = dual_rail_mux_u16(cv, cu, tv, tu, ev, eu, BranchXMode::IeeeOptimistic);
        let (tm_v, tm_u) = dual_rail_mux_u16(cv, cu, tv, tu, ev, eu, BranchXMode::TMerge);
        let (xm_v, xm_u) = dual_rail_mux_u16(cv, cu, tv, tu, ev, eu, BranchXMode::XMerge);

        if !cu {
            // Known selector: all modes agree identically.
            assert_eq!((opt_v, opt_u), (tm_v, tm_u));
            assert_eq!((tm_v, tm_u), (xm_v, xm_u));
        } else {
            // Unknown selector: XMerge over-approximates TMerge, and TMerge over-approximates IeeeOptimistic.
            assert_eq!(eval_sec_mismatch_u16(SecComparisonMode::XAsDontCare, xm_v, xm_u, tm_v, tm_u), 0);
            assert_eq!(eval_sec_mismatch_u16(SecComparisonMode::XAsDontCare, tm_v, tm_u, opt_v, opt_u), 0);
            // TMerge agrees with identical branches: if t == e, TMerge preserves t exactly.
            if tv == ev && tu == eu {
                assert_eq!((tm_v, tm_u), (tv, tu));
            }
        }
    }
}
