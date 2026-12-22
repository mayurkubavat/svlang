//! Tri-state expression evaluation (`en ? d : 'z`), per-bit enable masks, and
//! tri-state driver attachment onto resolved bus slots.

use sv_semantic::{CVal, ExprArena, ExprId, ExprKind, Loc, RtlType};

use crate::drivers::{DriverKind, TriEnable};
use crate::expr_lower::{ObjSlot, ObjVal};
use crate::ir::{NetOp, ValueId};

use super::DesignLowerer;

#[derive(Clone, Debug)]
pub(super) enum TriObjVal {
    Packed { en: TriEnable, data: ValueId },
    Struct(Vec<(String, TriObjVal)>),
    Elems { left: i128, right: i128, elems: Vec<TriObjVal> },
}

impl<'a> DesignLowerer<'a> {
    pub(super) fn eval_tristate_rhs(&mut self, arena: &ExprArena, eid: ExprId) -> Option<TriObjVal> {
        if !expr_may_contain_z(arena, eid) {
            let val = self.eval_comb_expr(arena, eid)?;
            return Some(lift_always_tri_val(val));
        }
        let expr = arena.get(eid);
        let loc = expr.loc;
        if let Some(cv) = &expr.cval {
            if expr.ty.is_packed() {
                return Some(self.const_to_tri_val(cv, expr.ty.is_four_state(), loc));
            }
        }
        match &expr.kind {
            ExprKind::Const(cv) => Some(self.const_to_tri_val(cv, expr.ty.is_four_state(), loc)),
            ExprKind::UnbasedUnsized(bs) => {
                let (w, s, four) = expr.ty.integral_shape().unwrap_or((1, false, true));
                let cv = match bs {
                    sv_semantic::BitState::Zero => CVal::new(w, s, 0),
                    sv_semantic::BitState::One => CVal::new(w, s, -1),
                    sv_semantic::BitState::X => CVal::all_x(w, s),
                    sv_semantic::BitState::Z => CVal::all_z(w, s),
                };
                Some(self.const_to_tri_val(&cv, four, loc))
            }
            ExprKind::Cond { cond, then_val, else_val } => {
                let raw_c = self.eval_comb_expr(arena, *cond)?.as_packed()?;
                let cv = self.builder.alloc_bool(raw_c, loc);
                let tv = self.eval_tristate_rhs(arena, *then_val)?;
                let ev = self.eval_tristate_rhs(arena, *else_val)?;
                self.mux_tri_obj_val(cv, tv, ev, &expr.ty, loc)
            }
            ExprKind::Concat(parts) => {
                let (w, s, four) = expr.ty.integral_shape()?;
                let mut items = Vec::with_capacity(parts.len());
                for &p in parts {
                    if matches!(arena.get(p).kind, ExprKind::Replicate { count: 0, .. }) {
                        continue;
                    }
                    let pw = arena.get(p).ty.bit_width()?;
                    let TriObjVal::Packed { en, data } = self.eval_tristate_rhs(arena, p)? else { return None };
                    let du = self.builder.resize_val(data, pw, false, false, loc);
                    items.push((pw, en, du));
                }
                if items.is_empty() {
                    self.builder.unsup(loc, "zero-width concatenation is not supported");
                    return None;
                }
                let datas: Vec<ValueId> = items.iter().map(|&(_, _, d)| d).collect();
                let data_cat = self.builder.alloc_op(NetOp::Concat, datas, w, s, four, loc);
                let en = if items.iter().all(|&(_, e, _)| e == TriEnable::Never) {
                    TriEnable::Never
                } else if items.iter().all(|&(_, e, _)| e == TriEnable::Always) {
                    TriEnable::Always
                } else if let TriEnable::Bit(b0) = items[0].1 {
                    if items.iter().all(|&(_, e, _)| e == TriEnable::Bit(b0)) {
                        TriEnable::Bit(b0)
                    } else {
                        let masks: Vec<ValueId> =
                            items.iter().map(|&(pw, e, _)| self.tri_enable_to_mask(e, pw, loc)).collect();
                        let mcat = self.builder.alloc_op(NetOp::Concat, masks, w, false, false, loc);
                        if w == 1 {
                            TriEnable::Bit(mcat)
                        } else {
                            TriEnable::Mask(mcat)
                        }
                    }
                } else {
                    let masks: Vec<ValueId> =
                        items.iter().map(|&(pw, e, _)| self.tri_enable_to_mask(e, pw, loc)).collect();
                    let mcat = self.builder.alloc_op(NetOp::Concat, masks, w, false, false, loc);
                    if w == 1 {
                        TriEnable::Bit(mcat)
                    } else {
                        TriEnable::Mask(mcat)
                    }
                };
                Some(TriObjVal::Packed { en, data: data_cat })
            }
            ExprKind::Replicate { count, expr: inner } => {
                let (w, s, four) = expr.ty.integral_shape()?;
                if *count == 0 {
                    let z = self.builder.alloc_const(CVal::new(1, false, 0), false, loc);
                    return Some(TriObjVal::Packed { en: TriEnable::Always, data: z });
                }
                let iw = arena.get(*inner).ty.bit_width()?;
                let TriObjVal::Packed { en: ien, data: idata } = self.eval_tristate_rhs(arena, *inner)? else {
                    return None;
                };
                let idu = self.builder.resize_val(idata, iw, false, false, loc);
                let data = self.builder.alloc_op(NetOp::Concat, vec![idu; *count as usize], w, s, four, loc);
                let en = match ien {
                    TriEnable::Always => TriEnable::Always,
                    TriEnable::Never => TriEnable::Never,
                    TriEnable::Bit(b) => TriEnable::Bit(b),
                    TriEnable::Mask(m) => {
                        let mu = self.builder.resize_val(m, iw, false, false, loc);
                        let mcat =
                            self.builder.alloc_op(NetOp::Concat, vec![mu; *count as usize], w, false, false, loc);
                        if w == 1 {
                            TriEnable::Bit(mcat)
                        } else {
                            TriEnable::Mask(mcat)
                        }
                    }
                };
                Some(TriObjVal::Packed { en, data })
            }
            ExprKind::Resize { arg, width, signed: ext_signed } => {
                let aw = arena.get(*arg).ty.bit_width()?;
                let TriObjVal::Packed { en: aen, data: adata } = self.eval_tristate_rhs(arena, *arg)? else {
                    return None;
                };
                let out_s = expr.ty.is_signed();
                let data = self.builder.resize_val(adata, *width, *ext_signed, out_s, loc);
                let en = if *width <= aw {
                    self.slice_tri_rhs_en(aen, 0, *width, loc)
                } else {
                    let pad_w = *width - aw;
                    match aen {
                        TriEnable::Always => TriEnable::Always,
                        TriEnable::Never if *ext_signed => TriEnable::Never,
                        TriEnable::Bit(b) if *ext_signed => TriEnable::Bit(b),
                        _ => {
                            let lo_m = self.tri_enable_to_mask(aen, aw, loc);
                            let hi_m = if *ext_signed {
                                let msb = self.builder.alloc_op(
                                    NetOp::Slice { hi: aw - 1, lo: aw - 1 },
                                    vec![lo_m],
                                    1,
                                    false,
                                    false,
                                    loc,
                                );
                                if pad_w == 1 {
                                    msb
                                } else {
                                    self.builder.alloc_op(
                                        NetOp::Concat,
                                        vec![msb; pad_w as usize],
                                        pad_w,
                                        false,
                                        false,
                                        loc,
                                    )
                                }
                            } else {
                                self.builder.alloc_const(CVal::new(pad_w, false, -1), false, loc)
                            };
                            let cat = self.builder.alloc_op(NetOp::Concat, vec![hi_m, lo_m], *width, false, false, loc);
                            TriEnable::Mask(cat)
                        }
                    }
                };
                Some(TriObjVal::Packed { en, data })
            }
            ExprKind::CastSign { arg, signed: target_s } => {
                let TriObjVal::Packed { en, data: av } = self.eval_tristate_rhs(arena, *arg)? else { return None };
                let (w, cur_s, four) = self.builder.node_shape(av);
                let data = if cur_s == *target_s {
                    av
                } else {
                    self.builder.alloc_op(NetOp::Slice { hi: w - 1, lo: 0 }, vec![av], w, *target_s, four, loc)
                };
                Some(TriObjVal::Packed { en, data })
            }
            ExprKind::CastFourState { arg, four_state } => {
                if !*four_state {
                    let val = self.eval_comb_expr(arena, eid)?;
                    return Some(lift_always_tri_val(val));
                }
                let TriObjVal::Packed { en, data: av } = self.eval_tristate_rhs(arena, *arg)? else { return None };
                let (w, s, cur_four) = self.builder.node_shape(av);
                let data = if cur_four == *four_state {
                    av
                } else {
                    self.builder.alloc_op(
                        NetOp::CastFourState { four_state: *four_state },
                        vec![av],
                        w,
                        s,
                        *four_state,
                        loc,
                    )
                };
                Some(TriObjVal::Packed { en, data })
            }
            ExprKind::Member { base, field, packed_slice } => {
                let bv = self.eval_tristate_rhs(arena, *base)?;
                if let Some((lo, slice_w)) = *packed_slice {
                    let TriObjVal::Packed { en, data } = bv else { return None };
                    let (_, s, four) = expr.ty.integral_shape()?;
                    let sd = self.builder.alloc_op(
                        NetOp::Slice { hi: lo + slice_w - 1, lo },
                        vec![data],
                        slice_w,
                        s,
                        four,
                        loc,
                    );
                    let sen = self.slice_tri_rhs_en(en, lo, slice_w, loc);
                    return Some(TriObjVal::Packed { en: sen, data: sd });
                }
                match bv {
                    TriObjVal::Struct(fields) => fields.into_iter().find(|(n, _)| n == field).map(|(_, v)| v),
                    _ => None,
                }
            }
            ExprKind::BitSelect { base, index, bounds, elem_width } => {
                if let Some(icv) = arena.get(*index).cval.clone() {
                    if icv.known() {
                        let TriObjVal::Packed { en, data } = self.eval_tristate_rhs(arena, *base)? else { return None };
                        let (total_w, _, _) = self.builder.node_shape(data);
                        let (out_w, out_s, out_four) = expr.ty.integral_shape()?;
                        if let Some(bit_lo) = sv_semantic::expr::map_bit_offset(icv.i(), *bounds, *elem_width, total_w)
                        {
                            let sd = self.builder.alloc_op(
                                NetOp::Slice { hi: bit_lo + *elem_width - 1, lo: bit_lo },
                                vec![data],
                                out_w,
                                out_s,
                                out_four,
                                loc,
                            );
                            let sen = self.slice_tri_rhs_en(en, bit_lo, out_w, loc);
                            return Some(TriObjVal::Packed { en: sen, data: sd });
                        }
                    }
                }
                let val = self.eval_comb_expr(arena, eid)?;
                Some(lift_always_tri_val(val))
            }
            ExprKind::PartSelect { base, msb, lsb, bounds, elem_width } => {
                let TriObjVal::Packed { en, data } = self.eval_tristate_rhs(arena, *base)? else { return None };
                let (total_w, _, _) = self.builder.node_shape(data);
                let (out_w, out_s, out_four) = expr.ty.integral_shape()?;
                let count = ((*msb - *lsb).unsigned_abs() as usize) + 1;
                let step = if bounds.0 >= bounds.1 { 1i128 } else { -1i128 };
                let low_idx = if bounds.0 >= bounds.1 { (*msb).min(*lsb) } else { (*msb).max(*lsb) };
                let first_off = sv_semantic::expr::map_bit_offset(low_idx, *bounds, *elem_width, total_w);
                let last_idx = low_idx + ((count.saturating_sub(1)) as i128) * step;
                let last_off = sv_semantic::expr::map_bit_offset(last_idx, *bounds, *elem_width, total_w);
                if let (Some(lo_bit), Some(hi_elem_bit)) = (first_off, last_off) {
                    if lo_bit <= hi_elem_bit && (hi_elem_bit + *elem_width - lo_bit) == out_w {
                        let sd = self.builder.alloc_op(
                            NetOp::Slice { hi: lo_bit + out_w - 1, lo: lo_bit },
                            vec![data],
                            out_w,
                            out_s,
                            out_four,
                            loc,
                        );
                        let sen = self.slice_tri_rhs_en(en, lo_bit, out_w, loc);
                        return Some(TriObjVal::Packed { en: sen, data: sd });
                    }
                }
                let val = self.eval_comb_expr(arena, eid)?;
                Some(lift_always_tri_val(val))
            }
            ExprKind::AssignPattern(entries) => match &expr.ty {
                RtlType::UnpackedStruct { fields, .. } => {
                    let mut out = Vec::with_capacity(fields.len());
                    for (idx, (fname, _)) in fields.iter().enumerate() {
                        let e_id = entries
                            .iter()
                            .find(|(k, _)| k.as_deref() == Some(fname.as_str()))
                            .or_else(|| entries.get(idx))
                            .map(|(_, e)| *e)?;
                        out.push((fname.clone(), self.eval_tristate_rhs(arena, e_id)?));
                    }
                    Some(TriObjVal::Struct(out))
                }
                RtlType::UnpackedArray { dims, .. } if !dims.is_empty() => {
                    let (left, right) = dims[0];
                    let mut elems = Vec::with_capacity(entries.len());
                    for (_, e_id) in entries {
                        elems.push(self.eval_tristate_rhs(arena, *e_id)?);
                    }
                    if left > right {
                        elems.reverse();
                    }
                    Some(TriObjVal::Elems { left, right, elems })
                }
                _ => {
                    let val = self.eval_comb_expr(arena, eid)?;
                    Some(lift_always_tri_val(val))
                }
            },
            // Per IEEE 1800 §11.4, arithmetic, bitwise, relational, and reduction operators convert
            // any 'z' input bits to 'x' and never produce high-impedance 'z' outputs.
            _ => {
                let val = self.eval_comb_expr(arena, eid)?;
                Some(lift_always_tri_val(val))
            }
        }
    }

