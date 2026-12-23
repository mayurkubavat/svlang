//! Concurrent SVA collection, unrolled procedural SVA attachment, hierarchical
//! check/property naming, and external property lowering onto an existing [`Netlist`].

use sv_semantic::fx::{FxMap, FxSet};
use sv_semantic::{
    BoundProperty, CVal, ElaboratedDesign, ExprArena, ExprId, ExprKind, InsideItem, InstanceId, Loc, LocalId, PropExpr,
    RtlType, SeqExpr, SvaBinder, SvaClock, SvaEdge, SymbolId, SymbolKind,
};
use sv_syntax::{NodeId, Tree};

use crate::builder::{BuildKind, NetBuilder};
use crate::drivers::SignalSlot;
use crate::expr_lower::{extract_lsb_bit0, ExprLowerer, FuncInliner, ObjSlot, ObjVal};
use crate::ir::{
    Check, CheckKind, ClockSpec, Edge, FreeKind, LowerConfig, MemId, Netlist, NetlistDiag, ValueId, ValueKind,
    ValueNode,
};

use super::DesignLowerer;

/// Clock-qualified lowered SVA expression entry `(expr, clock, value)`.
pub(crate) type ClockedPropValue = (ExprId, Option<ClockSpec>, ValueId);
/// Plain and clock-qualified lowered expression values for an external property.
pub(crate) type ExternalPropValues = (Vec<(ExprId, ValueId)>, Vec<ClockedPropValue>);

impl<'a> DesignLowerer<'a> {
    pub(super) fn collect_sva_recursive(
        &mut self,
        inst_id: InstanceId,
        sva_arena: &mut ExprArena,
        properties: &mut Vec<BoundProperty>,
    ) {
        if self.boxed.contains(&inst_id) {
            return;
        }
        let mut binder = SvaBinder::new(self.trees, self.design, sva_arena);
        let bound = binder.bind_instance_properties(inst_id);
        let diags = binder.diags;
        self.flush_expr_diags(diags);
        properties.extend(bound);

        let children = self.design.instance(inst_id).children.clone();
        for cid in children {
            self.collect_sva_recursive(cid, sva_arena, properties);
        }
    }

    pub(super) fn collect_unrolled_sva(
        &mut self,
        sva_arena: &mut ExprArena,
        properties: &mut Vec<BoundProperty>,
        prop_locals: &mut Vec<Option<FxMap<LocalId, ObjVal>>>,
        unrolled_enables: &mut Vec<Option<ValueId>>,
    ) {
        if self.proc_unrolled_asserts.is_empty() {
            return;
        }
        let unrolled = std::mem::take(&mut self.proc_unrolled_asserts);
        for ua in unrolled {
            if self.boxed.contains(&ua.inst_id) {
                continue;
            }
            let mut binder = SvaBinder::new(self.trees, self.design, sva_arena);
            binder.extra_local_decls = ua.local_decls;
            binder.extra_local_typedefs = ua.local_typedefs;
            let inherited_clk = ua.proc_root.as_ref().and_then(|(ptree, pnode, pinst, pscope, pgens)| {
                binder.extract_procedural_clock(*ptree, *pnode, *pinst, pscope, pgens)
            });
            let bound = binder.bind_concurrent_assert(
                ua.tree_idx,
                ua.node,
                ua.inst_id,
                &ua.scope_prefix,
                &ua.gen_consts,
                inherited_clk,
            );
            let diags = binder.diags;
            self.flush_expr_diags(diags);
            if let Some(bp) = bound {
                properties.push(bp);
                prop_locals.push(Some(ua.local_vals));
                unrolled_enables.push(Some(ua.reach));
            }
        }
    }

    pub(super) fn lower_sva_properties(
        &mut self,
        sva_arena: &ExprArena,
        properties: &[BoundProperty],
        prop_locals: &[Option<FxMap<LocalId, ObjVal>>],
    ) -> (Vec<Option<ValueId>>, Vec<ClockedPropValue>) {
        let mut out = vec![None; sva_arena.exprs.len()];
        let mut out_clocked: FxMap<(ExprId, Option<ClockSpec>), ValueId> = FxMap::default();
        let mut out_clocked_order: Vec<(ExprId, Option<ClockSpec>)> = Vec::new();
        let empty_syms = FxMap::default();
        let empty_locals = FxMap::default();
        let sym_slots = std::rc::Rc::clone(&self.sym_slots);
        let placeholders = std::rc::Rc::clone(&self.slot_placeholders);
        let config = self.config;
        let mut builder = std::mem::replace(&mut self.builder, NetBuilder::new(String::new(), Vec::new()));

        for (idx, prop) in properties.iter().enumerate() {
            let cur_locals = prop_locals.get(idx).and_then(|o| o.as_ref()).unwrap_or(&empty_locals);
            lower_bound_property_exprs(
                sva_arena,
                prop,
                config,
                &sym_slots,
                &placeholders,
                &empty_syms,
                cur_locals,
                self,
                &mut builder,
                &mut out,
                &mut out_clocked,
                &mut out_clocked_order,
            );
        }

        self.builder = builder;
        let clocked_vec = out_clocked_order.into_iter().map(|(e, c)| (e, c, out_clocked[&(e, c)])).collect();
        (out, clocked_vec)
    }
}

