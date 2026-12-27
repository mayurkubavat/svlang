//! Graph transformation, synthesis, memory-blasting, formal-coverage, and
//! topological-compaction passes on [`Netlist`].
//!
//! # Architecture & Invariants
//!
//! - [`Netlist::visit_value_ids_mut`] / [`Netlist::visit_value_uses_mut`] are
//!   the single canonical traversal over every [`ValueId`] stored anywhere in
//!   [`Netlist`] (including `table_words`, `branch_muxes`, and
//!   `abstractions.entries`).
//! - [`Netlist::toposort`] performs an iterative heap-stack post-order DFS
//!   followed by a two-pass ID remap (assigning every new ID before rewriting
//!   any operand) and refreshes [`Netlist::x_sources`].
//! - [`Netlist::blast_memories`] expands eligible unpacked-array memories into
//!   constant ROM tables or explicit per-word flip-flops, sharing one
//!   address-compare/mux builder across both paths.

use sv_semantic::{BoundProperty, CVal, ElaboratedDesign, ExprArena, ExprId, Loc, SampledKind};

use crate::ir::{
    Check, CheckKind, ClockSpec, Edge, FreeKind, MemId, Memory, NetOp, Netlist, NetlistDiag, SampledNode, State,
    StateId, TraceSignal, UndrivenSlice, UndrivenXSource, UninitStateSource, ValueId, ValueKind, ValueNode,
    XConstSource, XSourceManifest,
};

/// Linear-time wildcard `*` glob match (each `*` matches zero or more bytes).
fn glob_match(pattern: &str, text: &str) -> bool {
    let p = pattern.as_bytes();
    let t = text.as_bytes();
    let (mut pi, mut ti) = (0usize, 0usize);
    let mut star_pi: Option<usize> = None;
    let mut star_ti = 0usize;
    while ti < t.len() {
        if pi < p.len() && p[pi] == b'*' {
            star_pi = Some(pi);
            pi += 1;
            star_ti = ti;
        } else if pi < p.len() && p[pi] == t[ti] {
            pi += 1;
            ti += 1;
        } else if let Some(sp) = star_pi {
            pi = sp + 1;
            star_ti += 1;
            ti = star_ti;
        } else {
            return false;
        }
    }
    while pi < p.len() && p[pi] == b'*' {
        pi += 1;
    }
    pi == p.len()
}

/// Returns `true` when hierarchical memory name `name` matches `pattern`:
/// - exact match (`"top.u_fifo.mem"`),
/// - dot-boundary suffix match (`".u_fifo.mem"` or `"u_fifo.mem"` matching `"top.u_fifo.mem"`), or
/// - wildcard `*` glob match (against the full name or any dot-delimited suffix when `pattern`
///   does not start with `*`).
pub(crate) fn memory_name_matches_pattern(name: &str, pattern: &str) -> bool {
    if pattern.is_empty() {
        return false;
    }
    if pattern.contains('*') {
        if let Some(sub) = pattern.strip_prefix('.') {
            return name.char_indices().any(|(i, c)| c == '.' && glob_match(sub, &name[i + 1..]));
        }
        if glob_match(pattern, name) {
            return true;
        }
        if !pattern.starts_with('*') {
            return name.char_indices().any(|(i, c)| c == '.' && glob_match(pattern, &name[i + 1..]));
        }
        return false;
    }
    if let Some(sub) = pattern.strip_prefix('.') {
        return !sub.is_empty()
            && name.ends_with(sub)
            && name.len() > sub.len()
            && name.as_bytes()[name.len() - sub.len() - 1] == b'.';
    }
    name == pattern
        || (name.ends_with(pattern)
            && name.len() > pattern.len()
            && name.as_bytes()[name.len() - pattern.len() - 1] == b'.')
}

impl Netlist {
    /// Recomputes [`Self::x_sources`] from [`Self::states`], [`Self::values`], and [`Self::undriven`].
    pub fn refresh_x_sources(&mut self) {
        let mut manifest = XSourceManifest::default();
        for st in &self.states {
            if st.four_state && st.init.as_ref().is_none_or(|c| !c.known()) {
                manifest.uninit_states.push(UninitStateSource {
                    state: st.id,
                    name: st.name.clone(),
                    width: st.width,
                    four_state: st.four_state,
                    is_latch: st.latch_enable.is_some(),
                    loc: st.loc,
                });
            }
        }
        for v in &self.values {
            if let ValueKind::Const(cv) = &v.kind {
                if !cv.known() {
                    let mut x_bits = 0u32;
                    let mut z_bits = 0u32;
                    for i in 0..v.width {
                        match cv.bit_state(i) {
                            sv_semantic::BitState::X => x_bits += 1,
                            sv_semantic::BitState::Z => z_bits += 1,
                            _ => {}
                        }
                    }
                    manifest.x_const_inputs.push(XConstSource {
                        value: v.id,
                        width: v.width,
                        x_bits,
                        z_bits,
                        loc: v.loc,
                    });
                }
            }
        }
        for (idx, u) in self.undriven.iter().enumerate() {
            if u.free == FreeKind::Undriven {
                manifest.undriven_inputs.push(UndrivenXSource {
                    undriven_idx: idx,
                    value: u.value,
                    signal: u.signal.clone(),
                    hi: u.hi,
                    lo: u.lo,
                    loc: u.loc,
                });
            }
        }
        self.x_sources = manifest;
    }

    /// Lowers all boolean, clock, and reset [`ExprId`]s referenced by an externally bound
    /// [`BoundProperty`] (such as one produced by `Compilation::bind_property_in_scope`) into
    /// [`Self::values`] in topological order.
    ///
    /// Returns `Ok(pairs)` mapping each lowered [`ExprId`] in `arena` to its topologically sorted
    /// [`ValueId`] in `self.values`. Note that calling this method may re-index [`Self::values`]
    /// (updating [`Self::prop_expr_values`], [`Self::symbol_values`], ports, states, and checks
    /// consistently). On error or unsupported construct, `self` is left unmodified and `Err(diags)`
    /// is returned.
    pub fn lower_external_property(
        &mut self,
        design: &ElaboratedDesign,
        arena: &ExprArena,
        prop: &BoundProperty,
        allow_four_state_ops: bool,
    ) -> Result<Vec<(ExprId, ValueId)>, Vec<NetlistDiag>> {
        crate::lower::lower_external_property_on_netlist(
            self,
            &[],
            design,
            arena,
            prop,
            allow_four_state_ops,
            crate::ir::IsUnknownMode::Reject,
        )
    }

