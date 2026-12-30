//! Bit-select, constant part-select, indexed part-select (`+:`/`-:`), and
//! packed vector declaration-bounds resolution for [`ExprBinder`].

use sv_ir::cval::{range_len_u32, CVal, MAX_BIT_WIDTH};
use sv_ir::Loc;
use sv_syntax::NodeId;

use super::ir::{cval_pos_u32, map_bit_offset, slice_cval_bounds, ExprId, ExprKind};
use super::ExprBinder;
use crate::elab_ir::RtlType;

impl<'a> ExprBinder<'a> {
    pub(super) fn base_packed_bounds(&self, base_id: ExprId) -> (i128, i128) {
        let be = self.arena.get(base_id);
        match &be.ty {
            RtlType::PackedArray { left, right, .. } => (*left, *right),
            _ => {
                // Unwrap nested unpacked `ArrayIndex` chains (`arr[i][j]`) when indexing into
                // a leaf `Integral` element so `logic [63:6] arr [0:3]` preserves `(63, 6)`.
                let mut root_id = base_id;
                if matches!(be.ty, RtlType::Integral { .. }) {
                    while let ExprKind::ArrayIndex { base, .. } = self.arena.get(root_id).kind {
                        root_id = base;
                    }
                }
                if let Some(b) = self.arena.packed_bounds(root_id) {
                    return b;
                }
                let re = self.arena.get(root_id);
                if let ExprKind::Symbol(sid) = re.kind {
                    if let Some(b) = self.design.symbol(sid).packed_bounds {
                        return b;
                    }
                }
                // A struct or union member is indexed against the range it is declared with.
                if let ExprKind::Member { base, field, .. } = &re.kind {
                    if let Some(b) = self.arena.get(*base).ty.packed_field(field).and_then(|f| f.bounds) {
                        return b;
                    }
                }
                if let ExprKind::Local(lid) = re.kind {
                    for lb in self.locals.values() {
                        if lb.id == lid {
                            if let Some(b) = lb.packed_bounds {
                                return b;
                            }
                        }
                    }
                }
                let w = be.ty.bit_width().unwrap_or(1);
                ((w.saturating_sub(1)) as i128, 0)
            }
        }
    }