/// Returns `true` if `id` is a compile-time constant with no `X`/`Z` bits (unwrapping
/// coercion wrappers emitted by `bind_case_eq`).
fn expr_is_known_const(arena: &ExprArena, id: ExprId) -> bool {
    let e = arena.get(id);
    if let Some(c) = &e.cval {
        return c.known();
    }
    match &e.kind {
        ExprKind::Const(c) => c.known(),
        ExprKind::UnbasedUnsized(sv_semantic::BitState::Zero | sv_semantic::BitState::One) => true,
        ExprKind::Resize { arg, .. } | ExprKind::CastSign { arg, .. } | ExprKind::CastFourState { arg, .. } => {
            expr_is_known_const(arena, *arg)
        }
        _ => false,
    }
}

/// Pure read-only predicate checking whether `eid` is a synthesized SVA property `case`
/// condition (`CaseEq` with a known-constant RHS, or `LogOr` of such items).
fn is_sva_case_cond_2state(arena: &ExprArena, eid: ExprId) -> bool {
    match &arena.get(eid).kind {
        ExprKind::Binary { op: sv_semantic::BinaryOp::CaseEq, rhs, .. } => expr_is_known_const(arena, *rhs),
        ExprKind::Binary { op: sv_semantic::BinaryOp::LogOr, lhs, rhs } => {
            is_sva_case_cond_2state(arena, *lhs) && is_sva_case_cond_2state(arena, *rhs)
        }
        _ => false,
    }
}

/// Lowers a verified SVA property `case` condition (`is_sva_case_cond_2state == true`) to
/// 2-state `NetOp::Eq` when `!config.allow_four_state_ops`, matching procedural `case`
/// lowering (`proc/stmt.rs`). Preserves `NetOp::CaseEq` whenever `allow_four_state_ops` is
/// enabled or any item contains `X`/`Z` bits (IEEE 1800-2023 §16.12.16).
fn lower_sva_case_cond_2state<I: FuncInliner>(
    arena: &ExprArena,
    eid: ExprId,
    lowerer: &mut ExprLowerer<'_, I>,
    builder: &mut NetBuilder,
) -> Option<ValueId> {
    let loc = arena.get(eid).loc;
    match &arena.get(eid).kind {
        ExprKind::Binary { op: sv_semantic::BinaryOp::CaseEq, lhs, rhs } => {
            let lv = lowerer.lower_packed(builder, *lhs)?;
            let rv = lowerer.lower_packed(builder, *rhs)?;
            Some(builder.alloc_op(crate::ir::NetOp::Eq, vec![lv, rv], 1, false, false, loc))
        }
        ExprKind::Binary { op: sv_semantic::BinaryOp::LogOr, lhs, rhs } => {
            let lv = lower_sva_case_cond_2state(arena, *lhs, lowerer, builder)?;
            let rv = lower_sva_case_cond_2state(arena, *rhs, lowerer, builder)?;
            Some(builder.alloc_or1(lv, rv, loc))
        }
        _ => None,
    }
}

