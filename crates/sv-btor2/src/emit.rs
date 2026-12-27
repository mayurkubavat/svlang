//! Btor2 line emitters, operator lowering, memory arrays, formal checks, and
//! the top-level emission driver (`Writer::run`).
//!
//! # Architecture & Invariants
//!
//! - Every Btor2 line receives a strictly increasing positive ID (`Writer::next`),
//!   and initial-value constants are pre-emitted before any `state` line so every
//!   `init <sort> <state> <const>` satisfies reference Btor2 parser ordering.
//! - Each non-blasted [`sv_netlist::Memory`] derives a single canonical index bit
//!   width across all read and write ports (`>= addr_bits(depth)` and `>= 1`),
//!   resizing every port address via zero-extension/slicing so Btor2 `read`/`write`
//!   sorts always match.
//! - [`NetOp::CaseEq`]/[`NetOp::CaseNeq`] on 4-state operands is governed by
//!   [`crate::Options::case_eq_mode`] (default [`crate::CaseEqMode::Reject`]);
//!   [`NetOp::IsUnknown`] is governed by [`crate::Options::isunknown_mode`]
//!   (default [`crate::IsUnknownMode::Reject`]).
//! - Partial undriven slices compare against the parent signal's full declared
//!   width so `[3:0]` of an 8-bit signal is never mislabeled as the whole signal.

use std::collections::HashSet;
use std::fmt::Write as _;

use sv_netlist::{CheckKind, ClockSpec, FreeKind, MemId, NetOp, Netlist, ValueId, ValueKind};
use sv_semantic::{BitState, CVal, PropKind, SampledKind};

use crate::{
    bits, bits_x_as_one, check_label, symbol, Btor2AbstractionInput, Btor2XSource, CaseEqMode, Fail, IsUnknownMode,
    NonResettableInit, Writer,
};

/// Returns `true` for synthetic monitor states synthesized by SVA or formal coverage compilation
/// (never part of the user RTL datapath).
fn is_sva_monitor_state(st: &sv_netlist::State) -> bool {
    st.name.rsplit_once('.').is_some_and(|(_, leaf)| leaf.starts_with("_sva_") || leaf.starts_with("_cov_post_reset_"))
}

/// Classification of statically reachable `X`/`Z` constant bits in a netlist operand.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum StaticXz {
    /// No `X`/`Z` constant bits are statically reachable in the combinational cone.
    None,
    /// Some `X`/`Z` constant bit is reachable in the combinational cone (e.g. through a `Mux`
    /// or arithmetic/bitwise op), so the operand may evaluate to `X`/`Z` dynamically.
    Maybe,
    /// At least one bit of the operand is structurally guaranteed to be a static `X`/`Z`
    /// constant bit (through `Const`, `Concat`, `Slice`, `ZeroExt`, `SignExt`, `CastFourState`).
    Definite,
}

/// Decision for lowering a `NetOp::CaseEq` / `NetOp::CaseNeq` node in Btor2.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum CaseEqDecision {
    /// Lower operands normally and emit 2-state `eq` / `neq`.
    TwoStateCompare,
    /// Short-circuit to constant `0` / `1` without lowering operands.
    FoldConst(bool),
    /// Fail closed with the given rejection reason.
    Reject(&'static str),
}

/// Returns `true` if `root` structurally guarantees at least one static `X`/`Z` constant bit
/// (memoized on `(ValueId, lo, hi)` to prevent exponential blowup on DAG diamonds).
fn has_definite_const_xz_bit(nl: &Netlist, root: ValueId) -> bool {
    let mut visited: HashSet<(u32, u32, u32)> = HashSet::new();
    let mut stack: Vec<(ValueId, u32, u32)> = vec![(root, 0, nl.value(root).width.saturating_sub(1))];
    while let Some((id, lo, hi)) = stack.pop() {
        let v = nl.value(id);
        if !v.four_state || !visited.insert((id.0, lo, hi)) {
            continue;
        }
        match &v.kind {
            ValueKind::Const(c) => {
                if (lo..=hi.min(v.width.saturating_sub(1)))
                    .any(|bit| matches!(c.bit_state(bit), BitState::X | BitState::Z))
                {
                    return true;
                }
            }
            ValueKind::Op { op: NetOp::CastFourState { four_state: true }, args } => {
                stack.push((args[0], lo, hi));
            }
            ValueKind::Op { op: NetOp::Slice { lo: slo, .. }, args } => {
                stack.push((args[0], slo + lo, slo + hi));
            }
            ValueKind::Op { op: NetOp::ZeroExt { .. }, args } => {
                let aw = nl.value(args[0]).width;
                if aw > 0 && lo < aw {
                    stack.push((args[0], lo, hi.min(aw - 1)));
                }
            }
            ValueKind::Op { op: NetOp::SignExt { .. }, args } => {
                let aw = nl.value(args[0]).width;
                if aw > 0 {
                    stack.push((args[0], lo.min(aw - 1), hi.min(aw - 1)));
                }
            }
            ValueKind::Op { op: NetOp::Concat, args } => {
                // `Concat` is MSB-first; walk LSB-to-MSB to project `[lo..=hi]` onto overlapping parts.
                let mut cur_lo = 0u32;
                for &part in args.iter().rev() {
                    let pw = nl.value(part).width;
                    if pw == 0 {
                        continue;
                    }
                    let cur_hi = cur_lo + pw - 1;
                    if cur_hi >= lo && cur_lo <= hi {
                        let sub_lo = lo.saturating_sub(cur_lo);
                        let sub_hi = hi.min(cur_hi) - cur_lo;
                        stack.push((part, sub_lo, sub_hi));
                    }
                    cur_lo += pw;
                }
            }
            _ => {}
        }
    }
    false
}

/// Returns `true` if any `Const` with an `X`/`Z` bit is reachable in the combinational
/// 4-state `Op` cone of `root` (stopping at sequential/leaf boundaries and 2-state casts).
fn has_reachable_const_xz(nl: &Netlist, root: ValueId) -> bool {
    let mut visited: HashSet<u32> = HashSet::new();
    let mut stack: Vec<ValueId> = vec![root];
    while let Some(id) = stack.pop() {
        let v = nl.value(id);
        if !v.four_state || !visited.insert(id.0) {
            continue;
        }
        match &v.kind {
            ValueKind::Const(c) => {
                if !c.known() {
                    return true;
                }
            }
            ValueKind::Op { op: NetOp::CastFourState { four_state: false }, .. } => {}
            ValueKind::Op { args, .. } => {
                for &a in args {
                    stack.push(a);
                }
            }
            ValueKind::Input(_)
            | ValueKind::Undriven(_)
            | ValueKind::StateOut(_)
            | ValueKind::MemRead { .. }
            | ValueKind::Sampled(_)
            | ValueKind::ClockEdge(_) => {}
        }
    }
    false
}