    /// Like [`Self::lower_external_property`], additionally accepting the parsed CST `trees`
    /// so pure RTL package and module functions called inside `prop` can be inlined.
    pub fn lower_external_property_with_trees(
        &mut self,
        trees: &[sv_syntax::Tree],
        design: &ElaboratedDesign,
        arena: &ExprArena,
        prop: &BoundProperty,
        allow_four_state_ops: bool,
    ) -> Result<Vec<(ExprId, ValueId)>, Vec<NetlistDiag>> {
        crate::lower::lower_external_property_on_netlist(
            self,
            trees,
            design,
            arena,
            prop,
            allow_four_state_ops,
            crate::ir::IsUnknownMode::Reject,
        )
    }

    /// Like [`Self::lower_external_property_with_trees`], additionally accepting
    /// `isunknown_is_false` so 2-state lowering of `$isunknown` / `$countbits` matches
    /// [`crate::LowerConfig::isunknown_is_false`].
    pub fn lower_external_property_with_options(
        &mut self,
        trees: &[sv_syntax::Tree],
        design: &ElaboratedDesign,
        arena: &ExprArena,
        prop: &BoundProperty,
        allow_four_state_ops: bool,
        isunknown_is_false: bool,
    ) -> Result<Vec<(ExprId, ValueId)>, Vec<NetlistDiag>> {
        crate::lower::lower_external_property_on_netlist(
            self,
            trees,
            design,
            arena,
            prop,
            allow_four_state_ops,
            if isunknown_is_false { crate::ir::IsUnknownMode::AlwaysFalse } else { crate::ir::IsUnknownMode::Reject },
        )
    }

    /// Expands eligible [`Memory`] arrays with `depth as usize <= max_depth`:
    /// - Read-only memories (`writes.is_empty()`) expand into pure combinational mux trees over
    ///   [`Memory::init`] (and out-of-bounds default) with zero [`State`] registers.
    /// - Single-clock synchronous memories (where every [`crate::MemWritePort`] has `clock.is_some()` and
    ///   shares the exact same [`ClockSpec`]) expand into `depth` word [`State`] registers with
    ///   write-enable mux chains on `next` and read mux trees replacing [`ValueKind::MemRead`].
    /// - Memories with `depth as usize > max_depth`, unclocked write ports, or multi-clock write
    ///   ports remain in [`Self::memories`].
    ///
    /// Preserves the topological ordering of [`Self::values`] and remaps [`Self::prop_expr_values`]
    /// and [`Self::symbol_values`].
    pub fn blast_memories(&mut self, max_depth: usize) {
        self.blast_memories_with_options(max_depth, None, &[]);
    }