/// Returns `true` if `id` contains any sampled-value system call (`$past`, `$rose`, `$fell`,
/// `$stable`, `$changed`, `$sampled`) whose sampling clock may depend on enclosing clock flow.
fn expr_has_sampled_call(arena: &ExprArena, id: ExprId) -> bool {
    match &arena.get(id).kind {
        ExprKind::Sampled { .. } => true,
        ExprKind::SysCall { args, .. } | ExprKind::FuncCall { args, .. } | ExprKind::Concat(args) => {
            args.iter().any(|&a| expr_has_sampled_call(arena, a))
        }
        ExprKind::Unary { arg, .. }
        | ExprKind::Replicate { expr: arg, .. }
        | ExprKind::Member { base: arg, .. }
        | ExprKind::PartSelect { base: arg, .. }
        | ExprKind::Resize { arg, .. }
        | ExprKind::CastSign { arg, .. }
        | ExprKind::CastFourState { arg, .. } => expr_has_sampled_call(arena, *arg),
        ExprKind::Binary { lhs, rhs, .. }
        | ExprKind::BitSelect { base: lhs, index: rhs, .. }
        | ExprKind::IndexedPartSelect { base: lhs, base_idx: rhs, .. }
        | ExprKind::ArrayIndex { base: lhs, index: rhs, .. } => {
            expr_has_sampled_call(arena, *lhs) || expr_has_sampled_call(arena, *rhs)
        }
        ExprKind::Cond { cond, then_val, else_val } => {
            expr_has_sampled_call(arena, *cond)
                || expr_has_sampled_call(arena, *then_val)
                || expr_has_sampled_call(arena, *else_val)
        }
        ExprKind::Inside { expr: target, items } => {
            expr_has_sampled_call(arena, *target)
                || items.iter().any(|item| match item {
                    InsideItem::Single(ie) => expr_has_sampled_call(arena, *ie),
                    InsideItem::Range(lo, hi) => expr_has_sampled_call(arena, *lo) || expr_has_sampled_call(arena, *hi),
                })
        }
        ExprKind::AssignPattern(entries) => entries.iter().any(|(_, ae)| expr_has_sampled_call(arena, *ae)),
        ExprKind::Tagged { value, .. } => value.is_some_and(|v| expr_has_sampled_call(arena, v)),
        ExprKind::Matches { expr, guard, .. } => {
            expr_has_sampled_call(arena, *expr) || guard.is_some_and(|g| expr_has_sampled_call(arena, g))
        }
        ExprKind::Symbol(_) | ExprKind::Local(_) | ExprKind::Const(_) | ExprKind::UnbasedUnsized(_) => false,
    }
}

