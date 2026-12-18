//! Formal abstraction metadata, cutpoint insertion, and sound over-approximation memory abstraction.
//!
//! All transformations in this module are **sound over-approximations**: every execution trace of
//! the concrete RTL netlist remains a valid trace of the abstracted netlist, so any safety
//! property proved on the abstracted netlist holds on the concrete RTL.

use sv_semantic::{CVal, Loc};

use crate::ir::{FreeKind, MemId, NetOp, Netlist, State, StateId, UndrivenSlice, ValueId, ValueKind, ValueNode};

/// Strategy for abstracting an unpacked-array [`crate::Memory`] in formal verification.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum MemoryAbstractMode {
    /// Every [`ValueKind::MemRead`] returns a fresh unconstrained [`FreeKind::Cut`] value on each
    /// step. Sound over-approximation with zero added state elements.
    UnconstrainedRead,
    /// Sound over-approximation that tracks the most recent `tracked_slots` synchronous writes
    /// `(valid, addr, data)` and returns the written word on an address match, falling back to an
    /// unconstrained [`FreeKind::Cut`] value on a miss. Preserves read-after-write consistency for
    /// recently written addresses while keeping all untracked addresses soundly over-approximated.
    ConsistentReadWrite {
        /// Number of tracked recently-written slots (`>= 1`).
        tracked_slots: usize,
    },
}

/// Classification of a formal abstraction recorded in [`AbstractionManifest`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum AbstractionKind {
    /// Internal signal or register disconnected from its driver and replaced by a [`FreeKind::Cut`] input.
    CutPoint,
    /// All instances of a named module black-boxed at their output ports.
    BlackBoxModule,
    /// Specific hierarchical instance black-boxed at its output ports.
    BlackBoxInstance,
    /// Wide variable arithmetic cone (`*`, `/`, `%`) replaced by a [`FreeKind::Cut`] input.
    ArithBlackBox,
    /// Memory array abstracted according to [`MemoryAbstractMode`].
    MemoryAbstract(MemoryAbstractMode),
}

/// Single recorded abstraction entry with its introduced unconstrained cut values.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct AbstractionEntry {
    /// Kind of abstraction applied.
    pub kind: AbstractionKind,
    /// Target hierarchical signal, instance, module, or memory path.
    pub target: String,
    /// Bit width of the abstracted target (word width for memories).
    pub width: u32,
    /// Unconstrained [`ValueKind::Undriven`] (`FreeKind::Cut`) values introduced by this abstraction.
    pub cut_values: Vec<ValueId>,
    /// `true` when the transformation is a sound over-approximation of the concrete RTL.
    pub sound_over_approx: bool,
}

/// Structured manifest of formal abstractions applied to a [`Netlist`].
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct AbstractionManifest {
    /// Recorded abstractions in application order.
    pub entries: Vec<AbstractionEntry>,
}

impl AbstractionManifest {
    /// Returns `true` when no abstractions have been recorded.
    pub fn is_empty(&self) -> bool {
        self.entries.is_empty()
    }

    /// Returns `true` when every recorded entry is marked as a sound over-approximation.
    pub fn is_sound_over_approximation(&self) -> bool {
        self.entries.iter().all(|e| e.sound_over_approx)
    }

    /// Iterates over entries matching `kind`.
    pub fn entries_by_kind(&self, kind: AbstractionKind) -> impl Iterator<Item = &AbstractionEntry> {
        self.entries.iter().filter(move |e| e.kind == kind)
    }
}

impl Netlist {
    /// Returns the structured [`AbstractionManifest`] recording all cutpoints, black boxes,
    /// arithmetic boxes, and memory abstractions applied to this netlist.
    #[inline]
    pub fn abstraction_manifest(&self) -> &AbstractionManifest {
        &self.abstractions
    }

