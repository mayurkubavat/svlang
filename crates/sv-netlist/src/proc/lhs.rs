//! Procedural LHS decomposition and packed/unpacked/memory read-modify-write lowering.
//!
//! # Invariants
//!
//! - Every LHS target (`sym`, `sym[i]`, `sym[hi:lo]`, `sym.field`, `{a, b}`, `mem[addr]`)
//!   is decomposed into a root ([`LhsRoot`]) plus normalized physical-offset [`LhsStep`]s.
//! - Out-of-bounds dynamic packed or memory writes are masked via `coerce_two_state_en`
//!   so out-of-range or unknown indices never corrupt valid storage elements.

use std::rc::Rc;

use sv_semantic::fx::FxMap;
use sv_semantic::{CVal, ExprArena, ExprId, ExprKind, Loc, PortDir, RtlType, SymbolKind};

use crate::builder::BuildKind;
use crate::expr_lower::{
    addr_bits as proc_addr_bits, coerce_two_state_en, coerce_two_state_obj_val,
    compute_packed_slice_offset as proc_packed_offset, compute_unpacked_index_bounds as proc_unpacked_bounds,
    lower_dynamic_packed_slice, make_oob_obj_val, mux_obj_val, replace_const_packed_slice, rmw_dynamic_packed_slice,
    ObjSlot, ObjVal,
};
use crate::ir::{MemWritePort, NetOp, ValueId};
use crate::lower::DesignLowerer;

use super::{LhsRoot, LhsStep, ProcCtx, SlotWriteState, SmallBitSet};

/// Computes the in-bounds physical overlap `(phys_lo, overlap_w, rhs_lo)` for a constant
/// part-select / indexed part-select starting at `low_idx` across `count` elements of `elem_w` bits.
pub(crate) fn compute_const_slice_overlap(
    bounds: (i128, i128),
    elem_width: u32,
    base_w: u32,
    low_idx: i128,
    count: usize,
) -> Option<(u32, u32, u32)> {
    if elem_width == 0 || count == 0 {
        return None;
    }
    let step = if bounds.0 >= bounds.1 { 1i128 } else { -1i128 };
    let mut first_in_bounds: Option<(usize, u32)> = None;
    let mut in_bounds_count = 0u32;
    for k in 0..count {
        let Some(cur_idx) = (k as i128).checked_mul(step).and_then(|d| low_idx.checked_add(d)) else {
            continue;
        };
        if let Some(off) = sv_semantic::expr::map_bit_offset(cur_idx, bounds, elem_width, base_w) {
            if first_in_bounds.is_none() {
                first_in_bounds = Some((k, off));
            }
            in_bounds_count = in_bounds_count.checked_add(1)?;
        }
    }
    let (k0, base_lo) = first_in_bounds?;
    let overlap_w = in_bounds_count.checked_mul(elem_width)?;
    let rhs_lo = u32::try_from(k0).ok()?.checked_mul(elem_width)?;
    base_lo.checked_add(overlap_w).is_some_and(|end| end <= base_w).then_some((base_lo, overlap_w, rhs_lo))
}

fn compose_slice_overlap(
    (base_slot, b_phys_lo, b_overlap_w, b_rhs_lo): (ObjSlot, u32, u32, u32),
    (step_phys_lo, step_overlap_w, step_rhs_lo, step_total_w): (u32, u32, u32, u32),
) -> (ObjSlot, u32, u32, u32, u32) {
    let inter_start = step_phys_lo.max(b_rhs_lo);
    let inter_end = (step_phys_lo + step_overlap_w).min(b_rhs_lo + b_overlap_w);
    if inter_start >= inter_end {
        return (base_slot, b_phys_lo, 0, 0, step_total_w);
    }
    let new_overlap_w = inter_end - inter_start;
    let new_phys_lo = b_phys_lo + (inter_start - b_rhs_lo);
    let new_rhs_lo = step_rhs_lo + (inter_start - step_phys_lo);
    (base_slot, new_phys_lo, new_overlap_w, new_rhs_lo, step_total_w)
}

impl<'a> DesignLowerer<'a> {
    /// Recursively resolves a constant LHS slice chain, returning
    /// `(slot, phys_lo, overlap_w, rhs_lo, slice_total_w)` so nested or partially out-of-bounds
    /// constant selects (`assign w[6 +: 4][3:2] = ...`, `assign arr[-1 +: 2][11:8] = ...`)
    /// compose cleanly and drive only in-bounds physical bits.
    pub(crate) fn resolve_const_lhs_slice_overlap(
        &mut self,
        arena: &ExprArena,
        eid: ExprId,
        loc: Loc,
    ) -> Option<(ObjSlot, u32, u32, u32, u32)> {
        let e = arena.get(eid);
        match &e.kind {
            ExprKind::Symbol(sid) => {
                let slot = self.sym_slots.get(sid)?.clone();
                let w = e.ty.bit_width().unwrap_or(0);
                Some((slot, 0, w, 0, w))
            }
            ExprKind::Member { base, field, packed_slice } => {
                let (base_slot, b_phys_lo, b_ow, b_rhs_lo, _) =
                    self.resolve_const_lhs_slice_overlap(arena, *base, loc)?;
                if let Some((f_lo, f_w)) = *packed_slice {
                    return Some(compose_slice_overlap((base_slot, b_phys_lo, b_ow, b_rhs_lo), (f_lo, f_w, 0, f_w)));
                }
                if let ObjSlot::Struct(fields) = base_slot {
                    let (_, fslot) = fields.into_iter().find(|(n, _)| n == field)?;
                    let w = e.ty.bit_width().unwrap_or(0);
                    return Some((fslot, 0, w, 0, w));
                }
                None
            }
            ExprKind::BitSelect { base, index, bounds, elem_width } => {
                let (base_slot, b_phys_lo, b_ow, b_rhs_lo, b_tot) =
                    self.resolve_const_lhs_slice_overlap(arena, *base, loc)?;
                let icv = arena.get(*index).cval.as_ref()?;
                if !icv.known() {
                    return None;
                }
                let Some(off) = sv_semantic::expr::map_bit_offset(icv.i(), *bounds, *elem_width, b_tot) else {
                    return Some((base_slot, b_phys_lo, 0, 0, *elem_width));
                };
                Some(compose_slice_overlap((base_slot, b_phys_lo, b_ow, b_rhs_lo), (off, *elem_width, 0, *elem_width)))
            }
            ExprKind::PartSelect { base, msb, lsb, bounds, elem_width } => {
                let (base_slot, b_phys_lo, b_ow, b_rhs_lo, b_tot) =
                    self.resolve_const_lhs_slice_overlap(arena, *base, loc)?;
                let low = if bounds.0 >= bounds.1 { (*msb).min(*lsb) } else { (*msb).max(*lsb) };
                let count = ((*msb - *lsb).unsigned_abs() as usize) + 1;
                let total_w = u32::try_from(count).ok()?.checked_mul(*elem_width)?;
                let Some((off, ow, rhs_lo)) = compute_const_slice_overlap(*bounds, *elem_width, b_tot, low, count)
                else {
                    return Some((base_slot, b_phys_lo, 0, 0, total_w));
                };
                Some(compose_slice_overlap((base_slot, b_phys_lo, b_ow, b_rhs_lo), (off, ow, rhs_lo, total_w)))
            }
            ExprKind::IndexedPartSelect { base, base_idx, width, ascending, bounds, elem_width } => {
                let (base_slot, b_phys_lo, b_ow, b_rhs_lo, b_tot) =
                    self.resolve_const_lhs_slice_overlap(arena, *base, loc)?;
                let icv = arena.get(*base_idx).cval.as_ref().filter(|c| c.known())?;
                let span = (width.saturating_sub(1)) as i128;
                let (lo_sv, hi_sv) = if *ascending { (icv.i(), icv.i() + span) } else { (icv.i() - span, icv.i()) };
                let low = if bounds.0 >= bounds.1 { lo_sv } else { hi_sv };
                let total_w = width.checked_mul(*elem_width)?;
                let Some((off, ow, rhs_lo)) =
                    compute_const_slice_overlap(*bounds, *elem_width, b_tot, low, *width as usize)
                else {
                    return Some((base_slot, b_phys_lo, 0, 0, total_w));
                };
                Some(compose_slice_overlap((base_slot, b_phys_lo, b_ow, b_rhs_lo), (off, ow, rhs_lo, total_w)))
            }
            ExprKind::ArrayIndex { .. } => {
                self.resolve_const_lhs_slice(arena, eid, loc).map(|(s, lo, w)| (s, lo, w, 0, w))
            }
            _ => None,
        }
    }