#[allow(clippy::too_many_arguments)]
fn lower_bound_property_exprs<I: FuncInliner>(
    arena: &ExprArena,
    prop: &BoundProperty,
    config: &LowerConfig,
    sym_slots: &FxMap<SymbolId, ObjSlot>,
    placeholders: &[ValueId],
    empty_syms: &FxMap<SymbolId, ObjVal>,
    empty_locals: &FxMap<sv_semantic::LocalId, ObjVal>,
    inliner: &mut I,
    builder: &mut NetBuilder,
    out: &mut [Option<ValueId>],
    out_clocked: &mut FxMap<(ExprId, Option<ClockSpec>), ValueId>,
    out_clocked_order: &mut Vec<(ExprId, Option<ClockSpec>)>,
) {
    let mut lower_one_or_case2 = |eid: ExprId,
                                  is_clk_sig: bool,
                                  active_clock: Option<ClockSpec>,
                                  builder: &mut NetBuilder,
                                  is_if_cond: bool|
     -> Option<ValueId> {
        let idx = eid.0 as usize;
        let has_sampled = !is_clk_sig && expr_has_sampled_call(arena, eid);
        if has_sampled {
            if let Some(&existing) = out_clocked.get(&(eid, active_clock)) {
                return Some(existing);
            }
        } else if let Some(existing) = out.get(idx).and_then(|v| *v) {
            return Some(existing);
        }
        let loc = arena.get(eid).loc;
        let mut lowerer = ExprLowerer {
            arena,
            config,
            active_clock,
            sym_slots,
            slot_placeholders: placeholders,
            cur_syms: empty_syms,
            cur_locals: empty_locals,
            inliner,
        };
        let raw = if is_if_cond && !config.allow_four_state_ops && is_sva_case_cond_2state(arena, eid) {
            lower_sva_case_cond_2state(arena, eid, &mut lowerer, builder)?
        } else {
            lowerer.lower_packed(builder, eid)?
        };
        let val = if is_clk_sig { extract_lsb_bit0(builder, raw, loc) } else { raw };
        if has_sampled {
            if out_clocked.insert((eid, active_clock), val).is_none() {
                out_clocked_order.push((eid, active_clock));
            }
            if let Some(slot) = out.get_mut(idx) {
                if slot.is_none() {
                    *slot = Some(val);
                }
            }
        } else if let Some(slot) = out.get_mut(idx) {
            *slot = Some(val);
        }
        Some(val)
    };

    fn resolve_sva_clock<F>(clock: &SvaClock, lower_one: &mut F, builder: &mut NetBuilder) -> Option<ClockSpec>
    where
        F: FnMut(ExprId, bool, Option<ClockSpec>, &mut NetBuilder, bool) -> Option<ValueId>,
    {
        let sig_val = lower_one(clock.signal, true, None, builder, false)?;
        let edge = match clock.edge {
            SvaEdge::Posedge => Edge::Posedge,
            SvaEdge::Negedge => Edge::Negedge,
            SvaEdge::AnyEdge => Edge::AnyEdge,
        };
        let base_clk = ClockSpec::simple(sig_val, edge);
        let iff = clock.iff.and_then(|iff_e| lower_one(iff_e, false, Some(base_clk), builder, false));
        Some(ClockSpec { signal: sig_val, edge, iff })
    }

    /// Walks `seq` lowering all leaf expressions under the flowing clock per IEEE 1800-2023 §16.13.3,
    /// returning the trailing clock at the end of `seq`.
    fn walk_seq<F>(
        seq: &SeqExpr,
        clk: Option<ClockSpec>,
        lower_one: &mut F,
        builder: &mut NetBuilder,
    ) -> Option<ClockSpec>
    where
        F: FnMut(ExprId, bool, Option<ClockSpec>, &mut NetBuilder, bool) -> Option<ValueId>,
    {
        match seq {
            SeqExpr::Bool(e) => {
                let _ = lower_one(*e, false, clk, builder, false);
                clk
            }
            SeqExpr::Delay { lhs, rhs, .. } => {
                let rhs_clk = match lhs {
                    Some(l) => walk_seq(l, clk, lower_one, builder),
                    None => clk,
                };
                walk_seq(rhs, rhs_clk, lower_one, builder)
            }
            SeqExpr::Fusion(a, b) => {
                let b_clk = walk_seq(a, clk, lower_one, builder);
                walk_seq(b, b_clk, lower_one, builder)
            }
            SeqExpr::And(a, b) | SeqExpr::Or(a, b) | SeqExpr::Intersect(a, b) | SeqExpr::Within(a, b) => {
                let _ = walk_seq(a, clk, lower_one, builder);
                let _ = walk_seq(b, clk, lower_one, builder);
                clk
            }
            SeqExpr::Repeat { seq: inner, .. } | SeqExpr::FirstMatch(inner) => walk_seq(inner, clk, lower_one, builder),
            SeqExpr::MatchItems { seq: inner, assigns, calls } => {
                let end_clk = walk_seq(inner, clk, lower_one, builder);
                for (_, rhs) in assigns {
                    let _ = lower_one(*rhs, false, end_clk, builder, false);
                }
                for call in calls {
                    for &arg in &call.args {
                        let _ = lower_one(arg, false, end_clk, builder, false);
                    }
                }
                end_clk
            }
            SeqExpr::Throughout { cond, seq: inner } => {
                let _ = lower_one(*cond, false, clk, builder, false);
                walk_seq(inner, clk, lower_one, builder)
            }
            SeqExpr::Clocked { clock, seq: inner } => {
                let inner_clk = resolve_sva_clock(clock, lower_one, builder).or(clk);
                walk_seq(inner, inner_clk, lower_one, builder)
            }
        }
    }

    fn walk_prop<F>(p: &PropExpr, clk: Option<ClockSpec>, lower_one: &mut F, builder: &mut NetBuilder)
    where
        F: FnMut(ExprId, bool, Option<ClockSpec>, &mut NetBuilder, bool) -> Option<ValueId>,
    {
        match p {
            PropExpr::Seq(s) | PropExpr::Strong(s) | PropExpr::Weak(s) => {
                let _ = walk_seq(s, clk, lower_one, builder);
            }
            PropExpr::Not(inner)
            | PropExpr::Nexttime { prop: inner, .. }
            | PropExpr::Always { prop: inner, .. }
            | PropExpr::Eventually { prop: inner, .. } => walk_prop(inner, clk, lower_one, builder),
            PropExpr::And(a, b)
            | PropExpr::Or(a, b)
            | PropExpr::Implies(a, b)
            | PropExpr::Iff(a, b)
            | PropExpr::Until { lhs: a, rhs: b, .. } => {
                walk_prop(a, clk, lower_one, builder);
                walk_prop(b, clk, lower_one, builder);
            }
            PropExpr::OverlappedImplication { lhs, rhs }
            | PropExpr::NonOverlappedImplication { lhs, rhs }
            | PropExpr::FollowedBy { lhs, rhs, .. } => {
                let trailing_clk = walk_seq(lhs, clk, lower_one, builder);
                walk_prop(rhs, trailing_clk, lower_one, builder);
            }
            PropExpr::IfElse { cond, then_prop, else_prop } => {
                let _ = lower_one(*cond, false, clk, builder, true);
                walk_prop(then_prop, clk, lower_one, builder);
                if let Some(ep) = else_prop {
                    walk_prop(ep, clk, lower_one, builder);
                }
            }
            PropExpr::AcceptOn { cond, prop: inner, .. } => {
                let _ = lower_one(*cond, false, clk, builder, false);
                walk_prop(inner, clk, lower_one, builder);
            }
            PropExpr::Clocked { clock, prop: inner } => {
                let inner_clk = resolve_sva_clock(clock, lower_one, builder).or(clk);
                walk_prop(inner, inner_clk, lower_one, builder);
            }
        }
    }

    let top_clk = prop.clock.as_ref().and_then(|c| resolve_sva_clock(c, &mut lower_one_or_case2, builder));
    if let Some(dis) = prop.disable_iff {
        let _ = lower_one_or_case2(dis, false, top_clk, builder, false);
    }
    walk_prop(&prop.expr, top_clk, &mut lower_one_or_case2, builder);
}

