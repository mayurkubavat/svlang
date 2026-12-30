//! Register, transparent async-reset, initialization, reset-step counter, and memory array emission.

use sv_netlist::{AsyncReset, MemId, ValueKind};
use sv_semantic::{BitState, CVal};

use crate::{bits, bits_x_as_one, symbol, Btor2XSource, Fail, NonResettableInit, Writer};

impl Writer<'_> {
    /// Lowers an asynchronous reset trigger and reset value into `(active_cond, reset_val)`.
    fn async_reset_pair(&mut self, r: AsyncReset) -> Result<(u32, u32), Fail> {
        let sig = self.value(r.signal)?;
        let sig = self.bool(sig);
        let on = if r.active_high { sig } else { self.un("not", sig) };
        let val = self.value(r.value)?;
        Ok((on, val))
    }

    /// Lowers a register with asynchronous reset in transparent same-step mode:
    /// emits a backing `<name>$arst` state and returns `ite(on, val, raw_state)` so
    /// asynchronous reset takes effect immediately in the same model step it asserts.
    pub(crate) fn transparent_arst_register(&mut self, sidx: usize) -> Result<u32, Fail> {
        let st = &self.nl.states[sidx];
        let (w, name, loc) = (st.width, st.name.clone(), st.loc);
        let r = st.async_reset.expect("transparent_arst_register requires async_reset");
        if !self.latch_open.insert(sidx) {
            return self.rejected_at(
                loc,
                Some(&name),
                format!("register {name}: its asynchronous reset depends on its own value within a step"),
            );
        }
        for v in self.cone(r.signal) {
            self.value(v)?;
        }
        for v in self.cone(r.value) {
            self.value(v)?;
        }
        let (on, val) = self.async_reset_pair(r)?;
        let (raw_state, raw_sym) = self.state_named(w, &format!("{name}$arst"));
        self.emit_state_init(sidx, raw_state, raw_sym);
        let out = self.ite(on, val, raw_state);
        self.transparent_arst_regs.push((sidx, raw_state, on, val));
        self.latch_open.remove(&sidx);
        Ok(out)
    }

    // ---- memories

    /// Computes a canonical index bit width for memory `id` across all of its read and
    /// write ports (`>= addr_bits(depth)` and `>= 1`), preventing Btor2 sort mismatches.
    fn mem_index_width(&self, id: MemId) -> u32 {
        let mem = &self.nl.memories[id.0 as usize];
        let min_w = if mem.depth <= 1 { 1 } else { 32 - (mem.depth - 1).leading_zeros() };
        let mut w = min_w;
        for p in &mem.writes {
            w = w.max(self.nl.value(p.addr).width);
        }
        for v in &self.nl.values {
            if let ValueKind::MemRead { mem: m, addr } = v.kind {
                if m == id {
                    w = w.max(self.nl.value(addr).width);
                }
            }
        }
        w.max(1)
    }

    /// Zero-extends or slices a Btor2 address node to `target_w` bits.
    pub(super) fn resize_addr(&mut self, addr: u32, target_w: u32) -> u32 {
        let aw = self.w(addr);
        if aw == target_w {
            addr
        } else if aw < target_w {
            self.uext(addr, target_w)
        } else {
            self.slice(addr, target_w - 1, 0)
        }
    }

    /// Returns `(state_node, array_sort, index_width)` for a non-blasted memory.
    pub(super) fn memory(&mut self, id: MemId) -> Result<(u32, u32, u32), Fail> {
        if let Some(&entry) = self.mems.get(&id.0) {
            return Ok(entry);
        }
        let mem = &self.nl.memories[id.0 as usize];
        let mem_name = mem.name.clone();
        let mem_loc = mem.loc;
        let mem_width = mem.width;
        let mem_default = mem.default_init.clone();
        let mem_init = mem.init.clone();
        let iw = self.mem_index_width(id);
        let s = self.array_sort(iw, mem_width);
        let nr_mode = self.opts.effective_non_resettable_init();
        let fill_cval = |cv: &CVal| match nr_mode {
            NonResettableInit::One => bits_x_as_one(cv, mem_width),
            _ => bits(cv, mem_width),
        };
        let effective_default = match mem_default {
            Some(ref def_c) if def_c.known() => Some(bits(def_c, mem_width)),
            Some(ref def_c) => match nr_mode {
                NonResettableInit::Zero | NonResettableInit::One => Some(fill_cval(def_c)),
                NonResettableInit::Free => None,
            },
            None => match nr_mode {
                NonResettableInit::Zero => Some("0".repeat(mem_width as usize)),
                NonResettableInit::One => Some("1".repeat(mem_width as usize)),
                NonResettableInit::Free => None,
            },
        };
        let m = match effective_default {
            Some(def_bits) => {
                let c_id = self.konst(def_bits);
                if mem_init.is_empty() {
                    let name = self.unique(&mem_name);
                    let m = self.line(format!("state {s} {name}"));
                    self.line(format!("init {s} {m} {c_id}"));
                    m
                } else {
                    if nr_mode == NonResettableInit::Free && mem_init.iter().any(|(_, cv)| !cv.known()) {
                        return self.unsupported_at(
                            mem_loc,
                            Some(&mem_name),
                            format!(
                                "unknown initial word values of memory {} kept as an array (raise the blast limit)",
                                mem_name
                            ),
                        );
                    }
                    let base_name = self.unique(&format!("{}_meminit_{}", self.opts.name_prefix, id.0));
                    let base = self.line(format!("state {s} {base_name}"));
                    self.line(format!("init {s} {base} {c_id}"));
                    self.pending.push((s, base, base));
                    let mut cur = base;
                    for (idx, cv) in &mem_init {
                        let idx_n = self.num(iw, u64::from(*idx));
                        let val_n = self.konst(fill_cval(cv));
                        cur = self.line(format!("write {s} {cur} {idx_n} {val_n}"));
                    }
                    let name = self.unique(&mem_name);
                    let m = self.line(format!("state {s} {name}"));
                    self.line(format!("init {s} {m} {cur}"));
                    m
                }
            }
            None => {
                if !mem_init.is_empty() {
                    return self.unsupported_at(
                        mem_loc,
                        Some(&mem_name),
                        format!("initial values of memory {} kept as an array (raise the blast limit)", mem_name),
                    );
                }
                let name = self.unique(&mem_name);
                self.line(format!("state {s} {name}"))
            }
        };
        let entry = (m, s, iw);
        self.mems.insert(id.0, entry);
        Ok(entry)
    }

    /// Returns the bit string of a register's initial value: its own when known; under
    /// [`NonResettableInit::Zero`] / [`NonResettableInit::One`], known bits are preserved and
    /// unknown/missing bits are filled with `'0'` / `'1'` respectively; under
    /// [`NonResettableInit::Free`], returns `None` (unconstrained).
    pub(crate) fn init_bits(&self, st: &sv_netlist::State) -> Option<String> {
        let mode = self.opts.effective_non_resettable_init();
        match st.init.as_ref() {
            Some(init) if init.known() => Some(bits(init, st.width)),
            Some(init) => match mode {
                NonResettableInit::Zero => Some(bits(init, st.width)),
                NonResettableInit::One => Some(bits_x_as_one(init, st.width)),
                NonResettableInit::Free => None,
            },
            None => match mode {
                NonResettableInit::Zero => Some("0".repeat(st.width as usize)),
                NonResettableInit::One => Some("1".repeat(st.width as usize)),
                NonResettableInit::Free => None,
            },
        }
    }

    /// Lazily allocates a 1-bit `<prefix>_init_step` state (`init 1`, `next 0`) that is `1`
    /// only in cycle 0 and `0` in all subsequent cycles.
    pub(crate) fn init_step(&mut self) -> u32 {
        if let Some(s) = self.init_step {
            return s;
        }
        let one = self.num(1, 1);
        let zero = self.num(1, 0);
        let s = self.state(1, &format!("{}_init_step", self.opts.name_prefix));
        let srt = self.sort(1);
        self.line(format!("init {srt} {s} {one}"));
        self.pending.push((srt, s, zero));
        self.init_step = Some(s);
        s
    }

    /// Lazily allocates the shared `<prefix>_step` counter (`init 0`, saturating at `r.steps`)
    /// and returns `ult(step, r.steps)` (true during reset steps `0..r.steps`, false after),
    /// or `None` when [`crate::Options::reset`] is unset or has `steps == 0`.
    pub(crate) fn reset_early(&mut self) -> Option<u32> {
        let r = self.opts.reset?;
        if r.steps == 0 {
            return None;
        }
        if let Some(early) = self.reset_early {
            return Some(early);
        }
        let w = (32 - r.steps.leading_zeros()).max(1);
        let zero = self.num(w, 0);
        let step = self.state(w, &format!("{}_step", self.opts.name_prefix));
        let srt = self.sort(w);
        self.line(format!("init {srt} {step} {zero}"));
        let last = self.num(w, u64::from(r.steps));
        let early = self.cmp("ult", step, last);
        let one = self.num(w, 1);
        let up = self.bin("add", step, one);
        let next = self.ite(early, up, step);
        self.pending.push((srt, step, next));
        self.reset_early = Some(early);
        Some(early)
    }

    /// Returns `or(fire, reset_early)` (cached per `fire` node) when [`Self::reset_early`]
    /// is active, or `fire` unchanged otherwise.
    pub(crate) fn or_reset_early(&mut self, fire: u32) -> u32 {
        let Some(early) = self.reset_early() else {
            return fire;
        };
        if let Some(&cached) = self.fire_or_early.get(&fire) {
            return cached;
        }
        let combined = self.bin("or", fire, early);
        self.fire_or_early.insert(fire, combined);
        combined
    }

    /// Emits initialization metadata for state `sidx` (`node`, symbol `sym`):
    /// - Known initial value (or [`NonResettableInit::Zero`]/[`NonResettableInit::One`]):
    ///   emits `init <sort> <node> <const>`.
    /// - Partial-X initial value under [`NonResettableInit::Free`]: leaves `node` uninitialized
    ///   (`Init::Free`) and constrains its known bits at cycle 0 via
    ///   `implies(init_step, eq(and(node, mask), vals))`.
    /// - Records genuinely 4-state uninitialized/partial-X states in `x_sources.uninit_states`
    ///   (never recording 2-state `four_state == false` states).
    pub(crate) fn emit_state_init(&mut self, sidx: usize, node: u32, sym: String) {
        let st = &self.nl.states[sidx];
        let w = st.width;
        let four_state = st.four_state;
        if let Some(init) = self.init_bits(st) {
            let c = self.konst(init);
            let srt = self.sort(w);
            self.line(format!("init {srt} {node} {c}"));
            return;
        }
        if four_state {
            self.x_sources.uninit_states.push(Btor2XSource { node, symbol: sym, width: w });
        }
        if let Some(c) = st.init.clone() {
            let known_mask: String = (0..w)
                .rev()
                .map(|i| match c.bit_state(i) {
                    BitState::Zero | BitState::One => '1',
                    BitState::X | BitState::Z => '0',
                })
                .collect();
            if known_mask.contains('1') && known_mask.contains('0') {
                let mask_n = self.konst(known_mask);
                let vals_n = self.konst(bits(&c, w));
                let masked = self.bin("and", node, mask_n);
                let eq = self.cmp("eq", masked, vals_n);
                let step0 = self.init_step();
                let imp = self.bin("implies", step0, eq);
                let cname = format!("{}_partial_init", self.opts.name_prefix);
                self.constraint(imp, Some(&cname));
            }
        }
    }

    /// Emits `init` and pending `next` transitions for regular registers, transparent
    /// async-reset registers, and computed-clock registers.
    pub(super) fn emit_registers(&mut self) -> Result<(), Fail> {
        let nl = self.nl;
        // Registers.
        for st in &nl.states {
            if self.cut(&st.name) {
                continue;
            }
            // A latch: its value and held state are written where it is read. So is a
            // register on a computed clock or a transparent async-reset register
            // (their next values follow below).
            if st.latch_enable.is_some()
                || self.computed.contains(&(st.id.0 as usize))
                || (self.opts.transparent_async_reset && st.async_reset.is_some())
            {
                self.value(st.out)?;
                continue;
            }
            let s = self.value(st.out)?;
            let sym = self.node_symbols.get(&s).cloned().unwrap_or_else(|| symbol(&st.name));
            self.emit_state_init(st.id.0 as usize, s, sym);
            let mut n = self.value(st.next)?;
            if !st.model_step {
                if let Some(f) = self.fire(st.clock)? {
                    n = self.ite(f, n, s);
                }
            }
            if let Some(r) = st.async_reset {
                let (on, val) = self.async_reset_pair(r)?;
                n = self.ite(on, val, n);
            }
            let srt = self.sort(st.width);
            self.pending.push((srt, s, n));
        }
        // Transparent async-reset registers: their current-step value already applies
        // `ite(on, val, raw_state)`; update their backing state so reset holds into t+1.
        for i in 0..self.transparent_arst_regs.len() {
            let (sidx, raw_state, on, val) = self.transparent_arst_regs[i];
            let st = &nl.states[sidx];
            let mut n = self.value(st.next)?;
            if !st.model_step {
                if let Some(f) = self.fire(st.clock)? {
                    n = self.ite(f, n, raw_state);
                }
            }
            n = self.ite(on, val, n);
            let srt = self.sort(st.width);
            self.pending.push((srt, raw_state, n));
        }
        // A register on a computed clock: it keeps its value of this step, and its data of
        // this step; an asynchronous reset overrides both so the reset takes effect on the
        // next step even when the computed clock has no edge.
        for i in 0..self.computed_regs.len() {
            let (sidx, before, data, value) = self.computed_regs[i];
            let st = &nl.states[sidx];
            let mut n = self.value(st.next)?;
            let mut held = value;
            if let Some(r) = st.async_reset {
                let (on, val) = self.async_reset_pair(r)?;
                n = self.ite(on, val, n);
                held = self.ite(on, val, held);
            }
            let srt = self.sort(st.width);
            self.pending.push((srt, before, held));
            self.pending.push((srt, data, n));
        }
        Ok(())
    }

    /// Emits pending `next` array writes for all read non-blasted memories (later ports win).
    pub(super) fn emit_memory_writes(&mut self) -> Result<(), Fail> {
        let nl = self.nl;
        for (k, mem) in nl.memories.iter().enumerate() {
            // Written but never read: nothing observes it.
            let Some(&(m, srt, iw)) = self.mems.get(&(k as u32)) else {
                continue;
            };
            let mut cur = m;
            for p in &mem.writes {
                let a = self.value(p.addr)?;
                let a = self.resize_addr(a, iw);
                let d = self.value(p.data)?;
                let e = self.value(p.enable)?;
                let e = self.bool(e);
                let e = self.on_edge(p.clock, e)?;
                let wr = self.line(format!("write {srt} {cur} {a} {d}"));
                let pick = self.line(format!("ite {srt} {e} {wr} {cur}"));
                cur = pick;
            }
            self.pending.push((srt, m, cur));
        }
        Ok(())
    }
}