    pub(crate) fn apply_bound_lhs_write(
        &mut self,
        arena: &ExprArena,
        lhs_eid: ExprId,
        rhs_val: ObjVal,
        is_nba: bool,
        ctx: &mut ProcCtx,
        loc: Loc,
    ) {
        if let Some((root, steps)) = self.decompose_lhs(arena, lhs_eid, ctx, loc) {
            self.write_decomposed_lhs(root, &steps, rhs_val, is_nba, ctx, loc);
        }
    }

    fn decompose_const_part_select_step(
        &mut self,
        bounds: (i128, i128),
        elem_width: u32,
        base_w: u32,
        low_idx: i128,
        count: usize,
        loc: Loc,
    ) -> LhsStep {
        let slice_total_w = (count as u32) * elem_width;
        if let Some((base_lo, overlap_w, rhs_lo)) =
            compute_const_slice_overlap(bounds, elem_width, base_w, low_idx, count)
        {
            return LhsStep::PackedConstSlice { lo: base_lo, width: overlap_w, slice_total_w, rhs_lo };
        }
        let zero = self.builder.alloc_const(CVal::new(1, false, 0), false, loc);
        LhsStep::PackedDynSlice { in_bounds: zero, bit_lo: zero, slice_w: slice_total_w }
    }

    pub(super) fn decompose_lhs(
        &mut self,
        arena: &ExprArena,
        eid: ExprId,
        ctx: &mut ProcCtx,
        loc: Loc,
    ) -> Option<(LhsRoot, Vec<LhsStep>)> {
        let mut steps = Vec::new();
        let mut cur = eid;
        loop {
            let e = arena.get(cur);
            match &e.kind {
                ExprKind::Symbol(sid) => {
                    steps.reverse();
                    return Some((LhsRoot::Symbol(*sid), steps));
                }
                ExprKind::Local(lid) => {
                    steps.reverse();
                    return Some((LhsRoot::Local(*lid, e.ty.clone()), steps));
                }
                ExprKind::Member { base, field, packed_slice } => {
                    if let Some((lo, w)) = *packed_slice {
                        steps.push(LhsStep::PackedConstSlice { lo, width: w, slice_total_w: w, rhs_lo: 0 });
                    } else {
                        steps.push(LhsStep::StructField(field.clone()));
                    }
                    cur = *base;
                }
                ExprKind::BitSelect { base, index, bounds, elem_width } => {
                    let base_w = arena.get(*base).ty.bit_width().unwrap_or(1);
                    let idx_signed = arena.get(*index).ty.is_signed();
                    let (iv_opt, icv_opt) = if let Some(icv) = arena.get(*index).cval.clone() {
                        (None, Some(icv))
                    } else {
                        let iv = self.lower_in_proc(arena, *index, ctx)?.as_packed()?;
                        let icv = self.builder.const_cval(iv).cloned().map(|c| c.cast(c.w, idx_signed));
                        (Some(iv), icv)
                    };
                    if let Some(icv) = icv_opt {
                        if icv.known() {
                            if let Some(off) = sv_semantic::expr::map_bit_offset(icv.i(), *bounds, *elem_width, base_w)
                            {
                                steps.push(LhsStep::PackedConstSlice {
                                    lo: off,
                                    width: *elem_width,
                                    slice_total_w: *elem_width,
                                    rhs_lo: 0,
                                });
                                cur = *base;
                                continue;
                            }
                        }
                        let zero = self.builder.alloc_const(CVal::new(1, false, 0), false, loc);
                        steps.push(LhsStep::PackedDynSlice { in_bounds: zero, bit_lo: zero, slice_w: *elem_width });
                        cur = *base;
                        continue;
                    }
                    if ctx.env.kind.is_initial() {
                        self.builder.unsup(loc, "non-constant bit-select index on LHS inside initial block");
                        return None;
                    }
                    let iv = iv_opt.expect("index lowered when cval is None");
                    let (in_bounds, bit_lo) = proc_packed_offset(
                        &mut self.builder,
                        iv,
                        idx_signed,
                        *bounds,
                        *elem_width,
                        1,
                        true,
                        base_w,
                        loc,
                    );
                    steps.push(LhsStep::PackedDynSlice { in_bounds, bit_lo, slice_w: *elem_width });
                    cur = *base;
                }
                ExprKind::PartSelect { base, msb, lsb, bounds, elem_width } => {
                    let base_w = arena.get(*base).ty.bit_width().unwrap_or(1);
                    let count = ((*msb - *lsb).unsigned_abs() as usize) + 1;
                    let low_idx = if bounds.0 >= bounds.1 { (*msb).min(*lsb) } else { (*msb).max(*lsb) };
                    let step = self.decompose_const_part_select_step(*bounds, *elem_width, base_w, low_idx, count, loc);
                    steps.push(step);
                    cur = *base;
                }
                ExprKind::IndexedPartSelect { base, base_idx, width, ascending, bounds, elem_width } => {
                    let base_w = arena.get(*base).ty.bit_width().unwrap_or(1);
                    let slice_w = (*width) * (*elem_width);
                    let idx_signed = arena.get(*base_idx).ty.is_signed();
                    let (iv_opt, icv_opt) = if let Some(icv) = arena.get(*base_idx).cval.clone() {
                        (None, Some(icv))
                    } else {
                        let iv = self.lower_in_proc(arena, *base_idx, ctx)?.as_packed()?;
                        let icv = self.builder.const_cval(iv).cloned().map(|c| c.cast(c.w, idx_signed));
                        (Some(iv), icv)
                    };
                    if let Some(icv) = icv_opt {
                        if icv.known() {
                            let cnt = *width as usize;
                            let lo_sv = if *ascending { icv.i() } else { icv.i() - ((*width as i128) - 1) };
                            let hi_sv = lo_sv + ((*width as i128) - 1);
                            let low_idx = if bounds.0 >= bounds.1 { lo_sv } else { hi_sv };
                            let step =
                                self.decompose_const_part_select_step(*bounds, *elem_width, base_w, low_idx, cnt, loc);
                            steps.push(step);
                            cur = *base;
                            continue;
                        }
                        let zero = self.builder.alloc_const(CVal::new(1, false, 0), false, loc);
                        steps.push(LhsStep::PackedDynSlice { in_bounds: zero, bit_lo: zero, slice_w });
                        cur = *base;
                        continue;
                    }
                    if ctx.env.kind.is_initial() {
                        self.builder.unsup(loc, "non-constant indexed part-select on LHS inside initial block");
                        return None;
                    }
                    let iv = iv_opt.expect("base_idx lowered when cval is None");
                    if *width <= 1 {
                        let (in_bounds, bit_lo) = proc_packed_offset(
                            &mut self.builder,
                            iv,
                            idx_signed,
                            *bounds,
                            *elem_width,
                            1,
                            *ascending,
                            base_w,
                            loc,
                        );
                        steps.push(LhsStep::PackedDynSlice { in_bounds, bit_lo, slice_w });
                    } else {
                        steps.push(LhsStep::PackedIndexedSlice {
                            idx_val: iv,
                            idx_signed,
                            bounds: *bounds,
                            elem_w: *elem_width,
                            count: *width,
                            ascending: *ascending,
                        });
                    }
                    cur = *base;
                }
                ExprKind::ArrayIndex { base, index, dim } => {
                    let iv = self.lower_in_proc(arena, *index, ctx)?.as_packed()?;
                    if ctx.env.kind.is_initial() && self.builder.const_cval(iv).is_none() {
                        self.builder.unsup(loc, "non-constant array index on LHS inside initial block");
                        return None;
                    }
                    let idx_signed = arena.get(*index).ty.is_signed();
                    steps.push(LhsStep::ArrayElem { idx_val: iv, idx_signed, dim: *dim, elem_ty: e.ty.clone() });
                    cur = *base;
                }
                _ => {
                    self.builder.err(loc, "invalid assignment left-hand side expression");
                    return None;
                }
            }
        }
    }

