//! Symbolic procedural execution for `always_ff`, `always_comb`, `always_latch`,
//! `always @(...)`, and `always @*` blocks (IEEE 1800-2023 Clauses 9, 10, 12).
//!
//! # Architecture & Submodules
//!
//! - `mod.rs`: procedural context ([`ProcCtx`]), block entrypoints (`always_comb`,
//!   `always_latch`, `always_ff`), clocked state finalization, and expression binding helpers.
//! - `stmt.rs`: statement execution (`if`, `case`/`casez`/`casex`/`inside`, branch merging,
//!   immediate assertions, blocking/non-blocking assignments, `return`).
//! - `lhs.rs`: LHS decomposition and packed/unpacked/memory read-modify-write lowering.
//! - `async_reset.rs`: sensitivity-list parsing and asynchronous reset / synchronous clear
//!   pattern extraction.

mod async_reset;
mod lhs;
mod stmt;

pub(crate) use async_reset::unwrap_single_if_stmt;

use std::rc::Rc;

use sv_semantic::fx::FxMap;
use sv_semantic::{
    CVal, ElabItem, ExprArena, ExprBinder, ExprId, InstanceId, Int, Loc, LocalBinding, LocalId, RtlType, SymbolId,
};
use sv_syntax::{Child, NodeId, SyntaxKind, Tree};

use crate::builder::{BuildKind, NetBuilder};
use crate::drivers::DriverKind;
use crate::expr_lower::{coerce_two_state_en, extract_lsb_bit0, ExprLowerer, ObjSlot, ObjVal};
use crate::ir::{AsyncReset, BranchOrigin, ClockSpec, DecisionModifier, Edge, NetOp, State, StateId, ValueId};
use crate::lower::{own_first_tok, subtree_preorder, DesignLowerer};

use async_reset::{
    event_edge, extract_root_symbol, has_edge_kw, match_async_reset_or_sync_clear, top_if_else_stmt,
    unwrap_if_or_async_ternary, AsyncBranch, AsyncTop,
};

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(crate) enum ProcKind {
    Clocked,
    AlwaysComb,
    AlwaysLatch,
    LegacyComb,
    Subroutine,
    Initial,
}

impl ProcKind {
    #[inline]
    pub(crate) const fn is_comb(self) -> bool {
        matches!(self, Self::AlwaysComb | Self::LegacyComb)
    }

    #[inline]
    pub(crate) const fn is_ff(self) -> bool {
        matches!(self, Self::Clocked)
    }

    #[inline]
    pub(crate) const fn is_latch(self) -> bool {
        matches!(self, Self::AlwaysLatch)
    }

    #[inline]
    pub(crate) const fn is_initial(self) -> bool {
        matches!(self, Self::Initial)
    }

    /// True when per-bit runtime write-enable expressions (`write_cond`) are needed
    /// for transparent-latch synthesis (`always_latch` and legacy `always @*` / level-sensitive `always`).
    #[inline]
    pub(crate) const fn tracks_write_cond(self) -> bool {
        matches!(self, Self::AlwaysLatch | Self::LegacyComb)
    }
}

/// Compact bitset storing up to 128 bits inline without heap allocation,
/// spilling to a packed `Vec<u64>` for wider signals.
#[derive(Clone, Debug, PartialEq, Eq)]
pub(crate) struct SmallBitSet {
    len: u32,
    storage: BitStorage,
}

#[derive(Clone, Debug, PartialEq, Eq)]
enum BitStorage {
    Inline([u64; 2]),
    Heap(Vec<u64>),
}

impl SmallBitSet {
    pub fn new(num_bits: usize) -> Self {
        let storage = if num_bits <= 128 {
            BitStorage::Inline([0u64; 2])
        } else {
            BitStorage::Heap(vec![0u64; num_bits.div_ceil(64)])
        };
        Self { len: num_bits as u32, storage }
    }

    #[inline]
    pub fn len(&self) -> usize {
        self.len as usize
    }

    #[inline]
    fn words(&self) -> &[u64] {
        match &self.storage {
            BitStorage::Inline(arr) => arr,
            BitStorage::Heap(v) => v,
        }
    }

    #[inline]
    fn words_mut(&mut self) -> &mut [u64] {
        match &mut self.storage {
            BitStorage::Inline(arr) => arr,
            BitStorage::Heap(v) => v,
        }
    }

    #[inline]
    pub fn get(&self, bit: usize) -> bool {
        debug_assert!(bit < self.len());
        ((self.words()[bit >> 6] >> (bit & 63)) & 1) != 0
    }

    /// Sets all bits in the half-open range `[lo..hi_excl)`.
    pub fn set_range(&mut self, lo: usize, hi_excl: usize) {
        let hi_excl = hi_excl.min(self.len());
        if lo >= hi_excl {
            return;
        }
        let first_w = lo >> 6;
        let last_w = (hi_excl - 1) >> 6;
        let lo_mask = !0u64 << (lo & 63);
        let hi_rem = hi_excl & 63;
        let hi_mask = if hi_rem == 0 { !0u64 } else { (1u64 << hi_rem) - 1 };
        let words = self.words_mut();
        if first_w == last_w {
            words[first_w] |= lo_mask & hi_mask;
        } else {
            words[first_w] |= lo_mask;
            for w in &mut words[first_w + 1..last_w] {
                *w = !0u64;
            }
            words[last_w] |= hi_mask;
        }
    }

    /// Returns `true` if every bit in the inclusive range `[lo..=hi_incl]` is set.
    pub fn all_in_range(&self, lo: usize, hi_incl: usize) -> bool {
        if lo > hi_incl {
            return true;
        }
        debug_assert!(hi_incl < self.len());
        if hi_incl >= self.len() {
            return false;
        }
        let hi_excl = hi_incl + 1;
        let first_w = lo >> 6;
        let last_w = hi_incl >> 6;
        let lo_mask = !0u64 << (lo & 63);
        let hi_rem = hi_excl & 63;
        let hi_mask = if hi_rem == 0 { !0u64 } else { (1u64 << hi_rem) - 1 };
        let words = self.words();
        if first_w == last_w {
            let mask = lo_mask & hi_mask;
            (words[first_w] & mask) == mask
        } else {
            if (words[first_w] & lo_mask) != lo_mask {
                return false;
            }
            if words[first_w + 1..last_w].iter().any(|&w| w != !0u64) {
                return false;
            }
            (words[last_w] & hi_mask) == hi_mask
        }
    }

    /// Returns `true` if any bit set in `self` is unset in `other` (`(self & !other) != 0`).
    pub fn has_bit_not_in(&self, other: &Self) -> bool {
        debug_assert_eq!(self.len, other.len);
        self.words().iter().zip(other.words()).any(|(&a, &b)| (a & !b) != 0)
    }

    pub fn union_with(&mut self, other: &Self) {
        debug_assert_eq!(self.len, other.len);
        for (dst, &src) in self.words_mut().iter_mut().zip(other.words()) {
            *dst |= src;
        }
    }

    pub fn union(a: &Self, b: &Self) -> Self {
        let mut out = a.clone();
        out.union_with(b);
        out
    }

    pub fn intersect_with(&mut self, other: &Self) {
        debug_assert_eq!(self.len, other.len);
        for (dst, &src) in self.words_mut().iter_mut().zip(other.words()) {
            *dst &= src;
        }
    }

    pub fn intersect(a: &Self, b: &Self) -> Self {
        let mut out = a.clone();
        out.intersect_with(b);
        out
    }

    /// Maximal contiguous inclusive `[lo, hi]` ranges of set bits.
    pub fn contiguous_runs(&self) -> Vec<(u32, u32)> {
        let mut out = Vec::new();
        let n = self.len();
        let words = self.words();
        let mut i = 0usize;
        while i < n {
            let w_idx = i >> 6;
            let bit_in_w = i & 63;
            let shifted = words[w_idx] >> bit_in_w;
            if shifted == 0 {
                i = (w_idx + 1) << 6;
                continue;
            }
            let start = i + shifted.trailing_zeros() as usize;
            if start >= n {
                break;
            }
            let mut end = start;
            while end < n {
                let ew_idx = end >> 6;
                let ebit = end & 63;
                let eshifted = words[ew_idx] >> ebit;
                let ones = eshifted.trailing_ones() as usize;
                let avail = (64 - ebit).min(n - end);
                if ones < avail {
                    end += ones;
                    break;
                }
                end += avail;
            }
            out.push((start as u32, (end - 1) as u32));
            i = end;
        }
        out
    }