    fn const_to_tri_val(&mut self, cv: &CVal, four_state: bool, loc: Loc) -> TriObjVal {
        let w = cv.w.max(1);
        let cu = cv.cast(w, false);
        let z_mask = cu.u.and(&cu.v);
        if z_mask.is_zero() {
            let data = self.builder.alloc_const(cv.clone(), four_state, loc);
            return TriObjVal::Packed { en: TriEnable::Always, data };
        }
        let non_z = z_mask.not().trunc(w, false);
        if non_z.is_zero() {
            let data = self.builder.alloc_const(CVal::new(w, cv.s, 0), false, loc);
            return TriObjVal::Packed { en: TriEnable::Never, data };
        }
        let en_cv = CVal::new(w, false, non_z.clone());
        let en_val = self.builder.alloc_const(en_cv, false, loc);
        let data_u = CVal { w, s: false, v: cu.v.and(&non_z), u: cu.u.and(&non_z) };
        let data_cv = data_u.cast(w, cv.s);
        let has_x = !data_cv.u.is_zero();
        let data = self.builder.alloc_const(data_cv, four_state && has_x, loc);
        let en = if w == 1 { TriEnable::Bit(en_val) } else { TriEnable::Mask(en_val) };
        TriObjVal::Packed { en, data }
    }

