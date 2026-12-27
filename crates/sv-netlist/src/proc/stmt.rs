//! Procedural statement execution: `if`, `case`/`casez`/`casex`/`inside`, branch
//! context merging, immediate assertions, assignments, and `return`.
//!
//! # Invariants
//!
//! - Branch merging tracks per-bit definite-assignment flags (`def_written`) for
//!   `always_comb` latch checking and runtime write-enable masks (`write_cond`) for
//!   `always_latch` synthesis.
//! - Procedural `if` and `case` muxes register [`crate::BranchMux`] metadata with
//!   their [`DecisionModifier`] (`unique`/`unique0`/`priority`) for 4-state X-propagation.

use std::rc::Rc;

use sv_semantic::expr::is_streaming_concat_node;
use sv_semantic::fx::{FxMap, FxSet};
use sv_semantic::{CVal, ExprArena, ExprKind, Int, Loc, LocalId, RtlType};
use sv_syntax::{Child, NodeId, SyntaxKind, Tree};

use crate::expr_lower::{make_oob_obj_val, mux_obj_val, prepare_streaming_unpack_rhs, ObjSlot, ObjVal};
use crate::ir::{BranchOrigin, BranchXMode, Check, CheckKind, DecisionModifier, NetOp, ValueId};
use crate::lower::{own_first_tok, subtree_preorder, DesignLowerer};

use super::async_reset::top_if_else_stmt;
use super::{
    cval_x_only_mask, cval_z_mask, extract_decision_modifier, extract_decision_modifier_from_toks, extract_stmt_label,
    is_assign_op, is_report_task_call, own_toks, ConstCasePat, ProcCtx, ProcKind, SlotWriteState, SmallBitSet,
};

impl<'a> DesignLowerer<'a> {
    pub(crate) fn exec_stmt(&mut self, tree_idx: usize, stmt: NodeId, ctx: &mut ProcCtx) {
        if ctx.is_statically_unreachable(&self.builder) {
            return;
        }
        let t = &self.trees[tree_idx];
        if ctx.env.kind.is_initial() {
            match t.kind(stmt) {
                SyntaxKind::EmptyStmt | SyntaxKind::ImportDecl | SyntaxKind::EndLabel | SyntaxKind::Instantiation => {}
                SyntaxKind::AssertStmt => self.exec_initial_assert(tree_idx, stmt, ctx),
                // Reached only in a block that writes nothing (`exec_initial_block`), where
                // the time a check runs at does not change the netlist.
                SyntaxKind::TimedStmt => {
                    for ch in t.children(stmt) {
                        if !matches!(
                            t.kind(ch),
                            SyntaxKind::Attribute | SyntaxKind::StmtLabel | SyntaxKind::TimingControl
                        ) {
                            self.exec_stmt(tree_idx, ch, ctx);
                        }
                    }
                }
                SyntaxKind::LoopStmt | SyntaxKind::DoWhileStmt => self.exec_loop_stmt(tree_idx, stmt, ctx),
                SyntaxKind::DataDecl | SyntaxKind::ParamDecl => self.exec_local_decl(tree_idx, stmt, ctx),
                SyntaxKind::TypedefDecl => self.exec_local_typedef(tree_idx, stmt, ctx),
                SyntaxKind::SeqBlock => {
                    for ch in t.children(stmt) {
                        if !matches!(
                            t.kind(ch),
                            SyntaxKind::Attribute | SyntaxKind::StmtLabel | SyntaxKind::Name | SyntaxKind::EndLabel
                        ) {
                            self.exec_stmt(tree_idx, ch, ctx);
                        }
                    }
                }
                SyntaxKind::IfStmt => {
                    self.exec_if_stmt(tree_idx, stmt, ctx);
                }
                SyntaxKind::CaseStmt => {
                    self.exec_case_stmt(tree_idx, stmt, ctx);
                }
                SyntaxKind::ExprStmt => {
                    if let Some(expr_node) =
                        t.children(stmt).find(|&c| !matches!(t.kind(c), SyntaxKind::Attribute | SyntaxKind::StmtLabel))
                    {
                        self.exec_expr_stmt(tree_idx, expr_node, ctx);
                    }
                }
                other => {
                    let loc = self.stmt_loc(tree_idx, stmt, ctx);
                    self.builder.unsup(loc, format!("unsupported statement '{other:?}' inside initial block"));
                }
            }
            return;
        }
        match t.kind(stmt) {
            SyntaxKind::EmptyStmt | SyntaxKind::ImportDecl | SyntaxKind::EndLabel | SyntaxKind::Instantiation => {}
            SyntaxKind::ConcurrentAssert => {
                let loc = self.stmt_loc(tree_idx, stmt, ctx);
                let reach = ctx.effective_reach(&mut self.builder, loc);
                if ctx.env.kind == ProcKind::Subroutine {
                    self.builder.err(loc, "concurrent assertion inside a function is illegal");
                } else if !self.call_stack.is_empty() || ctx.loop_depth > 0 {
                    let mut gen_consts = ctx.env.gen_consts.clone();
                    let mut local_decls = ctx.local_decls.clone();
                    for (lname, lbind) in &mut local_decls {
                        if lbind.cval.is_none() {
                            if let Some(cv) = ctx
                                .cur_locals
                                .get(&lbind.id)
                                .and_then(|ov| ov.as_packed())
                                .and_then(|vid| self.builder.const_cval(vid).cloned())
                            {
                                lbind.cval = Some(cv);
                            }
                        }
                        if let Some(cv) = &lbind.cval {
                            gen_consts.retain(|(k, _)| k != lname);
                            gen_consts.push((lname.clone(), cv.clone()));
                        }
                    }
                    self.proc_unrolled_asserts.push(crate::lower::UnrolledProcAssert {
                        tree_idx,
                        node: stmt,
                        inst_id: ctx.env.inst_id,
                        scope_prefix: ctx.env.scope_prefix.clone(),
                        gen_consts,
                        local_decls,
                        local_typedefs: ctx.local_typedefs.clone(),
                        local_vals: ctx.cur_locals.clone(),
                        proc_root: self.cur_proc_root.clone(),
                        loc,
                        reach,
                    });
                } else {
                    // An attempt starts only when the flow reaches the assertion (§16.14.6).
                    self.proc_assert_enables.push((ctx.env.inst_id, ctx.env.scope_prefix.clone(), loc, reach));
                }
            }
            SyntaxKind::SeqBlock => {
                let saved_decls = ctx.local_decls.clone();
                let saved_tdefs = ctx.local_typedefs.clone();
                let saved_tdef_bounds = ctx.local_typedef_bounds.clone();
                for ch in t.children(stmt) {
                    if !matches!(
                        t.kind(ch),
                        SyntaxKind::Attribute | SyntaxKind::StmtLabel | SyntaxKind::Name | SyntaxKind::EndLabel
                    ) {
                        self.exec_stmt(tree_idx, ch, ctx);
                    }
                }
                ctx.restore_scope(&self.builder, saved_decls, saved_tdefs, saved_tdef_bounds);
            }
            SyntaxKind::DataDecl | SyntaxKind::ParamDecl => {
                self.exec_local_decl(tree_idx, stmt, ctx);
            }
            SyntaxKind::TypedefDecl => {
                self.exec_local_typedef(tree_idx, stmt, ctx);
            }
            SyntaxKind::IfStmt => {
                self.exec_if_stmt(tree_idx, stmt, ctx);
            }
            SyntaxKind::CaseStmt => {
                self.exec_case_stmt(tree_idx, stmt, ctx);
            }
            SyntaxKind::LoopStmt | SyntaxKind::DoWhileStmt => {
                self.exec_loop_stmt(tree_idx, stmt, ctx);
            }
            SyntaxKind::AssertStmt => {
                self.exec_immediate_assert(tree_idx, stmt, ctx);
            }
            SyntaxKind::ReturnStmt => {
                self.exec_return_stmt(tree_idx, stmt, ctx);
            }
            SyntaxKind::JumpStmt => {
                let loc = self.stmt_loc(tree_idx, stmt, ctx);
                let reach = ctx.local_reach(&mut self.builder, loc);
                let kw = own_first_tok(t, stmt).unwrap_or("");
                if kw == "break" {
                    ctx.break_cond = self.builder.alloc_or1(ctx.break_cond, reach, loc);
                } else if kw == "continue" {
                    ctx.continue_cond = self.builder.alloc_or1(ctx.continue_cond, reach, loc);
                }
            }
            SyntaxKind::ExprStmt => {
                let stmt_label = extract_stmt_label(t, stmt);
                if let Some(expr_node) =
                    t.children(stmt).find(|&c| !matches!(t.kind(c), SyntaxKind::Attribute | SyntaxKind::StmtLabel))
                {
                    self.exec_expr_stmt_with_label(tree_idx, expr_node, stmt_label, ctx);
                }
            }
            other => {
                let loc = self.stmt_loc(tree_idx, stmt, ctx);
                self.builder.unsup(loc, format!("unsupported procedural statement '{other:?}' in RTL"));
            }
        }
    }

    fn exec_if_stmt(&mut self, tree_idx: usize, stmt: NodeId, ctx: &mut ProcCtx) {
        self.exec_if_stmt_with_mod(tree_idx, stmt, DecisionModifier::None, ctx);
    }