    /// Maximal contiguous inclusive `[lo, hi]` ranges of set bits sharing the same `tag` bit.
    pub fn contiguous_runs_with_tag(&self, tag: &Self) -> Vec<(u32, u32, bool)> {
        debug_assert_eq!(self.len, tag.len);
        let mut out = Vec::new();
        let n = self.len();
        let mut i = 0usize;
        while i < n {
            if !self.get(i) {
                let w_idx = i >> 6;
                let bit_in_w = i & 63;
                let shifted = self.words()[w_idx] >> bit_in_w;
                if shifted == 0 {
                    i = (w_idx + 1) << 6;
                } else {
                    i += shifted.trailing_zeros() as usize;
                }
                continue;
            }
            let start = i;
            let t = tag.get(i);
            while i + 1 < n && self.get(i + 1) && tag.get(i + 1) == t {
                i += 1;
            }
            out.push((start as u32, i as u32, t));
            i += 1;
        }
        out
    }
}

#[derive(Clone, Debug)]
pub(crate) struct SlotWriteState {
    /// Current blocking-read value for this slot inside the procedural block.
    pub cur_val: ValueId,
    /// Staged next-state / combinational output value for this slot.
    pub next_val: ValueId,
    /// Per-bit flag: `true` if any statement in this block ever wrote bit `b`.
    pub ever_written: SmallBitSet,
    /// Per-bit syntactic definite-assignment flag (for `always_comb` latch checking).
    pub def_written: SmallBitSet,
    /// Per-bit runtime write-enable condition (for `always_latch` / legacy comb enable extraction;
    /// empty when `!env.kind.tracks_write_cond()`).
    pub write_cond: Vec<ValueId>,
    /// Source location of the first write to this slot in the block.
    pub first_loc: Loc,
    /// Whether any blocking (`=`) assignment targeted this slot in the current clocked block.
    pub has_blocking: bool,
    /// Whether any non-blocking (`<=`) assignment targeted this slot in the current clocked block.
    pub has_nba: bool,
}

/// Per-slot procedural write map with copy-on-write sharing across branches.
pub(crate) type SlotWriteMap = FxMap<usize, Rc<SlotWriteState>>;

/// Immutable per-block metadata shared across branch clones via `Rc`.
#[derive(Clone, Debug)]
pub(crate) struct ProcBlockEnv {
    pub inst_id: InstanceId,
    pub scope_prefix: String,
    pub gen_consts: Vec<(String, CVal)>,
    pub kind: ProcKind,
    pub active_clock: Option<ClockSpec>,
    pub ret_local: Option<(LocalId, RtlType)>,
    pub mem_writes_start: Vec<usize>,
}

#[derive(Clone)]
pub(crate) struct ProcCtx {
    pub env: Rc<ProcBlockEnv>,
    pub path_cond: ValueId,
    pub returned_cond: ValueId,
    pub break_cond: ValueId,
    pub continue_cond: ValueId,
    pub cur_syms: FxMap<SymbolId, ObjVal>,
    pub cur_locals: FxMap<LocalId, ObjVal>,
    pub local_decls: FxMap<String, LocalBinding>,
    pub local_typedefs: FxMap<String, RtlType>,
    pub local_typedef_bounds: FxMap<String, (i128, i128)>,
    pub slot_writes: SlotWriteMap,
    pub def_gated: bool,
    pub unconditional_lids: Vec<LocalId>,
    pub loop_depth: u32,
}

impl ProcCtx {
    pub fn new(
        builder: &mut NetBuilder,
        inst_id: InstanceId,
        scope_prefix: String,
        gen_consts: Vec<(String, CVal)>,
        kind: ProcKind,
        active_clock: Option<ClockSpec>,
        loc: Loc,
    ) -> Self {
        let one = builder.alloc_const(CVal::new(1, false, 1), false, loc);
        let zero = builder.alloc_const(CVal::new(1, false, 0), false, loc);
        let mem_writes_start = builder.memories.iter().map(|m| m.writes.len()).collect();
        Self {
            env: Rc::new(ProcBlockEnv {
                inst_id,
                scope_prefix,
                gen_consts,
                kind,
                active_clock,
                ret_local: None,
                mem_writes_start,
            }),
            path_cond: one,
            returned_cond: zero,
            break_cond: zero,
            continue_cond: zero,
            cur_syms: FxMap::default(),
            cur_locals: FxMap::default(),
            local_decls: FxMap::default(),
            local_typedefs: FxMap::default(),
            local_typedef_bounds: FxMap::default(),
            slot_writes: FxMap::default(),
            def_gated: false,
            unconditional_lids: Vec::new(),
            loop_depth: 0,
        }
    }

    pub fn jump_is_clean(&self, builder: &NetBuilder) -> bool {
        if self.def_gated {
            return false;
        }
        for &c in &[self.returned_cond, self.break_cond, self.continue_cond] {
            let is_zero = builder.const_cval(c).is_some_and(|cv| cv.known() && !cv.is_true());
            if !is_zero {
                return false;
            }
        }
        true
    }

    pub fn local_reach(&self, builder: &mut NetBuilder, loc: Loc) -> ValueId {
        let not_ret = builder.alloc_not1(self.returned_cond, loc);
        let not_brk = builder.alloc_not1(self.break_cond, loc);
        let not_cnt = builder.alloc_not1(self.continue_cond, loc);
        let a = builder.alloc_and1(not_ret, not_brk, loc);
        builder.alloc_and1(a, not_cnt, loc)
    }

    pub fn effective_reach(&self, builder: &mut NetBuilder, loc: Loc) -> ValueId {
        let lr = self.local_reach(builder, loc);
        builder.alloc_and1(self.path_cond, lr, loc)
    }

    pub fn restore_scope(
        &mut self,
        builder: &NetBuilder,
        mut saved_decls: FxMap<String, LocalBinding>,
        saved_tdefs: FxMap<String, RtlType>,
        saved_tdef_bounds: FxMap<String, (i128, i128)>,
    ) {
        for lb in saved_decls.values_mut() {
            if let Some(ov) = self.cur_locals.get(&lb.id) {
                lb.cval = ov.as_packed().and_then(|v| builder.const_cval(v).cloned());
            }
        }
        self.local_decls = saved_decls;
        self.local_typedefs = saved_tdefs;
        self.local_typedef_bounds = saved_tdef_bounds;
    }

    pub fn is_statically_unreachable(&self, builder: &NetBuilder) -> bool {
        if let Some(cv) = builder.const_cval(self.path_cond) {
            if cv.known() && !cv.is_true() {
                return true;
            }
        }
        for &c in &[self.returned_cond, self.break_cond, self.continue_cond] {
            if let Some(cv) = builder.const_cval(c) {
                if cv.known() && cv.is_true() {
                    return true;
                }
            }
        }
        false
    }
}