    fn tri_enable_to_mask(&mut self, en: TriEnable, width: u32, loc: Loc) -> ValueId {
        match en {
            TriEnable::Always => self.builder.alloc_const(CVal::new(width, false, -1), false, loc),
            TriEnable::Never => self.builder.alloc_const(CVal::new(width, false, 0), false, loc),
            TriEnable::Bit(b) => {
                let b1 = self.builder.alloc_bool(b, loc);
                if width == 1 {
                    b1
                } else {
                    let (_, _, f4) = self.builder.node_shape(b1);
                    self.builder.alloc_op(NetOp::Concat, vec![b1; width as usize], width, false, f4, loc)
                }
            }
            TriEnable::Mask(m) => self.builder.resize_val(m, width, false, false, loc),
        }
    }

    fn slice_tri_rhs_en(&mut self, en: TriEnable, lo: u32, width: u32, loc: Loc) -> TriEnable {
        match en {
            TriEnable::Always => TriEnable::Always,
            TriEnable::Never => TriEnable::Never,
            TriEnable::Bit(b) => TriEnable::Bit(b),
            TriEnable::Mask(m) => {
                let (mw, _, f4) = self.builder.node_shape(m);
                let s = if lo == 0 && width == mw {
                    m
                } else {
                    self.builder.alloc_op(NetOp::Slice { hi: lo + width - 1, lo }, vec![m], width, false, f4, loc)
                };
                if width == 1 {
                    TriEnable::Bit(s)
                } else {
                    TriEnable::Mask(s)
                }
            }
        }
    }

