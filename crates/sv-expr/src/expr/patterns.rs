//! Assignment patterns (`'{...}`), `tagged` union constructors, and `matches`
//! pattern-matching expressions for [`ExprBinder`].
//!
//! # Responsibilities
//!
//! - Positional, named-field, type-keyed, default, and replicated assignment
//!   patterns over packed/unpacked structs and arrays (IEEE 1800-2023 §10.9).
//! - Tagged union construction (`tagged Member expr`) and `matches` / `&&&`
//!   pattern-variable binding with proper `self_shapes` cache invalidation.

use sv_syntax::{NodeId, SyntaxKind, Tree};

use crate::elab_ir::RtlType;
use sv_ir::cval::{range_len_u32, CVal, MAX_ARRAY_ELEMS};
use sv_ir::Loc;

use super::ir::{cval_nonneg_u32, fill_cval};
use super::{ExprBinder, ExprId, ExprKind, LocalBinding, LocalId};

impl<'a> ExprBinder<'a> {
    pub(super) fn bind_assign_pattern(
        &mut self,
        tree_idx: usize,
        node: NodeId,
        target_ty: Option<&RtlType>,
    ) -> Option<ExprId> {
        let loc = self.loc_of(tree_idx, node);
        let Some(target_ty) = target_ty else {
            self.err(loc, "untyped assignment pattern requires an explicit type prefix or assignment context");
            return None;
        };
        let raw_items = parse_assign_pattern_items(self.tree(tree_idx), node);
        let mut raw_entries: Vec<(Option<String>, Option<NodeId>, NodeId)> = Vec::new();
        for item in raw_items {
            match item {
                RawPatternItem::Entry { key_text, key_node, val } => {
                    raw_entries.push((key_text, key_node, val));
                }
                RawPatternItem::Replicate { count, items } => {
                    let count_expr = self.bind_self(tree_idx, count)?;
                    let Some(cnt_cv) = self.arena.get(count_expr).cval.clone() else {
                        self.err(loc, "assignment pattern replication count must be a constant expression");
                        return None;
                    };
                    let Some(rep) = cval_nonneg_u32(&cnt_cv, MAX_ARRAY_ELEMS) else {
                        self.err(
                            loc,
                            "assignment pattern replication count is negative, unknown, or exceeds maximum limit",
                        );
                        return None;
                    };
                    let Some(added) = (rep as usize)
                        .checked_mul(items.len())
                        .filter(|&n| raw_entries.len() + n <= MAX_ARRAY_ELEMS as usize)
                    else {
                        self.err(loc, "assignment pattern replication exceeds maximum element count");
                        return None;
                    };
                    raw_entries.reserve(added);
                    for _ in 0..rep {
                        for &it in &items {
                            raw_entries.push((None, None, it));
                        }
                    }
                }
            }
        }
        if raw_entries.is_empty() {
            self.err(loc, "empty assignment pattern '{}' is illegal");
            return None;
        }
        match target_ty {
            RtlType::PackedStruct { width, signed, fields, .. } => {
                self.validate_struct_pattern_keys(
                    &raw_entries,
                    fields.len(),
                    |n| {
                        fields.iter().any(|f| f.name == n)
                            || struct_type_key_matches_any(n, fields.iter().map(|f| &f.ty))
                    },
                    loc,
                )?;
                let mut bound_fields: Vec<ExprId> = Vec::with_capacity(fields.len());
                for (idx, pf) in fields.iter().enumerate() {
                    let val_node = find_struct_pattern_entry(&raw_entries, idx, &pf.name, &pf.ty);
                    let Some(vn) = val_node else {
                        self.err(loc, format!("missing member '{}' in struct assignment pattern", pf.name));
                        return None;
                    };
                    bound_fields.push(self.bind_assigned(tree_idx, vn, &pf.ty)?);
                }
                let all_const = bound_fields.iter().all(|&e| self.arena.get(e).cval.is_some());
                let cval = if all_const && !bound_fields.is_empty() {
                    let mut it = bound_fields.iter().filter_map(|&e| self.arena.get(e).cval.clone());
                    let first = it.next()?;
                    Some(it.fold(first, |acc, x| CVal::concat(&acc, &x)).cast(*width, *signed))
                } else {
                    None
                };
                Some(self.arena.alloc(ExprKind::Concat(bound_fields), target_ty.clone(), cval, loc))
            }
            RtlType::PackedUnion { width, signed, four_state, fields, .. } => {
                if raw_entries.len() == 1 && raw_entries[0].0.as_deref() == Some("default") {
                    let bit_ty = RtlType::Integral { width: 1, signed: false, four_state: *four_state };
                    let b = self.bind_assigned(tree_idx, raw_entries[0].2, &bit_ty)?;
                    let cval = self
                        .arena
                        .get(b)
                        .cval
                        .as_ref()
                        .map(|bc| fill_cval(bc.bit_state(0), *width, *signed, *four_state));
                    return Some(self.arena.alloc(
                        ExprKind::Replicate { count: *width, expr: b },
                        target_ty.clone(),
                        cval,
                        loc,
                    ));
                }
                if raw_entries.len() != 1 {
                    self.err(loc, "packed union assignment pattern requires a single member or 'default'");
                    return None;
                }
                let pf = match &raw_entries[0].0 {
                    Some(k) => fields.iter().find(|f| &f.name == k),
                    None if fields.len() == 1 => fields.first(),
                    None => None,
                };
                let Some(pf) = pf else {
                    self.err(loc, "invalid or unknown member in packed union assignment pattern");
                    return None;
                };
                let bound = self.bind_assigned(tree_idx, raw_entries[0].2, &pf.ty)?;
                let coerced = self.arena.coerce(bound, *width, *signed, *four_state, loc);
                let cval = self.arena.get(coerced).cval.clone();
                Some(self.arena.alloc(ExprKind::Concat(vec![coerced]), target_ty.clone(), cval, loc))
            }
            RtlType::UnpackedStruct { fields, defaults, .. } => {
                self.validate_struct_pattern_keys(
                    &raw_entries,
                    fields.len(),
                    |n| {
                        fields.iter().any(|(fnm, _)| fnm == n)
                            || struct_type_key_matches_any(n, fields.iter().map(|(_, t)| t))
                    },
                    loc,
                )?;
                let mut out = Vec::with_capacity(fields.len());
                for (idx, (fname, fty)) in fields.iter().enumerate() {
                    let be = if let Some(vn) = find_struct_pattern_entry(&raw_entries, idx, fname, fty) {
                        self.bind_assigned(tree_idx, vn, fty)?
                    } else if let Some(Some(def)) = defaults.get(idx) {
                        if let (Some(cv), Some((w, s, _))) = (&def.cval, fty.integral_shape()) {
                            let c = cv.cast(w, s);
                            self.arena.alloc(ExprKind::Const(c.clone()), fty.clone(), Some(c), loc)
                        } else {
                            self.bind_assigned(def.expr.0, def.expr.1, fty)?
                        }
                    } else {
                        self.err(loc, format!("missing member '{fname}' in unpacked struct assignment pattern"));
                        return None;
                    };
                    out.push((Some(fname.clone()), be));
                }
                Some(self.arena.alloc(ExprKind::AssignPattern(out), target_ty.clone(), None, loc))
            }
            RtlType::PackedArray { elem, left, right, width, signed, .. } => {
                let Some(cnt_u32) = range_len_u32(*left, *right, MAX_ARRAY_ELEMS) else {
                    self.err(loc, "packed array assignment pattern exceeds maximum element count");
                    return None;
                };
                let cnt = cnt_u32 as usize;
                let resolved = self.resolve_array_pattern_entries(tree_idx, &raw_entries, *left, *right, cnt, loc)?;
                let mut parts = Vec::with_capacity(cnt);
                for vn in resolved {
                    parts.push(self.bind_assigned(tree_idx, vn, elem)?);
                }
                let all_const = parts.iter().all(|&e| self.arena.get(e).cval.is_some());
                let cval = if all_const && !parts.is_empty() {
                    let mut it = parts.iter().filter_map(|&e| self.arena.get(e).cval.clone());
                    let first = it.next()?;
                    Some(it.fold(first, |acc, x| CVal::concat(&acc, &x)).cast(*width, *signed))
                } else {
                    None
                };
                Some(self.arena.alloc(ExprKind::Concat(parts), target_ty.clone(), cval, loc))
            }
            RtlType::UnpackedArray { elem, dims } if !dims.is_empty() => {
                let (left, right) = dims[0];
                let Some(cnt_u32) = range_len_u32(left, right, MAX_ARRAY_ELEMS) else {
                    self.err(loc, "unpacked array assignment pattern exceeds maximum element count");
                    return None;
                };
                let cnt = cnt_u32 as usize;
                let resolved = self.resolve_array_pattern_entries(tree_idx, &raw_entries, left, right, cnt, loc)?;
                let sub_ty = if dims.len() > 1 {
                    RtlType::UnpackedArray { elem: elem.clone(), dims: dims[1..].to_vec() }
                } else {
                    (**elem).clone()
                };
                let mut out = Vec::with_capacity(cnt);
                for vn in resolved {
                    out.push((None, self.bind_assigned(tree_idx, vn, &sub_ty)?));
                }
                Some(self.arena.alloc(ExprKind::AssignPattern(out), target_ty.clone(), None, loc))
            }
            ty if ty.is_packed() => {
                let w = ty.bit_width().unwrap_or(1);
                let bit_ty = RtlType::Integral { width: 1, signed: false, four_state: ty.is_four_state() };
                if raw_entries.len() == 1 && raw_entries[0].0.as_deref() == Some("default") {
                    let b = self.bind_assigned(tree_idx, raw_entries[0].2, &bit_ty)?;
                    let cval = self
                        .arena
                        .get(b)
                        .cval
                        .as_ref()
                        .map(|bc| fill_cval(bc.bit_state(0), w, ty.is_signed(), ty.is_four_state()));
                    return Some(self.arena.alloc(ExprKind::Replicate { count: w, expr: b }, ty.clone(), cval, loc));
                }
                if w > MAX_ARRAY_ELEMS {
                    self.err(loc, "integral assignment pattern exceeds maximum element count");
                    return None;
                }
                if raw_entries.iter().any(|(k, _, _)| k.is_some()) {
                    self.err(loc, "named keys are illegal in integral assignment pattern");
                    return None;
                }
                if raw_entries.len() != w as usize {
                    self.err(
                        loc,
                        format!(
                            "assignment pattern for {w}-bit integral target requires {w} elements, got {}",
                            raw_entries.len()
                        ),
                    );
                    return None;
                }
                let mut parts = Vec::with_capacity(raw_entries.len());
                for (_, _, vn) in &raw_entries {
                    parts.push(self.bind_assigned(tree_idx, *vn, &bit_ty)?);
                }
                let all_const = parts.iter().all(|&e| self.arena.get(e).cval.is_some());
                let cval = if all_const && !parts.is_empty() {
                    let mut it = parts.iter().filter_map(|&e| self.arena.get(e).cval.clone());
                    let first = it.next()?;
                    Some(it.fold(first, |acc, x| CVal::concat(&acc, &x)).cast(w, ty.is_signed()))
                } else {
                    None
                };
                Some(self.arena.alloc(ExprKind::Concat(parts), ty.clone(), cval, loc))
            }
            _ => {
                self.err(loc, "assignment pattern is illegal for target type");
                None
            }
        }
    }