/// Projection step from a root `SymbolId` or `LocalId` on an assignment LHS.
#[derive(Clone, Debug)]
pub(super) enum LhsStep {
    StructField(String),
    PackedConstSlice {
        lo: u32,
        width: u32,
        slice_total_w: u32,
        rhs_lo: u32,
    },
    PackedDynSlice {
        in_bounds: ValueId,
        bit_lo: ValueId,
        slice_w: u32,
    },
    PackedIndexedSlice {
        idx_val: ValueId,
        idx_signed: bool,
        bounds: (i128, i128),
        elem_w: u32,
        count: u32,
        ascending: bool,
    },
    ArrayElem {
        idx_val: ValueId,
        idx_signed: bool,
        dim: (i128, i128),
        elem_ty: RtlType,
    },
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub(super) enum ResetTarget {
    Symbol(SymbolId),
    Member { base: Box<ResetTarget>, field: String },
    Bit { base: Box<ResetTarget>, index: i128 },
}

pub(super) enum ConstCasePat {
    Exact { val: CVal, cw: u32, cs: bool },
    Wild { val: CVal, wild_mask: Int, cw: u32, cs: bool },
    Range { lo: CVal, hi: CVal, cw: u32, cs: bool },
}

#[derive(Clone)]
struct BitCube {
    val: Int,
    mask: Int,
}

fn push_range_cubes(mut cur: Int, hi: &Int, dom_w: u32, out: &mut Vec<BitCube>) {
    let one = Int::from(1);
    let all_mask = one.shl(dom_w).sub(&one);
    while cur <= *hi {
        let mut max_k = 0u32;
        while max_k < dom_w && !cur.bit(max_k) {
            let block_end = cur.or(&one.shl(max_k + 1).sub(&one));
            if block_end <= *hi {
                max_k += 1;
            } else {
                break;
            }
        }
        let dc_mask = if max_k == 0 { Int::from(0) } else { one.shl(max_k).sub(&one) };
        let mask = all_mask.and(&dc_mask.not()).trunc(dom_w, false);
        let val = cur.and(&mask).trunc(dom_w, false);
        out.push(BitCube { val, mask });
        let block_end = cur.or(&dc_mask);
        if block_end == *hi {
            break;
        }
        cur = block_end.add(&one);
    }
}

fn push_wild_cube(val: &CVal, wild_mask: &Int, cw: u32, cs: bool, dom_w: u32, dom_s: bool, out: &mut Vec<BitCube>) {
    if cw < dom_w {
        return;
    }
    let keep = wild_mask.not().trunc(cw.max(1), false);
    let mut mask = keep.trunc(dom_w, false);
    let mut v = val.bits_v().and(&mask).trunc(dom_w, false);
    if cw > dom_w {
        let upper_keep = keep.bits(dom_w, cw - dom_w);
        if !upper_keep.is_zero() {
            let upper_val = val.bits_v().bits(dom_w, cw - dom_w).and(&upper_keep);
            if dom_s && cs {
                let need_one = !upper_val.is_zero();
                let need_zero = upper_val != upper_keep;
                if need_one && need_zero {
                    return;
                }
                let sign_bit = dom_w - 1;
                if mask.bit(sign_bit) && v.bit(sign_bit) != need_one {
                    return;
                }
                let sbit = Int::from(1).shl(sign_bit);
                mask = mask.or(&sbit).trunc(dom_w, false);
                if need_one {
                    v = v.or(&sbit).trunc(dom_w, false);
                } else {
                    v = v.and(&sbit.not()).trunc(dom_w, false);
                }
            } else if !upper_val.is_zero() {
                return;
            }
        }
    }
    out.push(BitCube { val: v, mask });
}

fn push_pat_cubes(pat: &ConstCasePat, dom_w: u32, dom_s: bool, out: &mut Vec<BitCube>) {
    match pat {
        ConstCasePat::Exact { val, cw, cs } => {
            if !val.known() {
                return;
            }
            push_wild_cube(val, &Int::from(0), *cw, *cs, dom_w, dom_s, out);
        }
        ConstCasePat::Wild { val, wild_mask, cw, cs } => {
            push_wild_cube(val, wild_mask, *cw, *cs, dom_w, dom_s, out);
        }
        ConstCasePat::Range { lo, hi, cw, cs } => {
            if !lo.known() || !hi.known() || *cw < dom_w {
                return;
            }
            let one = Int::from(1);
            let two_w = one.shl(dom_w);
            if *cs && (dom_s || *cw == dom_w) {
                let half = one.shl(dom_w - 1);
                let min_s = Int::from(0).sub(&half);
                let max_s = half.sub(&one);
                let a = if lo.v > min_s { lo.v.clone() } else { min_s };
                let b = if hi.v < max_s { hi.v.clone() } else { max_s };
                if a > b {
                    return;
                }
                let zero = Int::from(0);
                let neg_one = Int::from(-1);
                if b >= zero {
                    let pos_lo = if a > zero { a.clone() } else { zero };
                    push_range_cubes(pos_lo, &b, dom_w, out);
                }
                if a.is_neg() {
                    let neg_hi = if b < neg_one { b } else { neg_one };
                    push_range_cubes(a.add(&two_w), &neg_hi.add(&two_w), dom_w, out);
                }
            } else {
                let zero = Int::from(0);
                let max_u = two_w.sub(&one);
                let a = if lo.v > zero { lo.v.clone() } else { zero };
                let b = if hi.v < max_u { hi.v.clone() } else { max_u };
                if a <= b {
                    push_range_cubes(a, &b, dom_w, out);
                }
            }
        }
    }
}

fn cubes_cover_all(cubes: &[BitCube], dom_w: u32, budget: &mut usize) -> bool {
    if cubes.is_empty() {
        return false;
    }
    if cubes.iter().any(|c| c.mask.is_zero()) {
        return true;
    }
    let mut any_zero = Int::from(0);
    let mut any_one = Int::from(0);
    let mut common_mask = cubes[0].mask.clone();
    for c in cubes {
        let z = c.mask.and(&c.val.not()).trunc(dom_w, false);
        let o = c.mask.and(&c.val).trunc(dom_w, false);
        any_zero = any_zero.or(&z);
        any_one = any_one.or(&o);
        common_mask = common_mask.and(&c.mask);
    }
    let binate = any_zero.and(&any_one).trunc(dom_w, false);
    if !common_mask.and(&binate.not()).trunc(dom_w, false).is_zero() {
        return false;
    }
    if binate.is_zero() {
        return false;
    }
    if *budget == 0 {
        return false;
    }
    *budget -= 1;

    let one = Int::from(1);
    let mut unit_bits = Int::from(0);
    for c in cubes {
        if c.mask.and(&c.mask.sub(&one)).is_zero() {
            unit_bits = unit_bits.or(&c.mask);
        }
    }
    let mut best_bit: Option<u32> = None;
    let mut best_score: (bool, usize) = (false, 0);
    let max_b = binate.active_bits().min(dom_w);
    for b in 0..max_b {
        if !binate.bit(b) {
            continue;
        }
        let is_unit = unit_bits.bit(b);
        let freq = cubes.iter().filter(|c| c.mask.bit(b)).count();
        let score = (is_unit, freq);
        if best_bit.is_none() || score > best_score {
            best_bit = Some(b);
            best_score = score;
            if is_unit && freq == cubes.len() {
                break;
            }
        }
    }
    let Some(pivot) = best_bit else {
        return false;
    };
    let clear_pivot = one.shl(pivot).not();

    let mut cof0_univ = false;
    let mut cof0 = Vec::with_capacity(cubes.len());
    for c in cubes {
        if c.mask.bit(pivot) && c.val.bit(pivot) {
            continue;
        }
        let mask = c.mask.and(&clear_pivot).trunc(dom_w, false);
        if mask.is_zero() {
            cof0_univ = true;
            break;
        }
        let val = c.val.and(&clear_pivot).trunc(dom_w, false);
        cof0.push(BitCube { val, mask });
    }
    if !cof0_univ && !cubes_cover_all(&cof0, dom_w, budget) {
        return false;
    }

    let mut cof1_univ = false;
    let mut cof1 = Vec::with_capacity(cubes.len());
    for c in cubes {
        if c.mask.bit(pivot) && !c.val.bit(pivot) {
            continue;
        }
        let mask = c.mask.and(&clear_pivot).trunc(dom_w, false);
        if mask.is_zero() {
            cof1_univ = true;
            break;
        }
        let val = c.val.and(&clear_pivot).trunc(dom_w, false);
        cof1.push(BitCube { val, mask });
    }
    cof1_univ || cubes_cover_all(&cof1, dom_w, budget)
}

/// Returns `true` when `const_pats` exhaustively cover every 2-state value of a
/// `(dom_w, dom_s)` selector, using bounded recursive cube splitting (fail-safe
/// returning `false` if the node budget is exhausted).
pub(super) fn is_two_state_exhaustive(dom_w: u32, dom_s: bool, const_pats: &[ConstCasePat]) -> bool {
    if dom_w == 0 || const_pats.is_empty() {
        return false;
    }
    let mut cubes = Vec::with_capacity(const_pats.len());
    for pat in const_pats {
        push_pat_cubes(pat, dom_w, dom_s, &mut cubes);
        if cubes.len() > 8192 {
            return false;
        }
    }
    let mut budget = 4096usize;
    cubes_cover_all(&cubes, dom_w, &mut budget)
}

pub(super) fn cval_z_mask(cv: &CVal) -> Int {
    cv.u.and(&cv.bits_v()).trunc(cv.w.max(1), false)
}

pub(super) fn cval_x_only_mask(cv: &CVal) -> Int {
    cv.u.and(&cv.bits_v().not()).trunc(cv.w.max(1), false)
}

#[derive(Clone, Debug)]
pub(super) enum LhsRoot {
    Symbol(SymbolId),
    Local(LocalId, RtlType),
}

impl<'a> DesignLowerer<'a> {
    pub(crate) fn lower_procedural_block(&mut self, inst_id: InstanceId, item: &ElabItem) {
        self.cur_proc_root = Some((item.tree, item.node, inst_id, item.scope_prefix.clone(), item.gen_consts.clone()));
        self.lower_procedural_block_inner(inst_id, item);
        self.cur_proc_root = None;
    }