    pub(super) fn read_decomposed_lhs_packed(
        &mut self,
        root: &LhsRoot,
        steps: &[LhsStep],
        lhs_ty: &RtlType,
        ctx: &ProcCtx,
        loc: Loc,
    ) -> Option<ValueId> {
        let mut cur = match root {
            LhsRoot::Symbol(sid) => {
                if let Some(ov) = ctx.cur_syms.get(sid) {
                    ov.clone()
                } else {
                    let slot = self.sym_slots.get(sid)?.clone();
                    self.read_slot_obj(&slot, loc)
                }
            }
            LhsRoot::Local(lid, rty) => {
                ctx.cur_locals.get(lid).cloned().unwrap_or_else(|| make_oob_obj_val(&mut self.builder, rty, loc))
            }
        };

        for step in steps {
            match step {
                LhsStep::StructField(f) => {
                    if let ObjVal::Struct(fields) = cur {
                        cur = fields.into_iter().find(|(n, _)| n == f)?.1;
                    } else {
                        return None;
                    }
                }
                LhsStep::PackedConstSlice { lo, width, slice_total_w, rhs_lo } => {
                    let pv = cur.as_packed()?;
                    let (_, _, four) = self.builder.node_shape(pv);
                    let in_part = self.builder.alloc_op(
                        NetOp::Slice { hi: lo + width - 1, lo: *lo },
                        vec![pv],
                        *width,
                        false,
                        four,
                        loc,
                    );
                    if *rhs_lo == 0 && *width == *slice_total_w {
                        cur = ObjVal::Packed(in_part);
                    } else {
                        let mut parts = Vec::new();
                        if *rhs_lo + *width < *slice_total_w {
                            let hi_w = *slice_total_w - (*rhs_lo + *width);
                            let pad_cv = if four { CVal::all_x(hi_w, false) } else { CVal::new(hi_w, false, 0) };
                            parts.push(self.builder.alloc_const(pad_cv, four, loc));
                        }
                        parts.push(in_part);
                        if *rhs_lo > 0 {
                            let pad_cv = if four { CVal::all_x(*rhs_lo, false) } else { CVal::new(*rhs_lo, false, 0) };
                            parts.push(self.builder.alloc_const(pad_cv, four, loc));
                        }
                        cur = ObjVal::Packed(self.builder.alloc_op(
                            NetOp::Concat,
                            parts,
                            *slice_total_w,
                            false,
                            four,
                            loc,
                        ));
                    }
                }
                LhsStep::PackedDynSlice { in_bounds, bit_lo, slice_w } => {
                    let pv = cur.as_packed()?;
                    let (total_w, _, four) = self.builder.node_shape(pv);
                    let shifted = self.builder.alloc_op(NetOp::LShr, vec![pv, *bit_lo], total_w, false, four, loc);
                    let ext = self.builder.resize_val(shifted, *slice_w, false, false, loc);
                    let oob_cv = if four { CVal::all_x(*slice_w, false) } else { CVal::new(*slice_w, false, 0) };
                    let oob = self.builder.alloc_const(oob_cv, four, loc);
                    let mut muxed =
                        self.builder.alloc_op(NetOp::Mux, vec![*in_bounds, ext, oob], *slice_w, false, four, loc);
                    if !four && (self.builder.node_shape(*in_bounds).2 || self.builder.node_shape(ext).2) {
                        muxed = self.builder.alloc_op(
                            NetOp::CastFourState { four_state: false },
                            vec![muxed],
                            *slice_w,
                            false,
                            false,
                            loc,
                        );
                    }
                    cur = ObjVal::Packed(muxed);
                }
                LhsStep::PackedIndexedSlice { idx_val, idx_signed, bounds, elem_w, count, ascending } => {
                    let pv = cur.as_packed()?;
                    let (_, _, four) = self.builder.node_shape(pv);
                    cur = ObjVal::Packed(lower_dynamic_packed_slice(
                        &mut self.builder,
                        pv,
                        *idx_val,
                        *idx_signed,
                        *bounds,
                        *elem_w,
                        *count,
                        *ascending,
                        false,
                        four,
                        loc,
                    ));
                }
                LhsStep::ArrayElem { idx_val, idx_signed, dim, elem_ty } => match cur {
                    ObjVal::Memory(mid) => {
                        let (w, s, four) = elem_ty.integral_shape()?;
                        let min_b = dim.0.min(dim.1);
                        let max_b = dim.0.max(dim.1);
                        let addr_w = proc_addr_bits(((max_b - min_b) as u32) + 1);
                        let (in_b, addr) =
                            proc_unpacked_bounds(&mut self.builder, *idx_val, *idx_signed, min_b, max_b, addr_w, loc);
                        let rd = self.builder.alloc_raw(w, s, four, BuildKind::MemRead { mem: mid, addr }, None, loc);
                        let oob_cv = if four { CVal::all_x(w, s) } else { CVal::new(w, s, 0) };
                        let oob = self.builder.alloc_const(oob_cv, four, loc);
                        let mut muxed = self.builder.alloc_op(NetOp::Mux, vec![in_b, rd, oob], w, s, four, loc);
                        if !four
                            && (self.builder.node_shape(in_b).2
                                || self.builder.node_shape(rd).2
                                || self.builder.node_shape(addr).2)
                        {
                            muxed = self.builder.alloc_op(
                                NetOp::CastFourState { four_state: false },
                                vec![muxed],
                                w,
                                s,
                                false,
                                loc,
                            );
                        }
                        cur = ObjVal::Packed(muxed);
                    }
                    ObjVal::Elems { left, right, elems } => {
                        let min_b = left.min(right);
                        let max_b = left.max(right);
                        let addr_w = proc_addr_bits(elems.len() as u32);
                        let (in_b, addr) =
                            proc_unpacked_bounds(&mut self.builder, *idx_val, *idx_signed, min_b, max_b, addr_w, loc);
                        let (_, _, addr_four) = self.builder.node_shape(addr);
                        let mut acc = make_oob_obj_val(&mut self.builder, elem_ty, loc);
                        for (k, el) in elems.into_iter().enumerate().rev() {
                            let kc = self.builder.alloc_const(CVal::new(addr_w, false, k as i128), false, loc);
                            let eq = self.builder.alloc_op(NetOp::Eq, vec![addr, kc], 1, false, addr_four, loc);
                            let hit = self.builder.alloc_and1(in_b, eq, loc);
                            acc = mux_obj_val(&mut self.builder, hit, el, acc, elem_ty, None, loc);
                        }
                        if self.builder.node_shape(in_b).2 || addr_four {
                            acc = coerce_two_state_obj_val(&mut self.builder, acc, elem_ty, loc);
                        }
                        cur = acc;
                    }
                    _ => return None,
                },
            }
        }
        let _ = lhs_ty;
        cur.as_packed()
    }