    pub(super) fn bind_tagged(
        &mut self,
        tree_idx: usize,
        node: NodeId,
        target_ty: Option<&RtlType>,
        loc: Loc,
    ) -> Option<ExprId> {
        let own: Vec<&str> = self.tree(tree_idx).own_token_texts(node).collect();
        let member = own.get(1).copied()?.strip_prefix('\\').unwrap_or(own[1]).to_string();
        let payload_node = Self::expr_kids(self.tree(tree_idx), node).into_iter().next();
        match target_ty {
            Some(RtlType::TaggedUnion { packed, signed, four_state, tag_width, width, fields, .. }) => {
                let Some((tag_index, (_, member_ty))) = fields.iter().enumerate().find(|(_, (n, _))| n == &member)
                else {
                    self.err(loc, format!("tagged union has no member '{member}'"));
                    return None;
                };
                let member_ty = member_ty.clone();
                let value = if matches!(member_ty, RtlType::Void) {
                    if payload_node.is_some() {
                        self.err(loc, format!("void tagged union member '{member}' cannot take a value expression"));
                        return None;
                    }
                    None
                } else {
                    let Some(pnode) = payload_node else {
                        self.err(loc, format!("tagged union member '{member}' requires a value expression"));
                        return None;
                    };
                    Some(self.bind_assigned(tree_idx, pnode, &member_ty)?)
                };
                let cval = if *packed {
                    let total_w = width.unwrap_or(1);
                    let payload_w = total_w.saturating_sub(*tag_width);
                    let tag_cv =
                        if *tag_width > 0 { Some(CVal::new(*tag_width, false, tag_index as i128)) } else { None };
                    let pay_cv = match value {
                        None => Some(CVal::new(payload_w.max(1), false, 0)),
                        Some(vid) => self.arena.get(vid).cval.clone().map(|c| {
                            if payload_w == 0 {
                                CVal::new(1, false, 0)
                            } else {
                                c.cast(payload_w, false)
                            }
                        }),
                    };
                    match (tag_cv, pay_cv) {
                        (Some(tc), Some(pc)) if payload_w > 0 => {
                            let combined = CVal::concat(&tc, &pc).cast(total_w, *signed);
                            Some(if *four_state { combined } else { combined.two_state() })
                        }
                        (Some(tc), _) => {
                            let combined = tc.cast(total_w, *signed);
                            Some(if *four_state { combined } else { combined.two_state() })
                        }
                        (None, Some(pc)) => {
                            let combined = pc.cast(total_w, *signed);
                            Some(if *four_state { combined } else { combined.two_state() })
                        }
                        _ => None,
                    }
                } else {
                    None
                };
                Some(self.arena.alloc(
                    ExprKind::Tagged { member, tag_index, value },
                    target_ty.unwrap().clone(),
                    cval,
                    loc,
                ))
            }
            Some(_) => {
                self.err(loc, "tagged union expression requires a tagged union target type");
                None
            }
            None => {
                let value = match payload_node {
                    Some(pnode) => Some(self.bind_self(tree_idx, pnode)?),
                    None => None,
                };
                let ty = value.map(|v| self.arena.get(v).ty.clone()).unwrap_or(RtlType::Void);
                Some(self.arena.alloc(ExprKind::Tagged { member, tag_index: 0, value }, ty, None, loc))
            }
        }
    }