    fn lower_procedural_block_inner(&mut self, inst_id: InstanceId, item: &ElabItem) {
        let t = &self.trees[item.tree];
        let kw = own_first_tok(t, item.node).unwrap_or("");
        match kw {
            "initial" | "final" => {}
            "always_comb" => {
                let Some(body) = t.children(item.node).find(|&c| t.kind(c) != SyntaxKind::Attribute) else { return };
                self.run_comb_or_latch_block(inst_id, item, body, ProcKind::AlwaysComb);
            }
            "always_latch" => {
                let Some(body) = t.children(item.node).find(|&c| t.kind(c) != SyntaxKind::Attribute) else { return };
                self.run_comb_or_latch_block(inst_id, item, body, ProcKind::AlwaysLatch);
            }
            "always_ff" => {
                let Some(timed) = t.child(item.node, SyntaxKind::TimedStmt) else {
                    self.builder.err(item.loc, "always_ff requires an edge-triggered @(posedge/negedge ...) control");
                    return;
                };
                self.run_clocked_block(inst_id, item, timed, true);
            }
            "always" => {
                let Some(child) = t.children(item.node).find(|&c| t.kind(c) != SyntaxKind::Attribute) else { return };
                if t.kind(child) != SyntaxKind::TimedStmt {
                    self.builder.unsup(item.loc, "always block without sensitivity list is not synthesizable");
                    return;
                }
                let Some(tc) = t.child(child, SyntaxKind::TimingControl) else { return };
                let events: Vec<NodeId> = t.children(tc).filter(|&c| t.kind(c) == SyntaxKind::EventExpr).collect();
                let is_star = events.is_empty() && t.bare_text(tc).contains('*');
                let all_level = !events.is_empty()
                    && events.iter().all(|&ev| {
                        let inner = t.child(ev, SyntaxKind::EventExpr).unwrap_or(ev);
                        !has_edge_kw(t, inner)
                    });
                if is_star || all_level {
                    // Verify every signal in explicit sensitivity list `@(a or b)` resolves fail-closed!
                    for ev in &events {
                        let inner = t.child(*ev, SyntaxKind::EventExpr).unwrap_or(*ev);
                        if let Some(sig) = t.children(inner).find(|&c| t.kind(c) != SyntaxKind::Attribute) {
                            let mut arena = ExprArena::new();
                            let mut binder = ExprBinder::new(
                                self.trees,
                                self.design,
                                inst_id,
                                &item.scope_prefix,
                                &item.gen_consts,
                                &mut arena,
                            );
                            let _ = binder.bind_self(item.tree, sig);
                            self.flush_expr_diags(binder.diags);
                        }
                    }
                    let Some(body) = t
                        .children(child)
                        .find(|&c| !matches!(t.kind(c), SyntaxKind::Attribute | SyntaxKind::TimingControl))
                    else {
                        return;
                    };
                    self.run_comb_or_latch_block(inst_id, item, body, ProcKind::LegacyComb);
                } else {
                    self.run_clocked_block(inst_id, item, child, false);
                }
            }
            _ => {}
        }
    }

    pub(crate) fn lower_module_immediate_assert(&mut self, inst_id: InstanceId, item: &ElabItem) {
        let mut ctx = ProcCtx::new(
            &mut self.builder,
            inst_id,
            item.scope_prefix.clone(),
            item.gen_consts.clone(),
            ProcKind::AlwaysComb,
            None,
            item.loc,
        );
        self.exec_stmt(item.tree, item.node, &mut ctx);
    }

    fn run_comb_or_latch_block(&mut self, inst_id: InstanceId, item: &ElabItem, body: NodeId, kind: ProcKind) {
        if self.has_embedded_timing_control(item.tree, body) {
            self.builder.unsup(item.loc, "intra-block timing control ('#', '@', 'wait') is not synthesizable");
            return;
        }
        let mut ctx = ProcCtx::new(
            &mut self.builder,
            inst_id,
            item.scope_prefix.clone(),
            item.gen_consts.clone(),
            kind,
            None,
            item.loc,
        );
        self.exec_stmt(item.tree, body, &mut ctx);

        // Emit combinational or latch drivers for every written bit interval!
        let mut sidxs: Vec<usize> = ctx.slot_writes.keys().copied().collect();
        sidxs.sort_unstable();
        for sidx in sidxs {
            let sw = &ctx.slot_writes[&sidx];
            let runs = sw.ever_written.contiguous_runs();
            for (lo, hi) in runs {
                let slice_w = (hi - lo) + 1;
                let any_incomplete = !sw.def_written.all_in_range(lo as usize, hi as usize);
                if kind == ProcKind::AlwaysComb && any_incomplete {
                    let bits = if slice_w == self.slots[sidx].width {
                        String::new()
                    } else if lo == hi {
                        format!("[{lo}]")
                    } else {
                        format!("[{hi}:{lo}]")
                    };
                    self.builder.err(
                        sw.first_loc,
                        format!(
                            "inferred latch for '{}{bits}' in always_comb block (not assigned on all paths)",
                            self.slots[sidx].name
                        ),
                    );
                    continue;
                }
                if kind.is_latch() || (kind == ProcKind::LegacyComb && any_incomplete) {
                    // Split by distinct per-bit `write_cond` so each transparent latch `State`
                    // has one exact enable without introducing a merged-enable `Q -> D` loop.
                    for (sub_lo, sub_hi, en) in split_runs_by_write_cond(lo, hi, &sw.write_cond) {
                        let sub_w = (sub_hi - sub_lo) + 1;
                        let sub_incomplete = !sw.def_written.all_in_range(sub_lo as usize, sub_hi as usize);
                        let s_signed = sub_lo == 0 && sub_w == self.slots[sidx].width && self.slots[sidx].signed;
                        let s_four = self.slots[sidx].four_state;
                        if kind == ProcKind::LegacyComb && (!sub_incomplete || self.is_const_one(en)) {
                            let val = self.builder.alloc_op(
                                NetOp::Slice { hi: sub_hi, lo: sub_lo },
                                vec![sw.next_val],
                                sub_w,
                                s_signed,
                                s_four,
                                sw.first_loc,
                            );
                            self.slots[sidx].add_driver(sub_lo, sub_hi, val, DriverKind::AlwaysComb, sw.first_loc);
                            continue;
                        }
                        let state_id = StateId(self.builder.states.len() as u32);
                        let state_name = if sub_lo == 0 && sub_w == self.slots[sidx].width {
                            self.slots[sidx].name.clone()
                        } else {
                            format!("{}[{sub_hi}:{sub_lo}]", self.slots[sidx].name)
                        };
                        let out_val = self.builder.alloc_raw(
                            sub_w,
                            s_signed,
                            s_four,
                            BuildKind::StateOut(state_id),
                            Some(state_name.clone()),
                            sw.first_loc,
                        );
                        let data_slice = self.builder.alloc_op(
                            NetOp::Slice { hi: sub_hi, lo: sub_lo },
                            vec![sw.next_val],
                            sub_w,
                            s_signed,
                            s_four,
                            sw.first_loc,
                        );
                        let init_cv = self.slots[sidx].init.as_ref().map(|c| c.slice(sub_lo, sub_w, s_signed));
                        self.builder.states.push(State {
                            id: state_id,
                            name: state_name,
                            width: sub_w,
                            signed: s_signed,
                            four_state: s_four,
                            clock: None,
                            async_reset: None,
                            latch_enable: Some(en),
                            model_step: false,
                            init: init_cv,
                            next: data_slice,
                            out: out_val,
                            loc: sw.first_loc,
                        });
                        self.slots[sidx].add_driver(sub_lo, sub_hi, out_val, DriverKind::AlwaysLatch, sw.first_loc);
                    }
                } else {
                    let s_signed = lo == 0 && slice_w == self.slots[sidx].width && self.slots[sidx].signed;
                    let s_four = self.slots[sidx].four_state;
                    let val = self.builder.alloc_op(
                        NetOp::Slice { hi, lo },
                        vec![sw.next_val],
                        slice_w,
                        s_signed,
                        s_four,
                        sw.first_loc,
                    );
                    self.slots[sidx].add_driver(lo, hi, val, DriverKind::AlwaysComb, sw.first_loc);
                }
            }
        }
    }