    fn exec_if_stmt_with_mod(
        &mut self,
        tree_idx: usize,
        stmt: NodeId,
        inherited_mod: DecisionModifier,
        ctx: &mut ProcCtx,
    ) {
        let t = &self.trees[tree_idx];
        let own_mod = extract_decision_modifier(t, stmt);
        let modifier = if own_mod != DecisionModifier::None { own_mod } else { inherited_mod };
        let kids: Vec<NodeId> =
            t.children(stmt).filter(|&c| !matches!(t.kind(c), SyntaxKind::Attribute | SyntaxKind::StmtLabel)).collect();
        let Some(&cond_node) = kids.first() else { return };
        let Some(&then_stmt) = kids.get(1) else { return };
        let else_stmt = top_if_else_stmt(t, stmt, &kids);
        let else_is_chained_if = else_stmt.is_some_and(|es| t.kind(es) == SyntaxKind::IfStmt);

        let loc = self.stmt_loc(tree_idx, cond_node, ctx);
        let Some(cond_val) = self.eval_proc_cond(tree_idx, cond_node, ctx) else { return };

        // Constant-condition fast path: take only the active branch.
        if let Some(cc) = self.builder.const_cval(cond_val).cloned() {
            if cc.known() {
                if cc.is_true() {
                    self.exec_stmt(tree_idx, then_stmt, ctx);
                } else if let Some(es) = else_stmt {
                    if else_is_chained_if {
                        self.exec_if_stmt_with_mod(tree_idx, es, modifier, ctx);
                    } else {
                        self.exec_stmt(tree_idx, es, ctx);
                    }
                }
                return;
            }
        }
        if ctx.env.kind.is_initial() {
            self.builder.unsup(loc, "non-constant 'if' condition inside initial block is not supported");
            return;
        }

        let reach = ctx.effective_reach(&mut self.builder, loc);
        let then_path = self.builder.alloc_and1(reach, cond_val, loc);
        let not_cond = self.builder.alloc_not1(cond_val, loc);
        let else_path = self.builder.alloc_and1(reach, not_cond, loc);

        let saved_path_cond = ctx.path_cond;
        let mut then_ctx = ctx.clone();
        then_ctx.path_cond = then_path;
        self.exec_stmt(tree_idx, then_stmt, &mut then_ctx);

        ctx.path_cond = else_path;
        if let Some(es) = else_stmt {
            if else_is_chained_if {
                self.exec_if_stmt_with_mod(tree_idx, es, modifier, ctx);
            } else {
                self.exec_stmt(tree_idx, es, ctx);
            }
        }

        self.merge_branch_ctxs_into(cond_val, then_ctx, ctx, else_stmt.is_some(), BranchOrigin::If, modifier, loc);
        ctx.path_cond = saved_path_cond;
    }