fn classify_static_xz(nl: &Netlist, root: ValueId) -> StaticXz {
    if has_definite_const_xz_bit(nl, root) {
        StaticXz::Definite
    } else if has_reachable_const_xz(nl, root) {
        StaticXz::Maybe
    } else {
        StaticXz::None
    }
}

impl Writer<'_> {
    // ---- Btor2 lines

    pub(crate) fn line(&mut self, body: String) -> u32 {
        let id = self.next;
        self.next += 1;
        writeln!(self.text, "{id} {body}").unwrap();
        id
    }

    pub(crate) fn sort(&mut self, w: u32) -> u32 {
        if let Some(&s) = self.sorts.get(&w) {
            return s;
        }
        let s = self.line(format!("sort bitvec {w}"));
        self.sorts.insert(w, s);
        s
    }

    fn array_sort(&mut self, iw: u32, ew: u32) -> u32 {
        if let Some(&s) = self.array_sorts.get(&(iw, ew)) {
            return s;
        }
        let (i, e) = (self.sort(iw), self.sort(ew));
        let s = self.line(format!("sort array {i} {e}"));
        self.array_sorts.insert((iw, ew), s);
        s
    }

    /// Generates a unique Btor2 symbol based on `name`.
    fn unique(&mut self, name: &str) -> String {
        let base = symbol(name);
        let n = self.names.entry(base.clone()).or_insert(0);
        *n += 1;
        if *n == 1 {
            base
        } else {
            format!("{base}#{}", *n - 1)
        }
    }

    pub(crate) fn op(&mut self, name: &str, w: u32, args: &[u32], extra: &str) -> u32 {
        let s = self.sort(w);
        let mut body = format!("{name} {s}");
        for a in args {
            write!(body, " {a}").unwrap();
        }
        if !extra.is_empty() {
            write!(body, " {extra}").unwrap();
        }
        let id = self.line(body);
        self.width.insert(id, w);
        id
    }

    fn input_named(&mut self, w: u32, name: &str) -> (u32, String) {
        let name = self.unique(name);
        let id = self.op("input", w, &[], &name);
        self.node_symbols.insert(id, name.clone());
        (id, name)
    }

    pub(crate) fn input(&mut self, w: u32, name: &str) -> u32 {
        self.input_named(w, name).0
    }

    pub(crate) fn state_named(&mut self, w: u32, name: &str) -> (u32, String) {
        let name = self.unique(name);
        let id = self.op("state", w, &[], &name);
        self.node_symbols.insert(id, name.clone());
        (id, name)
    }

    pub(crate) fn state(&mut self, w: u32, name: &str) -> u32 {
        self.state_named(w, name).0
    }

    pub(crate) fn konst(&mut self, bits: String) -> u32 {
        let w = bits.len() as u32;
        if let Some(&c) = self.consts.get(&(w, bits.clone())) {
            return c;
        }
        let c = self.op("const", w, &[], &bits);
        self.consts.insert((w, bits), c);
        c
    }

    pub(crate) fn num(&mut self, w: u32, v: u64) -> u32 {
        let b: String = (0..w).rev().map(|i| if i < 64 && (v >> i) & 1 == 1 { '1' } else { '0' }).collect();
        self.konst(b)
    }

    pub(crate) fn w(&self, n: u32) -> u32 {
        self.width[&n]
    }

    pub(crate) fn un(&mut self, name: &str, a: u32) -> u32 {
        let w = self.w(a);
        self.op(name, w, &[a], "")
    }

    pub(crate) fn bin(&mut self, name: &str, a: u32, b: u32) -> u32 {
        let w = self.w(a);
        self.op(name, w, &[a, b], "")
    }

    pub(crate) fn cmp(&mut self, name: &str, a: u32, b: u32) -> u32 {
        self.op(name, 1, &[a, b], "")
    }

    fn slice(&mut self, a: u32, hi: u32, lo: u32) -> u32 {
        self.op("slice", hi - lo + 1, &[a], &format!("{hi} {lo}"))
    }

    fn uext(&mut self, a: u32, w: u32) -> u32 {
        let aw = self.w(a);
        if aw == w {
            return a;
        }
        self.op("uext", w, &[a], &(w - aw).to_string())
    }

    pub(crate) fn ite(&mut self, c: u32, t: u32, e: u32) -> u32 {
        let w = self.w(t);
        self.op("ite", w, &[c, t, e], "")
    }

    /// Emits a constant; its X and Z bits become free inputs on every step unless
    /// [`crate::Options::x_is_zero`] is enabled.
    fn constant(&mut self, c: &CVal, w: u32) -> u32 {
        let known = self.konst(bits(c, w));
        if self.opts.x_is_zero {
            return known;
        }
        let mask: String = (0..w)
            .rev()
            .map(|i| match c.bit_state(i) {
                BitState::X | BitState::Z => '1',
                _ => '0',
            })
            .collect();
        if !mask.contains('1') {
            return known;
        }
        let k = self.unknowns;
        self.unknowns += 1;
        let (free, free_sym) = self.input_named(w, &format!("{}_x_{k}", self.opts.name_prefix));
        self.x_sources.x_const_inputs.push(Btor2XSource { node: free, symbol: free_sym, width: w });
        if !mask.contains('0') {
            return free;
        }
        let m = self.konst(mask);
        let picked = self.bin("and", free, m);
        self.bin("or", known, picked)
    }

    /// Returns the full declared bit width of `signal` when present in the netlist's
    /// traces, states, or top-level ports.
    fn parent_signal_width(&self, signal: &str) -> Option<u32> {
        let nl = self.nl;
        nl.traces
            .iter()
            .find(|t| t.name == signal)
            .map(|t| t.width)
            .or_else(|| nl.states.iter().find(|s| s.name == signal).map(|s| s.width))
            .or_else(|| {
                nl.inputs
                    .iter()
                    .find(|p| p.name == signal || format!("{}.{}", nl.top, p.name) == signal)
                    .map(|p| p.width)
            })
            .or_else(|| {
                nl.outputs
                    .iter()
                    .find(|p| p.name == signal || format!("{}.{}", nl.top, p.name) == signal)
                    .map(|p| p.width)
            })
    }

    // ---- values

    /// Memoized lowering of netlist value `id` to its Btor2 node ID.
    pub(crate) fn value(&mut self, id: ValueId) -> Result<u32, Fail> {
        if let Some(n) = self.node[id.0 as usize] {
            return Ok(n);
        }
        let n = self.lower_value(id)?;
        self.node[id.0 as usize] = Some(n);
        Ok(n)
    }

    fn lower_value(&mut self, id: ValueId) -> Result<u32, Fail> {
        let nl = self.nl;
        let v = nl.value(id);
        let w = v.width;
        Ok(match &v.kind {
            ValueKind::Input(i) => {
                let name = format!("{}.{}", nl.top, nl.inputs[*i].name);
                let input = self.input(w, &name);
                // A clock the model drives as a half-cycle square wave is held to its wave level.
                if let Some(level) = self
                    .waves
                    .iter()
                    .find(|k| k.signal == id && k.mode == crate::clocks::WaveStepMode::HalfCycle)
                    .map(|k| k.level)
                {
                    let level = if w == 1 { level } else { self.op("uext", w, &[level], &(w - 1).to_string()) };
                    let same = self.cmp("eq", input, level);
                    let name = format!("{}_clock", self.opts.name_prefix);
                    self.constraint(same, Some(&name));
                }
                input
            }
            ValueKind::Undriven(i) => {
                let u = &nl.undriven[*i];
                let parent_w = self.parent_signal_width(&u.signal);
                let whole = u.lo == 0
                    && parent_w.is_none_or(|pw| u.hi + 1 == pw)
                    && nl.undriven.iter().filter(|x| x.signal == u.signal).count() == 1;
                let base = if whole { u.signal.clone() } else { format!("{}[{}:{}]", u.signal, u.hi, u.lo) };
                match u.free {
                    // Chosen once, then held: a state with no init whose
                    // next value is itself.
                    FreeKind::AnyConst => {
                        let (s, sym) = self.state_named(w, &base);
                        let srt = self.sort(w);
                        self.pending.push((srt, s, s));
                        self.anyconst_states.push(Btor2XSource { node: s, symbol: sym, width: w });
                        s
                    }
                    // A cut point: free on every step, under the signal's own name.
                    FreeKind::Cut => {
                        let (id, sym) = self.input_named(w, &base);
                        self.abstraction_inputs.push(Btor2AbstractionInput { node: id, symbol: sym, width: w });
                        id
                    }
                    FreeKind::AnySeq => self.input(w, &base),
                    FreeKind::Undriven => {
                        let (id, sym) = self.input_named(w, &format!("{base}_undriven"));
                        self.x_sources.undriven_inputs.push(Btor2XSource { node: id, symbol: sym, width: w });
                        id
                    }
                }
            }
            ValueKind::Const(c) => self.constant(c, w),
            ValueKind::StateOut(s) => {
                let st = &nl.states[s.0 as usize];
                // A cut register is not a state of the model: nothing
                // reads it (its readers got the free value).
                if self.cut(&st.name) {
                    return Ok(self.konst("0".repeat(w as usize)));
                }
                if st.latch_enable.is_some() {
                    return self.latch(s.0 as usize, id);
                }
                if self.computed.contains(&(s.0 as usize)) {
                    return self.computed_register(s.0 as usize);
                }
                if self.opts.transparent_async_reset && st.async_reset.is_some() {
                    return self.transparent_arst_register(s.0 as usize);
                }
                self.state(w, &st.name)
            }
            ValueKind::MemRead { mem, addr } => {
                let a = self.value(*addr)?;
                let (m, _, iw) = self.memory(*mem)?;
                let a = self.resize_addr(a, iw);
                self.op("read", w, &[m, a], "")
            }
            ValueKind::Sampled(i) => self.sampled(*i)?,
            ValueKind::ClockEdge(c) => self.clock_edge_node(id, *c)?,
            ValueKind::Op { op: op @ (NetOp::CaseEq | NetOp::CaseNeq), args } => {
                let is_eq = matches!(op, NetOp::CaseEq);
                match self.case_eq_decision(is_eq, args) {
                    CaseEqDecision::TwoStateCompare => {
                        let a0 = self.value(args[0])?;
                        let a1 = self.value(args[1])?;
                        self.cmp(if is_eq { "eq" } else { "neq" }, a0, a1)
                    }
                    CaseEqDecision::FoldConst(val) => self.num(1, u64::from(val)),
                    CaseEqDecision::Reject(msg) => return self.rejected_value(id, msg),
                }
            }
            ValueKind::Op { op: NetOp::IsUnknown, .. } => self.lower_isunknown(id)?,
            ValueKind::Op { op, args } => {
                let mut a = Vec::with_capacity(args.len());
                for x in args {
                    a.push(self.value(*x)?);
                }
                self.netop(id, op, &a, args, w)?
            }
        })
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
        let sig = self.value(r.signal)?;
        let sig = self.bool(sig);
        let on = if r.active_high { sig } else { self.un("not", sig) };
        let val = self.value(r.value)?;
        let (raw_state, raw_sym) = self.state_named(w, &format!("{name}$arst"));
        self.emit_state_init(sidx, raw_state, raw_sym);
        let out = self.ite(on, val, raw_state);
        self.transparent_arst_regs.push((sidx, raw_state, on, val));
        self.latch_open.remove(&sidx);
        Ok(out)
    }

    /// Lowers a combinational [`NetOp`] node over already-lowered Btor2 operands `a`.
    pub(crate) fn netop(
        &mut self,
        cur_id: ValueId,
        op: &NetOp,
        a: &[u32],
        ids: &[ValueId],
        w: u32,
    ) -> Result<u32, Fail> {
        use NetOp::*;
        Ok(match op {
            Add => self.bin("add", a[0], a[1]),
            Sub => self.bin("sub", a[0], a[1]),
            Mul => self.bin("mul", a[0], a[1]),
            UDiv => self.bin("udiv", a[0], a[1]),
            SDiv => self.bin("sdiv", a[0], a[1]),
            UMod => self.bin("urem", a[0], a[1]),
            SMod => self.bin("srem", a[0], a[1]),
            Pow => {
                let e = self.nl.value(ids[1]);
                let ValueKind::Const(c) = &e.kind else {
                    return self.unsupported_value(cur_id, "non-constant power");
                };
                let exp = if !c.known() || c.v.is_neg() || c.v.active_bits() > 13 {
                    None
                } else {
                    c.v.to_i128().filter(|&e| (0..=4096).contains(&e))
                };
                let Some(exp) = exp else {
                    return self.unsupported_value(cur_id, "power with a negative, unknown or large exponent");
                };
                let mut r = self.num(w, 1);
                for _ in 0..exp {
                    r = self.bin("mul", r, a[0]);
                }
                r
            }
            And => self.bin("and", a[0], a[1]),
            Or => self.bin("or", a[0], a[1]),
            Xor => self.bin("xor", a[0], a[1]),
            Xnor => self.bin("xnor", a[0], a[1]),
            Not => self.un("not", a[0]),
            Neg => self.un("neg", a[0]),
            RedAnd => self.op("redand", 1, &[a[0]], ""),
            RedOr => self.op("redor", 1, &[a[0]], ""),
            RedXor => self.op("redxor", 1, &[a[0]], ""),
            LogNot => {
                let b = self.bool(a[0]);
                self.un("not", b)
            }
            LogAnd => {
                let (x, y) = (self.bool(a[0]), self.bool(a[1]));
                self.bin("and", x, y)
            }
            LogOr => {
                let (x, y) = (self.bool(a[0]), self.bool(a[1]));
                self.bin("or", x, y)
            }
            Shl => self.shift("sll", a[0], a[1]),
            LShr => self.shift("srl", a[0], a[1]),
            AShr => self.shift("sra", a[0], a[1]),
            Eq => self.cmp("eq", a[0], a[1]),
            Neq => self.cmp("neq", a[0], a[1]),
            CaseEq | CaseNeq => {
                let is_eq = matches!(op, CaseEq);
                match self.case_eq_decision(is_eq, ids) {
                    CaseEqDecision::TwoStateCompare => self.cmp(if is_eq { "eq" } else { "neq" }, a[0], a[1]),
                    CaseEqDecision::FoldConst(val) => self.num(1, u64::from(val)),
                    CaseEqDecision::Reject(msg) => return self.rejected_value(cur_id, msg),
                }
            }
            WildEq { rhs } | WildNeq { rhs } => {
                let aw = self.w(a[0]);
                let mask: String = (0..aw)
                    .rev()
                    .map(|i| match rhs.bit_state(i) {
                        BitState::Zero | BitState::One => '1',
                        _ => '0',
                    })
                    .collect();
                let m = self.konst(mask);
                let r = self.konst(bits(rhs, aw));
                let x = self.bin("and", a[0], m);
                let y = self.bin("and", r, m);
                let name = if matches!(op, WildEq { .. }) { "eq" } else { "neq" };
                self.cmp(name, x, y)
            }
            ULt => self.cmp("ult", a[0], a[1]),
            SLt => self.cmp("slt", a[0], a[1]),
            ULe => self.cmp("ulte", a[0], a[1]),
            SLe => self.cmp("slte", a[0], a[1]),
            Mux => {
                let c = self.bool(a[0]);
                self.ite(c, a[1], a[2])
            }
            Concat => {
                let mut r = a[0];
                for &x in &a[1..] {
                    let rw = self.w(r) + self.w(x);
                    r = self.op("concat", rw, &[r, x], "");
                }
                r
            }
            Slice { hi, lo } => {
                if *lo == 0 && *hi + 1 == self.w(a[0]) {
                    a[0]
                } else {
                    self.slice(a[0], *hi, *lo)
                }
            }
            ZeroExt { width } => self.uext(a[0], *width),
            SignExt { width } => {
                let aw = self.w(a[0]);
                if aw == *width {
                    a[0]
                } else {
                    self.op("sext", *width, &[a[0]], &(width - aw).to_string())
                }
            }
            CastFourState { .. } => a[0],
            CountOnes => self.count_ones(a[0]),
            OneHot => {
                let c = self.count_ones(a[0]);
                let one = self.num(32, 1);
                self.cmp("eq", c, one)
            }
            OneHot0 => {
                let c = self.count_ones(a[0]);
                let one = self.num(32, 1);
                self.cmp("ulte", c, one)
            }
            IsUnknown => self.lower_isunknown(cur_id)?,
        })
    }

    /// A 1-bit truth value (operands of logical operators are already
    /// booleanized; this only guards against a wider one).
    pub(crate) fn bool(&mut self, a: u32) -> u32 {
        if self.w(a) == 1 {
            a
        } else {
            self.op("redor", 1, &[a], "")
        }
    }

    /// Btor2 shifts take an amount of the operand's width; a wider amount
    /// that does not fit shifts everything out.
    fn shift(&mut self, name: &str, a: u32, b: u32) -> u32 {
        let (aw, bw) = (self.w(a), self.w(b));
        if bw <= aw {
            let b = self.uext(b, aw);
            return self.bin(name, a, b);
        }
        let low = self.slice(b, aw - 1, 0);
        let shifted = self.bin(name, a, low);
        // Amount >= aw: everything shifted out (sign fill for sra, which a
        // shift by aw - 1 gives).
        let limit = self.num(bw, aw as u64 - 1);
        let over = self.cmp("ugt", b, limit);
        let out = if name == "sra" {
            let max = self.num(aw, aw as u64 - 1);
            self.bin("sra", a, max)
        } else {
            self.num(aw, 0)
        };
        self.ite(over, out, shifted)
    }

    fn count_ones(&mut self, a: u32) -> u32 {
        let w = self.w(a);
        let mut cnt = self.num(32, 0);
        for i in 0..w {
            let b = self.slice(a, i, i);
            let b = self.uext(b, 32);
            cnt = self.bin("add", cnt, b);
        }
        cnt
    }

    // ---- history

    /// `$past(v, depth)` gated by `gate`: a chain of `depth` registers that
    /// shift on every step the gate is on. Initializes to `0` iff `zero_init` is `true`.
    fn past(&mut self, v: u32, gate: Option<u32>, depth: u32, zero_init: bool) -> u32 {
        let mut cur = v;
        for d in 1..=depth {
            let key = (v, gate, d, zero_init);
            let s = match self.history.get(&key) {
                Some(&s) => s,
                None => {
                    let w = self.w(v);
                    let k = self.history.len() + self.history_computed.len();
                    let z = zero_init.then(|| self.num(w, 0));
                    let s = self.state(w, &format!("{}_past_{k}", self.opts.name_prefix));
                    let srt = self.sort(w);
                    if let Some(z) = z {
                        self.line(format!("init {srt} {s} {z}"));
                    }
                    let nxt = match gate {
                        Some(g) => self.ite(g, cur, s),
                        None => cur,
                    };
                    self.pending.push((srt, s, nxt));
                    self.history.insert(key, s);
                    s
                }
            };
            cur = s;
        }
        cur
    }

    /// Lowers a sampled-value function (`$past`, `$rose`, `$fell`, `$stable`, `$changed`, `$sampled`).
    fn sampled(&mut self, i: usize) -> Result<u32, Fail> {
        let s = &self.nl.sampled[i];
        let (kind, depth, gate_id, expr, clock) = (s.kind, s.depth, s.gate, s.expr, s.clock);
        let zero_init =
            !self.nl.value(expr).four_state || self.opts.effective_non_resettable_init() == NonResettableInit::Zero;
        let v = self.value(expr)?;
        let gate = match gate_id {
            Some(g) => {
                let g = self.value(g)?;
                Some(self.bool(g))
            }
            None => None,
        };
        if self.is_computed(clock) {
            let edge = self.computed_edge(clock.expect("a computed clock"))?;
            return Ok(match kind {
                SampledKind::Sampled => v,
                SampledKind::Past => self.past_computed(v, gate, depth.max(1), edge, zero_init),
                SampledKind::Rose | SampledKind::Fell => {
                    let b = self.slice_lsb(v);
                    let p = self.past_computed(b, gate, 1, edge, zero_init);
                    let (now, before) =
                        if kind == SampledKind::Rose { (b, self.un("not", p)) } else { (self.un("not", b), p) };
                    self.bin("and", now, before)
                }
                SampledKind::Stable | SampledKind::Changed => {
                    let p = self.past_computed(v, gate, 1, edge, zero_init);
                    let name = if kind == SampledKind::Stable { "eq" } else { "neq" };
                    self.cmp(name, v, p)
                }
            });
        }
        // On both edges, multi-clock waves, FreeAsync, or `iff`-gated clocks, history moves at
        // this function's own clock edge. When `Options::reset` holds reset active for the first
        // `r.steps` steps (`early == 1`), treat reset steps as active capture steps even when the
        // domain's clock edge does not fire on that step so post-reset `$past`/`$stable`/`$rose`/
        // `$fell` observe the cycle-0 reset value instead of stale `0`/free initial state.
        // An explicit IEEE 1800-2023 §16.9.3 gating expression (`$past(x, n, en)`) is still
        // respected via `(fire | early) & gate`.
        let clk_fire = self.fire(clock)?.map(|f| self.or_reset_early(f));
        let gate = match (clk_fire, gate) {
            (Some(f), Some(g)) => Some(self.bin("and", f, g)),
            (Some(f), None) => Some(f),
            (None, g) => g,
        };
        Ok(match kind {
            SampledKind::Sampled => v,
            SampledKind::Past => self.past(v, gate, depth.max(1), zero_init),
            SampledKind::Rose | SampledKind::Fell => {
                let b = self.slice_lsb(v);
                let p = self.past(b, gate, 1, zero_init);
                let (now, before) =
                    if kind == SampledKind::Rose { (b, self.un("not", p)) } else { (self.un("not", b), p) };
                self.bin("and", now, before)
            }
            SampledKind::Stable | SampledKind::Changed => {
                let p = self.past(v, gate, 1, zero_init);
                let name = if kind == SampledKind::Stable { "eq" } else { "neq" };
                self.cmp(name, v, p)
            }
        })
    }

    fn slice_lsb(&mut self, v: u32) -> u32 {
        if self.w(v) == 1 {
            v
        } else {
            self.slice(v, 0, 0)
        }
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
    fn resize_addr(&mut self, addr: u32, target_w: u32) -> u32 {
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
    fn memory(&mut self, id: MemId) -> Result<(u32, u32, u32), Fail> {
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

    /// Emits a `bad` line for check `c`, carrying its full hierarchical name when present.
    fn bad(&mut self, cond: u32, c: &sv_netlist::Check) {
        let mut body = format!("bad {cond}");
        if let Some(l) = check_label(c) {
            write!(body, " {}", symbol(l)).unwrap();
        }
        self.line(body);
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

    /// Emits a `constraint` line, optionally named for attribution.
    pub(crate) fn constraint(&mut self, cond: u32, name: Option<&str>) {
        let mut body = format!("constraint {cond}");
        if let Some(n) = name {
            write!(body, " {}", symbol(n)).unwrap();
        }
        self.line(body);
    }

    /// Classifies how `CaseEq` / `CaseNeq` with operands `args` should be lowered under
    /// [`crate::Options::case_eq_mode`].
    fn case_eq_decision(&self, is_eq: bool, args: &[ValueId]) -> CaseEqDecision {
        let (lv, rv) = (self.nl.value(args[0]), self.nl.value(args[1]));
        if !lv.four_state && !rv.four_state {
            return CaseEqDecision::TwoStateCompare;
        }
        let l_xz = classify_static_xz(self.nl, args[0]);
        let r_xz = classify_static_xz(self.nl, args[1]);
        match self.opts.case_eq_mode {
            CaseEqMode::Reject => CaseEqDecision::Reject(
                "case equality (=== / !==) on 4-state values (X and Z are not modelled: lower with lower_dual_rail first)",
            ),
            CaseEqMode::TwoStateKnown => match (l_xz, r_xz) {
                (StaticXz::None, StaticXz::None) => CaseEqDecision::TwoStateCompare,
                (StaticXz::Definite, StaticXz::None) | (StaticXz::None, StaticXz::Definite) => CaseEqDecision::Reject(
                    "case equality (=== / !==) against X/Z literal (X and Z are not modelled: lower with lower_dual_rail first)",
                ),
                _ => CaseEqDecision::Reject(
                    "case equality (=== / !==) with ambiguous X/Z operands (X and Z are not modelled: lower with lower_dual_rail first)",
                ),
            },
            CaseEqMode::TwoStateAll => match (l_xz, r_xz) {
                (StaticXz::Definite, StaticXz::Definite) => CaseEqDecision::Reject(
                    "case equality (=== / !==) with ambiguous X/Z operands (X and Z are not modelled: lower with lower_dual_rail first)",
                ),
                (StaticXz::Definite, _) | (_, StaticXz::Definite) => {
                    // Under 2-state semantics non-definite operands hold 2-state values, so
                    // `===` against a definite static X/Z literal is strictly 0 and `!==` is 1.
                    CaseEqDecision::FoldConst(!is_eq)
                }
                (StaticXz::None | StaticXz::Maybe, StaticXz::None | StaticXz::Maybe) => {
                    // Under 2-state Btor2, conditional `'x` arms are already modelled as 2-state values.
                    CaseEqDecision::TwoStateCompare
                }
            },
        }
    }

    /// Returns `true` when `id` is a `CaseEq`/`CaseNeq` node that short-circuits to a
    /// constant under [`CaseEqMode::TwoStateAll`] without reading its operands.
    pub(crate) fn is_folded_case_eq(&self, id: ValueId) -> bool {
        matches!(
            &self.nl.value(id).kind,
            ValueKind::Op { op: op @ (NetOp::CaseEq | NetOp::CaseNeq), args }
                if matches!(self.case_eq_decision(matches!(op, NetOp::CaseEq), args), CaseEqDecision::FoldConst(_))
        )
    }

    /// Returns `true` when `id` is reachable from SVA checks/liveness/monitor states and
    /// does not feed any RTL datapath, output, RTL state, memory write, or reset condition.
    pub(crate) fn is_sva_only_isunknown(&self, id: ValueId) -> bool {
        self.sva_only_isunknown.get(id.0 as usize).copied().unwrap_or(false)
    }

    /// Returns `true` when `id` is a `NetOp::IsUnknown` node that lowers directly to
    /// constant `1'b0` under [`crate::Options::effective_isunknown_mode`] without reading
    /// its operand.
    pub(crate) fn is_folded_isunknown(&self, id: ValueId) -> bool {
        matches!(&self.nl.value(id).kind, ValueKind::Op { op: NetOp::IsUnknown, .. })
            && match self.opts.effective_isunknown_mode() {
                IsUnknownMode::AlwaysFalse => true,
                IsUnknownMode::SvaTwoStateKnown => self.is_sva_only_isunknown(id),
                IsUnknownMode::Reject => false,
            }
    }

    /// Lowers a `NetOp::IsUnknown` node according to [`crate::Options::effective_isunknown_mode`].
    fn lower_isunknown(&mut self, cur_id: ValueId) -> Result<u32, Fail> {
        match self.opts.effective_isunknown_mode() {
            IsUnknownMode::AlwaysFalse => Ok(self.num(1, 0)),
            IsUnknownMode::SvaTwoStateKnown if self.is_sva_only_isunknown(cur_id) => {
                self.sva_isunknown_lowered += 1;
                Ok(self.num(1, 0))
            }
            IsUnknownMode::SvaTwoStateKnown => self
                .rejected_value(cur_id, "$isunknown in RTL datapath (X and Z are not modelled: values are two-state)"),
            IsUnknownMode::Reject => {
                self.rejected_value(cur_id, "$isunknown (X and Z are not modelled: values are two-state)")
            }
        }
    }

    /// Computes the mask of netlist [`ValueId`]s reachable from active Btor2 roots
    /// (primary/undriven inputs, outputs, non-cut states, emitted checks, liveness,
    /// reset, read memories' write ports, and traces when `trace_outputs` is enabled),
    /// and populates [`Writer::sva_only_isunknown`] distinguishing SVA-only cones from RTL
    /// datapath cones. Dead/unobserved value nodes and operands of short-circuited
    /// `CaseEq`/`CaseNeq` or folded `IsUnknown` nodes are excluded so they do not eagerly
    /// fail or emit spurious free X inputs.
    fn live_values(&mut self, trace_outputs: bool) -> Vec<bool> {
        let nl = self.nl;
        let n = nl.values.len();
        let mark = |id: ValueId, visited: &mut [bool], stack: &mut Vec<ValueId>| {
            let idx = id.0 as usize;
            if idx < visited.len() && !visited[idx] {
                visited[idx] = true;
                stack.push(id);
            }
        };
        let mark_clk = |c: ClockSpec, visited: &mut [bool], stack: &mut Vec<ValueId>| {
            mark(c.signal, visited, stack);
            if let Some(iff) = c.iff {
                mark(iff, visited, stack);
            }
        };
        let mark_state = |st: &sv_netlist::State, visited: &mut [bool], stack: &mut Vec<ValueId>| {
            mark(st.out, visited, stack);
            mark(st.next, visited, stack);
            if let Some(c) = st.clock {
                mark_clk(c, visited, stack);
            }
            if let Some(en) = st.latch_enable {
                mark(en, visited, stack);
            }
            if let Some(ar) = &st.async_reset {
                mark(ar.signal, visited, stack);
                mark(ar.value, visited, stack);
            }
        };
        let mark_mem_writes =
            |midx: usize, marked_mems: &mut [bool], rtl_live: &mut [bool], rtl_stack: &mut Vec<ValueId>| {
                if midx < marked_mems.len() && !marked_mems[midx] {
                    marked_mems[midx] = true;
                    for wp in &nl.memories[midx].writes {
                        mark(wp.addr, rtl_live, rtl_stack);
                        mark(wp.data, rtl_live, rtl_stack);
                        mark(wp.enable, rtl_live, rtl_stack);
                        if let Some(c) = wp.clock {
                            mark_clk(c, rtl_live, rtl_stack);
                        }
                    }
                }
            };

        // Pass 1: classify RTL-datapath reachability vs SVA-only reachability.
        let mut rtl_live = vec![false; n];
        let mut sva_live = vec![false; n];
        let mut trace_live = vec![false; n];
        let mut rtl_stack: Vec<ValueId> = Vec::new();
        let mut sva_stack: Vec<ValueId> = Vec::new();
        let mut trace_stack: Vec<ValueId> = Vec::new();
        let mut marked_mems = vec![false; nl.memories.len()];

        for o in &nl.outputs {
            mark(o.value, &mut rtl_live, &mut rtl_stack);
        }
        for st in &nl.states {
            if self.cut(&st.name) {
                continue;
            }
            if is_sva_monitor_state(st) {
                mark_state(st, &mut sva_live, &mut sva_stack);
            } else {
                mark_state(st, &mut rtl_live, &mut rtl_stack);
            }
        }
        if let Some(r) = self.opts.reset {
            mark(r.value, &mut rtl_live, &mut rtl_stack);
        }
        for c in &nl.checks {
            mark(c.enable, &mut sva_live, &mut sva_stack);
            mark(c.expr, &mut sva_live, &mut sva_stack);
            if let Some(clk) = c.clock {
                mark_clk(clk, &mut sva_live, &mut sva_stack);
            }
        }
        for l in &nl.liveness {
            mark(l.signal, &mut sva_live, &mut sva_stack);
            mark_clk(l.clock, &mut sva_live, &mut sva_stack);
        }
        if trace_outputs {
            for t in &nl.traces {
                mark(t.value, &mut trace_live, &mut trace_stack);
            }
        }

        let step_cone = |id: ValueId,
                         visited: &mut [bool],
                         stack: &mut Vec<ValueId>,
                         marked_mems: &mut [bool],
                         rtl_live: &mut [bool],
                         rtl_stack: &mut Vec<ValueId>| {
            if self.is_folded_case_eq(id) {
                return;
            }
            match &nl.value(id).kind {
                ValueKind::MemRead { mem, addr } => {
                    mark(*addr, visited, stack);
                    mark_mem_writes(mem.0 as usize, marked_mems, rtl_live, rtl_stack);
                }
                ValueKind::Sampled(si) => {
                    let s = &nl.sampled[*si];
                    mark(s.expr, visited, stack);
                    if let Some(c) = s.clock {
                        mark_clk(c, visited, stack);
                    }
                    if let Some(g) = s.gate {
                        mark(g, visited, stack);
                    }
                }
                ValueKind::ClockEdge(c) => mark_clk(*c, visited, stack),
                ValueKind::Op { args, .. } => {
                    for &a in args {
                        mark(a, visited, stack);
                    }
                }
                _ => {}
            }
        };

        loop {
            let mut progressed = false;
            while let Some(id) = rtl_stack.pop() {
                progressed = true;
                if self.is_folded_case_eq(id) {
                    continue;
                }
                match &nl.value(id).kind {
                    ValueKind::MemRead { mem, addr } => {
                        mark(*addr, &mut rtl_live, &mut rtl_stack);
                        mark_mem_writes(mem.0 as usize, &mut marked_mems, &mut rtl_live, &mut rtl_stack);
                    }
                    ValueKind::Sampled(si) => {
                        let s = &nl.sampled[*si];
                        mark(s.expr, &mut rtl_live, &mut rtl_stack);
                        if let Some(c) = s.clock {
                            mark_clk(c, &mut rtl_live, &mut rtl_stack);
                        }
                        if let Some(g) = s.gate {
                            mark(g, &mut rtl_live, &mut rtl_stack);
                        }
                    }
                    ValueKind::ClockEdge(c) => mark_clk(*c, &mut rtl_live, &mut rtl_stack),
                    ValueKind::Op { args, .. } => {
                        for &a in args {
                            mark(a, &mut rtl_live, &mut rtl_stack);
                        }
                    }
                    _ => {}
                }
            }
            while let Some(id) = sva_stack.pop() {
                progressed = true;
                step_cone(id, &mut sva_live, &mut sva_stack, &mut marked_mems, &mut rtl_live, &mut rtl_stack);
            }
            while let Some(id) = trace_stack.pop() {
                progressed = true;
                step_cone(id, &mut trace_live, &mut trace_stack, &mut marked_mems, &mut rtl_live, &mut rtl_stack);
            }
            if !progressed {
                break;
            }
        }

        self.sva_only_isunknown = (0..n).map(|i| !rtl_live[i] && sva_live[i]).collect();

        // Pass 2: exact emission liveness, skipping operands of folded `CaseEq`/`CaseNeq`
        // and folded `IsUnknown` nodes so they do not emit spurious free X inputs.
        let mut live = vec![false; n];
        let mut live_mems = vec![false; nl.memories.len()];
        let mut stack: Vec<ValueId> = Vec::new();

        for (i, v) in nl.values.iter().enumerate() {
            if matches!(v.kind, ValueKind::Input(_) | ValueKind::Undriven(_)) {
                mark(ValueId(i as u32), &mut live, &mut stack);
            }
        }
        for o in &nl.outputs {
            mark(o.value, &mut live, &mut stack);
        }
        for st in &nl.states {
            if self.cut(&st.name) {
                continue;
            }
            mark_state(st, &mut live, &mut stack);
        }
        for c in &nl.checks {
            if c.kind == CheckKind::Cover && !self.opts.covers {
                continue;
            }
            mark(c.enable, &mut live, &mut stack);
            mark(c.expr, &mut live, &mut stack);
            if let Some(clk) = c.clock {
                mark_clk(clk, &mut live, &mut stack);
            }
        }
        for l in &nl.liveness {
            mark(l.signal, &mut live, &mut stack);
            mark_clk(l.clock, &mut live, &mut stack);
        }
        if let Some(r) = self.opts.reset {
            mark(r.value, &mut live, &mut stack);
        }
        if trace_outputs {
            for t in &nl.traces {
                mark(t.value, &mut live, &mut stack);
            }
        }

        while let Some(id) = stack.pop() {
            if self.is_folded_case_eq(id) || self.is_folded_isunknown(id) {
                continue;
            }
            match &nl.value(id).kind {
                ValueKind::MemRead { mem, addr } => {
                    mark(*addr, &mut live, &mut stack);
                    let midx = mem.0 as usize;
                    if midx < live_mems.len() && !live_mems[midx] {
                        live_mems[midx] = true;
                        for wp in &nl.memories[midx].writes {
                            mark(wp.addr, &mut live, &mut stack);
                            mark(wp.data, &mut live, &mut stack);
                            mark(wp.enable, &mut live, &mut stack);
                            if let Some(c) = wp.clock {
                                mark_clk(c, &mut live, &mut stack);
                            }
                        }
                    }
                }
                ValueKind::Sampled(si) => {
                    let s = &nl.sampled[*si];
                    mark(s.expr, &mut live, &mut stack);
                    if let Some(c) = s.clock {
                        mark_clk(c, &mut live, &mut stack);
                    }
                    if let Some(g) = s.gate {
                        mark(g, &mut live, &mut stack);
                    }
                }
                ValueKind::ClockEdge(c) => mark_clk(*c, &mut live, &mut stack),
                ValueKind::Op { args, .. } => {
                    for &a in args {
                        mark(a, &mut live, &mut stack);
                    }
                }
                _ => {}
            }
        }

        live
    }

    // ---- driver

    /// Runs the full Btor2 emission sequence: init constants, clock waves, DAG values,
    /// concurrent property check, registers, computed-clock registers, memory write ports,
    /// formal checks, reset constraint, liveness/fairness, `next` lines, and optional traces.
    pub(crate) fn run(&mut self, trace_outputs: bool) -> Result<(), Fail> {
        let nl = self.nl;
        // The format wants an initial value declared before the state it initialises
        // (the reference parser refuses the other order), and a register can be
        // reached from logic long before its own turn below. So the constants go first.
        for st in &nl.states {
            if let Some(init) = self.init_bits(st) {
                self.konst(init);
            }
        }
        self.clock_waves();
        let live = self.live_values(trace_outputs);
        // Live values in netlist order (topological), so names come out in
        // declaration order without eagerly failing on dead/unobserved nodes.
        for (i, &is_live) in live.iter().enumerate() {
            if !is_live {
                continue;
            }
            self.value(ValueId(i as u32))?;
        }
        // Concurrent properties are written through the checks Netlist::compile_properties
        // made for them; the rest are left out, which is only safe for assertions and covers.
        let left_out: Vec<(usize, &sv_semantic::BoundProperty)> = nl
            .properties
            .iter()
            .enumerate()
            .filter(|(i, _)| {
                nl.property_checks.get(*i).copied().flatten().is_none()
                    && nl.property_liveness.get(*i).copied().flatten().is_none()
            })
            .collect();
        if !left_out.is_empty() {
            if let Some((idx, prop)) =
                left_out.iter().find(|(_, p)| matches!(p.kind, PropKind::Assume | PropKind::Restrict))
            {
                let hier = nl.property_names.get(*idx).map(String::as_str);
                return self.unsupported_at(
                    prop.loc,
                    hier,
                    "concurrent assumptions in the RTL (assume or restrict property) that are not compiled to checks: leaving them out would make the model weaker than the design says",
                );
            }
            self.notes.push(format!(
                "{} concurrent assertion(s) or cover(s) in the RTL are not written (see Netlist::compile_properties)",
                left_out.len()
            ));
        }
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
                let sig = self.value(r.signal)?;
                let sig = self.bool(sig);
                let on = if r.active_high { sig } else { self.un("not", sig) };
                let val = self.value(r.value)?;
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
                let sig = self.value(r.signal)?;
                let sig = self.bool(sig);
                let on = if r.active_high { sig } else { self.un("not", sig) };
                let val = self.value(r.value)?;
                n = self.ite(on, val, n);
                held = self.ite(on, val, held);
            }
            let srt = self.sort(st.width);
            self.pending.push((srt, before, held));
            self.pending.push((srt, data, n));
        }
        // Memory writes: later ports win.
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
        // Checks.
        let mut bads = 0;
        let mut covers_left_out = 0;
        for c in &nl.checks {
            if c.kind == CheckKind::Cover && !self.opts.covers {
                covers_left_out += 1;
                continue;
            }
            let en = self.value(c.enable)?;
            let en = self.bool(en);
            let ex = self.value(c.expr)?;
            let ex = self.bool(ex);
            if self.is_computed(c.clock) {
                // On a computed clock the edge is seen one step late, so the check is on
                // what the edge sampled: whether it failed (or was hit) in the step before.
                let edge = self.computed_edge(c.clock.expect("a computed clock"))?;
                let cover = c.kind == CheckKind::Cover;
                let then = if cover { ex } else { self.un("not", ex) };
                let then = self.bin("and", en, then);
                let was = self.value_before(then, true);
                let at_edge = self.bin("and", edge, was);
                if c.kind == CheckKind::Assume {
                    let ok = self.un("not", at_edge);
                    self.constraint(ok, check_label(c));
                } else {
                    self.bad(at_edge, c);
                    bads += usize::from(!cover);
                }
                continue;
            }
            // On both edges, a clocked check is looked at only at its own clock edge.
            let en = self.on_edge(c.clock, en)?;
            match c.kind {
                CheckKind::Assert => {
                    let nex = self.un("not", ex);
                    let bad = self.bin("and", en, nex);
                    self.bad(bad, c);
                    bads += 1;
                }
                CheckKind::Assume => {
                    let nen = self.un("not", en);
                    let ok = self.bin("or", nen, ex);
                    self.constraint(ok, check_label(c));
                }
                CheckKind::Cover if self.opts.covers => {
                    let hit = self.bin("and", en, ex);
                    self.bad(hit, c);
                }
                CheckKind::Cover => covers_left_out += 1,
            }
        }
        // The reset: held for the first steps, off after them.
        if let Some(r) = self.opts.reset {
            let on = self.value(r.value)?;
            let on = self.bool(on);
            let off = self.un("not", on);
            let name = format!("{}_reset", self.opts.name_prefix);
            if let Some(early) = self.reset_early() {
                let held = self.ite(early, on, off);
                self.constraint(held, Some(&name));
            } else {
                self.constraint(off, Some(&name));
            }
        }
        // Liveness: a `justice` line that a trace hitting it infinitely often witnesses, or
        // a `fair` line that every such trace has to hit infinitely often.
        if !nl.liveness.is_empty() && !self.async_groups.is_empty() {
            if let Some(dt) = self.det_tick {
                let fname = symbol(&format!("{}_async_fair_det", self.opts.name_prefix));
                self.line(format!("fair {dt} {fname}"));
            }
            for i in 0..self.async_groups.len() {
                let tick = self.async_groups[i].tick;
                let fname = symbol(&format!("{}_async_fair_{}", self.opts.name_prefix, self.async_groups[i].name));
                self.line(format!("fair {tick} {fname}"));
            }
        }
        for l in &nl.liveness {
            let v = self.value(l.signal)?;
            let mut v = self.bool(v);
            if l.assume {
                if !l.raw_step {
                    if self.is_computed(Some(l.clock)) {
                        let edge = self.computed_edge(l.clock)?;
                        let was = self.value_before(v, false);
                        v = self.bin("and", edge, was);
                    } else if let Some(f) = self.fire(Some(l.clock))? {
                        v = self.bin("and", f, v);
                    }
                }
                let mut body = format!("fair {v}");
                if let Some(name) = &l.label {
                    write!(body, " {}", symbol(name)).unwrap();
                }
                self.line(body);
            } else {
                let mut body = format!("justice 1 {v}");
                if let Some(name) = &l.label {
                    write!(body, " {}", symbol(name)).unwrap();
                }
                self.line(body);
                bads += 1;
            }
        }
        if self.sva_isunknown_lowered > 0 {
            self.notes.push(format!(
                "{} $isunknown() call(s) in SVA properties lowered as 1'b0 in 2-state mode",
                self.sva_isunknown_lowered
            ));
        }
        if covers_left_out > 0 {
            self.notes.push(format!("{covers_left_out} cover(s) in the RTL are not written (see Options::covers)"));
        }
        // `next` lines last; history registers may still be added while
        // lowering them, so loop by index.
        let mut i = 0;
        while i < self.pending.len() {
            let (srt, s, n) = self.pending[i];
            self.line(format!("next {srt} {s} {n}"));
            i += 1;
        }
        if bads == 0 {
            self.notes.push("the design has no assertions".into());
        }
        if trace_outputs {
            self.text.push_str(&self.opts.trace_marker);
            self.text.push('\n');
            let mut named: Vec<(String, ValueId)> = Vec::new();
            for t in &nl.traces {
                match nl.value(t.value).kind {
                    ValueKind::Input(_) => {}
                    // A register is a named state already; a latch, computed-clock flop, or
                    // transparent async-reset flop's value is combinational over its backing state.
                    ValueKind::StateOut(s)
                        if nl.states[s.0 as usize].latch_enable.is_none()
                            && !self.computed.contains(&(s.0 as usize))
                            && !(self.opts.transparent_async_reset
                                && nl.states[s.0 as usize].async_reset.is_some()) => {}
                    _ => named.push((t.name.clone(), t.value)),
                }
            }
            named.sort();
            named.dedup_by(|a, b| a.0 == b.0);
            for (name, v) in named {
                let n = self.value(v)?;
                let name = symbol(&name);
                self.line(format!("output {n} {name}"));
            }
        }
        Ok(())
    }
}
