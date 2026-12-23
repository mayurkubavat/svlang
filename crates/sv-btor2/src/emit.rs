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
//! - [`NetOp::CaseEq`]/[`NetOp::CaseNeq`] on 4-state operands and [`NetOp::IsUnknown`]
//!   are rejected with [`Fail::Rejected`] rather than approximated in 2-state Btor2.
//! - Partial undriven slices compare against the parent signal's full declared
//!   width so `[3:0]` of an 8-bit signal is never mislabeled as the whole signal.

use std::fmt::Write as _;

use sv_netlist::{CheckKind, FreeKind, MemId, NetOp, ValueId, ValueKind};
use sv_semantic::{BitState, CVal, PropKind, SampledKind};

use crate::{
    bits, bits_x_as_one, check_label, rejected, symbol, unsupported, Btor2AbstractionInput, Btor2XSource, Fail,
    NonResettableInit, Writer,
};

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

    fn input(&mut self, w: u32, name: &str) -> u32 {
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
                // A clock the model drives is held to its wave.
                if let Some(level) = self.waves.iter().find(|k| k.signal == id).map(|k| k.level) {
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
                self.state(w, &st.name)
            }
            ValueKind::MemRead { mem, addr } => {
                let a = self.value(*addr)?;
                let (m, _, iw) = self.memory(*mem)?;
                let a = self.resize_addr(a, iw);
                self.op("read", w, &[m, a], "")
            }
            ValueKind::Sampled(i) => self.sampled(*i)?,
            ValueKind::ClockEdge(c) => self.clock_edge_node(*c)?,
            ValueKind::Op { op, args } => {
                let mut a = Vec::with_capacity(args.len());
                for x in args {
                    a.push(self.value(*x)?);
                }
                self.netop(op, &a, args, w)?
            }
        })
    }

    /// Lowers a combinational [`NetOp`] node over already-lowered Btor2 operands `a`.
    pub(crate) fn netop(&mut self, op: &NetOp, a: &[u32], ids: &[ValueId], w: u32) -> Result<u32, Fail> {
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
                    return unsupported("non-constant power");
                };
                let exp = if !c.known() || c.v.is_neg() || c.v.active_bits() > 13 {
                    None
                } else {
                    c.v.to_i128().filter(|&e| (0..=4096).contains(&e))
                };
                let Some(exp) = exp else {
                    return unsupported("power with a negative, unknown or large exponent");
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
                let (lv, rv) = (self.nl.value(ids[0]), self.nl.value(ids[1]));
                if !lv.four_state && !rv.four_state {
                    self.cmp(if matches!(op, CaseEq) { "eq" } else { "neq" }, a[0], a[1])
                } else {
                    return rejected(
                        "case equality (=== / !==) on 4-state values (X and Z are not modelled: lower with lower_dual_rail first)",
                    );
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
            IsUnknown => return rejected("$isunknown (X and Z are not modelled: values are two-state)"),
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
        // On both edges, history moves only at this function's own clock edge.
        let gate = match (self.fire(clock)?, gate) {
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
                        return unsupported(format!(
                            "unknown initial word values of memory {} kept as an array (raise the blast limit)",
                            mem_name
                        ));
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
                    return unsupported(format!(
                        "initial values of memory {} kept as an array (raise the blast limit)",
                        mem_name
                    ));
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
    fn constraint(&mut self, cond: u32, name: Option<&str>) {
        let mut body = format!("constraint {cond}");
        if let Some(n) = name {
            write!(body, " {}", symbol(n)).unwrap();
        }
        self.line(body);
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
        // Values in netlist order (topological), so names come out in
        // declaration order.
        for i in 0..nl.values.len() {
            self.value(ValueId(i as u32))?;
        }
        // Concurrent properties are written through the checks Netlist::compile_properties
        // made for them; the rest are left out, which is only safe for assertions and covers.
        let left_out: Vec<&sv_semantic::BoundProperty> = nl
            .properties
            .iter()
            .enumerate()
            .filter(|(i, _)| {
                nl.property_checks.get(*i).copied().flatten().is_none()
                    && nl.property_liveness.get(*i).copied().flatten().is_none()
            })
            .map(|(_, p)| p)
            .collect();
        if !left_out.is_empty() {
            let assumes = left_out.iter().any(|p| matches!(p.kind, PropKind::Assume | PropKind::Restrict));
            if assumes {
                return unsupported(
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
            // register on a computed clock (its next values follow below).
            if st.latch_enable.is_some() || self.computed.contains(&(st.id.0 as usize)) {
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
            let en = self.value(c.enable)?;
            let en = self.bool(en);
            let ex = self.value(c.expr)?;
            let ex = self.bool(ex);
            if self.is_computed(c.clock) {
                // On a computed clock the edge is seen one step late, so the check is on
                // what the edge sampled: whether it failed (or was hit) in the step before.
                let edge = self.computed_edge(c.clock.expect("a computed clock"))?;
                let cover = c.kind == CheckKind::Cover;
                if cover && !self.opts.covers {
                    covers_left_out += 1;
                    continue;
                }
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
            if r.steps == 0 {
                self.constraint(off, Some(&name));
            } else {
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
                let held = self.ite(early, on, off);
                self.constraint(held, Some(&name));
            }
        }
        // Liveness: a `justice` line that a trace hitting it infinitely often witnesses, or
        // a `fair` line that every such trace has to hit infinitely often.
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
                    // A register is a named state already; a latch's value is not.
                    ValueKind::StateOut(s)
                        if nl.states[s.0 as usize].latch_enable.is_none()
                            && !self.computed.contains(&(s.0 as usize)) => {}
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