    pub(super) fn bind_select(
        &mut self,
        tree_idx: usize,
        node: NodeId,
        kids: &[NodeId],
        ctx: Option<(u32, bool, bool)>,
        loc: Loc,
    ) -> Option<ExprId> {
        let base_node = *kids.first()?;
        let base = self.bind_self(tree_idx, base_node)?;
        let base_ty = self.arena.get(base).ty.clone();
        let own: Vec<&str> = self.tree(tree_idx).own_token_texts(node).collect();

        // Unpacked array element index (`mem[idx]`).
        if let RtlType::UnpackedArray { elem, dims } = &base_ty {
            if own.iter().any(|tok| matches!(*tok, ":" | "+:" | "-:")) {
                self.unsup(loc, "unpacked array slice is not yet supported in RTL netlist lowering");
                return None;
            }
            let idx_node = *kids.get(1)?;
            let index = self.bind_self(tree_idx, idx_node)?;
            let dim = *dims.first().unwrap_or(&(0, 0));
            let res_ty = if dims.len() > 1 {
                RtlType::UnpackedArray { elem: elem.clone(), dims: dims[1..].to_vec() }
            } else {
                (**elem).clone()
            };
            let id = self.arena.alloc(ExprKind::ArrayIndex { base, index, dim }, res_ty, None, loc);
            return Some(self.apply_ctx(id, ctx, ctx.is_some(), loc));
        }

        let Some((bw, _, four)) = base_ty.integral_shape() else {
            self.err(loc, "cannot bit-select or part-select non-packed value");
            return None;
        };
        let bounds = self.base_packed_bounds(base);
        let (elem_ty, elem_w) = match &base_ty {
            RtlType::PackedArray { elem, .. } => ((**elem).clone(), elem.bit_width().unwrap_or(1)),
            _ => (RtlType::Integral { width: 1, signed: false, four_state: four }, 1),
        };

        // Single bit-select or packed-array element select (`base[i]`).
        if !own.iter().any(|tok| matches!(*tok, ":" | "+:" | "-:")) {
            let idx_node = *kids.get(1)?;
            let index = self.bind_self(tree_idx, idx_node)?;
            let cval = match (&self.arena.get(base).cval, &self.arena.get(index).cval) {
                (Some(bc), Some(ic)) => {
                    if !ic.known() {
                        Some(if four {
                            CVal::all_x(elem_w, elem_ty.is_signed())
                        } else {
                            CVal::new(elem_w, elem_ty.is_signed(), 0)
                        })
                    } else {
                        match ic.to_i128().and_then(|idx| map_bit_offset(idx, bounds, elem_w, bw)) {
                            Some(bit_lo) => Some(bc.slice(bit_lo, elem_w, elem_ty.is_signed())),
                            None => Some(if four {
                                CVal::all_x(elem_w, elem_ty.is_signed())
                            } else {
                                CVal::new(elem_w, elem_ty.is_signed(), 0)
                            }),
                        }
                    }
                }
                _ => None,
            };
            let id =
                self.arena.alloc(ExprKind::BitSelect { base, index, bounds, elem_width: elem_w }, elem_ty, cval, loc);
            return Some(self.apply_ctx(id, ctx, ctx.is_some(), loc));
        }

        // Constant part-select (`base[msb:lsb]`).
        if own.contains(&":") {
            let msb_expr = self.bind_self(tree_idx, *kids.get(1)?)?;
            let lsb_expr = self.bind_self(tree_idx, *kids.get(2)?)?;
            let (Some(mc), Some(lc)) = (&self.arena.get(msb_expr).cval, &self.arena.get(lsb_expr).cval) else {
                self.err(loc, "part-select bounds '[msb:lsb]' must be constant expressions (use '+:' or '-:' for variable part-selects)");
                return None;
            };
            if !mc.known() || !lc.known() {
                self.err(loc, "part-select bounds '[msb:lsb]' cannot contain x or z bits");
                return None;
            }
            let (Some(msb), Some(lsb)) = (mc.to_i128(), lc.to_i128()) else {
                self.err(loc, "part-select bounds '[msb:lsb]' exceed supported integer range");
                return None;
            };
            // The bounds run the way the declaration does (IEEE 1800 11.5.1): `a[0:3]` of
            // `logic [3:0] a` is an error, not `a[3:0]` written backwards.
            if (bounds.0 > bounds.1 && msb < lsb) || (bounds.0 < bounds.1 && msb > lsb) {
                self.err(
                    loc,
                    format!("part-select [{msb}:{lsb}] is reversed: the range is declared [{}:{}]", bounds.0, bounds.1),
                );
                return None;
            }
            let Some(count) = range_len_u32(msb, lsb, MAX_BIT_WIDTH) else {
                self.err(loc, "part-select width exceeds maximum bit width");
                return None;
            };
            let Some(out_w) = count.checked_mul(elem_w).filter(|w| (1..=MAX_BIT_WIDTH).contains(w)) else {
                self.err(loc, "part-select bit width exceeds maximum limit");
                return None;
            };
            let cval =
                self.arena.get(base).cval.as_ref().map(|bc| slice_cval_bounds(bc, msb, lsb, bounds, elem_w, bw, four));
            let id = self.arena.alloc(
                ExprKind::PartSelect { base, msb, lsb, bounds, elem_width: elem_w },
                RtlType::Integral { width: out_w, signed: false, four_state: four },
                cval,
                loc,
            );
            return Some(self.apply_ctx(id, ctx, ctx.is_some(), loc));
        }

        // Indexed part-select (`base[idx +: width]` or `base[idx -: width]`).
        let ascending = own.contains(&"+:");
        let base_idx = self.bind_self(tree_idx, *kids.get(1)?)?;
        let w_expr = self.bind_self(tree_idx, *kids.get(2)?)?;
        let Some(wc) = self.arena.get(w_expr).cval.clone() else {
            self.err(loc, "indexed part-select width must be a constant expression");
            return None;
        };
        let Some(count) = cval_pos_u32(&wc, MAX_BIT_WIDTH) else {
            self.err(loc, "indexed part-select width must be a positive constant within maximum bit width");
            return None;
        };
        let Some(out_w) = count.checked_mul(elem_w).filter(|w| (1..=MAX_BIT_WIDTH).contains(w)) else {
            self.err(loc, "indexed part-select bit width exceeds maximum limit");
            return None;
        };
        let cval = match (&self.arena.get(base).cval, &self.arena.get(base_idx).cval) {
            (Some(bc), Some(ic)) if ic.known() => {
                if let Some(start) = ic.to_i128() {
                    let span = (count as i128) - 1;
                    let end_opt = if ascending { start.checked_add(span) } else { start.checked_sub(span) };
                    end_opt.map(|end| {
                        let (msb, lsb) = if bounds.0 >= bounds.1 {
                            (start.max(end), start.min(end))
                        } else {
                            (start.min(end), start.max(end))
                        };
                        slice_cval_bounds(bc, msb, lsb, bounds, elem_w, bw, four)
                    })
                } else {
                    Some(if four { CVal::all_x(out_w, false) } else { CVal::new(out_w, false, 0) })
                }
            }
            (Some(_), Some(_)) => Some(if four { CVal::all_x(out_w, false) } else { CVal::new(out_w, false, 0) }),
            _ => None,
        };
        let id = self.arena.alloc(
            ExprKind::IndexedPartSelect { base, base_idx, width: count, ascending, bounds, elem_width: elem_w },
            RtlType::Integral { width: out_w, signed: false, four_state: four },
            cval,
            loc,
        );
        Some(self.apply_ctx(id, ctx, ctx.is_some(), loc))
    }
}