    fn exec_case_stmt(&mut self, tree_idx: usize, stmt: NodeId, ctx: &mut ProcCtx) {
        let t = &self.trees[tree_idx];
        let own = own_toks(t, stmt);
        let modifier = extract_decision_modifier_from_toks(&own);
        if own.contains(&"randcase") || own.contains(&"matches") {
            let loc = self.stmt_loc(tree_idx, stmt, ctx);
            self.builder.unsup(loc, "randcase / pattern-matching case statement is not supported in RTL");
            return;
        }
        let is_inside = own.contains(&"inside");
        let is_casez = own.contains(&"casez");
        let is_casex = own.contains(&"casex");

        let Some((Some(sel_node), branches, default_stmt)) = parse_case_branches(t, stmt) else {
            return;
        };
        let loc = self.stmt_loc(tree_idx, sel_node, ctx);

        // Bind selector (in IEEE 1800 section 12.5 table-wide context when not `case inside`).
        let (sel_arena, sel_eid, orig_sel_ty, case_w, case_signed, dom_w, dom_s) = if is_inside {
            let mut sa = ExprArena::new();
            let Some(se) = self.bind_in_proc(tree_idx, sel_node, ctx, &mut sa, false) else { return };
            let Some((sw, ss, _)) = sa.get(se).ty.integral_shape() else {
                self.builder.err(loc, "case selector expression must be integral or packed");
                return;
            };
            let orig_ty = sa.get(se).ty.clone();
            (sa, se, orig_ty, sw, ss, sw, ss)
        } else {
            let mut peek_arena = ExprArena::new();
            let mut peek_binder = self.make_proc_binder(ctx, &mut peek_arena);
            let d0 = peek_binder.diags.len();
            let sel_peek = peek_binder.peek_self_shape(tree_idx, sel_node);
            if peek_binder.diags.len() > d0 || sel_peek.is_none() {
                self.flush_expr_diags(peek_binder.diags);
                let mut sa = ExprArena::new();
                if self.bind_in_proc(tree_idx, sel_node, ctx, &mut sa, false).is_some() {
                    self.builder.err(loc, "case selector expression must be integral or packed");
                }
                return;
            }
            let (sw, ss, _) = sel_peek.expect("checked Some");
            let mut cw = sw;
            let mut cs = ss;
            for (pats, _) in &branches {
                for &pat_node in pats {
                    if sv_semantic::expr::ExprBinder::needs_target_type(&self.trees[tree_idx], pat_node) {
                        continue;
                    }
                    if let Some((pw, ps, _)) = peek_binder.peek_self_shape(tree_idx, pat_node) {
                        cw = cw.max(pw);
                        cs = cs && ps;
                    }
                }
            }
            let mut sa = ExprArena::new();
            let mut sb = self.make_proc_binder(ctx, &mut sa);
            let Some(se) = sb.bind_with_context(tree_idx, sel_node, cw, cs) else {
                self.flush_expr_diags(sb.diags);
                return;
            };
            self.flush_expr_diags(sb.diags);
            let mut root_e = se;
            while let ExprKind::Resize { arg, .. } | ExprKind::CastFourState { arg, .. } = sa.get(root_e).kind {
                root_e = arg;
            }
            let orig_ty = sa.get(root_e).ty.clone();
            let (dw, ds) = if orig_ty.bit_width() == Some(sw) { (sw, ss) } else { (cw, cs) };
            (sa, se, orig_ty, cw, cs, dw, ds)
        };
        let sel_ty = sel_arena.get(sel_eid).ty.clone();
        let sel_cval = sel_arena.get(sel_eid).cval.clone();
        if ctx.env.kind.is_initial() && sel_cval.as_ref().is_none_or(|c| !c.known()) {
            self.builder.unsup(loc, "non-constant 'case' selector inside initial block is not supported");
            return;
        }
        let Some(sel_val) = self.lower_in_proc(&sel_arena, sel_eid, ctx).and_then(|o| o.as_packed()) else { return };

        let base_ctx = ctx.clone();
        let orig_reach = ctx.effective_reach(&mut self.builder, loc);
        let mut unmatched = self.builder.alloc_const(CVal::new(1, false, 1), false, loc);
        let mut any_constant_exhaustive = false;
        let mut const_pats: Vec<ConstCasePat> = Vec::new();

        let mut arm_sws: Vec<FxMap<usize, Rc<SlotWriteState>>> = Vec::new();
        let mut evaluated_arms: Vec<(ValueId, ProcCtx)> = Vec::with_capacity(branches.len());

        for (pats, arm_stmt) in &branches {
            let mut arm_hit = self.builder.alloc_const(CVal::new(1, false, 0), false, loc);
            for &pat_node in pats {
                if let Some((hit, cp_opt)) = self.eval_case_item_match(
                    tree_idx,
                    pat_node,
                    sel_val,
                    &sel_ty,
                    &orig_sel_ty,
                    sel_cval.as_ref(),
                    case_w,
                    case_signed,
                    is_inside,
                    is_casez,
                    is_casex,
                    &base_ctx,
                    loc,
                ) {
                    if let Some(cp) = cp_opt {
                        const_pats.push(cp);
                    }
                    arm_hit = self.builder.alloc_or1(arm_hit, hit, loc);
                }
            }
            let take_arm = self.builder.alloc_and1(unmatched, arm_hit, loc);
            let arm_path = self.builder.alloc_and1(orig_reach, take_arm, loc);

            let mut arm_ctx = base_ctx.clone();
            arm_ctx.path_cond = arm_path;
            if !arm_ctx.is_statically_unreachable(&self.builder) {
                self.exec_stmt(tree_idx, *arm_stmt, &mut arm_ctx);
                arm_sws.push(arm_ctx.slot_writes.clone());
                evaluated_arms.push((arm_hit, arm_ctx));
                let not_hit = self.builder.alloc_not1(arm_hit, loc);
                unmatched = self.builder.alloc_and1(unmatched, not_hit, loc);
            }
        }

        if !const_pats.is_empty() {
            any_constant_exhaustive = super::is_two_state_exhaustive(dom_w, dom_s, &const_pats);
        }

        let dead_default = default_stmt.is_some()
            && any_constant_exhaustive
            && !self.config.allow_four_state_ops
            && self.config.branch_x_mode == BranchXMode::IeeeOptimistic;

        let def_ctx_opt = if let Some(def_s) = default_stmt {
            if dead_default {
                None
            } else {
                let def_path = self.builder.alloc_and1(orig_reach, unmatched, loc);
                let mut def_ctx = base_ctx.clone();
                def_ctx.path_cond = def_path;
                if !def_ctx.is_statically_unreachable(&self.builder) {
                    self.exec_stmt(tree_idx, def_s, &mut def_ctx);
                    arm_sws.push(def_ctx.slot_writes.clone());
                    Some(def_ctx)
                } else {
                    None
                }
            }
        } else {
            None
        };

        let mut accum_ctx = if let Some(def_ctx) = def_ctx_opt {
            let mut acc = def_ctx;
            for (arm_hit, arm_ctx) in evaluated_arms.into_iter().rev() {
                acc = self.merge_branch_ctxs(arm_hit, arm_ctx, acc, true, BranchOrigin::Case, modifier, loc);
            }
            acc
        } else if (default_stmt.is_some() || (any_constant_exhaustive && !sel_ty.is_four_state()))
            && !evaluated_arms.is_empty()
        {
            let (_, mut acc) = evaluated_arms.pop().expect("non-empty");
            for (arm_hit, arm_ctx) in evaluated_arms.into_iter().rev() {
                acc = self.merge_branch_ctxs(arm_hit, arm_ctx, acc, true, BranchOrigin::Case, modifier, loc);
            }
            acc
        } else if any_constant_exhaustive
            && sel_ty.is_four_state()
            && !evaluated_arms.is_empty()
            && !(ctx.env.kind.is_ff() || ctx.env.kind.is_latch() || ctx.env.kind.is_initial())
        {
            // Keep pre-case assignments in `base_ctx` so 4-state X/Z selectors follow
            // IEEE 1800-2023 §12.5, while avoiding combinational self-loops on slots that
            // had no pre-case write in `always_comb`.
            let mut acc = base_ctx.clone();
            let last_arm_ctx = &evaluated_arms.last().expect("non-empty").1;
            let mut filled_slots: FxSet<usize> = FxSet::default();
            for (&sidx, last_sw) in &last_arm_ctx.slot_writes {
                let all_arms_cover_written = arm_sws
                    .iter()
                    .all(|m| m.get(&sidx).is_some_and(|sw| !last_sw.ever_written.has_bit_not_in(&sw.def_written)));
                if !all_arms_cover_written {
                    continue;
                }
                match acc.slot_writes.get_mut(&sidx) {
                    None => {
                        acc.slot_writes.insert(sidx, Rc::clone(last_sw));
                        filled_slots.insert(sidx);
                    }
                    Some(bsw_rc) => {
                        let any_unwritten_pre = last_sw.ever_written.has_bit_not_in(&bsw_rc.def_written);
                        if any_unwritten_pre {
                            let w = self.slots[sidx].width;
                            let s = self.slots[sidx].signed;
                            let f4 = self.slots[sidx].four_state;
                            // Splice contiguous bit runs via `Slice` + `Concat` so `Slice(Concat(...))`
                            // eliminates any reference to the pre-case unwritten `slot_placeholder`.
                            let mut runs: Vec<(u32, u32, bool)> = Vec::new();
                            let mut b = 0usize;
                            while b < w as usize {
                                let take_pre = bsw_rc.def_written.get(b) || !last_sw.ever_written.get(b);
                                let lo = b as u32;
                                while b + 1 < w as usize
                                    && (bsw_rc.def_written.get(b + 1) || !last_sw.ever_written.get(b + 1)) == take_pre
                                {
                                    b += 1;
                                }
                                runs.push((lo, b as u32, take_pre));
                                b += 1;
                            }
                            let splice_runs = |builder: &mut crate::builder::NetBuilder,
                                               pre_v: ValueId,
                                               fill_v: ValueId|
                             -> ValueId {
                                if runs.len() == 1 {
                                    return if runs[0].2 { pre_v } else { fill_v };
                                }
                                // `NetOp::Concat` expects MSB-first operands.
                                let mut parts = Vec::with_capacity(runs.len());
                                for &(lo, hi, take_pre) in runs.iter().rev() {
                                    let src = if take_pre { pre_v } else { fill_v };
                                    parts.push(builder.alloc_op(
                                        NetOp::Slice { hi, lo },
                                        vec![src],
                                        hi - lo + 1,
                                        false,
                                        f4,
                                        loc,
                                    ));
                                }
                                builder.alloc_op(NetOp::Concat, parts, w, s, f4, loc)
                            };
                            let bsw = Rc::make_mut(bsw_rc);
                            bsw.cur_val = splice_runs(&mut self.builder, bsw.cur_val, last_sw.cur_val);
                            bsw.next_val = splice_runs(&mut self.builder, bsw.next_val, last_sw.next_val);
                            filled_slots.insert(sidx);
                        }
                    }
                }
            }
            if !filled_slots.is_empty() {
                fn slot_touches_any(slot: &ObjSlot, filled: &FxSet<usize>) -> bool {
                    match slot {
                        ObjSlot::Packed(sidx) => filled.contains(sidx),
                        ObjSlot::Struct(fields) => fields.iter().any(|(_, fs)| slot_touches_any(fs, filled)),
                        ObjSlot::Elems { elems, .. } => elems.iter().any(|es| slot_touches_any(es, filled)),
                        ObjSlot::Const(_, _) | ObjSlot::Memory(_) => false,
                    }
                }
                for &sid in last_arm_ctx.cur_syms.keys() {
                    if let Some(slot) = self.sym_slots.get(&sid).cloned() {
                        if slot_touches_any(&slot, &filled_slots) {
                            let refreshed = self.read_symbol_current_in_proc(&slot, &acc, loc);
                            acc.cur_syms.insert(sid, refreshed);
                        }
                    }
                }
            }
            for (arm_hit, arm_ctx) in evaluated_arms.into_iter().rev() {
                acc = self.merge_branch_ctxs(arm_hit, arm_ctx, acc, false, BranchOrigin::Case, modifier, loc);
            }
            acc
        } else {
            let mut acc = base_ctx.clone();
            for (arm_hit, arm_ctx) in evaluated_arms.into_iter().rev() {
                acc = self.merge_branch_ctxs(arm_hit, arm_ctx, acc, false, BranchOrigin::Case, modifier, loc);
            }
            acc
        };

        // Definite-assignment tracking across `case`: bit `b` is definitely assigned iff it was
        // already definitely assigned before `case`, OR (`covers_all` AND every arm assigned it).
        let covers_all = (default_stmt.is_some() || any_constant_exhaustive) && !arm_sws.is_empty();
        for (&sidx, sw_rc) in &mut accum_ctx.slot_writes {
            let w = sw_rc.def_written.len();
            let mut new_def =
                base_ctx.slot_writes.get(&sidx).map(|p| p.def_written.clone()).unwrap_or_else(|| SmallBitSet::new(w));
            if covers_all && arm_sws.iter().all(|m| m.contains_key(&sidx)) {
                let mut all_arms = arm_sws[0][&sidx].def_written.clone();
                for m in &arm_sws[1..] {
                    all_arms.intersect_with(&m[&sidx].def_written);
                }
                new_def.union_with(&all_arms);
            }
            if sw_rc.def_written != new_def {
                Rc::make_mut(sw_rc).def_written = new_def;
            }
        }

        accum_ctx.path_cond = ctx.path_cond;
        *ctx = accum_ctx;
    }