    fn run_clocked_block(&mut self, inst_id: InstanceId, item: &ElabItem, timed: NodeId, is_always_ff: bool) {
        let t = &self.trees[item.tree];
        let Some(tc) = t.child(timed, SyntaxKind::TimingControl) else { return };
        let Some(body) =
            t.children(timed).find(|&c| !matches!(t.kind(c), SyntaxKind::Attribute | SyntaxKind::TimingControl))
        else {
            return;
        };
        if self.has_embedded_timing_control(item.tree, body) {
            self.builder.unsup(
                item.loc,
                "intra-block timing control ('#', '@', 'wait') inside clocked block is not synthesizable",
            );
            return;
        }

        let events: Vec<NodeId> = t.children(tc).filter(|&c| t.kind(c) == SyntaxKind::EventExpr).collect();
        if events.is_empty() {
            // Bare `@clk` or `@cb` (e.g. checker `event clk = $inferred_clock` or named clocking block).
            let mut arena = ExprArena::new();
            let resolved = {
                let mut sb = sv_semantic::SvaBinder::new(self.trees, self.design, &mut arena);
                let out = sb.resolve_timing_control_clock(item.tree, tc, inst_id, &item.scope_prefix, &item.gen_consts);
                self.flush_expr_diags(sb.diags);
                out
            };
            if let Some(sva_clk) = resolved {
                let edge = match sva_clk.edge {
                    sv_semantic::SvaEdge::Posedge => Edge::Posedge,
                    sv_semantic::SvaEdge::Negedge => Edge::Negedge,
                    sv_semantic::SvaEdge::AnyEdge => {
                        self.builder
                            .err(item.loc, "clocked procedural block event must specify 'posedge' or 'negedge'");
                        return;
                    }
                };
                if let Some(sig_val) = self.eval_comb_expr(&arena, sva_clk.signal).and_then(|o| o.as_packed()) {
                    let lsb_sig = extract_lsb_bit0(&mut self.builder, sig_val, item.loc);
                    let clk = ClockSpec::simple(lsb_sig, edge);
                    let mut ctx = ProcCtx::new(
                        &mut self.builder,
                        inst_id,
                        item.scope_prefix.clone(),
                        item.gen_consts.clone(),
                        ProcKind::Clocked,
                        Some(clk),
                        item.loc,
                    );
                    self.exec_stmt(item.tree, body, &mut ctx);
                    self.finalize_clocked_states(&ctx.slot_writes, None, clk);
                }
                return;
            }
            self.builder.err(item.loc, "missing clock event in sensitivity list");
            return;
        }
        let mut parsed_events: Vec<(Edge, ValueId, Option<ResetTarget>, Loc)> = Vec::new();
        for ev in events {
            let inner = t.child(ev, SyntaxKind::EventExpr).unwrap_or(ev);
            let edge_opt = event_edge(t, inner);
            let Some(edge) = edge_opt else {
                // `@(clk)` where `clk` is a checker `event` port or `clocking` block.
                if parsed_events.is_empty() {
                    let mut arena = ExprArena::new();
                    let resolved = {
                        let mut sb = sv_semantic::SvaBinder::new(self.trees, self.design, &mut arena);
                        let out = sb.resolve_timing_control_clock(
                            item.tree,
                            tc,
                            inst_id,
                            &item.scope_prefix,
                            &item.gen_consts,
                        );
                        self.flush_expr_diags(sb.diags);
                        out
                    };
                    if let Some(sva_clk) = resolved {
                        if let Some(resolved_edge) = match sva_clk.edge {
                            sv_semantic::SvaEdge::Posedge => Some(Edge::Posedge),
                            sv_semantic::SvaEdge::Negedge => Some(Edge::Negedge),
                            sv_semantic::SvaEdge::AnyEdge => None,
                        } {
                            if let Some(sig_val) =
                                self.eval_comb_expr(&arena, sva_clk.signal).and_then(|o| o.as_packed())
                            {
                                let lsb_sig = extract_lsb_bit0(&mut self.builder, sig_val, item.loc);
                                parsed_events.push((resolved_edge, lsb_sig, None, item.loc));
                                continue;
                            }
                            return;
                        }
                    }
                }
                self.builder.err(item.loc, "clocked procedural block event must specify 'posedge' or 'negedge'");
                return;
            };
            if t.node(inner)
                .children
                .iter()
                .any(|c| matches!(*c, Child::Token(i) if &*t.tokens[i as usize].text == "iff"))
            {
                self.builder.unsup(item.loc, "clocking event 'iff' qualifier on procedural block is not supported");
                return;
            }
            let Some(sig_node) = t.children(inner).find(|&c| t.kind(c) != SyntaxKind::Attribute) else {
                continue;
            };
            let mut arena = ExprArena::new();
            let mut binder =
                ExprBinder::new(self.trees, self.design, inst_id, &item.scope_prefix, &item.gen_consts, &mut arena);
            let ev_loc = binder.loc_of(item.tree, inner);
            let Some(eid) = binder.bind_self(item.tree, sig_node) else {
                self.flush_expr_diags(binder.diags);
                return;
            };
            self.flush_expr_diags(binder.diags);
            let root_sym = extract_root_symbol(&arena, eid);
            let Some(sig_val) = self.eval_comb_expr(&arena, eid).and_then(|o| o.as_packed()) else {
                return;
            };
            let lsb_sig = extract_lsb_bit0(&mut self.builder, sig_val, ev_loc);
            parsed_events.push((edge, lsb_sig, root_sym, ev_loc));
        }

        if parsed_events.len() > 2 {
            self.builder
                .unsup(item.loc, "clocked procedural block with more than 2 sensitivity events is not synthesizable");
            return;
        }

        // Single-event synchronous block: `@(posedge clk)` / `@(negedge clk)`.
        if parsed_events.len() == 1 {
            let (edge, clk_sig, _, _) = parsed_events[0];
            let clk = ClockSpec::simple(clk_sig, edge);
            let mut ctx = ProcCtx::new(
                &mut self.builder,
                inst_id,
                item.scope_prefix.clone(),
                item.gen_consts.clone(),
                ProcKind::Clocked,
                Some(clk),
                item.loc,
            );
            self.exec_stmt(item.tree, body, &mut ctx);
            self.finalize_clocked_states(&ctx.slot_writes, None, clk);
            return;
        }

        // Two-event async-reset block: `@(posedge clk or posedge/negedge rst) if (rst_cond) ... else ...`
        // or single async-reset ternary assignment `lhs <= rst_cond ? rst_val : sync_val;`.
        let _ = is_always_ff;
        let Some((block_decls, top_if_or_tern)) = unwrap_if_or_async_ternary(t, body) else {
            self.builder
                .err(item.loc, "two-event clocked block must have top-level 'if (reset) ... else ...' structure");
            return;
        };
        let (cond_node, branch_action) = match top_if_or_tern {
            AsyncTop::If(top_if) => {
                let if_kids: Vec<NodeId> = t.children(top_if).filter(|&c| t.kind(c) != SyntaxKind::Attribute).collect();
                let Some(&cond_node) = if_kids.first() else { return };
                let Some(&rst_stmt) = if_kids.get(1) else { return };
                let clk_stmt_opt = top_if_else_stmt(t, top_if, &if_kids);
                (cond_node, AsyncBranch::Stmts { rst_stmt, clk_stmt_opt })
            }
            AsyncTop::Ternary { lhs, op, cond, rst_val, sync_val, loc_node } => {
                (cond, AsyncBranch::Ternary { lhs, op, rst_val, sync_val, loc_node })
            }
        };

        let mut cond_arena = ExprArena::new();
        let mut cond_binder =
            ExprBinder::new(self.trees, self.design, inst_id, &item.scope_prefix, &item.gen_consts, &mut cond_arena);
        let cond_loc = cond_binder.loc_of(item.tree, cond_node);
        let Some(cond_eid) = cond_binder.bind_condition(item.tree, cond_node) else {
            self.flush_expr_diags(cond_binder.diags);
            return;
        };
        self.flush_expr_diags(cond_binder.diags);

        let Some((rst_idx, active_high, sync_clear_eids)) =
            match_async_reset_or_sync_clear(&cond_arena, cond_eid, &parsed_events)
        else {
            self.builder.err(
                cond_loc,
                "asynchronous reset 'if' condition does not match sensitivity list signal or edge polarity",
            );
            return;
        };
        let clk_idx = 1 - rst_idx;
        let (clk_edge, clk_sig, _, _) = parsed_events[clk_idx];
        let (_, rst_sig, _, _) = parsed_events[rst_idx];
        let clk = ClockSpec::simple(clk_sig, clk_edge);

        let rst_asserted = if active_high { rst_sig } else { self.builder.alloc_not1(rst_sig, cond_loc) };
        let rst_deasserted = self.builder.alloc_not1(rst_asserted, cond_loc);

        // Execute reset branch to gather asynchronous reset values and gate immediate checks.
        let mut rst_ctx = ProcCtx::new(
            &mut self.builder,
            inst_id,
            item.scope_prefix.clone(),
            item.gen_consts.clone(),
            ProcKind::Clocked,
            Some(clk),
            cond_loc,
        );
        let rst_mem_marks: Vec<usize> = self.builder.memories.iter().map(|m| m.writes.len()).collect();
        let rst_check_mark = self.builder.checks.len();
        let rst_assert_mark = self.proc_assert_enables.len();
        let rst_unrolled_mark = self.proc_unrolled_asserts.len();
        // The block's own declarations are in scope in both branches.
        for &d in &block_decls {
            self.exec_stmt(item.tree, d, &mut rst_ctx);
        }
        match branch_action {
            AsyncBranch::Stmts { rst_stmt, .. } => self.exec_stmt(item.tree, rst_stmt, &mut rst_ctx),
            AsyncBranch::Ternary { lhs, op, rst_val, loc_node, .. } => {
                let loc = self.stmt_loc(item.tree, loc_node, &rst_ctx);
                self.exec_assignment(item.tree, lhs, op, Some(rst_val), &mut rst_ctx, loc);
            }
        }
        for ai in rst_assert_mark..self.proc_assert_enables.len() {
            let (old_en, aloc) = (self.proc_assert_enables[ai].3, self.proc_assert_enables[ai].2);
            self.proc_assert_enables[ai].3 = self.builder.alloc_and1(rst_asserted, old_en, aloc);
        }
        for ui in rst_unrolled_mark..self.proc_unrolled_asserts.len() {
            let (old_en, uloc) = (self.proc_unrolled_asserts[ui].reach, self.proc_unrolled_asserts[ui].loc);
            self.proc_unrolled_asserts[ui].reach = self.builder.alloc_and1(rst_asserted, old_en, uloc);
        }
        for (mi, &old_len) in rst_mem_marks.iter().enumerate() {
            if self.builder.memories[mi].writes.len() > old_len {
                let wloc = self.builder.memories[mi].writes[old_len].loc;
                self.builder.memories[mi].writes.truncate(old_len);
                self.builder.unsup(wloc, "memory write inside asynchronous reset branch is not supported");
            }
        }
        for ci in rst_check_mark..self.builder.checks.len() {
            let old_en = self.builder.checks[ci].enable;
            let cloc = self.builder.checks[ci].loc;
            self.builder.checks[ci].enable = self.builder.alloc_and1(rst_asserted, old_en, cloc);
        }

        // Execute synchronous `else` branch, guarding memory writes and checks by `rst_deasserted`.
        let mut sync_ctx = ProcCtx::new(
            &mut self.builder,
            inst_id,
            item.scope_prefix.clone(),
            item.gen_consts.clone(),
            ProcKind::Clocked,
            Some(clk),
            item.loc,
        );
        let mem_write_marks: Vec<usize> = self.builder.memories.iter().map(|m| m.writes.len()).collect();
        let check_mark = self.builder.checks.len();
        let assert_mark = self.proc_assert_enables.len();
        let unrolled_mark = self.proc_unrolled_asserts.len();
        if sync_clear_eids.is_empty() {
            match branch_action {
                AsyncBranch::Stmts { clk_stmt_opt: Some(clk_stmt), .. } => {
                    for &d in &block_decls {
                        self.exec_stmt(item.tree, d, &mut sync_ctx);
                    }
                    self.exec_stmt(item.tree, clk_stmt, &mut sync_ctx);
                }
                AsyncBranch::Stmts { clk_stmt_opt: None, .. } => {}
                AsyncBranch::Ternary { lhs, op, sync_val, loc_node, .. } => {
                    for &d in &block_decls {
                        self.exec_stmt(item.tree, d, &mut sync_ctx);
                    }
                    let loc = self.stmt_loc(item.tree, loc_node, &sync_ctx);
                    self.exec_assignment(item.tree, lhs, op, Some(sync_val), &mut sync_ctx, loc);
                }
            }
        } else {
            for &d in &block_decls {
                self.exec_stmt(item.tree, d, &mut sync_ctx);
            }
            let mut sync_cond_opt: Option<ValueId> = None;
            for &seid in &sync_clear_eids {
                let sloc = cond_arena.get(seid).loc;
                let Some(pv) = self.lower_in_proc(&cond_arena, seid, &sync_ctx).and_then(|v| v.as_packed()) else {
                    return;
                };
                let bv = self.builder.alloc_bool(pv, sloc);
                sync_cond_opt = Some(match sync_cond_opt {
                    None => bv,
                    Some(acc) => self.builder.alloc_or1(acc, bv, sloc),
                });
            }
            let sync_cond = sync_cond_opt.expect("sync_clear_eids is non-empty");
            let reach = sync_ctx.effective_reach(&mut self.builder, cond_loc);
            let then_path = self.builder.alloc_and1(reach, sync_cond, cond_loc);
            let not_cond = self.builder.alloc_not1(sync_cond, cond_loc);
            let else_path = self.builder.alloc_and1(reach, not_cond, cond_loc);

            let mut then_ctx = sync_ctx.clone();
            then_ctx.path_cond = then_path;
            let mut else_ctx = sync_ctx.clone();
            else_ctx.path_cond = else_path;

            let has_else = match branch_action {
                AsyncBranch::Stmts { rst_stmt, clk_stmt_opt } => {
                    self.exec_stmt(item.tree, rst_stmt, &mut then_ctx);
                    if let Some(clk_stmt) = clk_stmt_opt {
                        self.exec_stmt(item.tree, clk_stmt, &mut else_ctx);
                        true
                    } else {
                        false
                    }
                }
                AsyncBranch::Ternary { lhs, op, rst_val, sync_val, loc_node, .. } => {
                    let loc = self.stmt_loc(item.tree, loc_node, &sync_ctx);
                    self.exec_assignment(item.tree, lhs, op, Some(rst_val), &mut then_ctx, loc);
                    self.exec_assignment(item.tree, lhs, op, Some(sync_val), &mut else_ctx, loc);
                    true
                }
            };
            let saved_path_cond = sync_ctx.path_cond;
            let mut merged = self.merge_branch_ctxs(
                sync_cond,
                then_ctx,
                else_ctx,
                has_else,
                BranchOrigin::If,
                DecisionModifier::None,
                cond_loc,
            );
            merged.path_cond = saved_path_cond;
            sync_ctx = merged;
        }
        for ai in assert_mark..self.proc_assert_enables.len() {
            let (old_en, aloc) = (self.proc_assert_enables[ai].3, self.proc_assert_enables[ai].2);
            self.proc_assert_enables[ai].3 = self.builder.alloc_and1(rst_deasserted, old_en, aloc);
        }
        for ui in unrolled_mark..self.proc_unrolled_asserts.len() {
            let (old_en, uloc) = (self.proc_unrolled_asserts[ui].reach, self.proc_unrolled_asserts[ui].loc);
            self.proc_unrolled_asserts[ui].reach = self.builder.alloc_and1(rst_deasserted, old_en, uloc);
        }
        for (mi, &old_len) in mem_write_marks.iter().enumerate() {
            let writes_len = self.builder.memories[mi].writes.len();
            for wi in old_len..writes_len {
                let old_en = self.builder.memories[mi].writes[wi].enable;
                let wloc = self.builder.memories[mi].writes[wi].loc;
                let gated_en = self.builder.alloc_and1(rst_deasserted, old_en, wloc);
                let two_state_en = coerce_two_state_en(&mut self.builder, gated_en, wloc);
                self.builder.memories[mi].writes[wi].enable = two_state_en;
            }
        }
        for ci in check_mark..self.builder.checks.len() {
            let old_en = self.builder.checks[ci].enable;
            let cloc = self.builder.checks[ci].loc;
            self.builder.checks[ci].enable = self.builder.alloc_and1(rst_deasserted, old_en, cloc);
        }

        self.finalize_clocked_states(
            &sync_ctx.slot_writes,
            Some((rst_sig, active_high, rst_asserted, &rst_ctx.slot_writes)),
            clk,
        );
    }