struct ExternalPropInliner;

impl FuncInliner for ExternalPropInliner {
    fn inline_func_call(
        &mut self,
        builder: &mut NetBuilder,
        _callee: (usize, NodeId),
        _callee_inst: Option<InstanceId>,
        _callee_scope_prefix: &str,
        _name: &str,
        args: &[ObjVal],
        _ret_ty: &RtlType,
        loc: Loc,
    ) -> Option<ObjVal> {
        let _ = args;
        builder.unsup(loc, "non-constant user function call in external SVA property is not supported");
        None
    }
}

/// Assigns unique full hierarchical names (`<inst_path>.[<scope>.]<leaf>[_<k>]`) to every
/// immediate [`Check`] and concurrent [`BoundProperty`] across the elaborated design.
///
/// Unlabelled checks and properties synthesize `_assert_<n>`, `_assume_<n>`, `_cover_<n>`, or
/// `_restrict_<n>` counted from 1 over the design; repeated names (such as unrolled loop
/// iterations, repeated task calls, or split reset/sync branches) receive a `_<k>` suffix.
pub(super) fn assign_check_and_property_names(
    design: &ElaboratedDesign,
    checks: &mut [Check],
    check_scopes: &[(InstanceId, String)],
    properties: &[BoundProperty],
) -> Vec<String> {
    debug_assert_eq!(checks.len(), check_scopes.len());
    let mut unnamed = [0u32; 4];
    let mut seen: FxMap<String, u32> = FxMap::default();
    let mut qualify = |inst: InstanceId, scope_prefix: &str, label: Option<String>, slot: usize, kind: &str| {
        let leaf = label.unwrap_or_else(|| {
            unnamed[slot] += 1;
            format!("_{kind}_{}", unnamed[slot])
        });
        let scope = scope_prefix.trim_matches('.');
        let path = &design.instance(inst).path;
        let name = if scope.is_empty() { format!("{path}.{leaf}") } else { format!("{path}.{scope}.{leaf}") };
        let n = seen.entry(name.clone()).or_insert(0);
        *n += 1;
        if *n == 1 {
            name
        } else {
            format!("{name}_{n}")
        }
    };

    for (c, (inst, scope)) in checks.iter_mut().zip(check_scopes) {
        let (slot, kind) = match c.kind {
            CheckKind::Assert => (0, "assert"),
            CheckKind::Assume => (1, "assume"),
            CheckKind::Cover => (2, "cover"),
        };
        let raw = c.label.take();
        c.label = Some(qualify(*inst, scope, raw, slot, kind));
    }

    properties
        .iter()
        .map(|p| {
            let (slot, kind) = match p.kind {
                sv_semantic::PropKind::Assert => (0, "assert"),
                sv_semantic::PropKind::Assume => (1, "assume"),
                sv_semantic::PropKind::Cover => (2, "cover"),
                sv_semantic::PropKind::Restrict => (3, "restrict"),
            };
            qualify(p.instance, &p.scope_prefix, p.label.clone(), slot, kind)
        })
        .collect()
}

pub(crate) fn lower_external_property_on_netlist(
    nl: &mut Netlist,
    trees: &[Tree],
    design: &ElaboratedDesign,
    arena: &ExprArena,
    prop: &BoundProperty,
    allow_four_state_ops: bool,
    isunknown_is_false: bool,
) -> Result<Vec<(ExprId, ValueId)>, Vec<NetlistDiag>> {
    let (pairs, _) =
        lower_external_property_with_clocked(nl, trees, design, arena, prop, allow_four_state_ops, isunknown_is_false)?;
    Ok(pairs)
}

