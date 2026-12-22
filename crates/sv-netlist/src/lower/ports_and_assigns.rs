//! Child-instance port stitching, continuous assignments, net aliases, sourceless
//! black-box port direction inference, and bidirectional `inout` port equating.

use sv_semantic::expr::is_streaming_concat_node;
use sv_semantic::{
    CVal, ExprArena, ExprBinder, ExprId, ExprKind, InstanceId, Loc, PortConn, PortDir, RtlType, SymbolKind,
};
use sv_syntax::{NodeId, SyntaxKind};

use crate::builder::BuildKind;
use crate::drivers::{DriverKind, NetEquiv, TriEnable};
use crate::expr_lower::{prepare_streaming_unpack_rhs, ObjSlot, ObjVal};
use crate::ir::{FreeKind, NetOp, UndrivenSlice};

use super::tristate::{expr_may_contain_z, TriObjVal};
use super::{expr_root_symbol, is_net_symbol, DesignLowerer};

impl<'a> DesignLowerer<'a> {
    pub(super) fn stitch_child_ports(&mut self, parent_id: InstanceId, child_id: InstanceId) {
        let child = self.design.instance(child_id);
        let ports = child.ports.clone();
        let conns = child.port_conns.clone();
        let inst_loc = child.loc;

        for (port_idx, port_sid) in ports.into_iter().enumerate() {
            let port_sym = self.design.symbol(port_sid);
            if matches!(port_sym.ty, RtlType::Interface { .. }) {
                continue;
            }
            let SymbolKind::Port { dir, .. } = port_sym.kind else { continue };
            let port_name = port_sym.name.clone();
            let port_ty = port_sym.ty.clone();
            let port_loc = port_sym.loc;
            let port_default = port_sym.init_node;
            let port_default_prefix = port_sym.init_scope_prefix.clone();

            let conn_opt: Option<PortConn> = conns
                .iter()
                .find(|c| c.port_name.as_deref() == Some(port_name.as_str()))
                .or_else(|| conns.iter().find(|c| c.port_name.is_none() && !c.wildcard && c.arg_index == port_idx))
                .or_else(|| conns.iter().find(|c| c.wildcard))
                .cloned();

            let Some(child_slot) = self.sym_slots.get(&port_sid).cloned() else { continue };

            match dir {
                PortDir::Input => {
                    match conn_opt {
                        Some(conn) if conn.implicit_named || conn.wildcard => {
                            let parent_inst = self.design.instance(parent_id);
                            if let Some(psid) = parent_inst.resolve_lexical(&conn.scope_prefix, &port_name) {
                                // Synthesize bound reference to `psid`, coerced to `port_ty`!
                                let mut arena = ExprArena::new();
                                let psym = self.design.symbol(psid);
                                let raw_id =
                                    arena.alloc(ExprKind::Symbol(psid), psym.ty.clone(), psym.cval.clone(), conn.loc);
                                let bound_id = if let Some((pw, ps, p4)) = port_ty.integral_shape() {
                                    arena.coerce(raw_id, pw, ps, p4, conn.loc)
                                } else {
                                    raw_id
                                };
                                if let Some(val) = self.eval_comb_expr(&arena, bound_id) {
                                    self.drive_obj_slot(&child_slot, val, DriverKind::InputPort, conn.loc);
                                }
                            } else if conn.wildcard && port_default.is_some() {
                                if let Some((dt, dn)) = port_default {
                                    self.drive_child_input_from_default(
                                        child_id,
                                        &child_slot,
                                        &port_ty,
                                        dt,
                                        dn,
                                        &port_default_prefix,
                                        port_loc,
                                    );
                                }
                            } else {
                                self.builder.err(
                                    conn.loc,
                                    format!("undeclared identifier '{port_name}' in implicit/wildcard port connection"),
                                );
                            }
                        }
                        Some(conn) if conn.expr.is_some() => {
                            let (tr, nd) = conn.expr.expect("checked Some");
                            let mut arena = ExprArena::new();
                            let mut binder = ExprBinder::new(
                                self.trees,
                                self.design,
                                parent_id,
                                &conn.scope_prefix,
                                &conn.gen_consts,
                                &mut arena,
                            );
                            let eid_opt = binder.bind_assigned(tr, nd, &port_ty);
                            self.flush_expr_diags(binder.diags);
                            if let Some(eid) = eid_opt {
                                if let Some(val) = self.eval_comb_expr(&arena, eid) {
                                    self.drive_obj_slot(&child_slot, val, DriverKind::InputPort, conn.loc);
                                }
                            }
                        }
                        _ => {
                            // Unconnected `.p()` or omitted port: apply default value if declared!
                            if let Some((dt, dn)) = port_default {
                                self.drive_child_input_from_default(
                                    child_id,
                                    &child_slot,
                                    &port_ty,
                                    dt,
                                    dn,
                                    &port_default_prefix,
                                    inst_loc,
                                );
                            }
                        }
                    }
                }
                PortDir::Output => {
                    let child_val = self.read_slot_obj(&child_slot, port_loc);
                    match conn_opt {
                        Some(conn) if conn.implicit_named || conn.wildcard => {
                            let parent_inst = self.design.instance(parent_id);
                            if let Some(psid) = parent_inst.resolve_lexical(&conn.scope_prefix, &port_name) {
                                if let Some(pslot) = self.sym_slots.get(&psid).cloned() {
                                    let pty = self.design.symbol(psid).ty.clone();
                                    let coerced = self.coerce_obj_val(child_val, &port_ty, &pty, conn.loc);
                                    self.drive_obj_slot(&pslot, coerced, DriverKind::ChildOutput, conn.loc);
                                }
                            } else if !conn.wildcard {
                                self.builder.err(
                                    conn.loc,
                                    format!("undeclared identifier '{port_name}' in implicit port connection"),
                                );
                            }
                        }
                        Some(conn) if conn.expr.is_some() => {
                            let (tr, nd) = conn.expr.expect("checked Some");
                            self.drive_lhs_expr_continuous(
                                parent_id,
                                tr,
                                nd,
                                &conn.scope_prefix,
                                &conn.gen_consts,
                                child_val,
                                &port_ty,
                                DriverKind::ChildOutput,
                                conn.loc,
                            );
                        }
                        _ => {
                            // Explicitly unconnected output `.out()` is allowed in Verilog and SystemVerilog.
                        }
                    }
                }
                PortDir::Inout => {
                    match conn_opt {
                        Some(conn) if conn.implicit_named || conn.wildcard => {
                            let parent_inst = self.design.instance(parent_id);
                            if let Some(psid) = parent_inst.resolve_lexical(&conn.scope_prefix, &port_name) {
                                if let Some(pslot) = self.sym_slots.get(&psid).cloned() {
                                    let p_is_net = is_net_symbol(self.design, psid);
                                    self.equate_inout_slots(&child_slot, &pslot, p_is_net, conn.loc);
                                }
                            } else if !conn.wildcard {
                                self.builder.err(
                                    conn.loc,
                                    format!("undeclared identifier '{port_name}' in implicit port connection"),
                                );
                            }
                        }
                        Some(conn) if conn.expr.is_some() => {
                            let (tr, nd) = conn.expr.expect("checked Some");
                            self.check_modport_lhs_legality(parent_id, tr, nd, &conn.scope_prefix, conn.loc);
                            let mut arena = ExprArena::new();
                            let eid_opt = {
                                let mut binder = ExprBinder::new(
                                    self.trees,
                                    self.design,
                                    parent_id,
                                    &conn.scope_prefix,
                                    &conn.gen_consts,
                                    &mut arena,
                                );
                                let out = binder.bind_self(tr, nd);
                                self.flush_expr_diags(binder.diags);
                                out
                            };
                            if let Some(eid) = eid_opt {
                                self.equate_inout_bound_expr(&arena, eid, &child_slot, conn.loc);
                            }
                        }
                        _ => {
                            // Explicitly unconnected `.io()` leaves the child `inout` net floating locally.
                        }
                    }
                }
                _ => {}
            }
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn drive_child_input_from_default(
        &mut self,
        child_id: InstanceId,
        child_slot: &ObjSlot,
        port_ty: &RtlType,
        tree_idx: usize,
        node: NodeId,
        scope_prefix: &str,
        loc: Loc,
    ) {
        let gen_consts = self.collect_scope_gen_consts(child_id, scope_prefix);
        let mut arena = ExprArena::new();
        let (mut eid_opt, mut c_diags) = {
            let mut binder = ExprBinder::new(self.trees, self.design, child_id, scope_prefix, &gen_consts, &mut arena);
            let out = binder.bind_assigned(tree_idx, node, port_ty);
            (out, binder.diags)
        };
        if eid_opt.is_none() && self.design.instance(child_id).is_checker {
            if let Some(parent_id) = self.design.instance(child_id).parent {
                arena = ExprArena::new();
                let p_consts = self.collect_scope_gen_consts(parent_id, "");
                let mut pbinder = ExprBinder::new(self.trees, self.design, parent_id, "", &p_consts, &mut arena);
                let peid = pbinder.bind_assigned(tree_idx, node, port_ty);
                if peid.is_some() {
                    c_diags.clear();
                    self.flush_expr_diags(pbinder.diags);
                    eid_opt = peid;
                }
            }
        }
        self.flush_expr_diags(c_diags);
        if let Some(eid) = eid_opt {
            if let Some(val) = self.eval_comb_expr(&arena, eid) {
                self.drive_obj_slot(child_slot, val, DriverKind::InputPort, loc);
            }
        }
    }

    pub(super) fn lower_continuous_assign(&mut self, inst_id: InstanceId, item: &sv_semantic::ElabItem) {
        let t = &self.trees[item.tree];
        if t.child(item.node, SyntaxKind::TimingControl).is_some() {
            // Reject non-synthesizable continuous assignment delay fail-closed (`unsupported`).
            self.builder.unsup(item.loc, "continuous assignment propagation delay '#d' is not supported");
            return;
        }
        for assign_expr in t.children(item.node).filter(|&c| t.kind(c) == SyntaxKind::BinaryExpr) {
            let kids: Vec<NodeId> = t.children(assign_expr).filter(|&c| t.kind(c) != SyntaxKind::Attribute).collect();
            if kids.len() != 2 {
                continue;
            }
            let (lhs_node, rhs_node) = (kids[0], kids[1]);
            let mut arena = ExprArena::new();
            let mut binder =
                ExprBinder::new(self.trees, self.design, inst_id, &item.scope_prefix, &item.gen_consts, &mut arena);
            let loc = binder.loc_of(item.tree, assign_expr);
            self.check_modport_lhs_legality(inst_id, item.tree, lhs_node, &item.scope_prefix, loc);
            if is_streaming_concat_node(t, lhs_node) {
                let Some(stream_lhs) = binder.bind_streaming_lhs(item.tree, lhs_node) else {
                    self.flush_expr_diags(binder.diags);
                    continue;
                };
                let Some(rhs_eid) = binder.bind_self(item.tree, rhs_node) else {
                    self.flush_expr_diags(binder.diags);
                    continue;
                };
                self.flush_expr_diags(binder.diags);
                if expr_may_contain_z(&arena, rhs_eid) {
                    let Some(TriObjVal::Packed { en: rhs_en, data: rhs_d }) = self.eval_tristate_rhs(&arena, rhs_eid)
                    else {
                        self.builder.unsup(loc, "unsupported aggregate tri-state streaming assignment");
                        continue;
                    };
                    let Some(rv) =
                        prepare_streaming_unpack_rhs(&mut self.builder, &ObjVal::Packed(rhs_d), &stream_lhs, loc)
                    else {
                        continue;
                    };
                    let unpacked_mask = match rhs_en {
                        TriEnable::Mask(m) => {
                            prepare_streaming_unpack_rhs(&mut self.builder, &ObjVal::Packed(m), &stream_lhs, loc)
                        }
                        _ => None,
                    };
                    let (total_w, _, four) = self.builder.node_shape(rv);
                    let mut hi_cursor = total_w;
                    for &part_eid in &stream_lhs.parts {
                        let pw = arena.get(part_eid).ty.bit_width().unwrap_or(1);
                        if hi_cursor < pw {
                            break;
                        }
                        let lo = hi_cursor - pw;
                        let slice = self.builder.alloc_op(
                            NetOp::Slice { hi: hi_cursor - 1, lo },
                            vec![rv],
                            pw,
                            false,
                            four,
                            loc,
                        );
                        let part_en = if let Some(um) = unpacked_mask {
                            let ms = self.builder.alloc_op(
                                NetOp::Slice { hi: hi_cursor - 1, lo },
                                vec![um],
                                pw,
                                false,
                                false,
                                loc,
                            );
                            if pw == 1 {
                                TriEnable::Bit(ms)
                            } else {
                                TriEnable::Mask(ms)
                            }
                        } else {
                            rhs_en
                        };
                        self.drive_bound_lhs_tristate(
                            &arena,
                            part_eid,
                            TriObjVal::Packed { en: part_en, data: slice },
                            DriverKind::ContinuousAssign,
                            loc,
                        );
                        hi_cursor = lo;
                    }
                    continue;
                }
                let Some(rhs_val) = self.eval_comb_expr(&arena, rhs_eid) else { continue };
                let Some(rv) = prepare_streaming_unpack_rhs(&mut self.builder, &rhs_val, &stream_lhs, loc) else {
                    continue;
                };
                let (total_w, _, four) = self.builder.node_shape(rv);
                let mut hi_cursor = total_w;
                for &part_eid in &stream_lhs.parts {
                    let pw = arena.get(part_eid).ty.bit_width().unwrap_or(1);
                    if hi_cursor < pw {
                        break;
                    }
                    let lo = hi_cursor - pw;
                    let slice =
                        self.builder.alloc_op(NetOp::Slice { hi: hi_cursor - 1, lo }, vec![rv], pw, false, four, loc);
                    self.drive_bound_lhs_continuous(
                        &arena,
                        part_eid,
                        ObjVal::Packed(slice),
                        DriverKind::ContinuousAssign,
                        loc,
                    );
                    hi_cursor = lo;
                }
                continue;
            }
            let Some(lhs_eid) = binder.bind_self(item.tree, lhs_node) else {
                self.flush_expr_diags(binder.diags);
                continue;
            };
            let lhs_ty = binder.arena.get(lhs_eid).ty.clone();
            let Some(rhs_eid) = binder.bind_assigned(item.tree, rhs_node, &lhs_ty) else {
                self.flush_expr_diags(binder.diags);
                continue;
            };
            self.flush_expr_diags(binder.diags);
            if expr_may_contain_z(&arena, rhs_eid) {
                let Some(tri_val) = self.eval_tristate_rhs(&arena, rhs_eid) else { continue };
                self.drive_bound_lhs_tristate(&arena, lhs_eid, tri_val, DriverKind::ContinuousAssign, loc);
                continue;
            }
            let Some(rhs_val) = self.eval_comb_expr(&arena, rhs_eid) else { continue };
            self.drive_bound_lhs_continuous(&arena, lhs_eid, rhs_val, DriverKind::ContinuousAssign, loc);
        }
    }

    pub(super) fn lower_net_alias(&mut self, inst_id: InstanceId, item: &sv_semantic::ElabItem) {
        let t = &self.trees[item.tree];
        let terms: Vec<NodeId> = t.children(item.node).filter(|&c| t.kind(c) != SyntaxKind::Attribute).collect();
        if terms.len() < 2 {
            self.builder.err(item.loc, "malformed 'alias' statement");
            return;
        }
        let mut arena = ExprArena::new();
        let mut eids = Vec::with_capacity(terms.len());
        {
            let mut binder =
                ExprBinder::new(self.trees, self.design, inst_id, &item.scope_prefix, &item.gen_consts, &mut arena);
            for &term in &terms {
                if let Some(eid) = binder.bind_self(item.tree, term) {
                    eids.push(eid);
                }
            }
            self.flush_expr_diags(binder.diags);
        }
        if eids.len() != terms.len() {
            return;
        }
        let Some(w0) = arena.get(eids[0]).ty.bit_width() else {
            self.builder.unsup(item.loc, "'alias' target does not resolve to a packed net");
            return;
        };
        if w0 == 0 {
            self.builder.err(item.loc, "'alias' nets must have non-zero width");
            return;
        }
        let mut resolved = Vec::with_capacity(eids.len());
        for &eid in &eids {
            let Some(wi) = arena.get(eid).ty.bit_width() else {
                self.builder.unsup(item.loc, "'alias' target does not resolve to a packed net");
                return;
            };
            if wi != w0 {
                self.builder.err(item.loc, format!("'alias' nets must have equal non-zero width (got {w0} and {wi})"));
                return;
            }
            let Some((ObjSlot::Packed(sidx), lo, bit_w)) = self.resolve_const_lhs_slice(&arena, eid, item.loc) else {
                self.builder.unsup(item.loc, "'alias' expression cannot be resolved to a constant net slice");
                return;
            };
            if bit_w != w0 || !self.slots[sidx].is_net {
                self.builder.unsup(item.loc, "'alias' requires net operands with constant slice bounds");
                return;
            }
            resolved.push((sidx, lo));
        }
        let (sidx_0, lo_0) = resolved[0];
        for &(sidx_k, lo_k) in &resolved[1..] {
            self.net_equivs.push(NetEquiv {
                sidx_a: sidx_0,
                lo_a: lo_0,
                sidx_b: sidx_k,
                lo_b: lo_k,
                width: w0,
                loc: item.loc,
            });
        }
    }

    /// Infers input vs. output port connections on source-less black-box instances (`-bbox_m`
    /// where the module declaration is absent from the source files). Any connected signal or
    /// constant bit-slice in the parent instance that has no other driver is treated as an
    /// unconstrained black-box output ([`FreeKind::Cut`]); expressions and already-driven signals
    /// are treated as black-box inputs.
    pub(super) fn stitch_sourceless_blackbox_stubs(&mut self, root_id: InstanceId) {
        let mut stubs = Vec::new();
        let mut stack = vec![root_id];
        while let Some(id) = stack.pop() {
            let inst = self.design.instance(id);
            if inst.is_blackbox_stub && self.boxed.contains(&id) {
                stubs.push(id);
            } else if !self.boxed.contains(&id) {
                for &cid in inst.children.iter().rev() {
                    stack.push(cid);
                }
            }
        }

        for child_id in stubs {
            let child = self.design.instance(child_id);
            let Some(parent_id) = child.parent else { continue };
            let def_name = child.definition.clone();
            let conns = child.port_conns.clone();
            for conn in conns {
                if conn.wildcard {
                    self.builder.unsup(
                        conn.loc,
                        format!(
                            "wildcard '.*' port connection on source-less black box '{def_name}' requires its module declaration"
                        ),
                    );
                    continue;
                }
                if conn.implicit_named {
                    let port_name = conn.port_name.as_deref().unwrap_or("");
                    if let Some(psid) = self.design.instance(parent_id).resolve_lexical(&conn.scope_prefix, port_name) {
                        if let Some(slot) = self.sym_slots.get(&psid).cloned() {
                            self.drive_undriven_stub_port_slot(&slot, conn.loc);
                        }
                    } else {
                        self.builder
                            .err(conn.loc, format!("undeclared identifier '{port_name}' in implicit port connection"));
                    }
                    continue;
                }
                if let Some((tr, nd)) = conn.expr {
                    let mut arena = ExprArena::new();
                    let eid_opt = {
                        let mut binder = ExprBinder::new(
                            self.trees,
                            self.design,
                            parent_id,
                            &conn.scope_prefix,
                            &conn.gen_consts,
                            &mut arena,
                        );
                        let out = binder.bind_self(tr, nd);
                        let diags = binder.diags;
                        self.flush_expr_diags(diags);
                        out
                    };
                    if let Some(eid) = eid_opt {
                        self.drive_undriven_stub_port_expr(&arena, eid, conn.loc);
                    }
                }
            }
        }
    }

    fn drive_undriven_stub_port_expr(&mut self, arena: &ExprArena, eid: ExprId, loc: Loc) {
        match &arena.get(eid).kind {
            ExprKind::Symbol(sid) => {
                if let Some(slot) = self.sym_slots.get(sid).cloned() {
                    self.drive_undriven_stub_port_slot(&slot, loc);
                }
            }
            ExprKind::Concat(parts) => {
                let parts = parts.clone();
                for part_eid in parts {
                    self.drive_undriven_stub_port_expr(arena, part_eid, loc);
                }
            }
            ExprKind::Member { .. }
            | ExprKind::BitSelect { .. }
            | ExprKind::PartSelect { .. }
            | ExprKind::IndexedPartSelect { .. }
            | ExprKind::ArrayIndex { .. } => {
                if let Some((slot, bit_lo, bit_w)) = self.resolve_const_lhs_slice(arena, eid, loc) {
                    if let ObjSlot::Packed(sidx) = slot {
                        if bit_w > 0 {
                            self.drive_undriven_stub_packed_slice(sidx, bit_lo, bit_lo + bit_w - 1, loc);
                        }
                    } else if bit_lo == 0 {
                        self.drive_undriven_stub_port_slot(&slot, loc);
                    }
                }
            }
            _ => {}
        }
    }

    fn drive_undriven_stub_port_slot(&mut self, slot: &ObjSlot, loc: Loc) {
        match slot {
            ObjSlot::Packed(sidx) => {
                let w = self.slots[*sidx].width;
                if w > 0 {
                    self.drive_undriven_stub_packed_slice(*sidx, 0, w - 1, loc);
                }
            }
            ObjSlot::Struct(fields) => {
                for (_, fslot) in fields {
                    self.drive_undriven_stub_port_slot(fslot, loc);
                }
            }
            ObjSlot::Elems { elems, .. } => {
                for eslot in elems {
                    self.drive_undriven_stub_port_slot(eslot, loc);
                }
            }
            ObjSlot::Memory(_) | ObjSlot::Const(_, _) => {}
        }
    }

    fn drive_undriven_stub_packed_slice(&mut self, sidx: usize, lo: u32, hi: u32, loc: Loc) {
        let slot = &self.slots[sidx];
        if lo > hi || hi >= slot.width {
            return;
        }
        if slot.free != FreeKind::Undriven || slot.init.is_some() || slot.pull.is_some() {
            return;
        }
        if slot.drivers.iter().any(|d| d.lo <= hi && lo <= d.hi) {
            return;
        }
        let w = hi - lo + 1;
        let whole = lo == 0 && hi + 1 == slot.width;
        let sig = if whole { slot.name.clone() } else { format!("{}[{hi}:{lo}]", slot.name) };
        let signed = whole && slot.signed;
        let four = slot.four_state;
        if slot.top_inout.is_some() {
            let oe_sig = format!("{sig}$stub_oe");
            let out_sig = format!("{sig}$stub_out");
            let oe_uid = self.builder.undriven.len();
            let oe_val =
                self.builder.alloc_raw(w, false, false, BuildKind::Undriven(oe_uid), Some(oe_sig.clone()), loc);
            self.builder.undriven.push(UndrivenSlice {
                signal: oe_sig,
                hi: w - 1,
                lo: 0,
                value: oe_val,
                loc,
                free: FreeKind::Cut,
            });
            let out_uid = self.builder.undriven.len();
            let out_val =
                self.builder.alloc_raw(w, signed, four, BuildKind::Undriven(out_uid), Some(out_sig.clone()), loc);
            self.builder.undriven.push(UndrivenSlice {
                signal: out_sig,
                hi: w - 1,
                lo: 0,
                value: out_val,
                loc,
                free: FreeKind::Cut,
            });
            let en = if w == 1 { TriEnable::Bit(oe_val) } else { TriEnable::Mask(oe_val) };
            self.slots[sidx].add_tristate_driver(lo, hi, out_val, en, DriverKind::BlackBoxInout, loc);
            return;
        }
        let uid = self.builder.undriven.len();
        let uval = self.builder.alloc_raw(w, signed, four, BuildKind::Undriven(uid), Some(sig.clone()), loc);
        self.builder.undriven.push(UndrivenSlice {
            signal: sig,
            hi: w - 1,
            lo: 0,
            value: uval,
            loc,
            free: FreeKind::Cut,
        });
        self.slots[sidx].add_driver(lo, hi, uval, DriverKind::ChildOutput, loc);
    }

    #[allow(clippy::too_many_arguments)]
    fn drive_lhs_expr_continuous(
        &mut self,
        inst_id: InstanceId,
        tree_idx: usize,
        lhs_node: NodeId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        rhs_val: ObjVal,
        rhs_ty: &RtlType,
        kind: DriverKind,
        loc: Loc,
    ) {
        self.check_modport_lhs_legality(inst_id, tree_idx, lhs_node, scope_prefix, loc);
        let mut arena = ExprArena::new();
        let mut binder = ExprBinder::new(self.trees, self.design, inst_id, scope_prefix, gen_consts, &mut arena);
        let Some(lhs_eid) = binder.bind_self(tree_idx, lhs_node) else {
            self.flush_expr_diags(binder.diags);
            return;
        };
        self.flush_expr_diags(binder.diags);
        let lhs_ty = arena.get(lhs_eid).ty.clone();
        let coerced = self.coerce_obj_val(rhs_val, rhs_ty, &lhs_ty, loc);
        self.drive_bound_lhs_continuous(&arena, lhs_eid, coerced, kind, loc);
    }

    pub(super) fn drive_bound_lhs_continuous(
        &mut self,
        arena: &ExprArena,
        lhs_eid: ExprId,
        rhs_val: ObjVal,
        kind: DriverKind,
        loc: Loc,
    ) {
        let lhs_expr = arena.get(lhs_eid);
        match &lhs_expr.kind {
            ExprKind::Symbol(sid) => {
                if let Some(slot) = self.sym_slots.get(sid).cloned() {
                    self.drive_obj_slot(&slot, rhs_val, kind, loc);
                }
            }
            ExprKind::Concat(parts) => {
                let Some(rv) = rhs_val.as_packed() else {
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
                    self.drive_bound_lhs_continuous(arena, part_eid, ObjVal::Packed(slice), kind, loc);
                    hi_cursor = lo;
                }
            }
            _ => {
                // Constant bit-select / part-select / member chain on a signal (`assign w[3:0] = a;`, `assign s.field = b;`)!
                if let Some((slot, bit_lo, bit_w)) = self.resolve_const_lhs_slice(arena, lhs_eid, loc) {
                    if let ObjSlot::Packed(sidx) = slot {
                        if let Some(rv) = rhs_val.as_packed() {
                            let resized = self.builder.resize_val(rv, bit_w, false, false, loc);
                            self.slots[sidx].add_driver(bit_lo, bit_lo + bit_w - 1, resized, kind, loc);
                        }
                    } else if bit_lo == 0 {
                        self.drive_obj_slot(&slot, rhs_val, kind, loc);
                    }
                } else {
                    self.builder.err(loc, "continuous assignment LHS must have constant bit/element bounds");
                }
            }
        }
    }

    fn equate_inout_slots(&mut self, child_slot: &ObjSlot, parent_slot: &ObjSlot, parent_is_net: bool, loc: Loc) {
        match (child_slot, parent_slot) {
            (ObjSlot::Packed(cs), ObjSlot::Packed(ps)) => {
                if !self.slots[*ps].is_net && !parent_is_net {
                    self.builder.err(
                        loc,
                        format!("inout port connection '{}' must be a net, not a variable", self.slots[*ps].name),
                    );
                    return;
                }
                let common_w = self.slots[*cs].width.min(self.slots[*ps].width);
                if common_w > 0 {
                    self.net_equivs.push(NetEquiv { sidx_a: *cs, lo_a: 0, sidx_b: *ps, lo_b: 0, width: common_w, loc });
                }
            }
            (ObjSlot::Struct(cf), ObjSlot::Struct(pf)) => {
                for (fname, csub) in cf {
                    if let Some((_, psub)) = pf.iter().find(|(n, _)| n == fname) {
                        self.equate_inout_slots(csub, psub, parent_is_net, loc);
                    }
                }
            }
            (ObjSlot::Elems { left: cl, right: cr, elems: ce }, ObjSlot::Elems { left: pl, right: pr, elems: pe }) => {
                // IEEE 1800-2023 §23.3.3.6: connect unpacked array ports in left-to-right element order.
                if (*cl > *cr) != (*pl > *pr) {
                    for (csub, psub) in ce.iter().zip(pe.iter().rev()) {
                        self.equate_inout_slots(csub, psub, parent_is_net, loc);
                    }
                } else {
                    for (csub, psub) in ce.iter().zip(pe.iter()) {
                        self.equate_inout_slots(csub, psub, parent_is_net, loc);
                    }
                }
            }
            _ => {
                self.builder.err(loc, "incompatible aggregate inout port connection");
            }
        }
    }

    fn equate_inout_bound_expr(&mut self, arena: &ExprArena, eid: ExprId, child_slot: &ObjSlot, loc: Loc) {
        match child_slot {
            ObjSlot::Packed(cs) => {
                let cw = self.slots[*cs].width;
                if cw > 0 {
                    self.equate_inout_bound_slice(arena, eid, *cs, 0, 0, cw, loc);
                }
            }
            ObjSlot::Struct(_) | ObjSlot::Elems { .. } => {
                let root_is_net = expr_root_symbol(arena, eid).is_some_and(|sid| is_net_symbol(self.design, sid));
                if let Some((pslot, 0, _)) = self.resolve_const_lhs_slice(arena, eid, loc) {
                    self.equate_inout_slots(child_slot, &pslot, root_is_net, loc);
                } else {
                    self.builder.err(loc, "aggregate inout port connection must resolve to a net");
                }
            }
            _ => {}
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn equate_inout_bound_slice(
        &mut self,
        arena: &ExprArena,
        eid: ExprId,
        child_sidx: usize,
        child_lo: u32,
        parent_sub_lo: u32,
        req_w: u32,
        loc: Loc,
    ) {
        if req_w == 0 {
            return;
        }
        if let ExprKind::Concat(parts) = &arena.get(eid).kind {
            let parts = parts.clone();
            let mut non_empty = Vec::with_capacity(parts.len());
            let mut total_pw = 0u32;
            for p in parts {
                if matches!(arena.get(p).kind, ExprKind::Replicate { count: 0, .. }) {
                    continue;
                }
                let Some(pw) = arena.get(p).ty.bit_width() else {
                    self.builder.err(loc, "inout concatenation element must be a packed net");
                    return;
                };
                total_pw = total_pw.saturating_add(pw);
                non_empty.push((p, pw));
            }
            let mut part_hi_end = total_pw;
            for (part_eid, pw) in non_empty {
                let part_lo_in_concat = part_hi_end - pw;
                part_hi_end = part_lo_in_concat;
                let ov_lo = part_lo_in_concat.max(parent_sub_lo);
                let ov_end = (part_lo_in_concat + pw).min(parent_sub_lo + req_w);
                if ov_lo < ov_end {
                    let sub_w = ov_end - ov_lo;
                    let c_off = ov_lo - parent_sub_lo;
                    let p_off = ov_lo - part_lo_in_concat;
                    self.equate_inout_bound_slice(arena, part_eid, child_sidx, child_lo + c_off, p_off, sub_w, loc);
                }
            }
            return;
        }

        let root_is_net = expr_root_symbol(arena, eid).is_some_and(|sid| is_net_symbol(self.design, sid));
        let Some((ObjSlot::Packed(ps), p_lo, p_w)) = self.resolve_const_lhs_slice(arena, eid, loc) else {
            self.builder.err(loc, "inout port connection must be a net, constant net slice, or net concatenation");
            return;
        };
        if !self.slots[ps].is_net && !root_is_net {
            self.builder
                .err(loc, format!("inout port connection '{}' must be a net, not a variable", self.slots[ps].name));
            return;
        }
        if parent_sub_lo >= p_w {
            return;
        }
        let common_w = req_w.min(p_w - parent_sub_lo);
        if common_w > 0 {
            self.net_equivs.push(NetEquiv {
                sidx_a: child_sidx,
                lo_a: child_lo,
                sidx_b: ps,
                lo_b: p_lo + parent_sub_lo,
                width: common_w,
                loc,
            });
        }
    }

    pub(super) fn resolve_const_lhs_slice(
        &mut self,
        arena: &ExprArena,
        eid: ExprId,
        _loc: Loc,
    ) -> Option<(ObjSlot, u32, u32)> {
        let e = arena.get(eid);
        match &e.kind {
            ExprKind::Symbol(sid) => {
                let slot = self.sym_slots.get(sid)?.clone();
                let w = e.ty.bit_width().unwrap_or(0);
                Some((slot, 0, w))
            }
            ExprKind::Member { base, field, packed_slice } => {
                let (base_slot, base_lo, _) = self.resolve_const_lhs_slice(arena, *base, _loc)?;
                if let Some((f_lo, f_w)) = *packed_slice {
                    return Some((base_slot, base_lo + f_lo, f_w));
                }
                if let ObjSlot::Struct(fields) = base_slot {
                    let (_, fslot) = fields.into_iter().find(|(n, _)| n == field)?;
                    let w = e.ty.bit_width().unwrap_or(0);
                    return Some((fslot, 0, w));
                }
                None
            }
            ExprKind::BitSelect { base, index, bounds, elem_width } => {
                let (base_slot, base_lo, base_w) = self.resolve_const_lhs_slice(arena, *base, _loc)?;
                let icv = arena.get(*index).cval.as_ref()?;
                if !icv.known() {
                    return None;
                }
                let off = sv_semantic::expr::map_bit_offset(icv.i(), *bounds, *elem_width, base_w)?;
                Some((base_slot, base_lo + off, *elem_width))
            }
            ExprKind::PartSelect { base, msb, lsb, bounds, elem_width } => {
                let (base_slot, base_lo, base_w) = self.resolve_const_lhs_slice(arena, *base, _loc)?;
                let low_idx = if bounds.0 >= bounds.1 { (*msb).min(*lsb) } else { (*msb).max(*lsb) };
                let count = (((*msb - *lsb).unsigned_abs() as u32) + 1) * (*elem_width);
                let off = sv_semantic::expr::map_bit_offset(low_idx, *bounds, *elem_width, base_w)?;
                Some((base_slot, base_lo + off, count))
            }
            ExprKind::IndexedPartSelect { base, base_idx, width, ascending, bounds, elem_width } => {
                let (base_slot, base_lo, base_w) = self.resolve_const_lhs_slice(arena, *base, _loc)?;
                let icv = arena.get(*base_idx).cval.as_ref()?;
                if !icv.known() {
                    return None;
                }
                let span = (width.saturating_sub(1)) as i128;
                let (lo_sv, hi_sv) = if *ascending { (icv.i(), icv.i() + span) } else { (icv.i() - span, icv.i()) };
                let phys_idx = if bounds.0 >= bounds.1 { lo_sv } else { hi_sv };
                let off = sv_semantic::expr::map_bit_offset(phys_idx, *bounds, *elem_width, base_w)?;
                Some((base_slot, base_lo + off, (*width) * (*elem_width)))
            }
            ExprKind::ArrayIndex { base, index, dim } => {
                let (base_slot, _, _) = self.resolve_const_lhs_slice(arena, *base, _loc)?;
                let icv = arena.get(*index).cval.as_ref()?;
                if !icv.known() {
                    return None;
                }
                let min_b = dim.0.min(dim.1);
                let max_b = dim.0.max(dim.1);
                if icv.i() < min_b || icv.i() > max_b {
                    return None;
                }
                if let ObjSlot::Elems { elems, .. } = base_slot {
                    let eslot = elems.get((icv.i() - min_b) as usize)?.clone();
                    let w = e.ty.bit_width().unwrap_or(0);
                    return Some((eslot, 0, w));
                }
                None
            }
            _ => None,
        }
    }
}