    /// Like [`Self::blast_memories`], additionally enforcing an optional total bit budget
    /// `max_bits` (`depth.saturating_mul(width) <= max_bits`) and skipping any memory whose
    /// hierarchical name matches an entry in `exclude` (exact match, dot-suffix, or `*` glob).
    pub fn blast_memories_with_options(&mut self, max_depth: usize, max_bits: Option<usize>, exclude: &[String]) {
        enum BlastedMem {
            Kept(MemId),
            Rom {
                width: u32,
                depth: u32,
                signed: bool,
                four_state: bool,
                init: Vec<(u32, CVal)>,
                default_init: Option<CVal>,
            },
            Regs {
                depth: u32,
                outs: Vec<ValueId>,
            },
        }

        let can_blast = |m: &Memory| -> bool {
            if (m.depth as usize) > max_depth {
                return false;
            }
            if let Some(limit) = max_bits {
                if u64::from(m.depth).saturating_mul(u64::from(m.width)) > limit as u64 {
                    return false;
                }
            }
            if exclude.iter().any(|pat| memory_name_matches_pattern(&m.name, pat)) {
                return false;
            }
            if m.writes.is_empty() {
                return true;
            }
            let Some(first_clk) = m.writes[0].clock else {
                return false;
            };
            m.writes.iter().all(|wp| wp.clock == Some(first_clk))
        };

        if !self.memories.iter().any(can_blast) {
            return;
        }

        let mut actions: Vec<Option<BlastedMem>> = (0..self.memories.len()).map(|_| None).collect();
        let mut kept_memories: Vec<Memory> = Vec::new();

        let old_memories = std::mem::take(&mut self.memories);
        for mem in old_memories {
            let mid_idx = mem.id.0 as usize;
            if !can_blast(&mem) {
                let new_id = MemId(kept_memories.len() as u32);
                actions[mid_idx] = Some(BlastedMem::Kept(new_id));
                let mut m = mem;
                m.id = new_id;
                kept_memories.push(m);
                continue;
            }

            if mem.writes.is_empty() {
                // Each word under the name of its array element, so that a property bound
                // after lowering can still read `mem[i]` (kept apart from the traces: a
                // table of constants is not a waveform).
                for w_idx in 0..mem.depth {
                    let cv = mem
                        .init
                        .iter()
                        .find(|(i, _)| *i == w_idx)
                        .map(|(_, c)| c.clone())
                        .or_else(|| mem.default_init.clone())
                        .unwrap_or_else(|| {
                            if mem.four_state {
                                CVal::all_x(mem.width, mem.signed)
                            } else {
                                CVal::new(mem.width, mem.signed, 0)
                            }
                        });
                    let value = self.push_const(cv, mem.four_state, mem.loc);
                    self.table_words.push(TraceSignal {
                        name: format!("{}[{}]", mem.name, mem.lo_idx + i128::from(w_idx)),
                        width: mem.width,
                        signed: mem.signed,
                        four_state: mem.four_state,
                        value,
                        loc: mem.loc,
                    });
                }
                actions[mid_idx] = Some(BlastedMem::Rom {
                    width: mem.width,
                    depth: mem.depth,
                    signed: mem.signed,
                    four_state: mem.four_state,
                    init: mem.init,
                    default_init: mem.default_init,
                });
                continue;
            }

            let clk = mem.writes[0].clock;
            let req_addr_w = crate::expr_lower::addr_bits(mem.depth);
            let mut outs = Vec::with_capacity(mem.depth as usize);
            for w_idx in 0..mem.depth {
                let state_id = StateId(self.states.len() as u32);
                let out_val = ValueId(self.values.len() as u32);
                let word_name = format!("{}[{}]", mem.name, mem.lo_idx + (w_idx as i128));
                self.values.push(ValueNode {
                    id: out_val,
                    width: mem.width,
                    signed: mem.signed,
                    four_state: mem.four_state,
                    kind: ValueKind::StateOut(state_id),
                    name: Some(word_name.clone()),
                    loc: mem.loc,
                });

                let mut cur = out_val;
                for wp in &mem.writes {
                    let wp_addr_node = self.value(wp.addr);
                    let addr_w = wp_addr_node.width;
                    let addr_four = wp_addr_node.four_state;
                    let cmp_w = addr_w.max(req_addr_w);
                    let addr_cmp = if addr_w < cmp_w {
                        self.push_op(NetOp::ZeroExt { width: cmp_w }, vec![wp.addr], cmp_w, false, addr_four, wp.loc)
                    } else {
                        wp.addr
                    };
                    let idx_const = self.push_const(CVal::new(cmp_w, false, w_idx as i128), false, wp.loc);
                    let eq_val = self.push_op(NetOp::Eq, vec![addr_cmp, idx_const], 1, false, addr_four, wp.loc);
                    let en_four = self.value(wp.enable).four_state;
                    let hit_four = en_four || addr_four;
                    let hit_raw = self.push_op(NetOp::And, vec![wp.enable, eq_val], 1, false, hit_four, wp.loc);
                    // IEEE 1800-2023 §7.4.6: writing with an X/Z address or write-enable is a no-op.
                    // Coerce `hit` to 2-state (`v & !u`, `u = 0`) so unknown addresses/enables never
                    // trigger 4-state T-merge/X-merge corruption on untouched words under `lower_dual_rail`.
                    let hit = self.push_op(
                        NetOp::CastFourState { four_state: false },
                        vec![hit_raw],
                        1,
                        false,
                        false,
                        wp.loc,
                    );
                    let data_four = self.value(wp.data).four_state;
                    let cur_four = self.value(cur).four_state;
                    let mux_four = mem.four_state || data_four || cur_four;
                    cur = self.push_op(NetOp::Mux, vec![hit, wp.data, cur], mem.width, mem.signed, mux_four, wp.loc);
                }
                if !mem.four_state && self.value(cur).four_state {
                    cur = self.push_op(
                        NetOp::CastFourState { four_state: false },
                        vec![cur],
                        mem.width,
                        mem.signed,
                        false,
                        mem.loc,
                    );
                }

                let init_cv = mem
                    .init
                    .iter()
                    .find(|(i, _)| *i == w_idx)
                    .map(|(_, c)| c.clone())
                    .or_else(|| mem.default_init.clone());
                // Named like an element of the array, so that a property bound after
                // lowering can still read `mem[i]`.
                self.traces.push(TraceSignal {
                    name: word_name.clone(),
                    width: mem.width,
                    signed: mem.signed,
                    four_state: mem.four_state,
                    value: out_val,
                    loc: mem.loc,
                });
                self.states.push(State {
                    id: state_id,
                    name: word_name,
                    width: mem.width,
                    signed: mem.signed,
                    four_state: mem.four_state,
                    clock: clk,
                    async_reset: None,
                    latch_enable: None,
                    model_step: false,
                    init: init_cv,
                    next: cur,
                    out: out_val,
                    loc: mem.loc,
                });
                outs.push(out_val);
            }
            actions[mid_idx] = Some(BlastedMem::Regs { depth: mem.depth, outs });
        }
        self.memories = kept_memories;

        let orig_len = self.values.len();
        for vi in 0..orig_len {
            let (mid_opt, addr_val, vw, vs, v4, vloc) = match &self.values[vi].kind {
                ValueKind::MemRead { mem, addr } => (
                    Some(*mem),
                    *addr,
                    self.values[vi].width,
                    self.values[vi].signed,
                    self.values[vi].four_state,
                    self.values[vi].loc,
                ),
                _ => (None, ValueId(0), 0, false, false, Loc::default()),
            };
            let Some(mid) = mid_opt else { continue };
            let Some(action) = actions[mid.0 as usize].as_ref() else { continue };
            match action {
                BlastedMem::Kept(new_mid) => {
                    self.values[vi].kind = ValueKind::MemRead { mem: *new_mid, addr: addr_val };
                }
                BlastedMem::Rom { width, depth, signed, four_state, init, default_init } => {
                    let (mw, md, ms, m4) = (*width, *depth, *signed, *four_state);
                    let init_clone = init.clone();
                    let def_clone = default_init.clone();
                    let mut word_vals = Vec::with_capacity(md as usize);
                    for k in 0..md {
                        let cv = init_clone
                            .iter()
                            .find(|(idx, _)| *idx == k)
                            .map(|(_, c)| c.clone())
                            .or_else(|| def_clone.clone())
                            .unwrap_or_else(|| if m4 { CVal::all_x(mw, ms) } else { CVal::new(mw, ms, 0) });
                        word_vals.push(self.push_const(cv, m4, vloc));
                    }
                    let acc = self.mux_blasted_mem_read(addr_val, md, &word_vals, (vw, vs, v4), vloc);
                    self.values[vi].kind = self.values[acc.0 as usize].kind.clone();
                }
                BlastedMem::Regs { depth, outs } => {
                    let md = *depth;
                    let outs_clone = outs.clone();
                    let acc = self.mux_blasted_mem_read(addr_val, md, &outs_clone, (vw, vs, v4), vloc);
                    self.values[vi].kind = self.values[acc.0 as usize].kind.clone();
                }
            }
        }

        self.toposort();
    }

    /// Abstracts variable-by-variable multiplier, divider, and modulo operations (`*`, `/`, `%`)
    /// whose result or operand bit width is `>= min_width` into unconstrained [`FreeKind::Cut`]
    /// values (`elaborate -bbox_mul`). Returns the number of arithmetic cones boxed.
    pub fn black_box_multipliers(&mut self, min_width: u32) -> usize {
        let mut boxed = 0usize;
        for vi in 0..self.values.len() {
            let should_box = match &self.values[vi].kind {
                ValueKind::Op { op: NetOp::Mul | NetOp::UDiv | NetOp::SDiv | NetOp::UMod | NetOp::SMod, args } => {
                    let max_w = self.values[vi].width.max(args.iter().map(|&a| self.value(a).width).max().unwrap_or(0));
                    max_w >= min_width && args.iter().all(|&a| !matches!(self.value(a).kind, ValueKind::Const(_)))
                }
                _ => false,
            };
            if !should_box {
                continue;
            }
            let uid = self.undriven.len();
            let sig = self.values[vi].name.clone().unwrap_or_else(|| format!("{}._bbox_mul_{boxed}", self.top));
            let w = self.values[vi].width;
            let vid = self.values[vi].id;
            let loc = self.values[vi].loc;
            self.undriven.push(UndrivenSlice {
                signal: sig.clone(),
                hi: w - 1,
                lo: 0,
                value: vid,
                loc,
                free: FreeKind::Cut,
            });
            self.abstractions.entries.push(crate::abstraction::AbstractionEntry {
                kind: crate::abstraction::AbstractionKind::ArithBlackBox,
                target: sig.clone(),
                width: w,
                cut_values: vec![vid],
                sound_over_approx: true,
            });
            self.values[vi].kind = ValueKind::Undriven(uid);
            if self.values[vi].name.is_none() {
                self.values[vi].name = Some(sig);
            }
            boxed += 1;
        }
        if boxed > 0 {
            self.toposort();
        }
        boxed
    }