    pub(super) fn bind_matches(
        &mut self,
        tree_idx: usize,
        node: NodeId,
        ctx: Option<(u32, bool, bool)>,
        loc: Loc,
    ) -> Option<ExprId> {
        let mut pat_bindings = Vec::new();
        let id = self.bind_matches_inner(tree_idx, node, &mut pat_bindings, loc)?;
        Some(self.apply_ctx(id, ctx, ctx.is_some(), loc))
    }

    fn bind_matches_inner(
        &mut self,
        tree_idx: usize,
        node: NodeId,
        pat_bindings: &mut Vec<(String, RtlType)>,
        loc: Loc,
    ) -> Option<ExprId> {
        let own: Vec<&str> = self.tree(tree_idx).own_token_texts(node).collect();
        let kids: Vec<NodeId> = self.tree(tree_idx).children(node).collect();
        let bit_ty = RtlType::Integral { width: 1, signed: false, four_state: false };
        if own.first() == Some(&"&&&") {
            let lhs_node = *kids.first()?;
            let rhs_node = *kids.get(1)?;
            let lhs_id = if self.tree(tree_idx).kind(lhs_node) == SyntaxKind::MatchExpr {
                self.bind_matches_inner(tree_idx, lhs_node, pat_bindings, loc)?
            } else {
                self.bind_condition(tree_idx, lhs_node)?
            };
            // Temporarily expose pattern variables bound by `lhs` to the `&&&` guard expression.
            let mut saved: Vec<(String, Option<LocalBinding>)> = Vec::with_capacity(pat_bindings.len());
            let base_lid = self.locals.values().map(|b| b.id.0).max().unwrap_or(0) + 1;
            for (offset, (name, ty)) in pat_bindings.iter().enumerate() {
                let prev = self.locals.insert(
                    name.clone(),
                    LocalBinding {
                        id: LocalId(base_lid + offset as u32),
                        ty: ty.clone(),
                        packed_bounds: None,
                        cval: None,
                    },
                );
                saved.push((name.clone(), prev));
            }
            if !saved.is_empty() {
                self.self_shapes.clear();
            }
            let rhs_res = if self.tree(tree_idx).kind(rhs_node) == SyntaxKind::MatchExpr {
                self.bind_matches_inner(tree_idx, rhs_node, pat_bindings, loc)
            } else {
                self.bind_condition(tree_idx, rhs_node)
            };
            let had_saved = !saved.is_empty();
            for (name, prev) in saved.into_iter().rev() {
                match prev {
                    Some(b) => {
                        self.locals.insert(name, b);
                    }
                    None => {
                        self.locals.remove(&name);
                    }
                }
            }
            if had_saved {
                self.self_shapes.clear();
            }
            let rhs_id = rhs_res?;
            return Some(self.arena.alloc(
                ExprKind::Matches { expr: lhs_id, tagged_member: None, guard: Some(rhs_id) },
                bit_ty,
                None,
                loc,
            ));
        }
        // `expr matches pattern`
        let scrutinee_node = *kids.first()?;
        let pat_node = *kids.get(1)?;
        let scrutinee_id = self.bind_self(tree_idx, scrutinee_node)?;
        let scrutinee_ty = self.arena.get(scrutinee_id).ty.clone();
        let (tagged_member, pat_expr) = self.bind_pattern(tree_idx, pat_node, &scrutinee_ty, pat_bindings)?;
        Some(self.arena.alloc(
            ExprKind::Matches { expr: scrutinee_id, tagged_member, guard: pat_expr },
            bit_ty,
            None,
            loc,
        ))
    }