    /// Verifies structural soundness invariants across [`Self::abstractions`]:
    /// - every entry declares `sound_over_approx == true`;
    /// - every entry exposes at least one introduced cut value;
    /// - every referenced cut [`ValueId`] is in range and backed by an unconstrained
    ///   [`ValueKind::Undriven`] slice with [`FreeKind::Cut`] or [`FreeKind::AnySeq`];
    /// - no cutpoint silently overrides a top-level primary input port.
    ///
    /// # Errors
    ///
    /// Returns `Err(violations)` listing every failed soundness invariant.
    pub fn verify_abstraction_soundness(&self) -> Result<(), Vec<String>> {
        let mut errs = Vec::new();
        for (idx, entry) in self.abstractions.entries.iter().enumerate() {
            if !entry.sound_over_approx {
                errs.push(format!("abstraction[{idx}] '{}' is not marked sound_over_approx", entry.target));
            }
            if entry.cut_values.is_empty() {
                errs.push(format!("abstraction[{idx}] '{}' has no cut_values", entry.target));
            }
            for &vid in &entry.cut_values {
                let Some(node) = self.values.get(vid.0 as usize) else {
                    errs.push(format!(
                        "abstraction[{idx}] '{}' references out-of-range ValueId({})",
                        entry.target, vid.0
                    ));
                    continue;
                };
                match node.kind {
                    ValueKind::Undriven(uid) => match self.undriven.get(uid) {
                        Some(u) if matches!(u.free, FreeKind::Cut | FreeKind::AnySeq) => {}
                        Some(u) => errs.push(format!(
                            "abstraction[{idx}] '{}' cut ValueId({}) has non-free kind {:?}",
                            entry.target, vid.0, u.free
                        )),
                        None => errs.push(format!(
                            "abstraction[{idx}] '{}' references invalid undriven index {uid}",
                            entry.target
                        )),
                    },
                    ValueKind::Input(_) => errs.push(format!(
                        "abstraction[{idx}] '{}' cut ValueId({}) collides with a primary input",
                        entry.target, vid.0
                    )),
                    _ => errs.push(format!(
                        "abstraction[{idx}] '{}' cut ValueId({}) is not an unconstrained cutpoint ({:?})",
                        entry.target, vid.0, node.kind
                    )),
                }
            }
        }
        if errs.is_empty() {
            Ok(())
        } else {
            Err(errs)
        }
    }

    /// Inserts a formal cutpoint on an internal signal, register, or output named `signal_name`
    /// (accepting either the full hierarchical path `"top.u0.sig"` or a top-relative `"u0.sig"`).
    ///
    /// All readers of the target value are rewired to a fresh unconstrained [`FreeKind::Cut`]
    /// input, the abstraction is recorded in [`Self::abstractions`], and [`Self::toposort`]
    /// compacts the graph cleanly.
    ///
    /// # Errors
    ///
    /// Returns `Err` if `signal_name` does not match any non-input signal or register in the netlist.
    pub fn apply_cutpoint(&mut self, signal_name: &str) -> Result<AbstractionEntry, String> {
        let qualified = format!("{}.{signal_name}", self.top);
        let matches_name = |candidate: &str| candidate == signal_name || candidate == qualified;

        if self.inputs.iter().any(|p| p.name == signal_name || format!("{}.{}", self.top, p.name) == signal_name) {
            return Err(format!("cannot apply cutpoint to primary input '{signal_name}'"));
        }

        let target_val = self
            .states
            .iter()
            .find(|s| matches_name(&s.name))
            .map(|s| (s.out, s.name.clone(), s.loc))
            .or_else(|| self.traces.iter().find(|t| matches_name(&t.name)).map(|t| (t.value, t.name.clone(), t.loc)))
            .or_else(|| {
                self.outputs
                    .iter()
                    .find(|o| matches_name(&o.name))
                    .map(|o| (o.value, format!("{}.{}", self.top, o.name), o.loc))
            })
            .or_else(|| {
                self.values
                    .iter()
                    .find(|v| v.name.as_deref().is_some_and(matches_name))
                    .map(|v| (v.id, v.name.clone().unwrap_or_else(|| signal_name.to_string()), v.loc))
            });

        let Some((orig_val, full_name, loc)) = target_val else {
            return Err(format!("cutpoint signal '{signal_name}' not found in netlist '{}'", self.top));
        };
        if matches!(self.value(orig_val).kind, ValueKind::Input(_)) {
            return Err(format!("cannot apply cutpoint to primary input '{full_name}'"));
        }

        let orig_node = self.value(orig_val).clone();
        let uid = self.undriven.len();
        let cut_val = ValueId(self.values.len() as u32);
        self.values.push(ValueNode {
            id: cut_val,
            width: orig_node.width,
            signed: orig_node.signed,
            four_state: orig_node.four_state,
            kind: ValueKind::Undriven(uid),
            name: Some(full_name.clone()),
            loc,
        });
        self.undriven.push(UndrivenSlice {
            signal: full_name.clone(),
            hi: orig_node.width - 1,
            lo: 0,
            value: cut_val,
            loc,
            free: FreeKind::Cut,
        });

        self.replace_value_uses(orig_val, cut_val);

        let entry = AbstractionEntry {
            kind: AbstractionKind::CutPoint,
            target: full_name,
            width: orig_node.width,
            cut_values: vec![cut_val],
            sound_over_approx: true,
        };
        self.abstractions.entries.push(entry);
        self.toposort();
        Ok(self.abstractions.entries.last().expect("entry pushed").clone())
    }