    /// Abstracts [`Memory`] arrays with `(depth as usize) >= min_words` by replacing all of their
    /// [`ValueKind::MemRead`] ports with unconstrained [`FreeKind::Cut`] values and removing the
    /// boxed memories (`elaborate -bbox_a`). Returns the number of memories boxed.
    pub fn black_box_memories(&mut self, min_words: usize) -> usize {
        self.black_box_memories_with_limits(Some(min_words), None)
    }

    /// Abstracts [`Memory`] arrays meeting either threshold — `min_words` (`depth >= min_words`)
    /// or `min_bits` (`depth.saturating_mul(width) >= min_bits`) — by replacing all of their
    /// [`ValueKind::MemRead`] ports with unconstrained [`FreeKind::Cut`] values and removing the
    /// boxed memories. Returns the number of memories boxed.
    pub fn black_box_memories_with_limits(&mut self, min_words: Option<usize>, min_bits: Option<usize>) -> usize {
        let should_box = |m: &Memory| -> bool {
            min_words.is_some_and(|w| (m.depth as usize) >= w)
                || min_bits.is_some_and(|b| u64::from(m.depth).saturating_mul(u64::from(m.width)) >= b as u64)
        };
        if !self.memories.iter().any(should_box) {
            return 0;
        }
        let mut remap: Vec<Option<MemId>> = vec![None; self.memories.len()];
        let mut mem_names: Vec<String> = vec![String::new(); self.memories.len()];
        let mut mem_widths: Vec<u32> = vec![0; self.memories.len()];
        let mut mem_cuts: Vec<Vec<ValueId>> = vec![Vec::new(); self.memories.len()];
        let mut kept: Vec<Memory> = Vec::new();
        let mut boxed = 0usize;
        for mut mem in std::mem::take(&mut self.memories) {
            let idx = mem.id.0 as usize;
            mem_names[idx] = mem.name.clone();
            mem_widths[idx] = mem.width;
            if should_box(&mem) {
                boxed += 1;
            } else {
                let new_id = MemId(kept.len() as u32);
                mem.id = new_id;
                remap[idx] = Some(new_id);
                kept.push(mem);
            }
        }
        self.memories = kept;

        let mut read_k = 0usize;
        for vi in 0..self.values.len() {
            let mem_idx = match &mut self.values[vi].kind {
                ValueKind::MemRead { mem, .. } => {
                    let old = mem.0 as usize;
                    if let Some(new_mid) = remap[old] {
                        *mem = new_mid;
                        None
                    } else {
                        Some(old)
                    }
                }
                _ => None,
            };
            let Some(old_idx) = mem_idx else { continue };
            let uid = self.undriven.len();
            let sig =
                self.values[vi].name.clone().unwrap_or_else(|| format!("{}._bbox_rd_{read_k}", mem_names[old_idx]));
            read_k += 1;
            let w = self.values[vi].width;
            let vid = self.values[vi].id;
            let loc = self.values[vi].loc;
            self.undriven.push(UndrivenSlice {
                signal: sig.clone(),
                hi: w - 1,
                lo: 0,
                value: vid,
                loc,
                free: FreeKind::Cut,
            });
            mem_cuts[old_idx].push(vid);
            self.values[vi].kind = ValueKind::Undriven(uid);
            if self.values[vi].name.is_none() {
                self.values[vi].name = Some(sig);
            }
        }
        for (old_idx, cuts) in mem_cuts.into_iter().enumerate() {
            if remap[old_idx].is_none() && !cuts.is_empty() {
                self.abstractions.entries.push(crate::abstraction::AbstractionEntry {
                    kind: crate::abstraction::AbstractionKind::MemoryAbstract(
                        crate::abstraction::MemoryAbstractMode::UnconstrainedRead,
                    ),
                    target: mem_names[old_idx].clone(),
                    width: mem_widths[old_idx],
                    cut_values: cuts,
                    sound_over_approx: true,
                });
            }
        }
        self.toposort();
        boxed
    }

    fn alloc_post_reset_gate(&mut self, skip_cycles: u32) -> ValueId {
        let mut gate = self.push_const(CVal::new(1, false, 1), false, Loc::default());
        if skip_cycles == 0 {
            return gate;
        }
        let clk = self
            .states
            .iter()
            .find_map(|s| s.clock)
            .or_else(|| self.checks.iter().find_map(|c| c.clock))
            .or_else(|| self.inputs.first().map(|p| ClockSpec::simple(p.value, Edge::Posedge)));
        let Some(clock) = clk else {
            return gate;
        };
        for step in 0..skip_cycles {
            let sid = StateId(self.states.len() as u32);
            let out_val = ValueId(self.values.len() as u32);
            let name = format!("{}._cov_post_reset_{step}", self.top);
            self.values.push(ValueNode {
                id: out_val,
                width: 1,
                signed: false,
                four_state: false,
                kind: ValueKind::StateOut(sid),
                name: Some(name.clone()),
                loc: Loc::default(),
            });
            self.states.push(State {
                id: sid,
                name,
                width: 1,
                signed: false,
                four_state: false,
                clock: Some(clock),
                async_reset: None,
                latch_enable: None,
                model_step: false,
                init: Some(CVal::new(1, false, 0)),
                next: gate,
                out: out_val,
                loc: Loc::default(),
            });
            gate = out_val;
        }
        gate
    }