    fn bind_pattern(
        &mut self,
        tree_idx: usize,
        pat_node: NodeId,
        expected_ty: &RtlType,
        pat_bindings: &mut Vec<(String, RtlType)>,
    ) -> Option<(Option<String>, Option<ExprId>)> {
        let loc = self.loc_of(tree_idx, pat_node);
        let own: Vec<String> = self.tree(tree_idx).own_token_texts(pat_node).map(str::to_string).collect();
        let kids: Vec<NodeId> = self.tree(tree_idx).children(pat_node).collect();
        if own.first().map(String::as_str) == Some("(") {
            if let Some(&inner) = kids.first() {
                return self.bind_pattern(tree_idx, inner, expected_ty, pat_bindings);
            }
        }
        if own.first().map(String::as_str) == Some(".") {
            if let Some(ident) = own.get(1) {
                if ident != "*" {
                    let clean = ident.strip_prefix('\\').unwrap_or(ident).to_string();
                    pat_bindings.push((clean, expected_ty.clone()));
                }
            }
            return Some((None, None));
        }
        if own.first().map(String::as_str) == Some("tagged") {
            let member = own.get(1).map(|s| s.strip_prefix('\\').unwrap_or(s).to_string())?;
            let RtlType::TaggedUnion { fields, .. } = expected_ty else {
                self.err(loc, "'tagged' pattern requires a tagged union expression");
                return None;
            };
            let Some((_, member_ty)) = fields.iter().find(|(n, _)| n == &member) else {
                self.err(loc, format!("tagged union has no member '{member}'"));
                return None;
            };
            let sub_pat = kids.first().copied();
            if matches!(member_ty, RtlType::Void) {
                if sub_pat.is_some() {
                    self.err(loc, format!("void tagged union member '{member}' cannot have a subpattern"));
                    return None;
                }
                return Some((Some(member), None));
            }
            let guard = if let Some(sp) = sub_pat {
                let (_, g) = self.bind_pattern(tree_idx, sp, member_ty, pat_bindings)?;
                g
            } else {
                None
            };
            return Some((Some(member), guard));
        }
        if own.first().map(String::as_str) == Some("'{") {
            // Struct/array pattern: validate each sub-pattern.
            for &ch in &kids {
                if self.tree(tree_idx).kind(ch) == SyntaxKind::Pattern {
                    self.bind_pattern(tree_idx, ch, expected_ty, pat_bindings)?;
                }
            }
            return Some((None, None));
        }
        if let Some(&expr_node) = kids.first() {
            let e = self.bind_self(tree_idx, expr_node)?;
            return Some((None, Some(e)));
        }
        Some((None, None))
    }