    #[allow(clippy::too_many_arguments)]
    fn eval_case_item_match(
        &mut self,
        tree_idx: usize,
        pat_node: NodeId,
        sel_val: ValueId,
        sel_ty: &RtlType,
        orig_sel_ty: &RtlType,
        sel_cval: Option<&CVal>,
        case_w: u32,
        case_signed: bool,
        is_inside: bool,
        is_casez: bool,
        is_casex: bool,
        ctx: &ProcCtx,
        loc: Loc,
    ) -> Option<(ValueId, Option<ConstCasePat>)> {
        let t = &self.trees[tree_idx];
        let (sw, ss, sf) = sel_ty.integral_shape()?;

        if is_inside && t.kind(pat_node) == SyntaxKind::OpenRange {
            let kids: Vec<NodeId> = t.children(pat_node).filter(|&c| t.kind(c) != SyntaxKind::Attribute).collect();
            if kids.len() == 2 {
                let lo_pat = sv_semantic::expr::ExprBinder::needs_target_type(t, kids[0]);
                let hi_pat = sv_semantic::expr::ExprBinder::needs_target_type(t, kids[1]);
                let (cw, cs) = {
                    let mut peek_arena = ExprArena::new();
                    let mut pb = self.make_proc_binder(ctx, &mut peek_arena);
                    let lsh = if lo_pat {
                        (sw, ss, sf)
                    } else {
                        pb.peek_self_shape(tree_idx, kids[0]).unwrap_or((sw, ss, sf))
                    };
                    let hsh = if hi_pat {
                        (sw, ss, sf)
                    } else {
                        pb.peek_self_shape(tree_idx, kids[1]).unwrap_or((sw, ss, sf))
                    };
                    (sw.max(lsh.0).max(hsh.0), ss && lsh.1 && hsh.1)
                };
                let mut arena = ExprArena::new();
                let (lo_e, hi_e) = {
                    let mut binder = self.make_proc_binder(ctx, &mut arena);
                    let le = if lo_pat {
                        binder.bind_assigned(tree_idx, kids[0], orig_sel_ty)
                    } else {
                        binder.bind_with_context(tree_idx, kids[0], cw, cs)
                    };
                    let he = if hi_pat {
                        binder.bind_assigned(tree_idx, kids[1], orig_sel_ty)
                    } else {
                        binder.bind_with_context(tree_idx, kids[1], cw, cs)
                    };
                    self.flush_expr_diags(binder.diags);
                    (le?, he?)
                };
                let ls = arena.get(lo_e).ty.is_signed();
                let lf = arena.get(lo_e).ty.is_four_state();
                let hs = arena.get(hi_e).ty.is_signed();
                let hf = arena.get(hi_e).ty.is_four_state();
                let lo_cval = arena.get(lo_e).cval.clone();
                let hi_cval = arena.get(hi_e).cval.clone();
                let lo_v = self.lower_in_proc(&arena, lo_e, ctx)?.as_packed()?;
                let hi_v = self.lower_in_proc(&arena, hi_e, ctx)?.as_packed()?;
                let eff_cs = ss && ls && hs;
                let f4 = sf || lf || hf;
                let s_ext = self.builder.resize_val(sel_val, cw, eff_cs, eff_cs, loc);
                let lo_ext = self.builder.resize_val(lo_v, cw, eff_cs, eff_cs, loc);
                let hi_ext = self.builder.resize_val(hi_v, cw, eff_cs, eff_cs, loc);
                let cmp = if eff_cs { NetOp::SLe } else { NetOp::ULe };
                let ge = self.builder.alloc_op(cmp.clone(), vec![lo_ext, s_ext], 1, false, f4, loc);
                let le = self.builder.alloc_op(cmp, vec![s_ext, hi_ext], 1, false, f4, loc);
                let cp = match (lo_cval, hi_cval) {
                    (Some(lc), Some(hc)) if lc.known() && hc.known() => {
                        Some(ConstCasePat::Range { lo: lc.cast(cw, eff_cs), hi: hc.cast(cw, eff_cs), cw, cs: eff_cs })
                    }
                    _ => None,
                };
                return Some((self.builder.alloc_and1(ge, le, loc), cp));
            }
        }

        let is_pat = sv_semantic::expr::ExprBinder::needs_target_type(&self.trees[tree_idx], pat_node);
        let (cw, cs) = if is_inside {
            if is_pat {
                (sw, ss)
            } else {
                let mut peek_arena = ExprArena::new();
                let mut pb = self.make_proc_binder(ctx, &mut peek_arena);
                let psh = pb.peek_self_shape(tree_idx, pat_node).unwrap_or((sw, ss, sf));
                (sw.max(psh.0), ss && psh.1)
            }
        } else {
            (case_w, case_signed)
        };

        let mut arena = ExprArena::new();
        let pat_e = {
            let mut binder = self.make_proc_binder(ctx, &mut arena);
            let r = if is_pat {
                binder.bind_assigned(tree_idx, pat_node, orig_sel_ty)
            } else {
                binder.bind_with_context(tree_idx, pat_node, cw, cs)
            };
            self.flush_expr_diags(binder.diags);
            r?
        };
        let ps = arena.get(pat_e).ty.is_signed();
        let pf = arena.get(pat_e).ty.is_four_state();
        let eff_cs = ss && ps;
        let pat_cval = arena.get(pat_e).cval.clone().map(|c| c.cast(cw, eff_cs));
        let sel_cval_ext = sel_cval.map(|c| c.cast(cw, eff_cs));

        // `case (...) inside`: asymmetric wildcard equality (`==?`), only RHS `x`/`z`/`?` are wildcards.
        if is_inside {
            if let Some(pat) = &pat_cval {
                if !pat.known() {
                    let s_ext = self.builder.resize_val(sel_val, cw, eff_cs, eff_cs, loc);
                    let hit = self.builder.alloc_op(NetOp::WildEq { rhs: pat.clone() }, vec![s_ext], 1, false, sf, loc);
                    let cp = ConstCasePat::Wild { val: pat.clone(), wild_mask: pat.u.clone(), cw, cs: eff_cs };
                    return Some((hit, Some(cp)));
                }
            }
            let pat_v = self.lower_in_proc(&arena, pat_e, ctx)?.as_packed()?;
            let s_ext = self.builder.resize_val(sel_val, cw, eff_cs, eff_cs, loc);
            let p_ext = self.builder.resize_val(pat_v, cw, eff_cs, eff_cs, loc);
            let hit = self.builder.alloc_op(NetOp::Eq, vec![s_ext, p_ext], 1, false, sf || pf, loc);
            let cp = pat_cval.filter(|c| c.known()).map(|val| ConstCasePat::Exact { val, cw, cs: eff_cs });
            return Some((hit, cp));
        }

        // `casez`: ONLY `z`/`?` bits (`cval_z_mask`) are wildcards, symmetric across constant `sel` and `pat`.
        if is_casez && !is_casex {
            let pat_z = pat_cval.as_ref().map(cval_z_mask).unwrap_or_else(|| Int::from(0));
            let sel_z = sel_cval_ext.as_ref().map(cval_z_mask).unwrap_or_else(|| Int::from(0));
            let wild_z = pat_z.or(&sel_z).trunc(cw.max(1), false);
            let keep_mask = wild_z.not().trunc(cw.max(1), false);
            let pat_x_nonwild =
                pat_cval.as_ref().map(|p| cval_x_only_mask(p).and(&keep_mask)).unwrap_or_else(|| Int::from(0));
            let sel_x_nonwild =
                sel_cval_ext.as_ref().map(|s| cval_x_only_mask(s).and(&keep_mask)).unwrap_or_else(|| Int::from(0));
            let has_nonwild_x = !pat_x_nonwild.is_zero() || !sel_x_nonwild.is_zero();

            if !self.config.allow_four_state_ops {
                if has_nonwild_x {
                    let zero = self.builder.alloc_const(CVal::new(1, false, 0), false, loc);
                    return Some((zero, None));
                }
                if !wild_z.is_zero() {
                    if let Some(pat) = &pat_cval {
                        let s_ext = self.builder.resize_val(sel_val, cw, eff_cs, eff_cs, loc);
                        let eff_pat = CVal::four(cw, eff_cs, pat.bits_v().or(&wild_z), wild_z.clone());
                        let hit = self.builder.alloc_op(NetOp::WildEq { rhs: eff_pat }, vec![s_ext], 1, false, sf, loc);
                        let cp = sel_z.is_zero().then(|| ConstCasePat::Wild {
                            val: pat.clone(),
                            wild_mask: wild_z,
                            cw,
                            cs: eff_cs,
                        });
                        return Some((hit, cp));
                    }
                    let pat_v = self.lower_in_proc(&arena, pat_e, ctx)?.as_packed()?;
                    let p_ext = self.builder.resize_val(pat_v, cw, eff_cs, eff_cs, loc);
                    let sel = sel_cval_ext.as_ref().expect("wild_z non-zero requires constant sel or pat");
                    let eff_sel = CVal::four(cw, eff_cs, sel.bits_v().or(&wild_z), wild_z);
                    let hit = self.builder.alloc_op(NetOp::WildEq { rhs: eff_sel }, vec![p_ext], 1, false, pf, loc);
                    return Some((hit, None));
                }
            } else {
                let pat_v = self.lower_in_proc(&arena, pat_e, ctx)?.as_packed()?;
                let s_ext = self.builder.resize_val(sel_val, cw, eff_cs, eff_cs, loc);
                let p_ext = self.builder.resize_val(pat_v, cw, eff_cs, eff_cs, loc);
                let hit = self.emit_symmetric_case_wild_eq(s_ext, p_ext, cw, sf, pf, &wild_z, &keep_mask, false, loc);
                let cp = if has_nonwild_x {
                    None
                } else {
                    pat_cval.map(|val| {
                        if wild_z.is_zero() {
                            ConstCasePat::Exact { val, cw, cs: eff_cs }
                        } else {
                            ConstCasePat::Wild { val, wild_mask: wild_z, cw, cs: eff_cs }
                        }
                    })
                };
                return Some((hit, cp));
            }
        }

        // `casex`: both `x` and `z`/`?` (`cval.u`) are wildcards, symmetric across constant `sel` and `pat`.
        if is_casex {
            let pat_w = pat_cval.as_ref().map(|p| p.u.clone()).unwrap_or_else(|| Int::from(0));
            let sel_w = sel_cval_ext.as_ref().map(|s| s.u.clone()).unwrap_or_else(|| Int::from(0));
            let wild = pat_w.or(&sel_w).trunc(cw.max(1), false);
            if !self.config.allow_four_state_ops {
                if !wild.is_zero() {
                    if let Some(pat) = &pat_cval {
                        let s_ext = self.builder.resize_val(sel_val, cw, eff_cs, eff_cs, loc);
                        let eff_pat = CVal::four(cw, eff_cs, pat.bits_v().or(&wild), wild.clone());
                        let hit = self.builder.alloc_op(NetOp::WildEq { rhs: eff_pat }, vec![s_ext], 1, false, sf, loc);
                        let cp = sel_w.is_zero().then(|| ConstCasePat::Wild {
                            val: pat.clone(),
                            wild_mask: wild,
                            cw,
                            cs: eff_cs,
                        });
                        return Some((hit, cp));
                    }
                    let pat_v = self.lower_in_proc(&arena, pat_e, ctx)?.as_packed()?;
                    let p_ext = self.builder.resize_val(pat_v, cw, eff_cs, eff_cs, loc);
                    let sel = sel_cval_ext.as_ref().expect("wild non-zero requires constant sel or pat");
                    let eff_sel = CVal::four(cw, eff_cs, sel.bits_v().or(&wild), wild);
                    let hit = self.builder.alloc_op(NetOp::WildEq { rhs: eff_sel }, vec![p_ext], 1, false, pf, loc);
                    return Some((hit, None));
                }
            } else {
                let pat_v = self.lower_in_proc(&arena, pat_e, ctx)?.as_packed()?;
                let s_ext = self.builder.resize_val(sel_val, cw, eff_cs, eff_cs, loc);
                let p_ext = self.builder.resize_val(pat_v, cw, eff_cs, eff_cs, loc);
                let keep_mask = wild.not().trunc(cw.max(1), false);
                let hit = self.emit_symmetric_case_wild_eq(s_ext, p_ext, cw, sf, pf, &wild, &keep_mask, true, loc);
                let cp = pat_cval.map(|val| {
                    if wild.is_zero() {
                        ConstCasePat::Exact { val, cw, cs: eff_cs }
                    } else {
                        ConstCasePat::Wild { val, wild_mask: wild, cw, cs: eff_cs }
                    }
                });
                return Some((hit, cp));
            }
        }

        // Plain `case` (or `casez`/`casex` in 2-state mode with zero wildcards/unknowns).
        let xprop_case = self.config.branch_x_mode != BranchXMode::IeeeOptimistic;
        if !self.config.allow_four_state_ops && !xprop_case {
            let pat_has_unk = pat_cval.as_ref().is_some_and(|p| !p.known());
            let sel_has_unk = sel_cval_ext.as_ref().is_some_and(|s| !s.known());
            if pat_has_unk || sel_has_unk {
                let eq = match (&sel_cval_ext, &pat_cval) {
                    (Some(sc), Some(pc)) => sc == pc,
                    _ => false,
                };
                let hit = self.builder.alloc_const(CVal::new(1, false, i128::from(eq)), false, loc);
                return Some((hit, None));
            }
        }

        let pat_v = self.lower_in_proc(&arena, pat_e, ctx)?.as_packed()?;
        let s_ext = self.builder.resize_val(sel_val, cw, eff_cs, eff_cs, loc);
        let p_ext = self.builder.resize_val(pat_v, cw, eff_cs, eff_cs, loc);
        let use_case_eq = self.config.allow_four_state_ops && !xprop_case;
        let cmp_op = if use_case_eq { NetOp::CaseEq } else { NetOp::Eq };
        let out_four = if use_case_eq { false } else { sf || pf };
        let hit = self.builder.alloc_op(cmp_op, vec![s_ext, p_ext], 1, false, out_four, loc);
        let cp = pat_cval.filter(|c| c.known()).map(|val| ConstCasePat::Exact { val, cw, cs: eff_cs });
        Some((hit, cp))
    }