    /// Synthesizes paired true/false [`CheckKind::Cover`] targets (`<top>._cov_branch_<k>_true`
    /// and `<top>._cov_branch_<k>_false`) on every source-located non-constant [`NetOp::Mux`]
    /// condition in the netlist (`check_cov -type branch`), gated off for the first `skip_steps`
    /// model steps when a reset sequence is active. Returns the number of covers added.
    pub fn add_branch_covers(&mut self, skip_steps: u32) -> usize {
        let mut candidates: Vec<(ValueId, Loc)> = Vec::new();
        let mut seen = std::collections::HashSet::new();
        for v in &self.values {
            let ValueKind::Op { op: NetOp::Mux, args } = &v.kind else { continue };
            if args.len() != 3 || v.loc.line == 0 {
                continue;
            }
            let cond = args[0];
            if matches!(self.value(cond).kind, ValueKind::Const(_)) {
                continue;
            }
            if seen.insert((cond, v.loc.file, v.loc.line)) {
                candidates.push((cond, v.loc));
            }
        }
        if candidates.is_empty() {
            return 0;
        }
        let enable = self.alloc_post_reset_gate(skip_steps);
        let mut added = 0usize;
        for (idx, (cond, loc)) in candidates.into_iter().enumerate() {
            let cond_b = if self.value(cond).width == 1 {
                cond
            } else {
                let four = self.value(cond).four_state;
                self.push_op(NetOp::RedOr, vec![cond], 1, false, four, loc)
            };
            let four = self.value(cond_b).four_state;
            let neg = self.push_op(NetOp::Not, vec![cond_b], 1, false, four, loc);
            self.checks.push(Check {
                kind: CheckKind::Cover,
                immediate: true,
                label: Some(format!("{}._cov_branch_{idx}_true", self.top)),
                enable,
                expr: cond_b,
                clock: None,
                loc,
            });
            self.checks.push(Check {
                kind: CheckKind::Cover,
                immediate: true,
                label: Some(format!("{}._cov_branch_{idx}_false", self.top)),
                enable,
                expr: neg,
                clock: None,
                loc,
            });
            added += 2;
        }
        self.toposort();
        added
    }

    /// Synthesizes `0 -> 1` (`_rise`) and `1 -> 0` (`_fall`) [`CheckKind::Cover`] targets on
    /// register bits in [`Self::states`] (`check_cov -type toggle`, capped at 32 bits per register
    /// or word-level `next != out` for wider buses), gated off for the first `skip_steps` model
    /// steps when a reset sequence is active. Returns the number of covers added.
    pub fn add_toggle_covers(&mut self, skip_steps: u32) -> usize {
        if self.states.is_empty() {
            return 0;
        }
        let snapshot: Vec<State> = self
            .states
            .iter()
            .filter(|st| {
                !st.name.contains("._cov_post_reset_")
                    && !self.undriven.iter().any(|u| u.free == FreeKind::Cut && u.signal == st.name)
            })
            .cloned()
            .collect();
        if snapshot.is_empty() {
            return 0;
        }
        let enable = self.alloc_post_reset_gate(skip_steps);
        let mut added = 0usize;
        for st in snapshot {
            let (name, width, four, clock, out, next, loc) =
                (st.name, st.width, st.four_state, st.clock, st.out, st.next, st.loc);
            let safe: String =
                name.chars().map(|c| if c.is_ascii_alphanumeric() || c == '.' || c == '_' { c } else { '_' }).collect();
            if width <= 32 {
                for bit in 0..width {
                    let (ob, nb) = if width == 1 {
                        (out, next)
                    } else {
                        let o = self.push_op(NetOp::Slice { hi: bit, lo: bit }, vec![out], 1, false, four, loc);
                        let n = self.push_op(NetOp::Slice { hi: bit, lo: bit }, vec![next], 1, false, four, loc);
                        (o, n)
                    };
                    let not_o = self.push_op(NetOp::Not, vec![ob], 1, false, four, loc);
                    let not_n = self.push_op(NetOp::Not, vec![nb], 1, false, four, loc);
                    let rise = self.push_op(NetOp::And, vec![not_o, nb], 1, false, four, loc);
                    let fall = self.push_op(NetOp::And, vec![ob, not_n], 1, false, four, loc);
                    let suffix = if width == 1 { String::new() } else { format!("_{bit}") };
                    self.checks.push(Check {
                        kind: CheckKind::Cover,
                        immediate: true,
                        label: Some(format!("{safe}._cov_toggle{suffix}_rise")),
                        enable,
                        expr: rise,
                        clock,
                        loc,
                    });
                    self.checks.push(Check {
                        kind: CheckKind::Cover,
                        immediate: true,
                        label: Some(format!("{safe}._cov_toggle{suffix}_fall")),
                        enable,
                        expr: fall,
                        clock,
                        loc,
                    });
                    added += 2;
                }
            } else {
                let chg = self.push_op(NetOp::Neq, vec![out, next], 1, false, four, loc);
                self.checks.push(Check {
                    kind: CheckKind::Cover,
                    immediate: true,
                    label: Some(format!("{safe}._cov_toggle_chg")),
                    enable,
                    expr: chg,
                    clock,
                    loc,
                });
                added += 1;
            }
        }
        self.toposort();
        added
    }

    /// Synthesizes immediate [`CheckKind::Assert`] checks over [`Self::tristate_buses`] for
    /// multi-driver contention (`!(en_i && en_j && d_i != d_j)`, labeled `<sig>._tri_contention`)
    /// and/or floating internal buses (`&any_enable`, labeled `<sig>._tri_floating`), gated off
    /// for the first `skip_steps` model steps when a reset sequence is active.
    pub fn add_tristate_checks(&mut self, contention: bool, floating: bool, skip_steps: u32) -> usize {
        if (!contention && !floating) || self.tristate_buses.is_empty() {
            return 0;
        }
        let buses = self.tristate_buses.clone();
        let existing: std::collections::HashSet<String> = self.checks.iter().filter_map(|c| c.label.clone()).collect();
        let enable = self.alloc_post_reset_gate(skip_steps);
        let mut added = 0usize;
        for tb in buses {
            let safe: String = tb
                .signal
                .chars()
                .map(|c| if c.is_ascii_alphanumeric() || c == '.' || c == '_' { c } else { '_' })
                .collect();
            let slice_sfx = if tb.lo == 0 && tb.hi + 1 >= tb.full_width {
                String::new()
            } else if tb.lo == tb.hi {
                format!("_{}", tb.lo)
            } else {
                format!("_{}_{}", tb.hi, tb.lo)
            };
            if contention {
                if let Some(conf) = tb.conflict {
                    let lbl = format!("{safe}{slice_sfx}._tri_contention");
                    if !existing.contains(&lbl) {
                        let cw = self.value(conf).width;
                        let cf4 = self.value(conf).four_state;
                        let any_conf =
                            if cw == 1 { conf } else { self.push_op(NetOp::RedOr, vec![conf], 1, false, cf4, tb.loc) };
                        let ok = self.push_op(NetOp::LogNot, vec![any_conf], 1, false, cf4, tb.loc);
                        self.checks.push(Check {
                            kind: CheckKind::Assert,
                            label: Some(lbl),
                            immediate: true,
                            enable,
                            expr: ok,
                            clock: None,
                            loc: tb.loc,
                        });
                        added += 1;
                    }
                }
            }
            if floating && !tb.has_pull && !tb.is_top_inout {
                let lbl = format!("{safe}{slice_sfx}._tri_floating");
                if !existing.contains(&lbl) {
                    let ew = self.value(tb.any_enable).width;
                    let ef4 = self.value(tb.any_enable).four_state;
                    let all_en = if ew == 1 {
                        tb.any_enable
                    } else {
                        self.push_op(NetOp::RedAnd, vec![tb.any_enable], 1, false, ef4, tb.loc)
                    };
                    self.checks.push(Check {
                        kind: CheckKind::Assert,
                        label: Some(lbl),
                        immediate: true,
                        enable,
                        expr: all_en,
                        clock: None,
                        loc: tb.loc,
                    });
                    added += 1;
                }
            }
        }
        if added > 0 {
            self.toposort();
        }
        added
    }