    fn mux_tri_obj_val(
        &mut self,
        cond_1b: ValueId,
        tv: TriObjVal,
        ev: TriObjVal,
        ty: &RtlType,
        loc: Loc,
    ) -> Option<TriObjVal> {
        match (tv, ev) {
            (TriObjVal::Packed { en: t_en, data: t_d }, TriObjVal::Packed { en: e_en, data: e_d }) => {
                let (w, s, four) = ty.integral_shape()?;
                let td = self.builder.resize_val(t_d, w, false, s, loc);
                let ed = self.builder.resize_val(e_d, w, false, s, loc);
                let (_, _, cf) = self.builder.node_shape(cond_1b);
                let data = match (t_en, e_en) {
                    (TriEnable::Never, _) => ed,
                    (_, TriEnable::Never) => td,
                    _ => {
                        let f4 = four || cf || self.builder.node_shape(td).2 || self.builder.node_shape(ed).2;
                        self.builder.alloc_op(NetOp::Mux, vec![cond_1b, td, ed], w, s, f4, loc)
                    }
                };
                let en = match (t_en, e_en) {
                    (TriEnable::Never, TriEnable::Never) => TriEnable::Never,
                    (TriEnable::Always, TriEnable::Always) => TriEnable::Always,
                    (TriEnable::Always, TriEnable::Never) => TriEnable::Bit(cond_1b),
                    (TriEnable::Never, TriEnable::Always) => TriEnable::Bit(self.builder.alloc_not1(cond_1b, loc)),
                    (TriEnable::Bit(tb), TriEnable::Never) => TriEnable::Bit(self.builder.alloc_and1(cond_1b, tb, loc)),
                    (TriEnable::Never, TriEnable::Bit(eb)) => {
                        let nc = self.builder.alloc_not1(cond_1b, loc);
                        TriEnable::Bit(self.builder.alloc_and1(nc, eb, loc))
                    }
                    (TriEnable::Always, TriEnable::Bit(eb)) => TriEnable::Bit(self.builder.alloc_or1(cond_1b, eb, loc)),
                    (TriEnable::Bit(tb), TriEnable::Always) => {
                        let nc = self.builder.alloc_not1(cond_1b, loc);
                        TriEnable::Bit(self.builder.alloc_or1(nc, tb, loc))
                    }
                    (TriEnable::Bit(tb), TriEnable::Bit(eb)) => {
                        if tb == eb {
                            TriEnable::Bit(tb)
                        } else {
                            let f4 = cf || self.builder.node_shape(tb).2 || self.builder.node_shape(eb).2;
                            let m = self.builder.alloc_op(NetOp::Mux, vec![cond_1b, tb, eb], 1, false, f4, loc);
                            TriEnable::Bit(m)
                        }
                    }
                    _ => {
                        let tm = self.tri_enable_to_mask(t_en, w, loc);
                        let em = self.tri_enable_to_mask(e_en, w, loc);
                        let f4 = cf || self.builder.node_shape(tm).2 || self.builder.node_shape(em).2;
                        let m = self.builder.alloc_op(NetOp::Mux, vec![cond_1b, tm, em], w, false, f4, loc);
                        if w == 1 {
                            TriEnable::Bit(m)
                        } else {
                            TriEnable::Mask(m)
                        }
                    }
                };
                Some(TriObjVal::Packed { en, data })
            }
            (TriObjVal::Struct(tf), TriObjVal::Struct(ef)) => {
                let ty_fields = match ty {
                    RtlType::UnpackedStruct { fields, .. } => fields.as_slice(),
                    _ => &[],
                };
                let mut out = Vec::with_capacity(tf.len());
                for ((fname, tsub), (_, esub)) in tf.into_iter().zip(ef) {
                    let fty = ty_fields.iter().find(|(n, _)| n == &fname).map(|(_, t)| t)?;
                    out.push((fname, self.mux_tri_obj_val(cond_1b, tsub, esub, fty, loc)?));
                }
                Some(TriObjVal::Struct(out))
            }
            (
                TriObjVal::Elems { left: tl, right: tr, elems: mut te },
                TriObjVal::Elems { left: el, right: er, elems: mut ee },
            ) => {
                let (dst_l, dst_r, elem_ty) = match ty {
                    RtlType::UnpackedArray { elem, dims } if dims.len() > 1 => {
                        (dims[0].0, dims[0].1, RtlType::UnpackedArray { elem: elem.clone(), dims: dims[1..].to_vec() })
                    }
                    RtlType::UnpackedArray { elem, dims } if !dims.is_empty() => {
                        (dims[0].0, dims[0].1, (**elem).clone())
                    }
                    _ => return None,
                };
                let dst_desc = dst_l > dst_r;
                if (tl > tr) != dst_desc {
                    te.reverse();
                }
                if (el > er) != dst_desc {
                    ee.reverse();
                }
                let mut out = Vec::with_capacity(te.len());
                for (tsub, esub) in te.into_iter().zip(ee) {
                    out.push(self.mux_tri_obj_val(cond_1b, tsub, esub, &elem_ty, loc)?);
                }
                Some(TriObjVal::Elems { left: dst_l, right: dst_r, elems: out })
            }
            _ => None,
        }
    }