pub(crate) fn lower_external_property_with_clocked(
    nl: &mut Netlist,
    trees: &[Tree],
    design: &ElaboratedDesign,
    arena: &ExprArena,
    prop: &BoundProperty,
    allow_four_state_ops: bool,
    isunknown_is_false: bool,
) -> Result<ExternalPropValues, Vec<NetlistDiag>> {
    let mut builder = NetBuilder::from_netlist(nl);
    builder.preserve_four_state_mux = allow_four_state_ops;
    let max_file = arena
        .exprs
        .iter()
        .map(|e| e.loc.file as usize)
        .chain(std::iter::once(prop.loc.file as usize))
        .max()
        .unwrap_or(0);
    while builder.files.len() <= max_file {
        let idx = builder.files.len();
        let name = design.files.get(idx).cloned().unwrap_or_else(|| "<property>".into());
        builder.files.push(name);
    }

    let trace_map: FxMap<&str, ValueId> =
        nl.traces.iter().chain(&nl.table_words).map(|tr| (tr.name.as_str(), tr.value)).collect();
    let mem_map: FxMap<&str, MemId> = nl.memories.iter().map(|m| (m.name.as_str(), m.id)).collect();
    let mut sym_slots: FxMap<SymbolId, ObjSlot> = FxMap::default();
    let mut placeholders: Vec<ValueId> = Vec::new();

    fn rebuild_agg_slot(
        full_path: &str,
        ty: &RtlType,
        trace_map: &FxMap<&str, ValueId>,
        placeholders: &mut Vec<ValueId>,
    ) -> Option<ObjSlot> {
        if ty.integral_shape().is_some() {
            let vid = *trace_map.get(full_path)?;
            let idx = placeholders.len();
            placeholders.push(vid);
            return Some(ObjSlot::Packed(idx));
        }
        match ty {
            RtlType::UnpackedStruct { is_union: false, fields, .. } => {
                let mut out = Vec::with_capacity(fields.len());
                for (fname, fty) in fields {
                    let sub_path = format!("{full_path}.{fname}");
                    out.push((fname.clone(), rebuild_agg_slot(&sub_path, fty, trace_map, placeholders)?));
                }
                Some(ObjSlot::Struct(out))
            }
            RtlType::UnpackedArray { elem, dims } if !dims.is_empty() => {
                let (left, right) = dims[0];
                let min_b = left.min(right);
                let max_b = left.max(right);
                let sub_ty = if dims.len() > 1 {
                    RtlType::UnpackedArray { elem: elem.clone(), dims: dims[1..].to_vec() }
                } else {
                    (**elem).clone()
                };
                let mut elems = Vec::new();
                for sv_idx in min_b..=max_b {
                    let sub_path = format!("{full_path}[{sv_idx}]");
                    elems.push(rebuild_agg_slot(&sub_path, &sub_ty, trace_map, placeholders)?);
                }
                Some(ObjSlot::Elems { left, right, elems })
            }
            _ => None,
        }
    }

    for (idx, sym) in design.symbols.iter().enumerate() {
        let sid = SymbolId(idx as u32);
        if let Some(vid) = nl.symbol_value(sid) {
            let sidx = placeholders.len();
            placeholders.push(vid);
            sym_slots.insert(sid, ObjSlot::Packed(sidx));
        } else if matches!(sym.kind, SymbolKind::Param { .. } | SymbolKind::Genvar) {
            if let Some(cv) = &sym.cval {
                sym_slots.insert(sid, ObjSlot::Const(cv.clone(), sym.ty.is_four_state()));
            }
        } else if let Some(&mid) = mem_map.get(sym.full_path.as_str()) {
            sym_slots.insert(sid, ObjSlot::Memory(mid));
        } else if let Some(slot) = rebuild_agg_slot(&sym.full_path, &sym.ty, &trace_map, &mut placeholders) {
            sym_slots.insert(sid, slot);
        }
    }

    let config = LowerConfig { allow_four_state_ops, isunknown_is_false, ..LowerConfig::default() };
    let empty_syms = FxMap::default();
    let mut owned_arena;
    let mut owned_prop;
    let mut ext_locals = FxMap::default();
    let mut ext_prophecy_sids = Vec::new();
    let (arena_ref, prop_ref): (&ExprArena, &BoundProperty) = if !prop.sva_locals.is_empty() {
        owned_arena = arena.clone();
        owned_prop = prop.clone();
        let prophecy = if crate::sva_locals::prop_has_match_items(&owned_prop.expr) {
            crate::sva_locals::desugar_property_locals(&mut owned_arena, &mut owned_prop)
        } else {
            owned_prop.sva_locals.iter().map(|(id, ty, _)| (*id, ty.clone())).collect()
        };
        if !prophecy.is_empty() {
            ext_prophecy_sids =
                crate::sva_locals::alloc_prophecy_states(&mut builder, &prophecy, owned_prop.loc, &mut ext_locals);
        } else if !owned_prop.sva_locals.is_empty() {
            for (lid, ty, _) in &owned_prop.sva_locals {
                if let Some((w, s, four)) = ty.integral_shape() {
                    let z = builder.alloc_const(CVal::new(w, s, 0), four, owned_prop.loc);
                    ext_locals.insert(*lid, ObjVal::Packed(z));
                }
            }
        }
        (&owned_arena, &owned_prop)
    } else {
        (arena, prop)
    };
    let mut lowered_map: Vec<Option<ValueId>> = vec![None; arena_ref.exprs.len()];
    let mut lowered_clocked: FxMap<(ExprId, Option<ClockSpec>), ValueId> = FxMap::default();
    let mut lowered_clocked_order: Vec<(ExprId, Option<ClockSpec>)> = Vec::new();

    if trees.is_empty() {
        let mut inliner = ExternalPropInliner;
        lower_bound_property_exprs(
            arena_ref,
            prop_ref,
            &config,
            &sym_slots,
            &placeholders,
            &empty_syms,
            &ext_locals,
            &mut inliner,
            &mut builder,
            &mut lowered_map,
            &mut lowered_clocked,
            &mut lowered_clocked_order,
        );
    } else {
        let slots: Vec<SignalSlot> = placeholders
            .iter()
            .map(|&vid| {
                let vn = nl.value(vid);
                SignalSlot {
                    name: vn.name.clone().unwrap_or_default(),
                    width: vn.width,
                    signed: vn.signed,
                    four_state: vn.four_state,
                    is_net: false,
                    placeholder: vid,
                    init: None,
                    loc: vn.loc,
                    drivers: Vec::new(),
                    free: FreeKind::Undriven,
                    pull: None,
                    wired_op: None,
                    top_inout: None,
                }
            })
            .collect();
        let sym_rc = std::rc::Rc::new(sym_slots);
        let ph_rc = std::rc::Rc::new(placeholders);
        let mut lowerer = DesignLowerer {
            trees,
            design,
            config: &config,
            builder: NetBuilder::new(nl.top.clone(), Vec::new()),
            slots,
            slot_placeholders: std::rc::Rc::clone(&ph_rc),
            sym_slots: std::rc::Rc::clone(&sym_rc),
            eligible_memories: FxSet::default(),
            net_equivs: Vec::new(),
            next_local_id: 0,
            call_stack: Vec::new(),
            free_attrs: None,
            cut_seen: Default::default(),
            boxed: Default::default(),
            proc_assert_enables: Vec::new(),
            proc_unrolled_asserts: Vec::new(),
            cur_proc_root: None,
            check_scopes: Vec::new(),
            translate_off_lines: FxMap::default(),
            static_local_slots: FxMap::default(),
            static_local_bindings: FxMap::default(),
        };
        lower_bound_property_exprs(
            arena_ref,
            prop_ref,
            &config,
            &sym_rc,
            &ph_rc,
            &empty_syms,
            &ext_locals,
            &mut lowerer,
            &mut builder,
            &mut lowered_map,
            &mut lowered_clocked,
            &mut lowered_clocked_order,
        );
    }

    if !builder.diags.is_empty() {
        return Err(builder.diags);
    }

    if !ext_prophecy_sids.is_empty() {
        if let Some(clk) = &prop_ref.clock {
            let edge = match clk.edge {
                sv_semantic::sva_ir::SvaEdge::Negedge => Edge::Negedge,
                sv_semantic::sva_ir::SvaEdge::AnyEdge => Edge::AnyEdge,
                sv_semantic::sva_ir::SvaEdge::Posedge => Edge::Posedge,
            };
            if let Some(sig) = lowered_map.get(clk.signal.0 as usize).copied().flatten() {
                let iff = clk.iff.and_then(|e| lowered_map.get(e.0 as usize).copied().flatten());
                let cspec = ClockSpec { signal: sig, edge, iff };
                for sid in ext_prophecy_sids {
                    builder.states[sid.0 as usize].clock = Some(cspec);
                }
            }
        }
    }

    let mut pairs: Vec<(ExprId, ValueId)> =
        lowered_map.into_iter().enumerate().filter_map(|(i, opt)| opt.map(|vid| (ExprId(i as u32), vid))).collect();
    let mut clocked_pairs: Vec<(ExprId, Option<ClockSpec>, ValueId)> =
        lowered_clocked_order.into_iter().map(|(e, c)| (e, c, lowered_clocked[&(e, c)])).collect();

    let old_val_len = nl.values.len();
    let old_samp_len = nl.sampled.len();
    let old_state_len = nl.states.len();
    if builder.nodes.len() > old_val_len || builder.sampled.len() > old_samp_len || builder.states.len() > old_state_len
    {
        let resolve_alias = |mut v: ValueId| -> ValueId {
            while let BuildKind::Alias(next) = builder.nodes[v.0 as usize].kind {
                v = next;
            }
            v
        };
        // The index is also the value id / bit number, and the body borrows the container again.
        #[allow(clippy::needless_range_loop)]
        for i in old_val_len..builder.nodes.len() {
            let bn = &builder.nodes[i];
            let kind = match &bn.kind {
                BuildKind::Placeholder | BuildKind::Alias(_) => ValueKind::Const(CVal::new(bn.width, bn.signed, 0)),
                BuildKind::Input(pi) => ValueKind::Input(*pi),
                BuildKind::Const(cv) => ValueKind::Const(cv.clone()),
                BuildKind::StateOut(sid) => ValueKind::StateOut(*sid),
                BuildKind::Op { op, args } => {
                    ValueKind::Op { op: op.clone(), args: args.iter().map(|&a| resolve_alias(a)).collect() }
                }
                BuildKind::MemRead { mem, addr } => ValueKind::MemRead { mem: *mem, addr: resolve_alias(*addr) },
                BuildKind::Sampled(si) => ValueKind::Sampled(*si),
                BuildKind::Undriven(ui) => ValueKind::Undriven(*ui),
                BuildKind::ClockEdge(clk) => ValueKind::ClockEdge(ClockSpec {
                    signal: resolve_alias(clk.signal),
                    edge: clk.edge,
                    iff: clk.iff.map(&resolve_alias),
                }),
            };
            nl.values.push(ValueNode {
                id: ValueId(i as u32),
                width: bn.width,
                signed: bn.signed,
                four_state: bn.four_state,
                kind,
                name: bn.name.clone(),
                loc: bn.loc,
            });
        }
        for sn in builder.sampled.into_iter().skip(old_samp_len) {
            let mut sn = sn;
            sn.expr = resolve_alias(sn.expr);
            if let Some(clk) = &mut sn.clock {
                clk.signal = resolve_alias(clk.signal);
                if let Some(iff) = &mut clk.iff {
                    *iff = resolve_alias(*iff);
                }
            }
            if let Some(g) = &mut sn.gate {
                *g = resolve_alias(*g);
            }
            sn.out = resolve_alias(sn.out);
            nl.sampled.push(sn);
        }
        for mut st in builder.states.into_iter().skip(old_state_len) {
            st.next = resolve_alias(st.next);
            st.out = resolve_alias(st.out);
            if let Some(clk) = &mut st.clock {
                clk.signal = resolve_alias(clk.signal);
                if let Some(iff) = &mut clk.iff {
                    *iff = resolve_alias(*iff);
                }
            }
            if let Some(le) = &mut st.latch_enable {
                *le = resolve_alias(*le);
            }
            nl.states.push(st);
        }
        for (_, vid) in &mut pairs {
            *vid = resolve_alias(*vid);
        }
        for (_, clk_opt, vid) in &mut clocked_pairs {
            if let Some(clk) = clk_opt {
                clk.signal = resolve_alias(clk.signal);
                if let Some(iff) = &mut clk.iff {
                    *iff = resolve_alias(*iff);
                }
            }
            *vid = resolve_alias(*vid);
        }

        let orig_prop_len = nl.prop_expr_values.len();
        let orig_clk_len = nl.prop_expr_values_clocked.len();
        for &(_, vid) in &pairs {
            nl.prop_expr_values.push(Some(vid));
        }
        nl.prop_expr_values_clocked.extend(clocked_pairs.iter().copied());
        nl.toposort();
        for (idx, (_, vid)) in pairs.iter_mut().enumerate() {
            if let Some(Some(remapped)) = nl.prop_expr_values.get(orig_prop_len + idx) {
                *vid = *remapped;
            }
        }
        for (idx, item) in clocked_pairs.iter_mut().enumerate() {
            if let Some(&remapped) = nl.prop_expr_values_clocked.get(orig_clk_len + idx) {
                *item = remapped;
            }
        }
        nl.prop_expr_values.truncate(orig_prop_len);
        nl.prop_expr_values_clocked.truncate(orig_clk_len);
    }

    Ok((pairs, clocked_pairs))
}