    /// Builds the address-compare/mux cascade for a blasted memory read over `word_vals`.
    fn mux_blasted_mem_read(
        &mut self,
        addr_val: ValueId,
        depth: u32,
        word_vals: &[ValueId],
        shape: (u32, bool, bool),
        loc: Loc,
    ) -> ValueId {
        let (vw, vs, v4) = shape;
        let req_addr_w = crate::expr_lower::addr_bits(depth);
        let addr_w = self.value(addr_val).width;
        let addr_four = self.value(addr_val).four_state;
        let cmp_w = addr_w.max(req_addr_w);
        let addr_cmp = if addr_w < cmp_w {
            self.push_op(NetOp::ZeroExt { width: cmp_w }, vec![addr_val], cmp_w, false, addr_four, loc)
        } else {
            addr_val
        };
        let oob_cv = if v4 { CVal::all_x(vw, vs) } else { CVal::new(vw, vs, 0) };
        let mut acc = self.push_const(oob_cv, v4, loc);
        for (k, &w_val) in word_vals.iter().enumerate().rev() {
            let k_const = self.push_const(CVal::new(cmp_w, false, k as i128), false, loc);
            let eq = self.push_op(NetOp::Eq, vec![addr_cmp, k_const], 1, false, addr_four, loc);
            let w_four = self.value(w_val).four_state;
            let mux_four = addr_four || w_four || self.value(acc).four_state;
            acc = self.push_op(NetOp::Mux, vec![eq, w_val, acc], vw, vs, mux_four, loc);
        }
        if !v4 && self.value(acc).four_state {
            acc = self.push_op(NetOp::CastFourState { four_state: false }, vec![acc], vw, vs, false, loc);
        }
        acc
    }

    pub(crate) fn push_const(&mut self, cval: CVal, four_state: bool, loc: Loc) -> ValueId {
        let id = ValueId(self.values.len() as u32);
        let w = cval.w.max(1);
        let s = cval.s;
        self.values.push(ValueNode {
            id,
            width: w,
            signed: s,
            four_state,
            kind: ValueKind::Const(cval),
            name: None,
            loc,
        });
        id
    }

    pub(crate) fn push_op(
        &mut self,
        op: NetOp,
        args: Vec<ValueId>,
        width: u32,
        signed: bool,
        four_state: bool,
        loc: Loc,
    ) -> ValueId {
        let id = ValueId(self.values.len() as u32);
        self.values.push(ValueNode {
            id,
            width,
            signed,
            four_state,
            kind: ValueKind::Op { op, args },
            name: None,
            loc,
        });
        id
    }

    /// Visits every [`ValueId`] stored in this netlist (including `values` operands,
    /// `table_words`, `branch_muxes`, and `abstractions.entries`).
    pub(crate) fn visit_value_ids_mut(&mut self, mut f: impl FnMut(&mut ValueId)) {
        self.visit_value_ids_impl(true, None, &mut f);
    }

    /// Visits every consumer [`ValueId`] reference across the netlist (excluding defining
    /// slots `inputs[*].value`, `states[*].out`, `sampled[*].out`, `undriven[*].value`,
    /// and the operands of `skip_node` if provided).
    pub(crate) fn visit_value_uses_mut(&mut self, skip_node: Option<ValueId>, mut f: impl FnMut(&mut ValueId)) {
        self.visit_value_ids_impl(false, skip_node, &mut f);
    }

    fn visit_value_ids_impl(
        &mut self,
        include_defs: bool,
        skip_node: Option<ValueId>,
        f: &mut impl FnMut(&mut ValueId),
    ) {
        for node in &mut self.values {
            if skip_node == Some(node.id) {
                continue;
            }
            match &mut node.kind {
                ValueKind::Op { args, .. } => {
                    for a in args {
                        f(a);
                    }
                }
                ValueKind::MemRead { addr, .. } => f(addr),
                ValueKind::ClockEdge(clk) => {
                    f(&mut clk.signal);
                    if let Some(iff) = &mut clk.iff {
                        f(iff);
                    }
                }
                ValueKind::Input(_)
                | ValueKind::Const(_)
                | ValueKind::StateOut(_)
                | ValueKind::Undriven(_)
                | ValueKind::Sampled(_) => {}
            }
        }
        if include_defs {
            for p in &mut self.inputs {
                f(&mut p.value);
            }
        }
        for o in &mut self.outputs {
            f(&mut o.value);
        }
        for s in &mut self.states {
            if let Some(clk) = &mut s.clock {
                f(&mut clk.signal);
                if let Some(iff) = &mut clk.iff {
                    f(iff);
                }
            }
            if let Some(ar) = &mut s.async_reset {
                f(&mut ar.signal);
                f(&mut ar.value);
            }
            if let Some(le) = &mut s.latch_enable {
                f(le);
            }
            f(&mut s.next);
            if include_defs {
                f(&mut s.out);
            }
        }
        for m in &mut self.memories {
            for wp in &mut m.writes {
                if let Some(clk) = &mut wp.clock {
                    f(&mut clk.signal);
                    if let Some(iff) = &mut clk.iff {
                        f(iff);
                    }
                }
                f(&mut wp.addr);
                f(&mut wp.data);
                f(&mut wp.enable);
            }
        }
        for sn in &mut self.sampled {
            f(&mut sn.expr);
            if let Some(clk) = &mut sn.clock {
                f(&mut clk.signal);
                if let Some(iff) = &mut clk.iff {
                    f(iff);
                }
            }
            if let Some(g) = &mut sn.gate {
                f(g);
            }
            if include_defs {
                f(&mut sn.out);
            }
        }
        for c in &mut self.checks {
            f(&mut c.enable);
            f(&mut c.expr);
            if let Some(clk) = &mut c.clock {
                f(&mut clk.signal);
                if let Some(iff) = &mut clk.iff {
                    f(iff);
                }
            }
        }
        if include_defs {
            for u in &mut self.undriven {
                f(&mut u.value);
            }
        }
        for tr in self.traces.iter_mut().chain(&mut self.table_words) {
            f(&mut tr.value);
        }
        for pv in self.prop_expr_values.iter_mut().flatten() {
            f(pv);
        }
        for (_, clk_opt, pv) in &mut self.prop_expr_values_clocked {
            if let Some(clk) = clk_opt {
                f(&mut clk.signal);
                if let Some(iff) = &mut clk.iff {
                    f(iff);
                }
            }
            f(pv);
        }
        for pv in self.property_enables.iter_mut().flatten() {
            f(pv);
        }
        for l in &mut self.liveness {
            f(&mut l.signal);
            f(&mut l.clock.signal);
            if let Some(iff) = &mut l.clock.iff {
                f(iff);
            }
        }
        for (_, sv) in &mut self.symbol_values {
            f(sv);
        }
        for tb in &mut self.tristate_buses {
            f(&mut tb.any_enable);
            if let Some(conf) = &mut tb.conflict {
                f(conf);
            }
        }
        for bm in &mut self.branch_muxes {
            f(&mut bm.value);
        }
        for abs in &mut self.abstractions.entries {
            for cv in &mut abs.cut_values {
                f(cv);
            }
        }
    }