    pub(super) fn drive_bound_lhs_tristate(
        &mut self,
        arena: &ExprArena,
        lhs_eid: ExprId,
        rhs_val: TriObjVal,
        kind: DriverKind,
        loc: Loc,
    ) {
        let lhs_expr = arena.get(lhs_eid);
        match &lhs_expr.kind {
            ExprKind::Symbol(sid) => {
                if let Some(slot) = self.sym_slots.get(sid).cloned() {
                    self.drive_obj_slot_tristate(&slot, rhs_val, kind, loc);
                }
            }
            ExprKind::Concat(parts) => {
                let TriObjVal::Packed { en, data: rv } = rhs_val else {
                    self.builder.err(loc, "concatenation LHS requires packed RHS value");
                    return;
                };
                let (total_w, _, four) = self.builder.node_shape(rv);
                let mut hi_cursor = total_w;
                for &part_eid in parts {
                    let pw = arena.get(part_eid).ty.bit_width().unwrap_or(1);
                    if hi_cursor < pw {
                        break;
                    }
                    let lo = hi_cursor - pw;
                    let slice =
                        self.builder.alloc_op(NetOp::Slice { hi: hi_cursor - 1, lo }, vec![rv], pw, false, four, loc);
                    let part_en = self.slice_tri_rhs_en(en, lo, pw, loc);
                    self.drive_bound_lhs_tristate(
                        arena,
                        part_eid,
                        TriObjVal::Packed { en: part_en, data: slice },
                        kind,
                        loc,
                    );
                    hi_cursor = lo;
                }
            }
            _ => {
                if let Some((slot, bit_lo, bit_w)) = self.resolve_const_lhs_slice(arena, lhs_eid, loc) {
                    if let ObjSlot::Packed(sidx) = slot {
                        if let TriObjVal::Packed { en, data: rv } = rhs_val {
                            let resized = self.builder.resize_val(rv, bit_w, false, false, loc);
                            let resized_en = match en {
                                TriEnable::Mask(m) => {
                                    let rm = self.builder.resize_val(m, bit_w, false, false, loc);
                                    if bit_w == 1 {
                                        TriEnable::Bit(rm)
                                    } else {
                                        TriEnable::Mask(rm)
                                    }
                                }
                                other => other,
                            };
                            self.slots[sidx].add_tristate_driver(
                                bit_lo,
                                bit_lo + bit_w - 1,
                                resized,
                                resized_en,
                                kind,
                                loc,
                            );
                        }
                    } else if bit_lo == 0 {
                        self.drive_obj_slot_tristate(&slot, rhs_val, kind, loc);
                    }
                } else {
                    self.builder.err(loc, "continuous assignment LHS must have constant bit/element bounds");
                }
            }
        }
    }