    pub(super) fn write_decomposed_lhs(
        &mut self,
        root: LhsRoot,
        steps: &[LhsStep],
        rhs_val: ObjVal,
        is_nba: bool,
        ctx: &mut ProcCtx,
        loc: Loc,
    ) {
        match root {
            LhsRoot::Local(lid, root_ty) => {
                if let Some(slot) = self.static_local_bindings.get(&lid).cloned() {
                    let reach = ctx.local_reach(&mut self.builder, loc);
                    self.write_symbol_slot(&slot, steps, rhs_val, is_nba, reach, ctx, loc);
                    if !is_nba {
                        let refreshed = self.read_symbol_current_in_proc(&slot, ctx, loc);
                        let new_cval = refreshed.as_packed().and_then(|v| self.builder.const_cval(v).cloned());
                        for lb in ctx.local_decls.values_mut() {
                            if lb.id == lid {
                                lb.cval = new_cval.clone();
                            }
                        }
                        ctx.cur_locals.insert(lid, refreshed);
                    }
                    return;
                }
                let loc_reach = if ctx.unconditional_lids.contains(&lid) {
                    self.builder.alloc_const(CVal::new(1, false, 1), false, loc)
                } else {
                    ctx.local_reach(&mut self.builder, loc)
                };
                let old_obj = ctx
                    .cur_locals
                    .get(&lid)
                    .cloned()
                    .unwrap_or_else(|| make_oob_obj_val(&mut self.builder, &root_ty, loc));
                let updated = self.apply_steps_to_obj_val(old_obj, steps, rhs_val, loc_reach, &root_ty, loc);
                let new_cval = updated.as_packed().and_then(|v| self.builder.const_cval(v).cloned());
                for lb in ctx.local_decls.values_mut() {
                    if lb.id == lid {
                        lb.cval = new_cval.clone();
                    }
                }
                ctx.cur_locals.insert(lid, updated);
            }
            LhsRoot::Symbol(sid) => {
                let reach = ctx.local_reach(&mut self.builder, loc);
                let sym = self.design.symbol(sid);
                if matches!(
                    sym.kind,
                    SymbolKind::Port { dir: PortDir::Input, .. } | SymbolKind::Param { .. } | SymbolKind::Genvar
                ) {
                    self.builder.err(loc, format!("cannot procedurally assign to input/parameter '{}'", sym.full_path));
                    return;
                }
                let sym_ty = sym.ty.clone();
                let Some(slot) = self.sym_slots.get(&sid).cloned() else { return };
                self.write_symbol_slot(&slot, steps, rhs_val, is_nba, reach, ctx, loc);
                if !is_nba {
                    // Refresh `cur_syms[sid]` from updated `slot_writes` so subsequent blocking reads see the write.
                    let refreshed = self.read_symbol_current_in_proc(&slot, ctx, loc);
                    let _ = sym_ty;
                    ctx.cur_syms.insert(sid, refreshed);
                }
            }
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn write_symbol_slot(
        &mut self,
        slot: &ObjSlot,
        steps: &[LhsStep],
        rhs_val: ObjVal,
        is_nba: bool,
        reach: ValueId,
        ctx: &mut ProcCtx,
        loc: Loc,
    ) {
        match (slot, steps.first()) {
            (ObjSlot::Struct(fields), Some(LhsStep::StructField(fname))) => {
                if let Some((_, fslot)) = fields.iter().find(|(n, _)| n == fname) {
                    self.write_symbol_slot(fslot, &steps[1..], rhs_val, is_nba, reach, ctx, loc);
                }
            }
            (ObjSlot::Struct(fields), None) => {
                if let ObjVal::Struct(vfields) = rhs_val {
                    for (fname, fslot) in fields {
                        if let Some((_, fv)) = vfields.iter().find(|(n, _)| n == fname) {
                            self.write_symbol_slot(fslot, &[], fv.clone(), is_nba, reach, ctx, loc);
                        }
                    }
                }
            }
            (ObjSlot::Elems { left, right, elems }, Some(LhsStep::ArrayElem { idx_val, idx_signed, .. })) => {
                let min_b = (*left).min(*right);
                let max_b = (*left).max(*right);
                if let Some(icv) = self.builder.const_cval(*idx_val).cloned() {
                    if icv.known() && icv.i() >= min_b && icv.i() <= max_b {
                        let off = (icv.i() - min_b) as usize;
                        if let Some(eslot) = elems.get(off) {
                            self.write_symbol_slot(eslot, &steps[1..], rhs_val, is_nba, reach, ctx, loc);
                        }
                    }
                    // Static OOB write is a guaranteed no-op.
                    return;
                }
                let addr_w = proc_addr_bits(elems.len() as u32);
                let (in_b, addr) =
                    proc_unpacked_bounds(&mut self.builder, *idx_val, *idx_signed, min_b, max_b, addr_w, loc);
                let (_, _, addr_four) = self.builder.node_shape(addr);
                for (k, eslot) in elems.iter().enumerate() {
                    let kc = self.builder.alloc_const(CVal::new(addr_w, false, k as i128), false, loc);
                    let eq = self.builder.alloc_op(NetOp::Eq, vec![addr, kc], 1, false, addr_four, loc);
                    let raw_hit = self.builder.alloc_and1(in_b, eq, loc);
                    let hit = coerce_two_state_en(&mut self.builder, raw_hit, loc);
                    let elem_reach = self.builder.alloc_and1(reach, hit, loc);
                    self.write_symbol_slot(eslot, &steps[1..], rhs_val.clone(), is_nba, elem_reach, ctx, loc);
                }
            }
            (ObjSlot::Elems { left: sl, right: sr, elems }, None) => {
                if let ObjVal::Elems { left: vl, right: vr, elems: mut velems } = rhs_val {
                    // IEEE 1800-2023 §7.6: whole-array assignment copies in left-to-right element order.
                    if (*sl > *sr) != (vl > vr) {
                        velems.reverse();
                    }
                    for (eslot, ev) in elems.iter().zip(velems) {
                        self.write_symbol_slot(eslot, &[], ev, is_nba, reach, ctx, loc);
                    }
                }
            }
            (ObjSlot::Memory(mid), Some(LhsStep::ArrayElem { idx_val, idx_signed, dim, elem_ty })) => {
                let min_b = dim.0.min(dim.1);
                let max_b = dim.0.max(dim.1);
                let depth = ((max_b - min_b) as u32) + 1;
                let addr_w = proc_addr_bits(depth);
                let (in_b, norm_addr) =
                    proc_unpacked_bounds(&mut self.builder, *idx_val, *idx_signed, min_b, max_b, addr_w, loc);
                // If constant OOB (`in_b == 0`), skip emitting a dead write port completely.
                if let Some(ib_cv) = self.builder.const_cval(in_b) {
                    if ib_cv.known() && !ib_cv.is_true() {
                        return;
                    }
                }
                let mem_reach = self.builder.alloc_and1(ctx.path_cond, reach, loc);
                let raw_write_en = self.builder.alloc_and1(mem_reach, in_b, loc);
                let write_en = coerce_two_state_en(&mut self.builder, raw_write_en, loc);
                let (mem_w, mem_s, mem_4) = {
                    let m = &self.builder.memories[mid.0 as usize];
                    (m.width, m.signed, m.four_state)
                };
                let word_data = if steps.len() == 1 {
                    let Some(pv) = rhs_val.as_packed() else { return };
                    self.builder.resize_val(pv, mem_w, false, mem_s, loc)
                } else {
                    // Partial bit/member write inside a memory word (`mem[addr][3:0] <= nibble`):
                    // chain over any earlier writes emitted in the same procedural block so
                    // back-to-back partial-word NBAs (`mem[a][3:0] <= x; mem[a][7:4] <= y;`) compose.
                    let mut old_word = self.builder.alloc_raw(
                        mem_w,
                        mem_s,
                        mem_4,
                        BuildKind::MemRead { mem: *mid, addr: norm_addr },
                        None,
                        loc,
                    );
                    let start = ctx
                        .env
                        .mem_writes_start
                        .get(mid.0 as usize)
                        .copied()
                        .unwrap_or(self.builder.memories[mid.0 as usize].writes.len());
                    let prior_writes: Vec<(ValueId, ValueId, ValueId)> = self.builder.memories[mid.0 as usize].writes
                        [start..]
                        .iter()
                        .map(|wp| (wp.addr, wp.data, wp.enable))
                        .collect();
                    for (p_addr, p_data, p_en) in prior_writes {
                        let same_addr_four = self.builder.node_shape(p_addr).2 || self.builder.node_shape(norm_addr).2;
                        let same_addr =
                            self.builder.alloc_op(NetOp::Eq, vec![p_addr, norm_addr], 1, false, same_addr_four, loc);
                        let same_addr_2s = coerce_two_state_en(&mut self.builder, same_addr, loc);
                        let hit = self.builder.alloc_and1(p_en, same_addr_2s, loc);
                        old_word =
                            self.builder.alloc_op(NetOp::Mux, vec![hit, p_data, old_word], mem_w, mem_s, mem_4, loc);
                    }
                    let one = self.builder.alloc_const(CVal::new(1, false, 1), false, loc);
                    let updated =
                        self.apply_steps_to_obj_val(ObjVal::Packed(old_word), &steps[1..], rhs_val, one, elem_ty, loc);
                    let Some(pv) = updated.as_packed() else { return };
                    self.builder.resize_val(pv, mem_w, false, mem_s, loc)
                };
                self.builder.memories[mid.0 as usize].writes.push(MemWritePort {
                    clock: ctx.env.active_clock,
                    addr: norm_addr,
                    data: word_data,
                    enable: write_en,
                    loc,
                });
            }
            (ObjSlot::Packed(sidx), _) => {
                let Some(rhs_packed) = rhs_val.as_packed() else { return };
                self.write_packed_slot(*sidx, steps, rhs_packed, is_nba, reach, ctx, loc);
            }
            _ => {}
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn write_packed_slot(
        &mut self,
        sidx: usize,
        steps: &[LhsStep],
        mut rhs_packed: ValueId,
        is_nba: bool,
        reach: ValueId,
        ctx: &mut ProcCtx,
        loc: Loc,
    ) {
        let total_w = self.slots[sidx].width;
        let s_signed = self.slots[sidx].signed;
        let s_four = self.slots[sidx].four_state;
        let placeholder = self.slot_placeholders[sidx];
        let track_wc = ctx.env.kind.tracks_write_cond();
        let unconditional = ctx.jump_is_clean(&self.builder);

        // Expand multi-lane dynamic indexed part-select (`v[idx +: count] = rhs`) into per-lane writes
        // when it is the first dynamic step, so partial out-of-bounds lanes are discarded while
        // in-bounds lanes commit cleanly. If a `PackedDynSlice` precedes it, let the outer dynamic
        // step delegate the suffix to `apply_steps_to_obj_val`.
        let first_dyn = steps
            .iter()
            .position(|st| matches!(st, LhsStep::PackedDynSlice { .. } | LhsStep::PackedIndexedSlice { .. }));
        if let Some(pi) = first_dyn.filter(|&i| matches!(steps[i], LhsStep::PackedIndexedSlice { .. })) {
            let LhsStep::PackedIndexedSlice { idx_val, idx_signed, bounds, elem_w, count, ascending } =
                steps[pi].clone()
            else {
                unreachable!()
            };
            let prefix_w = steps[..pi]
                .iter()
                .rev()
                .find_map(|st| match st {
                    LhsStep::PackedConstSlice { slice_total_w, .. } => Some(*slice_total_w),
                    _ => None,
                })
                .unwrap_or(total_w);
            let slice_total_w = count * elem_w;
            let write_slice_val = if pi + 1 < steps.len() {
                let mut prefix_val =
                    ctx.slot_writes.get(&sidx).map_or(placeholder, |sw| if is_nba { sw.next_val } else { sw.cur_val });
                for st in &steps[..pi] {
                    if let LhsStep::PackedConstSlice { lo, width, slice_total_w: stw, rhs_lo } = st {
                        let (_, _, pf) = self.builder.node_shape(prefix_val);
                        let in_part = self.builder.alloc_op(
                            NetOp::Slice { hi: lo + width - 1, lo: *lo },
                            vec![prefix_val],
                            *width,
                            false,
                            pf,
                            loc,
                        );
                        prefix_val = if *rhs_lo == 0 && *width == *stw {
                            in_part
                        } else {
                            let mut parts = Vec::new();
                            if *rhs_lo + *width < *stw {
                                let hw = *stw - (*rhs_lo + *width);
                                let pad = if pf { CVal::all_x(hw, false) } else { CVal::new(hw, false, 0) };
                                parts.push(self.builder.alloc_const(pad, pf, loc));
                            }
                            parts.push(in_part);
                            if *rhs_lo > 0 {
                                let pad = if pf { CVal::all_x(*rhs_lo, false) } else { CVal::new(*rhs_lo, false, 0) };
                                parts.push(self.builder.alloc_const(pad, pf, loc));
                            }
                            self.builder.alloc_op(NetOp::Concat, parts, *stw, false, pf, loc)
                        };
                    }
                }
                let old_sub = lower_dynamic_packed_slice(
                    &mut self.builder,
                    prefix_val,
                    idx_val,
                    idx_signed,
                    bounds,
                    elem_w,
                    count,
                    ascending,
                    false,
                    s_four,
                    loc,
                );
                let sub_ty = RtlType::Integral { width: slice_total_w, signed: false, four_state: s_four };
                let one = self.builder.alloc_const(CVal::new(1, false, 1), false, loc);
                self.apply_steps_to_obj_val(
                    ObjVal::Packed(old_sub),
                    &steps[pi + 1..],
                    ObjVal::Packed(rhs_packed),
                    one,
                    &sub_ty,
                    loc,
                )
                .as_packed()
                .unwrap_or(old_sub)
            } else {
                rhs_packed
            };
            let rhs_sized = self.builder.resize_val(write_slice_val, slice_total_w, false, false, loc);
            let (_, _, rf) = self.builder.node_shape(rhs_sized);
            let (iw, _, if4) = self.builder.node_shape(idx_val);
            let calc_w = iw.max(32).max(proc_addr_bits(prefix_w)) + 2;
            let ext_idx = self.builder.resize_val(idx_val, calc_w, idx_signed, true, loc);
            let lo_sv = if ascending {
                ext_idx
            } else {
                let span_c = self.builder.alloc_const(CVal::new(calc_w, true, (count - 1) as i128), false, loc);
                self.builder.alloc_op(NetOp::Sub, vec![ext_idx, span_c], calc_w, true, if4, loc)
            };
            for k in 0..count {
                let sv_off = if bounds.0 >= bounds.1 { k } else { count - 1 - k };
                let lane_sv = if sv_off == 0 {
                    lo_sv
                } else {
                    let kc = self.builder.alloc_const(CVal::new(calc_w, true, sv_off as i128), false, loc);
                    self.builder.alloc_op(NetOp::Add, vec![lo_sv, kc], calc_w, true, if4, loc)
                };
                let (in_b_k, bit_lo_k) =
                    proc_packed_offset(&mut self.builder, lane_sv, true, bounds, elem_w, 1, true, prefix_w, loc);
                let rhs_k = self.builder.alloc_op(
                    NetOp::Slice { hi: (k + 1) * elem_w - 1, lo: k * elem_w },
                    vec![rhs_sized],
                    elem_w,
                    false,
                    rf,
                    loc,
                );
                let mut lane_steps = Vec::with_capacity(pi + 1);
                lane_steps.extend_from_slice(&steps[..pi]);
                lane_steps.push(LhsStep::PackedDynSlice { in_bounds: in_b_k, bit_lo: bit_lo_k, slice_w: elem_w });
                self.write_packed_slot(sidx, &lane_steps, rhs_k, is_nba, reach, ctx, loc);
            }
            return;
        }

        // Collapse constant slice steps, accounting for partial-OOB constant part-selects (`rhs_lo` / `slice_total_w`).
        let mut const_lo = 0u32;
        let mut const_w = total_w;
        let mut cur_rhs_lo = 0u32;
        let mut cur_slice_total_w = total_w;
        let mut dyn_step_idx: Option<usize> = None;
        for (i, st) in steps.iter().enumerate() {
            match st {
                LhsStep::PackedConstSlice { lo, width, slice_total_w, rhs_lo } => {
                    // Compose `[lo .. lo + width)` within parent's `[cur_rhs_lo .. cur_rhs_lo + const_w)`.
                    let eff_start = (*lo).max(cur_rhs_lo);
                    let eff_end = (*lo + *width).min(cur_rhs_lo + const_w);
                    if eff_start >= eff_end {
                        return;
                    }
                    const_lo += eff_start - cur_rhs_lo;
                    const_w = eff_end - eff_start;
                    cur_rhs_lo = *rhs_lo + (eff_start - *lo);
                    cur_slice_total_w = *slice_total_w;
                }
                LhsStep::PackedDynSlice { .. } => {
                    dyn_step_idx = Some(i);
                    break;
                }
                _ => {}
            }
        }

        if dyn_step_idx.is_none() && (cur_rhs_lo > 0 || const_w < cur_slice_total_w) {
            let rhs_full = self.builder.resize_val(rhs_packed, cur_slice_total_w, false, false, loc);
            let (_, _, rf) = self.builder.node_shape(rhs_full);
            rhs_packed = self.builder.alloc_op(
                NetOp::Slice { hi: cur_rhs_lo + const_w - 1, lo: cur_rhs_lo },
                vec![rhs_full],
                const_w,
                false,
                rf,
                loc,
            );
        }

        // Ensure `SlotWriteState` entry exists and check blocking/NBA mixing in clocked blocks.
        let (prev_has_blk, prev_has_nba) = {
            let sw_rc = ctx.slot_writes.entry(sidx).or_insert_with(|| {
                let write_cond = if track_wc {
                    let zero1 = self.builder.alloc_const(CVal::new(1, false, 0), false, loc);
                    vec![zero1; total_w as usize]
                } else {
                    Vec::new()
                };
                Rc::new(SlotWriteState {
                    cur_val: placeholder,
                    next_val: placeholder,
                    ever_written: SmallBitSet::new(total_w as usize),
                    def_written: SmallBitSet::new(total_w as usize),
                    write_cond,
                    first_loc: loc,
                    has_blocking: false,
                    has_nba: false,
                })
            });
            let sw = Rc::make_mut(sw_rc);
            let prev = (sw.has_blocking, sw.has_nba);
            if is_nba {
                sw.has_nba = true;
            } else {
                sw.has_blocking = true;
            }
            prev
        };
        if ctx.env.kind.is_ff()
            && ((is_nba && prev_has_blk && !prev_has_nba) || (!is_nba && prev_has_nba && !prev_has_blk))
        {
            self.builder.err(
                loc,
                format!(
                    "mixing blocking ('=') and non-blocking ('<=') assignments to '{}' in one clocked block is illegal",
                    self.slots[sidx].name
                ),
            );
        }

        if let Some(di) = dyn_step_idx {
            let LhsStep::PackedDynSlice { in_bounds, bit_lo, slice_w } = steps[di].clone() else { unreachable!() };
            if let Some(ib_cv) = self.builder.const_cval(in_bounds) {
                if ib_cv.known() && !ib_cv.is_true() {
                    return;
                }
            }
            let (write_en, total_bit_lo) = if cur_rhs_lo > 0 || const_w < cur_slice_total_w {
                let (bw, _, bf) = self.builder.node_shape(bit_lo);
                let cmp_w = bw.max(32);
                let bl_ext = self.builder.resize_val(bit_lo, cmp_w, false, false, loc);
                let rhs_lo_c = self.builder.alloc_const(CVal::new(cmp_w, false, cur_rhs_lo as i128), false, loc);
                let rhs_hi_c =
                    self.builder.alloc_const(CVal::new(cmp_w, false, (cur_rhs_lo + const_w) as i128), false, loc);
                let sw_c = self.builder.alloc_const(CVal::new(cmp_w, false, slice_w as i128), false, loc);
                let bit_end = self.builder.alloc_op(NetOp::Add, vec![bl_ext, sw_c], cmp_w, false, bf, loc);
                let ge_lo = self.builder.alloc_op(NetOp::ULe, vec![rhs_lo_c, bl_ext], 1, false, bf, loc);
                let le_hi = self.builder.alloc_op(NetOp::ULe, vec![bit_end, rhs_hi_c], 1, false, bf, loc);
                let in_overlap = self.builder.alloc_and1(ge_lo, le_hi, loc);
                let eff_in_bounds = self.builder.alloc_and1(in_bounds, in_overlap, loc);
                let write_en = self.builder.alloc_and1(reach, eff_in_bounds, loc);
                let shifted_lo = if cur_rhs_lo == 0 {
                    bl_ext
                } else {
                    self.builder.alloc_op(NetOp::Sub, vec![bl_ext, rhs_lo_c], cmp_w, false, bf, loc)
                };
                let total_lo = if const_lo == 0 {
                    shifted_lo
                } else {
                    let c_lo = self.builder.alloc_const(CVal::new(cmp_w, false, const_lo as i128), false, loc);
                    self.builder.alloc_op(NetOp::Add, vec![shifted_lo, c_lo], cmp_w, false, bf, loc)
                };
                (write_en, total_lo)
            } else {
                let write_en = self.builder.alloc_and1(reach, in_bounds, loc);
                let total_lo = if const_lo == 0 {
                    bit_lo
                } else {
                    let (bw, _, bf) = self.builder.node_shape(bit_lo);
                    let c_lo = self.builder.alloc_const(CVal::new(bw, false, const_lo as i128), false, loc);
                    self.builder.alloc_op(NetOp::Add, vec![bit_lo, c_lo], bw, false, bf, loc)
                };
                (write_en, total_lo)
            };

            let write_slice_val = if di + 1 < steps.len() {
                let base_src = if is_nba { ctx.slot_writes[&sidx].next_val } else { ctx.slot_writes[&sidx].cur_val };
                let shifted =
                    self.builder.alloc_op(NetOp::LShr, vec![base_src, total_bit_lo], total_w, false, s_four, loc);
                let old_sub = self.builder.resize_val(shifted, slice_w, false, false, loc);
                let sub_ty = RtlType::Integral { width: slice_w, signed: false, four_state: s_four };
                let one = self.builder.alloc_const(CVal::new(1, false, 1), false, loc);
                self.apply_steps_to_obj_val(
                    ObjVal::Packed(old_sub),
                    &steps[di + 1..],
                    ObjVal::Packed(rhs_packed),
                    one,
                    &sub_ty,
                    loc,
                )
                .as_packed()
                .unwrap_or(rhs_packed)
            } else {
                rhs_packed
            };

            let prev_nxt = ctx.slot_writes[&sidx].next_val;
            let new_nxt = rmw_dynamic_packed_slice(
                &mut self.builder,
                prev_nxt,
                write_slice_val,
                total_bit_lo,
                slice_w,
                write_en,
                loc,
            );
            let prev_cur = ctx.slot_writes[&sidx].cur_val;
            let new_cur = if is_nba {
                prev_cur
            } else {
                rmw_dynamic_packed_slice(
                    &mut self.builder,
                    prev_cur,
                    write_slice_val,
                    total_bit_lo,
                    slice_w,
                    write_en,
                    loc,
                )
            };

            let hi_bound = (const_lo + const_w).min(total_w) as usize;
            let mut new_wconds: Vec<(usize, ValueId)> = Vec::new();
            if track_wc {
                let (bw, _, _) = self.builder.node_shape(total_bit_lo);
                // The index is also the value id / bit number, and the body borrows the container again.
                #[allow(clippy::needless_range_loop)]
                for b in (const_lo as usize)..hi_bound {
                    let bc = self.builder.alloc_const(CVal::new(bw, false, b as i128), false, loc);
                    let hit_b = if slice_w == 1 {
                        self.builder.alloc_op(NetOp::Eq, vec![total_bit_lo, bc], 1, false, false, loc)
                    } else {
                        let ge_lo = self.builder.alloc_op(NetOp::ULe, vec![total_bit_lo, bc], 1, false, false, loc);
                        let sw_c = self.builder.alloc_const(CVal::new(bw, false, slice_w as i128), false, loc);
                        let end_lo = self.builder.alloc_op(NetOp::Add, vec![total_bit_lo, sw_c], bw, false, false, loc);
                        let lt_hi = self.builder.alloc_op(NetOp::ULt, vec![bc, end_lo], 1, false, false, loc);
                        self.builder.alloc_and1(ge_lo, lt_hi, loc)
                    };
                    let eff_b = self.builder.alloc_and1(write_en, hit_b, loc);
                    let prev_wc = ctx.slot_writes[&sidx].write_cond[b];
                    new_wconds.push((b, self.builder.alloc_or1(prev_wc, eff_b, loc)));
                }
            }
            let sw = Rc::make_mut(ctx.slot_writes.get_mut(&sidx).expect("inserted above"));
            sw.next_val = new_nxt;
            sw.cur_val = new_cur;
            sw.ever_written.set_range(const_lo as usize, hi_bound);
            for (b, wc) in new_wconds {
                sw.write_cond[b] = wc;
            }
            return;
        }

        // Constant slice `[const_lo .. const_lo + const_w - 1]`.
        let prev_nxt = ctx.slot_writes[&sidx].next_val;
        let replaced_nxt = replace_const_packed_slice(&mut self.builder, prev_nxt, rhs_packed, const_lo, const_w, loc);
        let new_nxt =
            self.builder.alloc_op(NetOp::Mux, vec![reach, replaced_nxt, prev_nxt], total_w, s_signed, s_four, loc);

        let prev_cur = ctx.slot_writes[&sidx].cur_val;
        let new_cur = if is_nba {
            prev_cur
        } else {
            let replaced_cur =
                replace_const_packed_slice(&mut self.builder, prev_cur, rhs_packed, const_lo, const_w, loc);
            self.builder.alloc_op(NetOp::Mux, vec![reach, replaced_cur, prev_cur], total_w, s_signed, s_four, loc)
        };

        let hi_bound = (const_lo + const_w).min(total_w) as usize;
        let mut new_wconds = Vec::new();
        if track_wc {
            new_wconds.reserve(hi_bound.saturating_sub(const_lo as usize));
            let mut shared: FxMap<ValueId, ValueId> = FxMap::default();
            // The index is also the bit number, and the body borrows the container again.
            #[allow(clippy::needless_range_loop)]
            for b in (const_lo as usize)..hi_bound {
                let prev_wc = ctx.slot_writes[&sidx].write_cond[b];
                let wc = match shared.get(&prev_wc) {
                    Some(&wc) => wc,
                    None => {
                        let wc = self.builder.alloc_or1(prev_wc, reach, loc);
                        shared.insert(prev_wc, wc);
                        wc
                    }
                };
                new_wconds.push((b, wc));
            }
        }
        let sw = Rc::make_mut(ctx.slot_writes.get_mut(&sidx).expect("inserted above"));
        sw.next_val = new_nxt;
        sw.cur_val = new_cur;
        sw.ever_written.set_range(const_lo as usize, hi_bound);
        if unconditional {
            sw.def_written.set_range(const_lo as usize, hi_bound);
        }
        for (b, wc) in new_wconds {
            sw.write_cond[b] = wc;
        }
    }

    fn apply_steps_to_obj_val(
        &mut self,
        old_obj: ObjVal,
        steps: &[LhsStep],
        rhs_val: ObjVal,
        reach: ValueId,
        cur_ty: &RtlType,
        loc: Loc,
    ) -> ObjVal {
        let Some(first) = steps.first() else {
            return mux_obj_val(&mut self.builder, reach, rhs_val, old_obj, cur_ty, None, loc);
        };
        match (old_obj, first) {
            (ObjVal::Struct(mut fields), LhsStep::StructField(fname)) => {
                let fty = match cur_ty {
                    RtlType::UnpackedStruct { fields: tf, .. } => {
                        tf.iter().find(|(n, _)| n == fname).map(|(_, t)| t.clone()).unwrap_or(RtlType::Void)
                    }
                    _ => RtlType::Void,
                };
                for (n, fv) in &mut fields {
                    if n == fname {
                        let prev = fv.clone();
                        *fv = self.apply_steps_to_obj_val(prev, &steps[1..], rhs_val, reach, &fty, loc);
                        break;
                    }
                }
                ObjVal::Struct(fields)
            }
            (ObjVal::Elems { left, right, mut elems }, LhsStep::ArrayElem { idx_val, idx_signed, .. }) => {
                let sub_ty = match cur_ty {
                    RtlType::UnpackedArray { elem, dims } if dims.len() > 1 => {
                        RtlType::UnpackedArray { elem: elem.clone(), dims: dims[1..].to_vec() }
                    }
                    RtlType::UnpackedArray { elem, .. } => (**elem).clone(),
                    _ => RtlType::Void,
                };
                let min_b = left.min(right);
                let max_b = left.max(right);
                let addr_w = proc_addr_bits(elems.len() as u32);
                let (in_b, addr) =
                    proc_unpacked_bounds(&mut self.builder, *idx_val, *idx_signed, min_b, max_b, addr_w, loc);
                let (_, _, idx_four) = self.builder.node_shape(addr);
                for (k, el) in elems.iter_mut().enumerate() {
                    let kc = self.builder.alloc_const(CVal::new(addr_w, false, k as i128), false, loc);
                    let eq = self.builder.alloc_op(NetOp::Eq, vec![addr, kc], 1, false, idx_four, loc);
                    let raw_hit = self.builder.alloc_and1(in_b, eq, loc);
                    let hit = coerce_two_state_en(&mut self.builder, raw_hit, loc);
                    let elem_reach = self.builder.alloc_and1(reach, hit, loc);
                    let prev = el.clone();
                    *el = self.apply_steps_to_obj_val(prev, &steps[1..], rhs_val.clone(), elem_reach, &sub_ty, loc);
                }
                ObjVal::Elems { left, right, elems }
            }
            (ObjVal::Packed(old_v), LhsStep::PackedConstSlice { lo, width, slice_total_w, rhs_lo }) => {
                let (tw, ts, tf) = self.builder.node_shape(old_v);
                let in_sub = self.builder.alloc_op(
                    NetOp::Slice { hi: lo + width - 1, lo: *lo },
                    vec![old_v],
                    *width,
                    false,
                    tf,
                    loc,
                );
                let old_sub = if *rhs_lo == 0 && *width == *slice_total_w {
                    in_sub
                } else {
                    let mut parts = Vec::new();
                    if *rhs_lo + *width < *slice_total_w {
                        let hi_w = *slice_total_w - (*rhs_lo + *width);
                        let pad = if tf { CVal::all_x(hi_w, false) } else { CVal::new(hi_w, false, 0) };
                        parts.push(self.builder.alloc_const(pad, tf, loc));
                    }
                    parts.push(in_sub);
                    if *rhs_lo > 0 {
                        let pad = if tf { CVal::all_x(*rhs_lo, false) } else { CVal::new(*rhs_lo, false, 0) };
                        parts.push(self.builder.alloc_const(pad, tf, loc));
                    }
                    self.builder.alloc_op(NetOp::Concat, parts, *slice_total_w, false, tf, loc)
                };
                let sub_ty = RtlType::Integral { width: *slice_total_w, signed: false, four_state: tf };
                let one = self.builder.alloc_const(CVal::new(1, false, 1), false, loc);
                let new_full = self
                    .apply_steps_to_obj_val(ObjVal::Packed(old_sub), &steps[1..], rhs_val, one, &sub_ty, loc)
                    .as_packed()
                    .unwrap_or(old_sub);
                let new_sub = if *rhs_lo == 0 && *width == *slice_total_w {
                    new_full
                } else {
                    let full_r = self.builder.resize_val(new_full, *slice_total_w, false, false, loc);
                    let (_, _, rf) = self.builder.node_shape(full_r);
                    self.builder.alloc_op(
                        NetOp::Slice { hi: rhs_lo + width - 1, lo: *rhs_lo },
                        vec![full_r],
                        *width,
                        false,
                        rf,
                        loc,
                    )
                };
                let replaced = replace_const_packed_slice(&mut self.builder, old_v, new_sub, *lo, *width, loc);
                ObjVal::Packed(self.builder.alloc_op(NetOp::Mux, vec![reach, replaced, old_v], tw, ts, tf, loc))
            }
            (ObjVal::Packed(old_v), LhsStep::PackedDynSlice { in_bounds, bit_lo, slice_w }) => {
                let (total_w, _, tf) = self.builder.node_shape(old_v);
                let write_slice_val = if steps.len() > 1 {
                    let (_, _, bf) = self.builder.node_shape(*bit_lo);
                    let shifted =
                        self.builder.alloc_op(NetOp::LShr, vec![old_v, *bit_lo], total_w, false, tf || bf, loc);
                    let old_sub = self.builder.resize_val(shifted, *slice_w, false, false, loc);
                    let sub_ty = RtlType::Integral { width: *slice_w, signed: false, four_state: tf };
                    let one = self.builder.alloc_const(CVal::new(1, false, 1), false, loc);
                    let Some(updated) = self
                        .apply_steps_to_obj_val(ObjVal::Packed(old_sub), &steps[1..], rhs_val, one, &sub_ty, loc)
                        .as_packed()
                    else {
                        return ObjVal::Packed(old_v);
                    };
                    updated
                } else {
                    let Some(rv) = rhs_val.as_packed() else { return ObjVal::Packed(old_v) };
                    rv
                };
                let write_en = self.builder.alloc_and1(reach, *in_bounds, loc);
                ObjVal::Packed(rmw_dynamic_packed_slice(
                    &mut self.builder,
                    old_v,
                    write_slice_val,
                    *bit_lo,
                    *slice_w,
                    write_en,
                    loc,
                ))
            }
            (
                ObjVal::Packed(old_v),
                LhsStep::PackedIndexedSlice { idx_val, idx_signed, bounds, elem_w, count, ascending },
            ) => {
                let (total_w, _, tf) = self.builder.node_shape(old_v);
                let slice_total_w = (*count) * (*elem_w);
                let write_slice_val = if steps.len() > 1 {
                    let old_sub = lower_dynamic_packed_slice(
                        &mut self.builder,
                        old_v,
                        *idx_val,
                        *idx_signed,
                        *bounds,
                        *elem_w,
                        *count,
                        *ascending,
                        false,
                        tf,
                        loc,
                    );
                    let sub_ty = RtlType::Integral { width: slice_total_w, signed: false, four_state: tf };
                    let one = self.builder.alloc_const(CVal::new(1, false, 1), false, loc);
                    let Some(updated) = self
                        .apply_steps_to_obj_val(ObjVal::Packed(old_sub), &steps[1..], rhs_val, one, &sub_ty, loc)
                        .as_packed()
                    else {
                        return ObjVal::Packed(old_v);
                    };
                    updated
                } else {
                    let Some(rv) = rhs_val.as_packed() else { return ObjVal::Packed(old_v) };
                    rv
                };
                let rhs_sized = self.builder.resize_val(write_slice_val, slice_total_w, false, false, loc);
                let (_, _, rf) = self.builder.node_shape(rhs_sized);
                let (iw, _, if4) = self.builder.node_shape(*idx_val);
                let calc_w = iw.max(32).max(proc_addr_bits(total_w)) + 2;
                let ext_idx = self.builder.resize_val(*idx_val, calc_w, *idx_signed, true, loc);
                let lo_sv = if *ascending {
                    ext_idx
                } else {
                    let span_c = self.builder.alloc_const(CVal::new(calc_w, true, (*count - 1) as i128), false, loc);
                    self.builder.alloc_op(NetOp::Sub, vec![ext_idx, span_c], calc_w, true, if4, loc)
                };
                let mut acc = old_v;
                for k in 0..*count {
                    let sv_off = if bounds.0 >= bounds.1 { k } else { *count - 1 - k };
                    let lane_sv = if sv_off == 0 {
                        lo_sv
                    } else {
                        let kc = self.builder.alloc_const(CVal::new(calc_w, true, sv_off as i128), false, loc);
                        self.builder.alloc_op(NetOp::Add, vec![lo_sv, kc], calc_w, true, if4, loc)
                    };
                    let (in_b_k, bit_lo_k) =
                        proc_packed_offset(&mut self.builder, lane_sv, true, *bounds, *elem_w, 1, true, total_w, loc);
                    let rhs_k = self.builder.alloc_op(
                        NetOp::Slice { hi: (k + 1) * (*elem_w) - 1, lo: k * (*elem_w) },
                        vec![rhs_sized],
                        *elem_w,
                        false,
                        rf,
                        loc,
                    );
                    let write_en_k = self.builder.alloc_and1(reach, in_b_k, loc);
                    acc = rmw_dynamic_packed_slice(&mut self.builder, acc, rhs_k, bit_lo_k, *elem_w, write_en_k, loc);
                }
                ObjVal::Packed(acc)
            }
            (other, _) => other,
        }
    }
}