    /// Abstracts the unpacked-array [`crate::Memory`] named `mem_name` (exact hierarchical path or
    /// top-relative name) using `mode` (`UnconstrainedRead` or `ConsistentReadWrite`), recording
    /// the abstraction in [`Self::abstractions`] and maintaining topological invariants.
    ///
    /// # Errors
    ///
    /// Returns `Err` if `mem_name` is not found or `tracked_slots == 0` for
    /// [`MemoryAbstractMode::ConsistentReadWrite`].
    pub fn abstract_memory(&mut self, mem_name: &str, mode: MemoryAbstractMode) -> Result<AbstractionEntry, String> {
        if let MemoryAbstractMode::ConsistentReadWrite { tracked_slots: 0 } = mode {
            return Err("ConsistentReadWrite requires tracked_slots >= 1".into());
        }
        let qualified = format!("{}.{mem_name}", self.top);
        let Some(target_idx) = self.memories.iter().position(|m| m.name == mem_name || m.name == qualified) else {
            return Err(format!("memory '{mem_name}' not found in netlist '{}'", self.top));
        };

        let target_mem = self.memories[target_idx].clone();
        let mut remap: Vec<Option<MemId>> = vec![None; self.memories.len()];
        let mut kept = Vec::with_capacity(self.memories.len().saturating_sub(1));
        for mut m in std::mem::take(&mut self.memories) {
            let idx = m.id.0 as usize;
            if idx == target_idx {
                continue;
            }
            let new_id = MemId(kept.len() as u32);
            m.id = new_id;
            remap[idx] = Some(new_id);
            kept.push(m);
        }
        self.memories = kept;

        // Build tracked `(valid, addr, data)` state slots when ConsistentReadWrite is requested
        // and the memory has at least one clocked write port.
        let mut tracked: Vec<(ValueId, ValueId, ValueId, u32)> = Vec::new();
        if let MemoryAbstractMode::ConsistentReadWrite { tracked_slots } = mode {
            if let Some(clk) = target_mem.writes.iter().find_map(|wp| wp.clock) {
                let req_addr_w = crate::expr_lower::addr_bits(target_mem.depth)
                    .max(target_mem.writes.iter().map(|wp| self.value(wp.addr).width).max().unwrap_or(1));
                let mut slot_ids = Vec::with_capacity(tracked_slots);
                for slot in 0..tracked_slots {
                    let v_out = self.alloc_state_out(
                        format!("{}._abs_slot{slot}_valid", target_mem.name),
                        1,
                        false,
                        false,
                        Some(clk),
                        Some(CVal::new(1, false, 0)),
                        target_mem.loc,
                    );
                    let a_out = self.alloc_state_out(
                        format!("{}._abs_slot{slot}_addr", target_mem.name),
                        req_addr_w,
                        false,
                        false,
                        Some(clk),
                        Some(CVal::new(req_addr_w, false, 0)),
                        target_mem.loc,
                    );
                    let d_out = self.alloc_state_out(
                        format!("{}._abs_slot{slot}_data", target_mem.name),
                        target_mem.width,
                        target_mem.signed,
                        target_mem.four_state,
                        Some(clk),
                        None,
                        target_mem.loc,
                    );
                    slot_ids.push((v_out, a_out, d_out));
                    tracked.push((v_out.1, a_out.1, d_out.1, req_addr_w));
                }

                // Wire write-port updates: each enabled write shifts older slots down and places
                // `(1, wp.addr, wp.data)` in slot 0 so slot 0 always holds the most recent write.
                let mut cur_v: Vec<ValueId> = slot_ids.iter().map(|s| s.0 .1).collect();
                let mut cur_a: Vec<ValueId> = slot_ids.iter().map(|s| s.1 .1).collect();
                let mut cur_d: Vec<ValueId> = slot_ids.iter().map(|s| s.2 .1).collect();
                let one_1b = self.alloc_const(CVal::new(1, false, 1), false, target_mem.loc);

                for wp in &target_mem.writes {
                    if wp.clock != Some(clk) {
                        continue;
                    }
                    let wp_addr_w = self.value(wp.addr).width;
                    let wp_addr = if wp_addr_w < req_addr_w {
                        self.alloc_op(
                            NetOp::ZeroExt { width: req_addr_w },
                            vec![wp.addr],
                            req_addr_w,
                            false,
                            false,
                            wp.loc,
                        )
                    } else if wp_addr_w > req_addr_w {
                        self.alloc_op(
                            NetOp::Slice { hi: req_addr_w - 1, lo: 0 },
                            vec![wp.addr],
                            req_addr_w,
                            false,
                            false,
                            wp.loc,
                        )
                    } else {
                        wp.addr
                    };
                    let en = if self.value(wp.enable).width == 1 {
                        wp.enable
                    } else {
                        self.alloc_op(NetOp::RedOr, vec![wp.enable], 1, false, false, wp.loc)
                    };

                    let mut next_v = Vec::with_capacity(tracked_slots);
                    let mut next_a = Vec::with_capacity(tracked_slots);
                    let mut next_d = Vec::with_capacity(tracked_slots);
                    for s in 0..tracked_slots {
                        let (src_v, src_a, src_d) = if s == 0 {
                            (one_1b, wp_addr, wp.data)
                        } else {
                            (cur_v[s - 1], cur_a[s - 1], cur_d[s - 1])
                        };
                        next_v.push(self.alloc_op(NetOp::Mux, vec![en, src_v, cur_v[s]], 1, false, false, wp.loc));
                        next_a.push(self.alloc_op(
                            NetOp::Mux,
                            vec![en, src_a, cur_a[s]],
                            req_addr_w,
                            false,
                            false,
                            wp.loc,
                        ));
                        next_d.push(self.alloc_op(
                            NetOp::Mux,
                            vec![en, src_d, cur_d[s]],
                            target_mem.width,
                            target_mem.signed,
                            target_mem.four_state,
                            wp.loc,
                        ));
                    }
                    cur_v = next_v;
                    cur_a = next_a;
                    cur_d = next_d;
                }

                for s in 0..tracked_slots {
                    self.states[slot_ids[s].0 .0 .0 as usize].next = cur_v[s];
                    self.states[slot_ids[s].1 .0 .0 as usize].next = cur_a[s];
                    self.states[slot_ids[s].2 .0 .0 as usize].next = cur_d[s];
                }
            }
        }

        let mut cut_values = Vec::new();
        let mut read_k = 0usize;
        let orig_len = self.values.len();
        for vi in 0..orig_len {
            let mem_hit = match &mut self.values[vi].kind {
                ValueKind::MemRead { mem, addr } => {
                    let old = mem.0 as usize;
                    if let Some(new_mid) = remap[old] {
                        *mem = new_mid;
                        None
                    } else {
                        Some(*addr)
                    }
                }
                _ => None,
            };
            let Some(addr_val) = mem_hit else { continue };
            let w = self.values[vi].width;
            let signed = self.values[vi].signed;
            let four = self.values[vi].four_state;
            let loc = self.values[vi].loc;
            let cut_sig = format!("{}._abs_rd_{read_k}", target_mem.name);
            read_k += 1;

            let uid = self.undriven.len();
            if tracked.is_empty() {
                let vid = self.values[vi].id;
                self.undriven.push(UndrivenSlice {
                    signal: cut_sig.clone(),
                    hi: w - 1,
                    lo: 0,
                    value: vid,
                    loc,
                    free: FreeKind::Cut,
                });
                self.values[vi].kind = ValueKind::Undriven(uid);
                if self.values[vi].name.is_none() {
                    self.values[vi].name = Some(cut_sig);
                }
                cut_values.push(vid);
            } else {
                let cut_vid = ValueId(self.values.len() as u32);
                self.values.push(ValueNode {
                    id: cut_vid,
                    width: w,
                    signed,
                    four_state: four,
                    kind: ValueKind::Undriven(uid),
                    name: Some(cut_sig.clone()),
                    loc,
                });
                self.undriven.push(UndrivenSlice {
                    signal: cut_sig,
                    hi: w - 1,
                    lo: 0,
                    value: cut_vid,
                    loc,
                    free: FreeKind::Cut,
                });
                cut_values.push(cut_vid);

                // Fold tracked slots from oldest to newest so the most recent write wins.
                let mut acc = cut_vid;
                let addr_w = self.value(addr_val).width;
                for &(slot_v, slot_a, slot_d, slot_aw) in tracked.iter().rev() {
                    let cmp_w = addr_w.max(slot_aw);
                    let rd_a = if addr_w < cmp_w {
                        self.alloc_op(NetOp::ZeroExt { width: cmp_w }, vec![addr_val], cmp_w, false, false, loc)
                    } else {
                        addr_val
                    };
                    let sl_a = if slot_aw < cmp_w {
                        self.alloc_op(NetOp::ZeroExt { width: cmp_w }, vec![slot_a], cmp_w, false, false, loc)
                    } else {
                        slot_a
                    };
                    let eq = self.alloc_op(NetOp::Eq, vec![rd_a, sl_a], 1, false, false, loc);
                    let hit = self.alloc_op(NetOp::And, vec![slot_v, eq], 1, false, false, loc);
                    acc = self.alloc_op(NetOp::Mux, vec![hit, slot_d, acc], w, signed, four, loc);
                }
                self.values[vi].kind = self.values[acc.0 as usize].kind.clone();
            }
        }

        // If the memory had no reads at all, create a sentinel cutpoint on its data width so
        // soundness verification still records the abstraction cleanly.
        if cut_values.is_empty() {
            let uid = self.undriven.len();
            let cut_sig = format!("{}._abs_rd_0", target_mem.name);
            let cut_vid = ValueId(self.values.len() as u32);
            self.values.push(ValueNode {
                id: cut_vid,
                width: target_mem.width,
                signed: target_mem.signed,
                four_state: target_mem.four_state,
                kind: ValueKind::Undriven(uid),
                name: Some(cut_sig.clone()),
                loc: target_mem.loc,
            });
            self.undriven.push(UndrivenSlice {
                signal: cut_sig,
                hi: target_mem.width - 1,
                lo: 0,
                value: cut_vid,
                loc: target_mem.loc,
                free: FreeKind::Cut,
            });
            cut_values.push(cut_vid);
        }

        self.abstractions.entries.push(AbstractionEntry {
            kind: AbstractionKind::MemoryAbstract(mode),
            target: target_mem.name,
            width: target_mem.width,
            cut_values,
            sound_over_approx: true,
        });
        self.toposort();
        Ok(self.abstractions.entries.last().expect("entry pushed").clone())
    }