    pub(super) fn drive_obj_slot_tristate(&mut self, slot: &ObjSlot, val: TriObjVal, kind: DriverKind, loc: Loc) {
        match (slot, val) {
            (ObjSlot::Packed(sidx), TriObjVal::Packed { en, data }) => {
                let w = self.slots[*sidx].width;
                let resized = self.builder.resize_val(data, w, false, self.slots[*sidx].signed, loc);
                let resized_en = match en {
                    TriEnable::Mask(m) => {
                        let rm = self.builder.resize_val(m, w, false, false, loc);
                        if w == 1 {
                            TriEnable::Bit(rm)
                        } else {
                            TriEnable::Mask(rm)
                        }
                    }
                    other => other,
                };
                self.slots[*sidx].add_tristate_driver(0, w - 1, resized, resized_en, kind, loc);
            }
            (ObjSlot::Struct(sfields), TriObjVal::Struct(vfields)) => {
                for (fname, fslot) in sfields {
                    if let Some((_, fv)) = vfields.iter().find(|(n, _)| n == fname) {
                        self.drive_obj_slot_tristate(fslot, fv.clone(), kind, loc);
                    }
                }
            }
            (
                ObjSlot::Elems { left: sl, right: sr, elems: selems },
                TriObjVal::Elems { left: vl, right: vr, elems: mut velems },
            ) => {
                if (*sl > *sr) != (vl > vr) {
                    velems.reverse();
                }
                for (es, ev) in selems.iter().zip(velems) {
                    self.drive_obj_slot_tristate(es, ev, kind, loc);
                }
            }
            _ => {
                self.builder.err(loc, "incompatible aggregate port/continuous connection");
            }
        }
    }
}

