//! Value lowering, combinational [`NetOp`] translation, and 4-state `CaseEq` / `IsUnknown` policies.

use std::collections::HashSet;

use sv_netlist::{FreeKind, NetOp, Netlist, ValueId, ValueKind};
use sv_semantic::{BitState, CVal};

use crate::{bits, Btor2AbstractionInput, Btor2XSource, CaseEqMode, Fail, IsUnknownMode, Writer};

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
}