    fn validate_struct_pattern_keys(
        &mut self,
        entries: &[(Option<String>, Option<NodeId>, NodeId)],
        field_count: usize,
        mut has_field: impl FnMut(&str) -> bool,
        loc: Loc,
    ) -> Option<()> {
        let any_pos = entries.iter().any(|(k, _, _)| k.is_none());
        let any_named = entries.iter().any(|(k, _, _)| k.as_deref().is_some_and(|s| s != "default"));
        if any_pos && any_named {
            self.err(loc, "cannot mix positional and named elements in struct assignment pattern");
            return None;
        }
        if any_pos && entries.iter().all(|(k, _, _)| k.is_none()) && entries.len() > field_count {
            self.err(
                loc,
                format!("excess elements in struct assignment pattern: expected {field_count}, got {}", entries.len()),
            );
            return None;
        }
        for (k_opt, _, _) in entries {
            if let Some(k) = k_opt {
                if k != "default" && !has_field(k) {
                    self.err(loc, format!("unknown member '{k}' in struct assignment pattern"));
                    return None;
                }
            }
        }
        Some(())
    }

    fn resolve_array_pattern_entries(
        &mut self,
        tree_idx: usize,
        entries: &[(Option<String>, Option<NodeId>, NodeId)],
        left: i128,
        right: i128,
        elem_count: usize,
        loc: Loc,
    ) -> Option<Vec<NodeId>> {
        let any_pos = entries.iter().any(|(k, _, _)| k.is_none());
        let any_keyed = entries.iter().any(|(k, _, _)| k.as_deref().is_some_and(|s| s != "default"));
        let any_default = entries.iter().any(|(k, _, _)| k.as_deref() == Some("default"));
        if any_pos && (any_keyed || any_default) {
            self.err(loc, "cannot mix positional and keyed/default elements in array assignment pattern");
            return None;
        }
        if any_pos && entries.iter().all(|(k, _, _)| k.is_none()) && entries.len() > elem_count {
            self.err(
                loc,
                format!("excess elements in array assignment pattern: expected {elem_count}, got {}", entries.len()),
            );
            return None;
        }
        let default_node = entries.iter().find(|(k, _, _)| k.as_deref() == Some("default")).map(|(_, _, n)| *n);
        if !any_keyed {
            let mut out = Vec::with_capacity(elem_count);
            for idx in 0..elem_count {
                let vn = if entries.iter().all(|(k, _, _)| k.is_none()) {
                    entries.get(idx).map(|(_, _, n)| *n)
                } else {
                    None
                }
                .or(default_node);
                let Some(vn) = vn else {
                    self.err(loc, "insufficient elements in array assignment pattern");
                    return None;
                };
                out.push(vn);
            }
            return Some(out);
        }
        let lo = left.min(right);
        let hi = left.max(right);
        let mut slots: Vec<Option<NodeId>> = vec![default_node; elem_count];
        let mut seen_indices: Vec<i128> = Vec::new();
        for (k_opt, k_node, vn) in entries {
            let Some(k) = k_opt else { continue };
            if k == "default" {
                continue;
            }
            let sv_idx = if let Some(kn) = *k_node {
                let ke = self.bind_self(tree_idx, kn)?;
                let Some(cv) = self.arena.get(ke).cval.clone().filter(|c| c.known()) else {
                    self.err(loc, format!("array assignment pattern index '{k}' must be a known constant expression"));
                    return None;
                };
                cv.i()
            } else if let Ok(v) = k.parse::<i128>() {
                v
            } else {
                self.err(loc, format!("unsupported key '{k}' in array assignment pattern"));
                return None;
            };
            if sv_idx < lo || sv_idx > hi {
                self.err(loc, format!("array assignment pattern index {sv_idx} out of bounds [{left}:{right}]"));
                return None;
            }
            if seen_indices.contains(&sv_idx) {
                self.err(loc, format!("duplicate index {sv_idx} in array assignment pattern"));
                return None;
            }
            seen_indices.push(sv_idx);
            let pos = (left - sv_idx).unsigned_abs() as usize;
            slots[pos] = Some(*vn);
        }
        let mut out = Vec::with_capacity(elem_count);
        for s in slots {
            let Some(vn) = s else {
                self.err(loc, "insufficient elements in array assignment pattern");
                return None;
            };
            out.push(vn);
        }
        Some(out)
    }
}