    fn finalize_clocked_states(
        &mut self,
        sync_writes: &SlotWriteMap,
        async_rst: Option<(ValueId, bool, ValueId, &SlotWriteMap)>,
        clk: ClockSpec,
    ) {
        let mut all_sidxs: Vec<usize> = sync_writes.keys().copied().collect();
        if let Some((_, _, _, rw)) = async_rst {
            for &k in rw.keys() {
                if !sync_writes.contains_key(&k) {
                    all_sidxs.push(k);
                }
            }
        }
        all_sidxs.sort_unstable();

        for sidx in all_sidxs {
            let w = self.slots[sidx].width as usize;
            let mut combined_ever = SmallBitSet::new(w);
            let mut loc = self.slots[sidx].loc;
            let mut any_blk = false;
            let mut any_nba = false;
            let mut already_mixed_in_single_branch = false;
            if let Some(sw) = sync_writes.get(&sidx) {
                loc = sw.first_loc;
                any_blk |= sw.has_blocking;
                any_nba |= sw.has_nba;
                already_mixed_in_single_branch |= sw.has_blocking && sw.has_nba;
                combined_ever.union_with(&sw.ever_written);
            }
            if let Some((_, _, _, rw_map)) = async_rst {
                if let Some(rw) = rw_map.get(&sidx) {
                    if !sync_writes.contains_key(&sidx) {
                        loc = rw.first_loc;
                    }
                    any_blk |= rw.has_blocking;
                    any_nba |= rw.has_nba;
                    already_mixed_in_single_branch |= rw.has_blocking && rw.has_nba;
                    combined_ever.union_with(&rw.ever_written);
                }
            }
            if any_blk && any_nba && !already_mixed_in_single_branch {
                self.builder.err(
                    loc,
                    format!(
                        "mixing blocking ('=') and non-blocking ('<=') assignments to '{}' in one clocked block is illegal",
                        self.slots[sidx].name
                    ),
                );
            }

            // Split runs whenever async-reset presence changes across bits of the same variable!
            let rst_mask: SmallBitSet = match async_rst {
                Some((_, _, _, rw_map)) => {
                    rw_map.get(&sidx).map(|rw| rw.ever_written.clone()).unwrap_or_else(|| SmallBitSet::new(w))
                }
                None => SmallBitSet::new(w),
            };
            let runs = combined_ever.contiguous_runs_with_tag(&rst_mask);
            for (lo, hi, has_rst) in runs {
                let slice_w = (hi - lo) + 1;
                let s_signed = lo == 0 && slice_w == self.slots[sidx].width && self.slots[sidx].signed;
                let s_four = self.slots[sidx].four_state;
                let state_id = StateId(self.builder.states.len() as u32);
                let state_name = if lo == 0 && slice_w == self.slots[sidx].width {
                    self.slots[sidx].name.clone()
                } else {
                    format!("{}[{hi}:{lo}]", self.slots[sidx].name)
                };
                let out_val = self.builder.alloc_raw(
                    slice_w,
                    s_signed,
                    s_four,
                    BuildKind::StateOut(state_id),
                    Some(state_name.clone()),
                    loc,
                );

                let raw_sync_next = match sync_writes.get(&sidx) {
                    Some(sw) => self.builder.alloc_op(
                        NetOp::Slice { hi, lo },
                        vec![sw.next_val],
                        slice_w,
                        s_signed,
                        s_four,
                        loc,
                    ),
                    None => out_val,
                };

                let (ar_spec, final_next) = match async_rst {
                    Some((rst_sig, active_high, _rst_asserted, rw_map)) if has_rst => {
                        let rw = &rw_map[&sidx];
                        let rst_val = self.builder.alloc_op(
                            NetOp::Slice { hi, lo },
                            vec![rw.next_val],
                            slice_w,
                            s_signed,
                            s_four,
                            rw.first_loc,
                        );
                        (Some(AsyncReset { signal: rst_sig, active_high, value: rst_val }), raw_sync_next)
                    }
                    Some((_, _, rst_asserted, _)) => {
                        // Unreset register inside `else` of `if (rst)`: hold `out_val` when `rst_asserted`!
                        let held = self.builder.alloc_op(
                            NetOp::Mux,
                            vec![rst_asserted, out_val, raw_sync_next],
                            slice_w,
                            s_signed,
                            s_four,
                            loc,
                        );
                        (None, held)
                    }
                    None => (None, raw_sync_next),
                };

                let init_cv = self.slots[sidx].init.as_ref().map(|c| c.slice(lo, slice_w, s_signed));
                self.builder.states.push(State {
                    id: state_id,
                    name: state_name,
                    width: slice_w,
                    signed: s_signed,
                    four_state: s_four,
                    clock: Some(clk),
                    async_reset: ar_spec,
                    latch_enable: None,
                    model_step: false,
                    init: init_cv,
                    next: final_next,
                    out: out_val,
                    loc,
                });
                self.slots[sidx].add_driver(lo, hi, out_val, DriverKind::AlwaysFf, loc);
            }
        }
    }