    /// Re-sorts [`Self::values`] into topological order using an iterative heap stack and
    /// compacts unreachable temporary nodes, remapping every [`ValueId`] across `inputs`,
    /// `outputs`, `states`, `memories`, `sampled`, `checks`, `undriven`, `traces`,
    /// `prop_expr_values`, and `symbol_values`.
    pub fn toposort(&mut self) {
        let n = self.values.len();
        let mut state = vec![0u8; n];
        let mut order: Vec<usize> = Vec::with_capacity(n);
        let mut stack: Vec<(usize, bool)> = Vec::new();

        let visit_root = |root: usize,
                          values: &[ValueNode],
                          memories: &[Memory],
                          sampled: &[SampledNode],
                          state: &mut [u8],
                          stack: &mut Vec<(usize, bool)>,
                          order: &mut Vec<usize>| {
            if state[root] == 2 {
                return;
            }
            stack.push((root, false));
            while let Some((idx, post)) = stack.pop() {
                if post {
                    if state[idx] != 2 {
                        state[idx] = 2;
                        order.push(idx);
                    }
                    continue;
                }
                if state[idx] != 0 {
                    continue;
                }
                state[idx] = 1;
                stack.push((idx, true));
                match &values[idx].kind {
                    ValueKind::Input(_) | ValueKind::Const(_) | ValueKind::StateOut(_) | ValueKind::Undriven(_) => {}
                    ValueKind::Op { args, .. } => {
                        for &a in args.iter().rev() {
                            let ai = a.0 as usize;
                            if state[ai] == 0 {
                                stack.push((ai, false));
                            }
                        }
                    }
                    ValueKind::MemRead { mem, addr } => {
                        for wp in memories[mem.0 as usize].writes.iter().rev() {
                            if wp.clock.is_none() {
                                for d in [wp.enable, wp.data, wp.addr] {
                                    let di = d.0 as usize;
                                    if state[di] == 0 {
                                        stack.push((di, false));
                                    }
                                }
                            }
                        }
                        let ai = addr.0 as usize;
                        if state[ai] == 0 {
                            stack.push((ai, false));
                        }
                    }
                    ValueKind::Sampled(si) => {
                        let sn = &sampled[*si];
                        if sn.kind != SampledKind::Past || sn.depth == 0 {
                            let ei = sn.expr.0 as usize;
                            if state[ei] == 0 {
                                stack.push((ei, false));
                            }
                        }
                    }
                    ValueKind::ClockEdge(clk) => {
                        if let Some(iff) = clk.iff {
                            let ii = iff.0 as usize;
                            if state[ii] == 0 {
                                stack.push((ii, false));
                            }
                        }
                        let si = clk.signal.0 as usize;
                        if state[si] == 0 {
                            stack.push((si, false));
                        }
                    }
                }
            }
        };

        for p in &self.inputs {
            visit_root(
                p.value.0 as usize,
                &self.values,
                &self.memories,
                &self.sampled,
                &mut state,
                &mut stack,
                &mut order,
            );
        }
        for s in &self.states {
            visit_root(
                s.out.0 as usize,
                &self.values,
                &self.memories,
                &self.sampled,
                &mut state,
                &mut stack,
                &mut order,
            );
        }
        for u in &self.undriven {
            visit_root(
                u.value.0 as usize,
                &self.values,
                &self.memories,
                &self.sampled,
                &mut state,
                &mut stack,
                &mut order,
            );
        }
        for o in &self.outputs {
            visit_root(
                o.value.0 as usize,
                &self.values,
                &self.memories,
                &self.sampled,
                &mut state,
                &mut stack,
                &mut order,
            );
        }
        for s in &self.states {
            if let Some(clk) = s.clock {
                visit_root(
                    clk.signal.0 as usize,
                    &self.values,
                    &self.memories,
                    &self.sampled,
                    &mut state,
                    &mut stack,
                    &mut order,
                );
                if let Some(iff) = clk.iff {
                    visit_root(
                        iff.0 as usize,
                        &self.values,
                        &self.memories,
                        &self.sampled,
                        &mut state,
                        &mut stack,
                        &mut order,
                    );
                }
            }
            if let Some(ar) = s.async_reset {
                visit_root(
                    ar.signal.0 as usize,
                    &self.values,
                    &self.memories,
                    &self.sampled,
                    &mut state,
                    &mut stack,
                    &mut order,
                );
                visit_root(
                    ar.value.0 as usize,
                    &self.values,
                    &self.memories,
                    &self.sampled,
                    &mut state,
                    &mut stack,
                    &mut order,
                );
            }
            if let Some(le) = s.latch_enable {
                visit_root(
                    le.0 as usize,
                    &self.values,
                    &self.memories,
                    &self.sampled,
                    &mut state,
                    &mut stack,
                    &mut order,
                );
            }
            visit_root(
                s.next.0 as usize,
                &self.values,
                &self.memories,
                &self.sampled,
                &mut state,
                &mut stack,
                &mut order,
            );
        }
        for m in &self.memories {
            for wp in &m.writes {
                if let Some(clk) = wp.clock {
                    visit_root(
                        clk.signal.0 as usize,
                        &self.values,
                        &self.memories,
                        &self.sampled,
                        &mut state,
                        &mut stack,
                        &mut order,
                    );
                    if let Some(iff) = clk.iff {
                        visit_root(
                            iff.0 as usize,
                            &self.values,
                            &self.memories,
                            &self.sampled,
                            &mut state,
                            &mut stack,
                            &mut order,
                        );
                    }
                }
                visit_root(
                    wp.addr.0 as usize,
                    &self.values,
                    &self.memories,
                    &self.sampled,
                    &mut state,
                    &mut stack,
                    &mut order,
                );
                visit_root(
                    wp.data.0 as usize,
                    &self.values,
                    &self.memories,
                    &self.sampled,
                    &mut state,
                    &mut stack,
                    &mut order,
                );
                visit_root(
                    wp.enable.0 as usize,
                    &self.values,
                    &self.memories,
                    &self.sampled,
                    &mut state,
                    &mut stack,
                    &mut order,
                );
            }
        }
        for sn in &self.sampled {
            visit_root(
                sn.out.0 as usize,
                &self.values,
                &self.memories,
                &self.sampled,
                &mut state,
                &mut stack,
                &mut order,
            );
            visit_root(
                sn.expr.0 as usize,
                &self.values,
                &self.memories,
                &self.sampled,
                &mut state,
                &mut stack,
                &mut order,
            );
            if let Some(clk) = sn.clock {
                visit_root(
                    clk.signal.0 as usize,
                    &self.values,
                    &self.memories,
                    &self.sampled,
                    &mut state,
                    &mut stack,
                    &mut order,
                );
                if let Some(iff) = clk.iff {
                    visit_root(
                        iff.0 as usize,
                        &self.values,
                        &self.memories,
                        &self.sampled,
                        &mut state,
                        &mut stack,
                        &mut order,
                    );
                }
            }
            if let Some(g) = sn.gate {
                visit_root(
                    g.0 as usize,
                    &self.values,
                    &self.memories,
                    &self.sampled,
                    &mut state,
                    &mut stack,
                    &mut order,
                );
            }
        }
        for c in &self.checks {
            visit_root(
                c.enable.0 as usize,
                &self.values,
                &self.memories,
                &self.sampled,
                &mut state,
                &mut stack,
                &mut order,
            );
            visit_root(
                c.expr.0 as usize,
                &self.values,
                &self.memories,
                &self.sampled,
                &mut state,
                &mut stack,
                &mut order,
            );
            if let Some(clk) = c.clock {
                visit_root(
                    clk.signal.0 as usize,
                    &self.values,
                    &self.memories,
                    &self.sampled,
                    &mut state,
                    &mut stack,
                    &mut order,
                );
                if let Some(iff) = clk.iff {
                    visit_root(
                        iff.0 as usize,
                        &self.values,
                        &self.memories,
                        &self.sampled,
                        &mut state,
                        &mut stack,
                        &mut order,
                    );
                }
            }
        }
        for v in self.prop_expr_values.iter().flatten() {
            visit_root(v.0 as usize, &self.values, &self.memories, &self.sampled, &mut state, &mut stack, &mut order);
        }
        for &(_, clk_opt, v) in &self.prop_expr_values_clocked {
            if let Some(clk) = clk_opt {
                visit_root(
                    clk.signal.0 as usize,
                    &self.values,
                    &self.memories,
                    &self.sampled,
                    &mut state,
                    &mut stack,
                    &mut order,
                );
                if let Some(iff) = clk.iff {
                    visit_root(
                        iff.0 as usize,
                        &self.values,
                        &self.memories,
                        &self.sampled,
                        &mut state,
                        &mut stack,
                        &mut order,
                    );
                }
            }
            visit_root(v.0 as usize, &self.values, &self.memories, &self.sampled, &mut state, &mut stack, &mut order);
        }
        for &(_, v) in &self.symbol_values {
            visit_root(v.0 as usize, &self.values, &self.memories, &self.sampled, &mut state, &mut stack, &mut order);
        }
        for v in self.property_enables.iter().flatten() {
            visit_root(v.0 as usize, &self.values, &self.memories, &self.sampled, &mut state, &mut stack, &mut order);
        }
        for l in &self.liveness {
            for v in [l.signal, l.clock.signal].into_iter().chain(l.clock.iff) {
                visit_root(
                    v.0 as usize,
                    &self.values,
                    &self.memories,
                    &self.sampled,
                    &mut state,
                    &mut stack,
                    &mut order,
                );
            }
        }
        for tr in self.traces.iter().chain(&self.table_words) {
            visit_root(
                tr.value.0 as usize,
                &self.values,
                &self.memories,
                &self.sampled,
                &mut state,
                &mut stack,
                &mut order,
            );
        }
        for tb in &self.tristate_buses {
            visit_root(
                tb.any_enable.0 as usize,
                &self.values,
                &self.memories,
                &self.sampled,
                &mut state,
                &mut stack,
                &mut order,
            );
            if let Some(conf) = tb.conflict {
                visit_root(
                    conf.0 as usize,
                    &self.values,
                    &self.memories,
                    &self.sampled,
                    &mut state,
                    &mut stack,
                    &mut order,
                );
            }
        }
        for abs in &self.abstractions.entries {
            for &cv in &abs.cut_values {
                visit_root(
                    cv.0 as usize,
                    &self.values,
                    &self.memories,
                    &self.sampled,
                    &mut state,
                    &mut stack,
                    &mut order,
                );
            }
        }

        // Filter out dead branch_muxes before remapping so every surviving entry has a valid ID.
        self.branch_muxes.retain(|bm| {
            let old_idx = bm.value.0 as usize;
            old_idx < state.len() && state[old_idx] == 2
        });

        // Two-pass remap: assign every new ID before rewriting any operand so even a
        // cyclic back-edge remaps to its real new ID rather than `ValueId(0)`.
        let mut remap = vec![ValueId(0); n];
        let mut new_values = Vec::with_capacity(order.len());
        for (new_idx, &old_idx) in order.iter().enumerate() {
            let new_id = ValueId(new_idx as u32);
            remap[old_idx] = new_id;
            let mut node = self.values[old_idx].clone();
            node.id = new_id;
            new_values.push(node);
        }
        self.values = new_values;

        self.visit_value_ids_mut(|v| *v = remap[v.0 as usize]);

        self.branch_muxes
            .retain(|bm| matches!(self.values[bm.value.0 as usize].kind, ValueKind::Op { op: NetOp::Mux, .. }));
        self.branch_muxes.sort_by_key(|b| b.value.0);
        self.branch_muxes.dedup_by_key(|b| b.value.0);
        self.refresh_x_sources();
    }
}