enum RawPatternItem {
    Entry { key_text: Option<String>, key_node: Option<NodeId>, val: NodeId },
    Replicate { count: NodeId, items: Vec<NodeId> },
}

fn parse_assign_pattern_items(t: &Tree, pat: NodeId) -> Vec<RawPatternItem> {
    let mut out = Vec::new();
    let mut pending_nodes: Vec<NodeId> = Vec::new();
    let mut has_colon = false;
    let mut key_tok: Option<String> = None;
    let mut key_node: Option<NodeId> = None;
    let flush = |pending: &mut Vec<NodeId>,
                 has_colon: &mut bool,
                 key_tok: &mut Option<String>,
                 key_node: &mut Option<NodeId>,
                 out: &mut Vec<RawPatternItem>| {
        if !*has_colon && pending.len() == 2 && t.kind(pending[1]) == SyntaxKind::ConcatExpr {
            let count = pending[0];
            let items: Vec<NodeId> = t.children(pending[1]).filter(|&c| t.kind(c) != SyntaxKind::Attribute).collect();
            out.push(RawPatternItem::Replicate { count, items });
        } else if let Some(vn) = pending.pop() {
            let kt = if *has_colon { key_tok.take() } else { None };
            let kn = if *has_colon { key_node.take() } else { None };
            out.push(RawPatternItem::Entry { key_text: kt, key_node: kn, val: vn });
        }
        pending.clear();
        *has_colon = false;
        *key_tok = None;
        *key_node = None;
    };
    for ch in &t.node(pat).children {
        match *ch {
            sv_syntax::Child::Token(ti) => {
                let tok = &t.tokens[ti as usize];
                if tok.kind.is_trivia() {
                    continue;
                }
                match &*tok.text {
                    "'{" | "{" => {}
                    ":" => {
                        has_colon = true;
                        if let Some(kn) = pending_nodes.pop() {
                            key_tok = Some(t.bare_text(kn).trim().to_string());
                            key_node = Some(kn);
                        }
                    }
                    "," | "}" => {
                        flush(&mut pending_nodes, &mut has_colon, &mut key_tok, &mut key_node, &mut out);
                    }
                    "default" => {
                        key_tok = Some("default".into());
                    }
                    kw @ ("int" | "integer" | "byte" | "shortint" | "longint" | "bit" | "logic" | "reg")
                        if key_tok.is_none() && pending_nodes.is_empty() =>
                    {
                        key_tok = Some(kw.into());
                    }
                    sign @ ("signed" | "unsigned") if !has_colon => {
                        if let Some(kt) = key_tok.as_mut() {
                            kt.push(' ');
                            kt.push_str(sign);
                        }
                    }
                    _ => {}
                }
            }
            sv_syntax::Child::Node(n) => {
                if t.kind(n) != SyntaxKind::Attribute {
                    pending_nodes.push(n);
                }
            }
        }
    }
    flush(&mut pending_nodes, &mut has_colon, &mut key_tok, &mut key_node, &mut out);
    out
}