    /// Emits exact IEEE 1800-2023 §12.5.1 symmetric 4-state `casez` / `casex` comparison:
    /// bit positions where either operand has `Z` (`casez`) or `X`/`Z` (`casex`) act as
    /// don't-cares at runtime, and all remaining bit positions compare via exact 4-state `===`.
    #[allow(clippy::too_many_arguments)]
    fn emit_symmetric_case_wild_eq(
        &mut self,
        s_ext: ValueId,
        p_ext: ValueId,
        cw: u32,
        sf: bool,
        pf: bool,
        static_wild: &Int,
        keep_mask: &Int,
        is_casex: bool,
        loc: Loc,
    ) -> ValueId {
        let s_cv = self.builder.const_cval(s_ext).cloned();
        let p_cv = self.builder.const_cval(p_ext).cloned();
        let s_is_const = s_cv.is_some();
        let p_is_const = p_cv.is_some();
        let s_dyn_4 = sf && !s_is_const;
        let p_dyn_4 = pf && !p_is_const;

        let mut eff_wild = static_wild.clone();
        if let Some(sc) = &s_cv {
            let w = if is_casex { sc.u.clone() } else { cval_z_mask(sc) };
            eff_wild = eff_wild.or(&w).trunc(cw.max(1), false);
        }
        if let Some(pc) = &p_cv {
            let w = if is_casex { pc.u.clone() } else { cval_z_mask(pc) };
            eff_wild = eff_wild.or(&w).trunc(cw.max(1), false);
        }
        let eff_keep =
            if eff_wild == *static_wild { keep_mask.clone() } else { eff_wild.not().trunc(cw.max(1), false) };

        // Fast path when neither operand can carry runtime unknown bits.
        if !s_dyn_4 && !p_dyn_4 {
            return if !eff_wild.is_zero() {
                let keep_c = self.builder.alloc_const(CVal::four(cw, false, eff_keep, Int::from(0)), false, loc);
                let lhs_m = self.builder.alloc_op(NetOp::And, vec![s_ext, keep_c], cw, false, sf, loc);
                let rhs_m = self.builder.alloc_op(NetOp::And, vec![p_ext, keep_c], cw, false, pf, loc);
                self.builder.alloc_op(NetOp::CaseEq, vec![lhs_m, rhs_m], 1, false, false, loc)
            } else {
                self.builder.alloc_op(NetOp::CaseEq, vec![s_ext, p_ext], 1, false, false, loc)
            };
        }

        let one_int = Int::from(1);
        let c_z1 = (!is_casex).then(|| self.builder.alloc_const(CVal::all_z(1, false), true, loc));
        let mut acc: Option<ValueId> = None;
        for bit in 0..cw {
            if !eff_wild.shr(bit).and(&one_int).is_zero() {
                continue;
            }
            let s_i = if cw == 1 {
                s_ext
            } else {
                self.builder.alloc_op(NetOp::Slice { hi: bit, lo: bit }, vec![s_ext], 1, false, sf, loc)
            };
            let p_i = if cw == 1 {
                p_ext
            } else {
                self.builder.alloc_op(NetOp::Slice { hi: bit, lo: bit }, vec![p_ext], 1, false, pf, loc)
            };
            let exact_i = self.builder.alloc_op(NetOp::CaseEq, vec![s_i, p_i], 1, false, false, loc);
            let mut bit_match = exact_i;
            if s_dyn_4 {
                let s_wild = if is_casex {
                    self.builder.alloc_op(NetOp::IsUnknown, vec![s_i], 1, false, false, loc)
                } else {
                    self.builder.alloc_op(NetOp::CaseEq, vec![s_i, c_z1.expect("z const")], 1, false, false, loc)
                };
                bit_match = self.builder.alloc_op(NetOp::Or, vec![bit_match, s_wild], 1, false, false, loc);
            }
            if p_dyn_4 {
                let p_wild = if is_casex {
                    self.builder.alloc_op(NetOp::IsUnknown, vec![p_i], 1, false, false, loc)
                } else {
                    self.builder.alloc_op(NetOp::CaseEq, vec![p_i, c_z1.expect("z const")], 1, false, false, loc)
                };
                bit_match = self.builder.alloc_op(NetOp::Or, vec![bit_match, p_wild], 1, false, false, loc);
            }
            acc = Some(match acc {
                None => bit_match,
                Some(prev) => self.builder.alloc_op(NetOp::And, vec![prev, bit_match], 1, false, false, loc),
            });
        }
        acc.unwrap_or_else(|| self.builder.alloc_const(CVal::new(1, false, 1), false, loc))
    }

    #[allow(clippy::too_many_arguments)]
    pub(crate) fn merge_branch_ctxs(
        &mut self,
        cond: ValueId,
        then_ctx: ProcCtx,
        mut else_ctx: ProcCtx,
        has_explicit_else: bool,
        origin: BranchOrigin,
        modifier: DecisionModifier,
        loc: Loc,
    ) -> ProcCtx {
        self.merge_branch_ctxs_into(cond, then_ctx, &mut else_ctx, has_explicit_else, origin, modifier, loc);
        else_ctx
    }