    pub(crate) fn read_symbol_current_in_proc(&mut self, slot: &ObjSlot, ctx: &ProcCtx, loc: Loc) -> ObjVal {
        match slot {
            ObjSlot::Packed(sidx) => {
                let v = ctx.slot_writes.get(sidx).map_or(self.slot_placeholders[*sidx], |sw| sw.cur_val);
                ObjVal::Packed(v)
            }
            ObjSlot::Const(cv, four) => ObjVal::Packed(self.builder.alloc_const(cv.clone(), *four, loc)),
            ObjSlot::Struct(fields) => ObjVal::Struct(
                fields.iter().map(|(n, fs)| (n.clone(), self.read_symbol_current_in_proc(fs, ctx, loc))).collect(),
            ),
            ObjSlot::Elems { left, right, elems } => ObjVal::Elems {
                left: *left,
                right: *right,
                elems: elems.iter().map(|es| self.read_symbol_current_in_proc(es, ctx, loc)).collect(),
            },
            ObjSlot::Memory(mid) => ObjVal::Memory(*mid),
        }
    }

    pub(crate) fn make_proc_binder<'b>(&'b self, ctx: &'b ProcCtx, arena: &'b mut ExprArena) -> ExprBinder<'b> {
        let mut binder = ExprBinder::new(
            self.trees,
            self.design,
            ctx.env.inst_id,
            &ctx.env.scope_prefix,
            &ctx.env.gen_consts,
            arena,
        );
        binder.locals = ctx.local_decls.clone();
        binder.local_typedefs = ctx.local_typedefs.clone();
        binder.local_typedef_bounds = ctx.local_typedef_bounds.clone();
        binder
    }

    pub(crate) fn bind_in_proc(
        &mut self,
        tree_idx: usize,
        node: NodeId,
        ctx: &ProcCtx,
        arena: &mut ExprArena,
        as_cond: bool,
    ) -> Option<ExprId> {
        let mut binder = self.make_proc_binder(ctx, arena);
        let res = if as_cond { binder.bind_condition(tree_idx, node) } else { binder.bind_self(tree_idx, node) };
        self.flush_expr_diags(binder.diags);
        res
    }

    pub(crate) fn lower_in_proc(&mut self, arena: &ExprArena, eid: ExprId, ctx: &ProcCtx) -> Option<ObjVal> {
        let sym_slots = std::rc::Rc::clone(&self.sym_slots);
        let placeholders = std::rc::Rc::clone(&self.slot_placeholders);
        let config = self.config;
        let mut builder = std::mem::replace(&mut self.builder, NetBuilder::new(String::new(), Vec::new()));
        let mut lowerer = ExprLowerer {
            arena,
            config,
            active_clock: ctx.env.active_clock,
            sym_slots: &sym_slots,
            slot_placeholders: &placeholders,
            cur_syms: &ctx.cur_syms,
            cur_locals: &ctx.cur_locals,
            inliner: self,
        };
        let res = lowerer.lower_any(&mut builder, eid);
        self.builder = builder;
        res
    }

    pub(crate) fn eval_proc_cond(&mut self, tree_idx: usize, node: NodeId, ctx: &ProcCtx) -> Option<ValueId> {
        let mut arena = ExprArena::new();
        let eid = self.bind_in_proc(tree_idx, node, ctx, &mut arena, true)?;
        let loc = arena.get(eid).loc;
        let pv = self.lower_in_proc(&arena, eid, ctx)?.as_packed()?;
        Some(self.builder.alloc_bool(pv, loc))
    }

    pub(crate) fn stmt_loc(&mut self, tree_idx: usize, node: NodeId, ctx: &ProcCtx) -> Loc {
        let mut arena = ExprArena::new();
        let mut binder = self.make_proc_binder(ctx, &mut arena);
        binder.loc_of(tree_idx, node)
    }

    pub(crate) fn has_embedded_timing_control(&self, tree_idx: usize, root: NodeId) -> bool {
        let t = &self.trees[tree_idx];
        for n in subtree_preorder(t, root) {
            if matches!(
                t.kind(n),
                SyntaxKind::TimedStmt | SyntaxKind::WaitStmt | SyntaxKind::TimedExpr | SyntaxKind::EventTrigger
            ) {
                return true;
            }
        }
        false
    }
}