    /// Rewrites all consumer references from `old` to `new_val` across the netlist.
    pub(crate) fn replace_value_uses(&mut self, old: ValueId, new_val: ValueId) {
        let sub = |v: &mut ValueId| {
            if *v == old {
                *v = new_val;
            }
        };
        for node in &mut self.values {
            if node.id == new_val {
                continue;
            }
            match &mut node.kind {
                ValueKind::Op { args, .. } => {
                    for a in args {
                        sub(a);
                    }
                }
                ValueKind::MemRead { addr, .. } => sub(addr),
                ValueKind::Input(_)
                | ValueKind::Const(_)
                | ValueKind::StateOut(_)
                | ValueKind::Undriven(_)
                | ValueKind::Sampled(_) => {}
            }
        }
        for o in &mut self.outputs {
            sub(&mut o.value);
        }
        for s in &mut self.states {
            if let Some(clk) = &mut s.clock {
                sub(&mut clk.signal);
            }
            if let Some(ar) = &mut s.async_reset {
                sub(&mut ar.signal);
                sub(&mut ar.value);
            }
            if let Some(le) = &mut s.latch_enable {
                sub(le);
            }
            sub(&mut s.next);
        }
        for m in &mut self.memories {
            for wp in &mut m.writes {
                if let Some(clk) = &mut wp.clock {
                    sub(&mut clk.signal);
                }
                sub(&mut wp.addr);
                sub(&mut wp.data);
                sub(&mut wp.enable);
            }
        }
        for sn in &mut self.sampled {
            sub(&mut sn.expr);
            if let Some(clk) = &mut sn.clock {
                sub(&mut clk.signal);
            }
            if let Some(g) = &mut sn.gate {
                sub(g);
            }
        }
        for c in &mut self.checks {
            sub(&mut c.enable);
            sub(&mut c.expr);
            if let Some(clk) = &mut c.clock {
                sub(&mut clk.signal);
            }
        }
        for l in &mut self.liveness {
            sub(&mut l.signal);
            sub(&mut l.clock.signal);
        }
        for pv in self.prop_expr_values.iter_mut().flatten() {
            sub(pv);
        }
        for pv in self.property_enables.iter_mut().flatten() {
            sub(pv);
        }
        for (_, sv) in &mut self.symbol_values {
            sub(sv);
        }
        for tr in &mut self.traces {
            sub(&mut tr.value);
        }
        for tb in &mut self.tristate_buses {
            sub(&mut tb.any_enable);
            if let Some(conf) = &mut tb.conflict {
                sub(conf);
            }
        }
    }

    pub(crate) fn alloc_const(&mut self, cval: CVal, four_state: bool, loc: Loc) -> ValueId {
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

    pub(crate) fn alloc_op(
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

    #[allow(clippy::too_many_arguments)]
    pub(crate) fn alloc_state_out(
        &mut self,
        name: String,
        width: u32,
        signed: bool,
        four_state: bool,
        clock: Option<crate::ir::ClockSpec>,
        init: Option<CVal>,
        loc: Loc,
    ) -> (StateId, ValueId) {
        let sid = StateId(self.states.len() as u32);
        let out_val = ValueId(self.values.len() as u32);
        self.values.push(ValueNode {
            id: out_val,
            width,
            signed,
            four_state,
            kind: ValueKind::StateOut(sid),
            name: Some(name.clone()),
            loc,
        });
        self.states.push(State {
            id: sid,
            name,
            width,
            signed,
            four_state,
            clock,
            async_reset: None,
            latch_enable: None,
            init,
            next: out_val,
            out: out_val,
            loc,
        });
        (sid, out_val)
    }
}