    #[allow(clippy::too_many_arguments)]
    pub(crate) fn merge_branch_ctxs_into(
        &mut self,
        cond: ValueId,
        then_ctx: ProcCtx,
        merged: &mut ProcCtx,
        has_explicit_else: bool,
        origin: BranchOrigin,
        modifier: DecisionModifier,
        loc: Loc,
    ) {
        let _ = has_explicit_else;
        if then_ctx.returned_cond != merged.returned_cond {
            merged.returned_cond = self.builder.alloc_op(
                NetOp::Mux,
                vec![cond, then_ctx.returned_cond, merged.returned_cond],
                1,
                false,
                false,
                loc,
            );
        }
        if then_ctx.break_cond != merged.break_cond {
            merged.break_cond = self.builder.alloc_op(
                NetOp::Mux,
                vec![cond, then_ctx.break_cond, merged.break_cond],
                1,
                false,
                false,
                loc,
            );
        }
        if then_ctx.continue_cond != merged.continue_cond {
            merged.continue_cond = self.builder.alloc_op(
                NetOp::Mux,
                vec![cond, then_ctx.continue_cond, merged.continue_cond],
                1,
                false,
                false,
                loc,
            );
        }

        // Merge local variables present in both branches in O(L) without linear scans.
        if !then_ctx.cur_locals.is_empty() && !merged.cur_locals.is_empty() {
            let mut lid_ty: FxMap<LocalId, RtlType> = FxMap::default();
            lid_ty.reserve(merged.local_decls.len());
            for lb in merged.local_decls.values() {
                lid_ty.entry(lb.id).or_insert_with(|| lb.ty.clone());
            }
            let mut merged_any = false;
            for (lid, t_ov) in then_ctx.cur_locals {
                if let Some(e_ov) = merged.cur_locals.remove(&lid) {
                    let ty = lid_ty.get(&lid).unwrap_or(&RtlType::Void);
                    let mv = mux_obj_val(&mut self.builder, cond, t_ov, e_ov, ty, Some((origin, modifier)), loc);
                    merged.cur_locals.insert(lid, mv);
                    merged_any = true;
                }
            }
            if merged_any {
                for lb in merged.local_decls.values_mut() {
                    if let Some(ov) = merged.cur_locals.get(&lb.id) {
                        lb.cval = ov.as_packed().and_then(|v| self.builder.const_cval(v).cloned());
                    }
                }
            }
        }

        // Merge module symbol blocking-read maps (`cur_syms`) in O(S) without linear scans.
        if !then_ctx.cur_syms.is_empty() || !merged.cur_syms.is_empty() {
            let mut else_syms = std::mem::take(&mut merged.cur_syms);
            merged.cur_syms.reserve(then_ctx.cur_syms.len().max(else_syms.len()));
            for (sid, t_ov) in then_ctx.cur_syms {
                if let Some(e_ov) = else_syms.remove(&sid) {
                    if !self.sym_slots.contains_key(&sid) {
                        continue;
                    }
                    let ty = &self.design.symbol(sid).ty;
                    let mv = mux_obj_val(&mut self.builder, cond, t_ov, e_ov, ty, Some((origin, modifier)), loc);
                    merged.cur_syms.insert(sid, mv);
                } else if let Some(slot) = self.sym_slots.get(&sid).cloned() {
                    let e_ov = self.read_slot_obj(&slot, loc);
                    let ty = &self.design.symbol(sid).ty;
                    let mv = mux_obj_val(&mut self.builder, cond, t_ov, e_ov, ty, Some((origin, modifier)), loc);
                    merged.cur_syms.insert(sid, mv);
                }
            }
            for (sid, e_ov) in else_syms {
                if let Some(slot) = self.sym_slots.get(&sid).cloned() {
                    let t_ov = self.read_slot_obj(&slot, loc);
                    let ty = &self.design.symbol(sid).ty;
                    let mv = mux_obj_val(&mut self.builder, cond, t_ov, e_ov, ty, Some((origin, modifier)), loc);
                    merged.cur_syms.insert(sid, mv);
                }
            }
        }

        // Merge per-slot writes (`slot_writes`) in O(K), skipping untouched shared slots in O(1) via `Rc::ptr_eq`
        // unless 4-state `Mux(cond, t, t)` must be preserved (`BranchXMode::XMerge` / `allow_four_state_ops`).
        if !then_ctx.slot_writes.is_empty() || !merged.slot_writes.is_empty() {
            let track_wc = merged.env.kind.tracks_write_cond();
            let preserve_mux = self.builder.preserve_four_state_mux && self.builder.node_shape(cond).2;
            let mut else_slots = std::mem::take(&mut merged.slot_writes);
            merged.slot_writes.reserve(then_ctx.slot_writes.len().max(else_slots.len()));
            let mut zero1_cache: Option<ValueId> = None;

            for (sidx, t_rc) in then_ctx.slot_writes {
                if let Some(e_rc) = else_slots.remove(&sidx) {
                    if !preserve_mux && Rc::ptr_eq(&t_rc, &e_rc) {
                        merged.slot_writes.insert(sidx, e_rc);
                        continue;
                    }
                    let sw = self.merge_slot_write_state(
                        sidx,
                        cond,
                        Some(&t_rc),
                        Some(&e_rc),
                        track_wc,
                        origin,
                        modifier,
                        loc,
                        &mut zero1_cache,
                    );
                    merged.slot_writes.insert(sidx, Rc::new(sw));
                } else {
                    let sw = self.merge_slot_write_state(
                        sidx,
                        cond,
                        Some(&t_rc),
                        None,
                        track_wc,
                        origin,
                        modifier,
                        loc,
                        &mut zero1_cache,
                    );
                    merged.slot_writes.insert(sidx, Rc::new(sw));
                }
            }
            for (sidx, e_rc) in else_slots {
                let sw = self.merge_slot_write_state(
                    sidx,
                    cond,
                    None,
                    Some(&e_rc),
                    track_wc,
                    origin,
                    modifier,
                    loc,
                    &mut zero1_cache,
                );
                merged.slot_writes.insert(sidx, Rc::new(sw));
            }
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn merge_slot_write_state(
        &mut self,
        sidx: usize,
        cond: ValueId,
        t_sw: Option<&SlotWriteState>,
        e_sw: Option<&SlotWriteState>,
        track_wc: bool,
        origin: BranchOrigin,
        modifier: DecisionModifier,
        loc: Loc,
        zero1_cache: &mut Option<ValueId>,
    ) -> SlotWriteState {
        let w = self.slots[sidx].width;
        let s = self.slots[sidx].signed;
        let four = self.slots[sidx].four_state;
        let def_v = self.slot_placeholders[sidx];

        let first_loc = t_sw.or(e_sw).map_or(loc, |x| x.first_loc);
        let has_blocking = t_sw.is_some_and(|x| x.has_blocking) || e_sw.is_some_and(|x| x.has_blocking);
        let has_nba = t_sw.is_some_and(|x| x.has_nba) || e_sw.is_some_and(|x| x.has_nba);

        let t_cur = t_sw.map_or(def_v, |x| x.cur_val);
        let e_cur = e_sw.map_or(def_v, |x| x.cur_val);
        let m_cur = self.builder.alloc_op(NetOp::Mux, vec![cond, t_cur, e_cur], w, s, four, loc);
        self.builder.record_branch_mux(m_cur, origin, modifier, loc);

        let t_nxt = t_sw.map_or(def_v, |x| x.next_val);
        let e_nxt = e_sw.map_or(def_v, |x| x.next_val);
        let m_nxt = self.builder.alloc_op(NetOp::Mux, vec![cond, t_nxt, e_nxt], w, s, four, loc);
        self.builder.record_branch_mux(m_nxt, origin, modifier, loc);

        let (ever, def) = match (t_sw, e_sw) {
            (Some(t), Some(e)) => (
                SmallBitSet::union(&t.ever_written, &e.ever_written),
                SmallBitSet::intersect(&t.def_written, &e.def_written),
            ),
            (Some(t), None) => (t.ever_written.clone(), SmallBitSet::new(w as usize)),
            (None, Some(e)) => (e.ever_written.clone(), SmallBitSet::new(w as usize)),
            (None, None) => (SmallBitSet::new(w as usize), SmallBitSet::new(w as usize)),
        };

        let wcond = if track_wc {
            let zero1 =
                *zero1_cache.get_or_insert_with(|| self.builder.alloc_const(CVal::new(1, false, 0), false, loc));
            let mut out = vec![zero1; w as usize];
            // Bits written together share their write condition: one node for each
            // distinct pair, none where both branches agree. A wide signal written a
            // field at a time would otherwise get a node for every bit at every `if`.
            let mut shared: FxMap<(ValueId, ValueId), ValueId> = FxMap::default();
            for (b, slot_wc) in out.iter_mut().enumerate() {
                let twc = t_sw.map_or(zero1, |x| x.write_cond[b]);
                let ewc = e_sw.map_or(zero1, |x| x.write_cond[b]);
                *slot_wc = if twc == ewc {
                    twc
                } else {
                    *shared.entry((twc, ewc)).or_insert_with(|| {
                        self.builder.alloc_op(NetOp::Mux, vec![cond, twc, ewc], 1, false, false, loc)
                    })
                };
            }
            out
        } else {
            Vec::new()
        };

        SlotWriteState {
            cur_val: m_cur,
            next_val: m_nxt,
            ever_written: ever,
            def_written: def,
            write_cond: wcond,
            first_loc,
            has_blocking,
            has_nba,
        }
    }

    fn exec_immediate_assert(&mut self, tree_idx: usize, stmt: NodeId, ctx: &mut ProcCtx) {
        let t = &self.trees[tree_idx];
        let loc = self.stmt_loc(tree_idx, stmt, ctx);
        let label = extract_stmt_label(t, stmt);
        let own = own_toks(t, stmt);
        let kind = if own.contains(&"assume") {
            CheckKind::Assume
        } else if own.contains(&"cover") {
            CheckKind::Cover
        } else {
            CheckKind::Assert
        };
        let Some(cond_node) =
            t.children(stmt).find(|&c| !matches!(t.kind(c), SyntaxKind::Attribute | SyntaxKind::StmtLabel))
        else {
            return;
        };
        let Some(expr_val) = self.eval_proc_cond(tree_idx, cond_node, ctx) else { return };
        let enable = ctx.effective_reach(&mut self.builder, loc);
        self.push_check(
            ctx.env.inst_id,
            &ctx.env.scope_prefix,
            Check { kind, label, immediate: true, enable, expr: expr_val, clock: ctx.env.active_clock, loc },
        );
    }

    /// An immediate assertion in an `initial` block is a check at time zero. One over
    /// constants (the usual parameter check) is decided here: true adds nothing to the
    /// netlist, false is an error unless its action only warns. One over signals is not
    /// modeled.
    fn exec_initial_assert(&mut self, tree_idx: usize, stmt: NodeId, ctx: &mut ProcCtx) {
        let t = &self.trees[tree_idx];
        let loc = self.stmt_loc(tree_idx, stmt, ctx);
        let own = own_toks(t, stmt);
        let Some(cond_node) =
            t.children(stmt).find(|&c| !matches!(t.kind(c), SyntaxKind::Attribute | SyntaxKind::StmtLabel))
        else {
            return;
        };
        let diags_before = self.builder.diags.len();
        let cond = self.eval_proc_cond(tree_idx, cond_node, ctx);
        if self.config.skip_initial_checks && cond.is_none_or(|c| self.builder.const_cval(c).is_none()) {
            // Left out on request, along with anything its condition could not lower.
            self.builder.diags.truncate(diags_before);
            return;
        }
        let Some(cond) = cond else { return };
        match self.builder.const_cval(cond) {
            Some(c) if c.known() && c.is_true() => {}
            Some(c) if c.known() => {
                if own.contains(&"cover") {
                    return;
                }
                // `else $warning(...)` or `else $info(...)` reports and carries on.
                let mut tasks = subtree_preorder(t, stmt)
                    .into_iter()
                    .filter(|&n| t.kind(n) == SyntaxKind::NameExpr)
                    .map(|n| t.bare_text(n).trim().to_string())
                    .filter(|name| name.starts_with('$'));
                let only_warns = t.child(stmt, SyntaxKind::ElseClause).is_some()
                    && tasks.all(|name| !matches!(name.as_str(), "$error" | "$fatal"));
                if !only_warns {
                    let what = if own.contains(&"assume") { "assumption" } else { "assertion" };
                    self.builder.err(loc, format!("immediate {what} in initial block is false"));
                }
            }
            _ => self
                .builder
                .unsup(loc, "immediate assertion on a non-constant value inside initial block is not supported"),
        }
    }

    /// Whether the statement can only check and report: assertions, the display and
    /// severity tasks, and the blocks, branches, loops and delays around them.
    pub(crate) fn is_check_only(&self, tree_idx: usize, root: NodeId) -> bool {
        let t = &self.trees[tree_idx];
        subtree_preorder(t, root).into_iter().all(|n| match t.kind(n) {
            SyntaxKind::ExprStmt => t
                .children(n)
                .find(|&c| !matches!(t.kind(c), SyntaxKind::Attribute | SyntaxKind::StmtLabel))
                .is_none_or(|e| is_report_task_call(t, e)),
            SyntaxKind::WaitStmt
            | SyntaxKind::EventTrigger
            | SyntaxKind::TimedExpr
            | SyntaxKind::DataDecl
            | SyntaxKind::CaseStmt => false,
            _ => true,
        })
    }

    fn exec_return_stmt(&mut self, tree_idx: usize, stmt: NodeId, ctx: &mut ProcCtx) {
        let t = &self.trees[tree_idx];
        let loc = self.stmt_loc(tree_idx, stmt, ctx);
        let expr_opt = t.children(stmt).find(|&c| t.kind(c) != SyntaxKind::Attribute);
        if let (Some(ret_expr), Some((ret_lid, ret_ty))) = (expr_opt, ctx.env.ret_local.clone()) {
            let mut arena = ExprArena::new();
            let mut binder = self.make_proc_binder(ctx, &mut arena);
            let eid_opt = binder.bind_assigned(tree_idx, ret_expr, &ret_ty);
            self.flush_expr_diags(binder.diags);
            if let Some(eid) = eid_opt {
                if let Some(val) = self.lower_in_proc(&arena, eid, ctx) {
                    let reach = ctx.local_reach(&mut self.builder, loc);
                    let prev = ctx
                        .cur_locals
                        .get(&ret_lid)
                        .cloned()
                        .unwrap_or_else(|| make_oob_obj_val(&mut self.builder, &ret_ty, loc));
                    let updated = mux_obj_val(&mut self.builder, reach, val, prev, &ret_ty, None, loc);
                    ctx.cur_locals.insert(ret_lid, updated);
                }
            }
        }
        let reach = ctx.local_reach(&mut self.builder, loc);
        ctx.returned_cond = self.builder.alloc_or1(ctx.returned_cond, reach, loc);
    }

    pub(crate) fn exec_expr_stmt(&mut self, tree_idx: usize, expr_node: NodeId, ctx: &mut ProcCtx) {
        self.exec_expr_stmt_with_label(tree_idx, expr_node, None, ctx);
    }

    pub(crate) fn exec_expr_stmt_with_label(
        &mut self,
        tree_idx: usize,
        expr_node: NodeId,
        stmt_label: Option<String>,
        ctx: &mut ProcCtx,
    ) {
        let t = &self.trees[tree_idx];
        let loc = self.stmt_loc(tree_idx, expr_node, ctx);
        if ctx.env.kind.is_initial() {
            if t.kind(expr_node) == SyntaxKind::BinaryExpr {
                let kids: Vec<NodeId> = t.children(expr_node).filter(|&c| t.kind(c) != SyntaxKind::Attribute).collect();
                let op = own_toks(t, expr_node).into_iter().next().unwrap_or("");
                if kids.len() == 2 && matches!(op, "=" | "<=") {
                    self.exec_assignment(tree_idx, kids[0], op, Some(kids[1]), ctx, loc);
                    return;
                }
            }
            if is_report_task_call(t, expr_node) {
                return;
            }
            self.builder.unsup(loc, "unsupported expression statement or task call inside initial block");
            return;
        }
        match t.kind(expr_node) {
            SyntaxKind::BinaryExpr => {
                let kids: Vec<NodeId> = t.children(expr_node).filter(|&c| t.kind(c) != SyntaxKind::Attribute).collect();
                let op = own_toks(t, expr_node).into_iter().next().unwrap_or("");
                if kids.len() == 2 && is_assign_op(op) {
                    self.exec_assignment(tree_idx, kids[0], op, Some(kids[1]), ctx, loc);
                    return;
                }
            }
            SyntaxKind::PrefixExpr | SyntaxKind::PostfixExpr => {
                let op = own_toks(t, expr_node).into_iter().next().unwrap_or("");
                if matches!(op, "++" | "--") {
                    if let Some(target) = t.children(expr_node).find(|&c| t.kind(c) != SyntaxKind::Attribute) {
                        let assign_op = if op == "++" { "+=" } else { "-=" };
                        self.exec_assignment(tree_idx, target, assign_op, None, ctx, loc);
                        return;
                    }
                }
            }
            SyntaxKind::CallExpr => {
                self.exec_call_stmt(tree_idx, expr_node, stmt_label, ctx, loc);
                return;
            }
            SyntaxKind::NameExpr | SyntaxKind::ScopedExpr | SyntaxKind::MemberExpr => {
                // Zero-arg task call (`my_task;`, `pkg::my_task;`, or `bus.clear;`).
                self.exec_call_stmt(tree_idx, expr_node, stmt_label, ctx, loc);
                return;
            }
            _ => {}
        }
        // Other standalone expression (e.g. `void'(fn_call(...))`): bind and evaluate for side-effects/inlining.
        let mut arena = ExprArena::new();
        if let Some(eid) = self.bind_in_proc(tree_idx, expr_node, ctx, &mut arena, false) {
            let _ = self.lower_in_proc(&arena, eid, ctx);
        }
    }

    pub(crate) fn exec_assignment(
        &mut self,
        tree_idx: usize,
        lhs_node: NodeId,
        op: &str,
        rhs_node: Option<NodeId>,
        ctx: &mut ProcCtx,
        loc: Loc,
    ) {
        let is_nba = op == "<=";
        if is_nba && ctx.env.kind.is_comb() {
            self.builder.err(loc, "non-blocking assignment ('<=') is illegal inside combinational block");
            return;
        }
        self.check_modport_lhs_legality(ctx.env.inst_id, tree_idx, lhs_node, &ctx.env.scope_prefix, loc);

        if is_streaming_concat_node(&self.trees[tree_idx], lhs_node) {
            if op != "=" && op != "<=" {
                self.builder.err(loc, "compound assignment on streaming concatenation LHS is illegal");
                return;
            }
            let Some(rn) = rhs_node else { return };
            let mut arena = ExprArena::new();
            let stream_lhs_opt = {
                let mut binder = self.make_proc_binder(ctx, &mut arena);
                let out = binder.bind_streaming_lhs(tree_idx, lhs_node);
                self.flush_expr_diags(binder.diags);
                out
            };
            let Some(stream_lhs) = stream_lhs_opt else { return };
            let Some(rhs_eid) = self.bind_in_proc(tree_idx, rn, ctx, &mut arena, false) else { return };
            if self.reject_tristate_z(&arena, rhs_eid) {
                return;
            }
            let Some(rhs_val) = self.lower_in_proc(&arena, rhs_eid, ctx) else { return };
            let Some(rv) = prepare_streaming_unpack_rhs(&mut self.builder, &rhs_val, &stream_lhs, loc) else {
                return;
            };
            if ctx.env.kind.is_initial() && self.builder.const_cval(rv).is_none() {
                self.builder.unsup(loc, "non-constant initial assignment is not supported");
                return;
            }
            let (total_w, _, four) = self.builder.node_shape(rv);
            let mut hi_cursor = total_w;
            for part_eid in stream_lhs.parts {
                let pw = arena.get(part_eid).ty.bit_width().unwrap_or(1);
                if hi_cursor < pw {
                    break;
                }
                let lo = hi_cursor - pw;
                let slice =
                    self.builder.alloc_op(NetOp::Slice { hi: hi_cursor - 1, lo }, vec![rv], pw, false, four, loc);
                self.apply_bound_lhs_write(&arena, part_eid, ObjVal::Packed(slice), is_nba, ctx, loc);
                hi_cursor = lo;
            }
            return;
        }

        let mut arena = ExprArena::new();
        let Some(lhs_eid) = self.bind_in_proc(tree_idx, lhs_node, ctx, &mut arena, false) else { return };
        let lhs_ty = arena.get(lhs_eid).ty.clone();

        // Concatenation LHS `{a, b} = rhs;` / `{a, b} <= rhs;`.
        if let ExprKind::Concat(parts) = arena.get(lhs_eid).kind.clone() {
            if op != "=" && op != "<=" {
                self.builder.err(loc, "compound assignment on concatenation LHS is illegal");
                return;
            }
            let Some(rn) = rhs_node else { return };
            let mut binder = self.make_proc_binder(ctx, &mut arena);
            let rhs_eid_opt = binder.bind_assigned(tree_idx, rn, &lhs_ty);
            self.flush_expr_diags(binder.diags);
            let Some(rhs_eid) = rhs_eid_opt else { return };
            let Some(rv) = self.lower_in_proc(&arena, rhs_eid, ctx).and_then(|o| o.as_packed()) else { return };
            if ctx.env.kind.is_initial() && self.builder.const_cval(rv).is_none() {
                self.builder.unsup(loc, "non-constant initial assignment is not supported");
                return;
            }
            let (total_w, _, four) = self.builder.node_shape(rv);
            let mut hi_cursor = total_w;
            for part_eid in parts {
                let pw = arena.get(part_eid).ty.bit_width().unwrap_or(1);
                if hi_cursor < pw {
                    break;
                }
                let lo = hi_cursor - pw;
                let slice =
                    self.builder.alloc_op(NetOp::Slice { hi: hi_cursor - 1, lo }, vec![rv], pw, false, four, loc);
                self.apply_bound_lhs_write(&arena, part_eid, ObjVal::Packed(slice), is_nba, ctx, loc);
                hi_cursor = lo;
            }
            return;
        }

        // Decompose LHS once so dynamic indices in `a[i] += b` or `a[i]++` are evaluated strictly once.
        let Some((root, steps)) = self.decompose_lhs(&arena, lhs_eid, ctx, loc) else { return };

        let final_rhs_val = if op == "=" || op == "<=" {
            let Some(rn) = rhs_node else { return };
            let mut binder = self.make_proc_binder(ctx, &mut arena);
            let rhs_eid_opt = binder.bind_assigned(tree_idx, rn, &lhs_ty);
            self.flush_expr_diags(binder.diags);
            let Some(rhs_eid) = rhs_eid_opt else { return };
            if self.reject_tristate_z(&arena, rhs_eid) {
                return;
            }
            let Some(val) = self.lower_in_proc(&arena, rhs_eid, ctx) else { return };
            if ctx.env.kind.is_initial() && !self.is_const_obj_val(&val) {
                self.builder.unsup(loc, "non-constant initial assignment is not supported");
                return;
            }
            val
        } else {
            // Compound assignment (`+=`, `-=`, ..., `++`, `--`): read current LHS value using pre-evaluated `steps`.
            let Some(cur_lhs_packed) = self.read_decomposed_lhs_packed(&root, &steps, &lhs_ty, ctx, loc) else {
                return;
            };
            let Some((lw, ls, l4)) = lhs_ty.integral_shape() else {
                self.builder.err(loc, "compound assignment requires integral/packed operand");
                return;
            };
            let is_shift = matches!(op, "<<=" | ">>=" | "<<<=" | ">>>=");
            let (rhs_packed, rw, rs, r4) = match rhs_node {
                Some(rn) => {
                    let re = if is_shift {
                        self.bind_in_proc(tree_idx, rn, ctx, &mut arena, false)
                    } else {
                        let (rhs_self_w, rhs_self_s) = {
                            let mut peek_arena = ExprArena::new();
                            let mut pb = self.make_proc_binder(ctx, &mut peek_arena);
                            pb.peek_self_shape(tree_idx, rn).map_or((lw, ls), |(w, s, _)| (w, s))
                        };
                        let cw = lw.max(rhs_self_w);
                        let cs = ls && rhs_self_s;
                        let mut binder = self.make_proc_binder(ctx, &mut arena);
                        let r = binder.bind_with_context(tree_idx, rn, cw, cs);
                        self.flush_expr_diags(binder.diags);
                        r
                    };
                    let Some(re) = re else { return };
                    let Some((rw, rs, r4)) = arena.get(re).ty.integral_shape() else {
                        self.builder.err(loc, "compound assignment right-hand side must be integral/packed");
                        return;
                    };
                    let Some(rv) = self.lower_in_proc(&arena, re, ctx).and_then(|o| o.as_packed()) else { return };
                    (rv, rw, rs, r4)
                }
                None => (self.builder.alloc_const(CVal::new(lw, ls, 1), false, loc), lw, ls, false),
            };
            let res = if is_shift {
                let nop = match op {
                    "<<=" | "<<<=" => NetOp::Shl,
                    ">>>=" if ls => NetOp::AShr,
                    _ => NetOp::LShr,
                };
                self.builder.alloc_op(nop, vec![cur_lhs_packed, rhs_packed], lw, ls, l4 || r4, loc)
            } else {
                let cw = lw.max(rw);
                let cs = ls && rs;
                let f4 = l4 || r4;
                let l_ext = self.builder.resize_val(cur_lhs_packed, cw, cs, cs, loc);
                let r_ext = self.builder.resize_val(rhs_packed, cw, cs, cs, loc);
                let nop = match op {
                    "+=" => NetOp::Add,
                    "-=" => NetOp::Sub,
                    "*=" => NetOp::Mul,
                    "/=" => {
                        if cs {
                            NetOp::SDiv
                        } else {
                            NetOp::UDiv
                        }
                    }
                    "%=" => {
                        if cs {
                            NetOp::SMod
                        } else {
                            NetOp::UMod
                        }
                    }
                    "&=" => NetOp::And,
                    "|=" => NetOp::Or,
                    _ => NetOp::Xor,
                };
                let wide = self.builder.alloc_op(nop, vec![l_ext, r_ext], cw, cs, f4, loc);
                self.builder.resize_val(wide, lw, cs, ls, loc)
            };
            ObjVal::Packed(res)
        };

        self.write_decomposed_lhs(root, &steps, final_rhs_val, is_nba, ctx, loc);
    }

    fn is_const_obj_val(&self, val: &ObjVal) -> bool {
        match val {
            ObjVal::Packed(v) => self.builder.const_cval(*v).is_some(),
            ObjVal::Struct(fields) => fields.iter().all(|(_, fv)| self.is_const_obj_val(fv)),
            ObjVal::Elems { elems, .. } => elems.iter().all(|ev| self.is_const_obj_val(ev)),
            ObjVal::Memory(_) => false,
        }
    }
}

#[allow(clippy::type_complexity)]
fn parse_case_branches(t: &Tree, stmt: NodeId) -> Option<(Option<NodeId>, Vec<(Vec<NodeId>, NodeId)>, Option<NodeId>)> {
    let mut sel_node: Option<NodeId> = None;
    let mut branches: Vec<(Vec<NodeId>, NodeId)> = Vec::new();
    let mut default_stmt: Option<NodeId> = None;
    let mut cur_pats: Vec<NodeId> = Vec::new();
    let mut in_default = false;
    let mut after_colon = false;

    for ch in &t.node(stmt).children {
        match *ch {
            Child::Token(ti) => {
                let tok = &t.tokens[ti as usize];
                if tok.kind.is_trivia() {
                    continue;
                }
                match &*tok.text {
                    "default" => {
                        in_default = true;
                        // Note: `default` may omit `:` in SV (`default y = 0;`)!
                        after_colon = true;
                    }
                    ":" => after_colon = true,
                    _ => {}
                }
            }
            Child::Node(n) => {
                if matches!(t.kind(n), SyntaxKind::Attribute | SyntaxKind::StmtLabel) {
                    continue;
                }
                if sel_node.is_none() {
                    sel_node = Some(n);
                    continue;
                }
                if after_colon {
                    if in_default {
                        default_stmt = Some(n);
                    } else {
                        branches.push((std::mem::take(&mut cur_pats), n));
                    }
                    in_default = false;
                    after_colon = false;
                } else {
                    cur_pats.push(n);
                }
            }
        }
    }
    Some((sel_node, branches, default_stmt))
}