fn struct_type_key_matches(key: &str, ty: &RtlType) -> bool {
    match ty {
        RtlType::Integral { width, signed, four_state } => match key {
            "bit" | "bit unsigned" => *width == 1 && !*signed && !*four_state,
            "bit signed" => *width == 1 && *signed && !*four_state,
            "logic" | "reg" | "logic unsigned" | "reg unsigned" => *width == 1 && !*signed && *four_state,
            "logic signed" | "reg signed" => *width == 1 && *signed && *four_state,
            "byte" | "byte signed" => *width == 8 && *signed && !*four_state,
            "byte unsigned" => *width == 8 && !*signed && !*four_state,
            "shortint" | "shortint signed" => *width == 16 && *signed && !*four_state,
            "shortint unsigned" => *width == 16 && !*signed && !*four_state,
            "int" | "int signed" => *width == 32 && *signed && !*four_state,
            "int unsigned" => *width == 32 && !*signed && !*four_state,
            "integer" | "integer signed" => *width == 32 && *signed && *four_state,
            "integer unsigned" => *width == 32 && !*signed && *four_state,
            "longint" | "longint signed" => *width == 64 && *signed && !*four_state,
            "longint unsigned" => *width == 64 && !*signed && !*four_state,
            _ => false,
        },
        RtlType::PackedStruct { name: Some(n), .. }
        | RtlType::PackedUnion { name: Some(n), .. }
        | RtlType::Enum { name: Some(n), .. }
        | RtlType::UnpackedStruct { name: Some(n), .. } => n == key || n.rsplit("::").next() == Some(key),
        _ => false,
    }
}

fn struct_type_key_matches_any<'a>(key: &str, mut tys: impl Iterator<Item = &'a RtlType>) -> bool {
    tys.any(|t| struct_type_key_matches(key, t))
}