pub(super) fn lift_always_tri_val(val: ObjVal) -> TriObjVal {
    match val {
        ObjVal::Packed(data) => TriObjVal::Packed { en: TriEnable::Always, data },
        ObjVal::Struct(fields) => {
            TriObjVal::Struct(fields.into_iter().map(|(n, v)| (n, lift_always_tri_val(v))).collect())
        }
        ObjVal::Elems { left, right, elems } => {
            TriObjVal::Elems { left, right, elems: elems.into_iter().map(lift_always_tri_val).collect() }
        }
        ObjVal::Memory(_) => unreachable!("memory cannot appear as packed/aggregate value RHS"),
    }
}

pub(super) fn cval_has_z(cv: &CVal) -> bool {
    let cu = cv.cast(cv.w.max(1), false);
    !cu.u.and(&cu.v).is_zero()
}

pub(super) fn expr_may_contain_z(arena: &ExprArena, root: ExprId) -> bool {
    let mut stack = vec![root];
    while let Some(id) = stack.pop() {
        let e = arena.get(id);
        if e.cval.as_ref().is_some_and(cval_has_z) {
            return true;
        }
        match &e.kind {
            ExprKind::Const(cv) if cval_has_z(cv) => return true,
            ExprKind::UnbasedUnsized(sv_semantic::BitState::Z) => return true,
            ExprKind::Cond { then_val, else_val, .. } => {
                stack.push(*then_val);
                stack.push(*else_val);
            }
            ExprKind::Concat(parts) => stack.extend(parts.iter().copied()),
            ExprKind::Replicate { expr: inner, .. }
            | ExprKind::Resize { arg: inner, .. }
            | ExprKind::CastSign { arg: inner, .. } => stack.push(*inner),
            ExprKind::CastFourState { arg: inner, four_state: true } => stack.push(*inner),
            ExprKind::Member { base, .. } | ExprKind::BitSelect { base, .. } | ExprKind::PartSelect { base, .. } => {
                stack.push(*base)
            }
            ExprKind::AssignPattern(entries) => stack.extend(entries.iter().map(|(_, ie)| *ie)),
            _ => {}
        }
    }
    false
}