/// A call of a system task that only reports or controls the simulator, so it leaves no
/// trace in a netlist: `$display("...")`, `$error`, `$finish`.
pub(crate) fn is_report_task_call(t: &Tree, expr: NodeId) -> bool {
    let name_node = match t.kind(expr) {
        SyntaxKind::CallExpr => t.child(expr, SyntaxKind::NameExpr),
        SyntaxKind::NameExpr => Some(expr),
        _ => None,
    };
    let Some(name_node) = name_node else { return false };
    matches!(
        t.bare_text(name_node).trim(),
        "$display"
            | "$displayb"
            | "$displayh"
            | "$displayo"
            | "$write"
            | "$writeb"
            | "$writeh"
            | "$writeo"
            | "$strobe"
            | "$monitor"
            | "$monitoron"
            | "$monitoroff"
            | "$info"
            | "$warning"
            | "$error"
            | "$fatal"
            | "$finish"
            | "$stop"
            | "$fflush"
            | "$timeformat"
            | "$printtimescale"
            | "$dumpfile"
            | "$dumpvars"
            | "$dumpon"
            | "$dumpoff"
            | "$dumpall"
            | "$dumpflush"
            | "$dumplimit"
            | "$asserton"
            | "$assertoff"
            | "$assertkill"
            | "$assertcontrol"
    )
}

pub(crate) fn own_toks(t: &Tree, node: NodeId) -> Vec<&str> {
    t.node(node)
        .children
        .iter()
        .filter_map(|c| match *c {
            Child::Token(i) if !t.tokens[i as usize].kind.is_trivia() => Some(&*t.tokens[i as usize].text),
            _ => None,
        })
        .collect()
}

pub(super) fn extract_decision_modifier(t: &Tree, stmt: NodeId) -> DecisionModifier {
    extract_decision_modifier_from_toks(&own_toks(t, stmt))
}

pub(super) fn extract_decision_modifier_from_toks(toks: &[&str]) -> DecisionModifier {
    for &tok in toks {
        match tok {
            "unique" => return DecisionModifier::Unique,
            "unique0" => return DecisionModifier::Unique0,
            "priority" => return DecisionModifier::Priority,
            _ => {}
        }
    }
    DecisionModifier::None
}

/// Splits `[lo..=hi]` into maximal contiguous bit runs sharing the same `write_cond` node.
fn split_runs_by_write_cond(lo: u32, hi: u32, write_cond: &[ValueId]) -> Vec<(u32, u32, ValueId)> {
    let mut out = Vec::new();
    let mut b = lo;
    while b <= hi {
        let start = b;
        let en = write_cond[b as usize];
        while b < hi && write_cond[(b + 1) as usize] == en {
            b += 1;
        }
        out.push((start, b, en));
        b += 1;
    }
    out
}

pub(crate) fn is_assign_op(op: &str) -> bool {
    matches!(op, "=" | "<=" | "+=" | "-=" | "*=" | "/=" | "%=" | "&=" | "|=" | "^=" | "<<=" | ">>=" | "<<<=" | ">>>=")
}

pub(crate) fn extract_stmt_label(t: &Tree, stmt: NodeId) -> Option<String> {
    t.child(stmt, SyntaxKind::StmtLabel)
        .map(|l| t.bare_text(l).trim_end_matches(':').trim().to_string())
        .filter(|s| !s.is_empty())
}

#[cfg(test)]
mod tests {
    use super::SmallBitSet;

    #[test]
    fn small_bitset_inline_and_heap_boundaries() {
        for &w in &[0usize, 1, 7, 63, 64, 65, 127, 128, 129, 256] {
            let mut a = SmallBitSet::new(w);
            assert_eq!(a.len(), w);
            assert!(a.contiguous_runs().is_empty());
            if w > 0 {
                a.set_range(0, w);
                assert_eq!(a.contiguous_runs(), vec![(0, (w - 1) as u32)]);
                assert!(a.all_in_range(0, w - 1));
            }
        }

        // Cross-word boundary runs (bits 62..=65 and 126..=131 in a 200-bit heap bitset).
        let mut bs = SmallBitSet::new(200);
        bs.set_range(62, 66);
        bs.set_range(126, 132);
        assert_eq!(bs.contiguous_runs(), vec![(62, 65), (126, 131)]);
        assert!(bs.all_in_range(62, 65));
        assert!(!bs.all_in_range(61, 65));
        assert!(!bs.all_in_range(62, 66));
        assert!(bs.all_in_range(126, 131));

        let mut tag = SmallBitSet::new(200);
        tag.set_range(64, 66);
        tag.set_range(126, 129);
        assert_eq!(
            bs.contiguous_runs_with_tag(&tag),
            vec![(62, 63, false), (64, 65, true), (126, 128, true), (129, 131, false)]
        );

        let mut b = SmallBitSet::new(200);
        b.set_range(64, 130);
        let u = SmallBitSet::union(&bs, &b);
        assert_eq!(u.contiguous_runs(), vec![(62, 131)]);
        let inter = SmallBitSet::intersect(&bs, &b);
        assert_eq!(inter.contiguous_runs(), vec![(64, 65), (126, 129)]);
        assert!(bs.has_bit_not_in(&b));
        assert!(!inter.has_bit_not_in(&bs));
    }
}