fn find_struct_pattern_entry(
    entries: &[(Option<String>, Option<NodeId>, NodeId)],
    pos: usize,
    field_name: &str,
    field_ty: &RtlType,
) -> Option<NodeId> {
    if !field_name.is_empty() {
        if let Some((_, _, n)) = entries.iter().rev().find(|(k, _, _)| k.as_deref() == Some(field_name)) {
            return Some(*n);
        }
    }
    if entries.iter().all(|(k, _, _)| k.is_none()) {
        if let Some((_, _, n)) = entries.get(pos) {
            return Some(*n);
        }
    }
    if let Some((_, _, n)) = entries
        .iter()
        .rev()
        .find(|(k, _, _)| k.as_deref().is_some_and(|kt| kt != "default" && struct_type_key_matches(kt, field_ty)))
    {
        return Some(*n);
    }
    entries.iter().rev().find(|(k, _, _)| k.as_deref() == Some("default")).map(|(_, _, n)| *n)
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::elab_ir::{ElaboratedDesign, InstanceId};
    use crate::expr::ExprArena;

    #[test]
    fn bind_matches_inner_clears_self_shapes_on_local_shadowing() {
        // Parse a `matches tagged A .x &&& (x == 16'h1234)` expression where an outer
        // local `x` is 1-bit, while the pattern binding `.x` has width 16.
        let src = "module top; assign y = (u matches tagged A .x &&& (x == 16'h1234)); endmodule\n";
        let tree = sv_syntax::parse_source(src, "m.sv", Default::default());
        assert!(tree.errors.is_empty(), "{:?}", tree.errors);

        let match_node =
            tree.preorder().into_iter().find(|&n| tree.kind(n) == SyntaxKind::MatchExpr).expect("MatchExpr node");
        // Find the `x` NameExpr inside the `&&&` guard `(x == 16'h1234)`.
        let guard_x = tree
            .preorder()
            .into_iter()
            .find(|&n| tree.kind(n) == SyntaxKind::NameExpr && tree.bare_text(n) == "x")
            .expect("guard NameExpr x");

        let mut design = ElaboratedDesign::default();
        design.instances.push(crate::elab_ir::Instance {
            id: InstanceId(0),
            parent: None,
            name: "top".into(),
            rel_path: "top".into(),
            path: "top".into(),
            definition: "top".into(),
            library: "work".into(),
            is_cell: false,
            is_interface: false,
            is_checker: false,
            is_bound: false,
            is_blackbox_stub: false,
            checker_events: Vec::new(),
            checker_untyped: Vec::new(),
            def_node: (0, NodeId(0)),
            timescale: None,
            params: Vec::new(),
            type_params: Vec::new(),
            typedefs: Vec::new(),
            typedef_bounds: Vec::new(),
            array_meta: None,
            imports: Vec::new(),
            ports: Vec::new(),
            port_conns: Vec::new(),
            symbols: Vec::new(),
            enum_consts: Vec::new(),
            modports: Vec::new(),
            items: Vec::new(),
            subroutines: Vec::new(),
            children: Vec::new(),
            net_strengths: Default::default(),
            charge_strengths: Default::default(),
            gate_insts: Vec::new(),
            net_aliases: Vec::new(),
            specify_blocks: Vec::new(),
            loc: Loc::default(),
            sym_by_rel: Default::default(),
        });
        let u_ty = RtlType::TaggedUnion {
            name: Some("u_t".into()),
            packed: true,
            signed: false,
            four_state: false,
            tag_width: 1,
            width: Some(17),
            fields: vec![("A".into(), RtlType::Integral { width: 16, signed: false, four_state: false })],
        };

        let trees = [tree];
        let mut arena = ExprArena::new();
        let mut binder = ExprBinder::new(&trees, &design, InstanceId(0), "", &[], &mut arena);
        binder.insert_local("u", LocalBinding { id: LocalId(0), ty: u_ty, packed_bounds: None, cval: None });
        // Install an outer 1-bit local `x` and warm `self_shapes` on `guard_x`.
        binder.insert_local(
            "x",
            LocalBinding {
                id: LocalId(1),
                ty: RtlType::Integral { width: 1, signed: false, four_state: false },
                packed_bounds: None,
                cval: None,
            },
        );
        assert_eq!(binder.peek_self_shape(0, guard_x), Some((1, false, false)));

        let bound = binder.bind_self(0, match_node).expect("bound matches expr");
        assert!(binder.diags.is_empty(), "{:?}", binder.diags);
        // Inside the `&&&` guard, `x` must have been bound with the 16-bit pattern local,
        // NOT resized from the cached 1-bit outer shape!
        let ExprKind::Matches { guard: Some(guard_id), .. } = &binder.arena.get(bound).kind else {
            panic!("expected Matches with guard");
        };
        let ExprKind::Binary { lhs, .. } = &binder.arena.get(*guard_id).kind else {
            panic!("expected binary == in guard, got {:?}", binder.arena.get(*guard_id).kind);
        };
        assert_eq!(
            binder.arena.get(*lhs).ty.bit_width(),
            Some(16),
            "pattern binding x must be 16-bit, got {:?}",
            binder.arena.get(*lhs)
        );
        assert!(
            matches!(binder.arena.get(*lhs).kind, ExprKind::Local(_)),
            "pattern binding x must not be wrapped in Resize from stale 1-bit self_shape: {:?}",
            binder.arena.get(*lhs).kind
        );
        // After `bind_matches_inner` restores `self.locals`, `guard_x` must see 1-bit again.
        assert_eq!(binder.peek_self_shape(0, guard_x), Some((1, false, false)));
    }
}
