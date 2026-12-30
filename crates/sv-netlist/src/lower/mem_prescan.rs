//! Conservative pre-scan deciding which 1-D unpacked arrays remain word-level
//! [`crate::Memory`] arrays (for array-theory solvers or bounded blasting) versus
//! being scalarized into explicit flip-flop slots.

use sv_semantic::expr::{is_streaming_concat_node, resolve_interface_port};
use sv_semantic::fx::{FxMap, FxSet};
use sv_semantic::{
    CVal, ElabItemKind, ElaboratedDesign, ExprArena, ExprBinder, ExprId, ExprKind, InstanceId, PortDir, RtlType,
    SvaBinder, SymbolId, SymbolKind,
};
use sv_syntax::{Child, NodeId, SyntaxKind, Tree};

use super::{own_first_tok, resolve_call_target_in_scope, subtree_preorder, SymbolNetInitExt};

#[derive(Clone, Copy, PartialEq, Eq)]
enum ProcScanMode {
    Initial,
    Comb,
    Clocked((InstanceId, usize)),
}

pub(super) fn prescan_eligible_memories(
    trees: &[Tree],
    design: &ElaboratedDesign,
    top_id: InstanceId,
) -> FxSet<SymbolId> {
    let mut candidates: FxSet<SymbolId> = FxSet::default();
    let mut all_insts: Vec<InstanceId> = Vec::new();
    fn gather_insts(
        design: &ElaboratedDesign,
        id: InstanceId,
        insts: &mut Vec<InstanceId>,
        cands: &mut FxSet<SymbolId>,
    ) {
        insts.push(id);
        let inst = design.instance(id);
        for &sid in &inst.symbols {
            let sym = design.symbol(sid);
            if sym.kind == SymbolKind::Var {
                if let RtlType::UnpackedArray { elem, dims } = &sym.ty {
                    if dims.len() == 1 && elem.integral_shape().is_some_and(|(w, _, _)| w > 0) {
                        cands.insert(sid);
                    }
                }
            }
        }
        for &cid in &inst.children {
            gather_insts(design, cid, insts, cands);
        }
    }
    gather_insts(design, top_id, &mut all_insts, &mut candidates);
    if candidates.is_empty() {
        return candidates;
    }

    let mut disqualified: FxSet<SymbolId> = FxSet::default();
    let mut clocked_writers: FxMap<SymbolId, FxSet<(InstanceId, usize)>> = FxMap::default();

    let mark_aggregate_sym_uses = |arena: &ExprArena, disq: &mut FxSet<SymbolId>| {
        let mut indexed_bases: FxSet<u32> = FxSet::default();
        for e in &arena.exprs {
            if let ExprKind::ArrayIndex { base, .. } = &e.kind {
                if matches!(arena.get(*base).kind, ExprKind::Symbol(_)) {
                    indexed_bases.insert(base.0);
                }
            }
        }
        for (idx, e) in arena.exprs.iter().enumerate() {
            if let ExprKind::Symbol(sid) = e.kind {
                if candidates.contains(&sid) && !indexed_bases.contains(&(idx as u32)) {
                    disq.insert(sid);
                }
            }
        }
    };

    fn mark_lhs_root_syms(arena: &ExprArena, eid: ExprId, cands: &FxSet<SymbolId>, disq: &mut FxSet<SymbolId>) {
        match &arena.get(eid).kind {
            ExprKind::Symbol(sid) => {
                if cands.contains(sid) {
                    disq.insert(*sid);
                }
            }
            ExprKind::Concat(parts) => {
                for &p in parts {
                    mark_lhs_root_syms(arena, p, cands, disq);
                }
            }
            ExprKind::Member { base, .. }
            | ExprKind::BitSelect { base, .. }
            | ExprKind::PartSelect { base, .. }
            | ExprKind::IndexedPartSelect { base, .. }
            | ExprKind::ArrayIndex { base, .. } => {
                mark_lhs_root_syms(arena, *base, cands, disq);
            }
            _ => {}
        }
    }

    let scope_gen_consts = |inst_id: InstanceId, scope_prefix: &str| -> Vec<(String, CVal)> {
        let inst = design.instance(inst_id);
        let mut scoped: Vec<(usize, String, CVal)> = Vec::new();
        for &sid in &inst.symbols {
            let sym = design.symbol(sid);
            if sym.kind == SymbolKind::Genvar {
                if let Some(cv) = &sym.cval {
                    if sym.rel_path == sym.name
                        || scope_prefix == sym.init_scope_prefix
                        || scope_prefix.starts_with(&format!("{}.", sym.init_scope_prefix))
                    {
                        scoped.push((sym.init_scope_prefix.len(), sym.name.clone(), cv.clone()));
                    }
                }
            }
        }
        scoped.sort_by_key(|a| std::cmp::Reverse(a.0));
        scoped.into_iter().map(|(_, n, cv)| (n, cv)).collect()
    };

    for &inst_id in &all_insts {
        let inst = design.instance(inst_id);

        // 1. Net declaration continuous assignments.
        for &sid in &inst.symbols {
            let sym = design.symbol(sid);
            if sym.is_net_with_init() {
                if let Some((tr, nd)) = sym.init_node {
                    let gcs = scope_gen_consts(inst_id, &sym.init_scope_prefix);
                    let mut arena = ExprArena::new();
                    let mut binder = ExprBinder::new(trees, design, inst_id, &sym.init_scope_prefix, &gcs, &mut arena);
                    if binder.bind_assigned(tr, nd, &sym.ty).is_some() {
                        mark_aggregate_sym_uses(&arena, &mut disqualified);
                    }
                }
            } else if let Some((tr, nd)) = sym.init_node {
                let gcs = scope_gen_consts(inst_id, &sym.init_scope_prefix);
                let mut arena = ExprArena::new();
                let mut binder = ExprBinder::new(trees, design, inst_id, &sym.init_scope_prefix, &gcs, &mut arena);
                if binder.bind_assigned(tr, nd, &sym.ty).is_some() {
                    mark_aggregate_sym_uses(&arena, &mut disqualified);
                }
            }
        }

        // 2. Child port connections.
        for &cid in &inst.children {
            let child = design.instance(cid);
            for (port_idx, &port_sid) in child.ports.iter().enumerate() {
                let port_sym = design.symbol(port_sid);
                if matches!(port_sym.ty, RtlType::Interface { .. }) {
                    continue;
                }
                let SymbolKind::Port { dir, .. } = port_sym.kind else { continue };
                let conn_opt = child
                    .port_conns
                    .iter()
                    .find(|c| c.port_name.as_deref() == Some(port_sym.name.as_str()))
                    .or_else(|| {
                        child
                            .port_conns
                            .iter()
                            .find(|c| c.port_name.is_none() && !c.wildcard && c.arg_index == port_idx)
                    })
                    .or_else(|| child.port_conns.iter().find(|c| c.wildcard));
                if let Some(conn) = conn_opt {
                    if conn.implicit_named || conn.wildcard {
                        if let Some(psid) = inst.resolve_lexical(&conn.scope_prefix, &port_sym.name) {
                            if candidates.contains(&psid) {
                                disqualified.insert(psid);
                            }
                        }
                    } else if let Some((tr, nd)) = conn.expr {
                        let mut arena = ExprArena::new();
                        let mut binder =
                            ExprBinder::new(trees, design, inst_id, &conn.scope_prefix, &conn.gen_consts, &mut arena);
                        if let Some(eid) = binder.bind_self(tr, nd) {
                            mark_aggregate_sym_uses(&arena, &mut disqualified);
                            if dir != PortDir::Input {
                                mark_lhs_root_syms(&arena, eid, &candidates, &mut disqualified);
                            }
                        }
                    }
                }
            }
        }

        // 3. Concurrent SVA properties.
        {
            let mut sva_arena = ExprArena::new();
            let mut sva_binder = SvaBinder::new(trees, design, &mut sva_arena);
            let _ = sva_binder.bind_instance_properties(inst_id);
            mark_aggregate_sym_uses(&sva_arena, &mut disqualified);
        }

        // 4. Active items (`assign`, gates, `alias`, immediate assertions, procedural blocks).
        for (item_idx, item) in inst.items.iter().enumerate() {
            let t = &trees[item.tree];
            match item.kind {
                ElabItemKind::ContinuousAssign => {
                    for assign_expr in t.children(item.node).filter(|&c| t.kind(c) == SyntaxKind::BinaryExpr) {
                        let kids: Vec<NodeId> =
                            t.children(assign_expr).filter(|&c| t.kind(c) != SyntaxKind::Attribute).collect();
                        if kids.len() != 2 {
                            continue;
                        }
                        let mut arena = ExprArena::new();
                        let le_opt = {
                            let mut binder = ExprBinder::new(
                                trees,
                                design,
                                inst_id,
                                &item.scope_prefix,
                                &item.gen_consts,
                                &mut arena,
                            );
                            let le = binder.bind_self(item.tree, kids[0]);
                            let _ = binder.bind_self(item.tree, kids[1]);
                            le
                        };
                        if let Some(le) = le_opt {
                            mark_lhs_root_syms(&arena, le, &candidates, &mut disqualified);
                        }
                        mark_aggregate_sym_uses(&arena, &mut disqualified);
                    }
                }
                ElabItemKind::GateInst => {
                    let gate_kw = own_first_tok(t, item.node).unwrap_or("");
                    let arg_lists: Vec<NodeId> = subtree_preorder(t, item.node)
                        .into_iter()
                        .filter(|&n| t.kind(n) == SyntaxKind::ArgList)
                        .collect();
                    for al in arg_lists {
                        let args: Vec<NodeId> = t
                            .children(al)
                            .filter(|&c| t.kind(c) != SyntaxKind::Attribute)
                            .filter_map(|c| {
                                if t.kind(c) == SyntaxKind::Arg {
                                    t.children(c).find(|&k| t.kind(k) != SyntaxKind::Attribute)
                                } else {
                                    Some(c)
                                }
                            })
                            .collect();
                        if args.len() < 2 {
                            continue;
                        }
                        let mut arena = ExprArena::new();
                        let out_eids = {
                            let mut binder = ExprBinder::new(
                                trees,
                                design,
                                inst_id,
                                &item.scope_prefix,
                                &item.gen_consts,
                                &mut arena,
                            );
                            let out_slice =
                                if matches!(gate_kw, "buf" | "not") { &args[..args.len() - 1] } else { &args[..1] };
                            let mut outs = Vec::new();
                            for &on in out_slice {
                                if let Some(oe) = binder.bind_self(item.tree, on) {
                                    outs.push(oe);
                                }
                            }
                            for &an in &args {
                                let _ = binder.bind_self(item.tree, an);
                            }
                            outs
                        };
                        for oe in out_eids {
                            mark_lhs_root_syms(&arena, oe, &candidates, &mut disqualified);
                        }
                        mark_aggregate_sym_uses(&arena, &mut disqualified);
                    }
                }
                ElabItemKind::UdpInst => {
                    let arg_lists: Vec<NodeId> = subtree_preorder(t, item.node)
                        .into_iter()
                        .filter(|&n| t.kind(n) == SyntaxKind::ArgList)
                        .collect();
                    for al in arg_lists {
                        let args: Vec<NodeId> = t
                            .children(al)
                            .filter(|&c| t.kind(c) != SyntaxKind::Attribute)
                            .filter_map(|c| {
                                if t.kind(c) == SyntaxKind::Arg {
                                    t.children(c).find(|&k| t.kind(k) != SyntaxKind::Attribute)
                                } else {
                                    Some(c)
                                }
                            })
                            .collect();
                        let mut arena = ExprArena::new();
                        let out_eid = {
                            let mut binder = ExprBinder::new(
                                trees,
                                design,
                                inst_id,
                                &item.scope_prefix,
                                &item.gen_consts,
                                &mut arena,
                            );
                            let oe = args.first().and_then(|&on| binder.bind_self(item.tree, on));
                            for &an in &args {
                                let _ = binder.bind_self(item.tree, an);
                            }
                            oe
                        };
                        if let Some(oe) = out_eid {
                            mark_lhs_root_syms(&arena, oe, &candidates, &mut disqualified);
                        }
                        mark_aggregate_sym_uses(&arena, &mut disqualified);
                    }
                }
                ElabItemKind::NetAlias => {
                    let mut arena = ExprArena::new();
                    let term_eids = {
                        let mut binder =
                            ExprBinder::new(trees, design, inst_id, &item.scope_prefix, &item.gen_consts, &mut arena);
                        let mut outs = Vec::new();
                        for term in t.children(item.node).filter(|&c| t.kind(c) != SyntaxKind::Attribute) {
                            if let Some(te) = binder.bind_self(item.tree, term) {
                                outs.push(te);
                            }
                        }
                        outs
                    };
                    for te in term_eids {
                        mark_lhs_root_syms(&arena, te, &candidates, &mut disqualified);
                    }
                    mark_aggregate_sym_uses(&arena, &mut disqualified);
                }
                ElabItemKind::AssertStmt => {
                    let mut arena = ExprArena::new();
                    let mut binder =
                        ExprBinder::new(trees, design, inst_id, &item.scope_prefix, &item.gen_consts, &mut arena);
                    for c in t.children(item.node) {
                        if t.kind(c) == SyntaxKind::ParenExpr {
                            let _ = binder.bind_self(item.tree, c);
                        }
                    }
                    mark_aggregate_sym_uses(&arena, &mut disqualified);
                }
                ElabItemKind::ProceduralBlock => {
                    let kw = own_first_tok(t, item.node).unwrap_or("");
                    let Some(body) = t.children(item.node).find(|&c| t.kind(c) != SyntaxKind::Attribute) else {
                        continue;
                    };
                    let mode = if kw == "initial" {
                        ProcScanMode::Initial
                    } else if kw == "always_ff" || (kw == "always" && is_edge_timed_stmt(t, body)) {
                        ProcScanMode::Clocked((inst_id, item_idx))
                    } else {
                        ProcScanMode::Comb
                    };
                    let mut locals = FxSet::default();
                    let mut visited_subs = FxSet::default();
                    prescan_proc_node(
                        trees,
                        design,
                        inst_id,
                        &item.scope_prefix,
                        item.tree,
                        body,
                        None,
                        mode,
                        &mut locals,
                        &mut visited_subs,
                        &candidates,
                        &mut disqualified,
                        &mut clocked_writers,
                    );
                    // An array written in the reset branch of an async-reset block is
                    // cleared as a whole on reset: registers, not a memory. Scanning that
                    // branch as combinational code disqualifies what it writes by index.
                    if let (ProcScanMode::Clocked(_), Some(reset_branch)) = (mode, async_reset_branch(t, body)) {
                        let mut locals = FxSet::default();
                        let mut visited_subs = FxSet::default();
                        prescan_proc_node(
                            trees,
                            design,
                            inst_id,
                            &item.scope_prefix,
                            item.tree,
                            reset_branch,
                            None,
                            ProcScanMode::Comb,
                            &mut locals,
                            &mut visited_subs,
                            &candidates,
                            &mut disqualified,
                            &mut clocked_writers,
                        );
                    }
                }
                _ => {}
            }
        }
    }

    candidates
        .into_iter()
        .filter(|s| !disqualified.contains(s) && clocked_writers.get(s).map_or(0, |w| w.len()) <= 1)
        .collect()
}

/// The reset branch of `@(posedge clk or negedge rst_n) if (!rst_n) ... else ...`:
/// the `then` statement of the block's one `if`, when the block has two edge events.
fn async_reset_branch(t: &Tree, stmt: NodeId) -> Option<NodeId> {
    if t.kind(stmt) != SyntaxKind::TimedStmt {
        return None;
    }
    let tc = t.child(stmt, SyntaxKind::TimingControl)?;
    let edges = subtree_preorder(t, tc)
        .into_iter()
        .filter(|&n| t.kind(n) == SyntaxKind::EventExpr)
        .filter(|&n| crate::proc::own_toks(t, n).iter().any(|k| matches!(*k, "posedge" | "negedge")))
        .count();
    if edges < 2 {
        return None;
    }
    let body = t
        .children(stmt)
        .find(|&c| !matches!(t.kind(c), SyntaxKind::TimingControl | SyntaxKind::Attribute | SyntaxKind::StmtLabel))?;
    let top_if = crate::proc::unwrap_single_if_stmt(t, body)?;
    // Children of an `if`: the condition, then the `then` statement.
    t.children(top_if).filter(|&c| !matches!(t.kind(c), SyntaxKind::Attribute | SyntaxKind::StmtLabel)).nth(1)
}

fn is_edge_timed_stmt(t: &Tree, stmt: NodeId) -> bool {
    if t.kind(stmt) != SyntaxKind::TimedStmt {
        return false;
    }
    let Some(tc) = t.child(stmt, SyntaxKind::TimingControl) else {
        return false;
    };
    subtree_preorder(t, tc)
        .into_iter()
        .any(|n| own_first_tok(t, n).is_some_and(|tk| matches!(tk, "posedge" | "negedge")))
}

fn resolve_cst_ref_sym(
    trees: &[Tree],
    design: &ElaboratedDesign,
    inst_id: InstanceId,
    scope_prefix: &str,
    locals: &FxSet<String>,
    t: &Tree,
    node: NodeId,
) -> Option<SymbolId> {
    match t.kind(node) {
        SyntaxKind::NameExpr => {
            let raw = t.bare_text(node);
            let name = raw.trim().strip_prefix('\\').unwrap_or(raw.trim());
            if locals.contains(name) {
                return None;
            }
            design.instance(inst_id).resolve_lexical(scope_prefix, name)
        }
        SyntaxKind::MemberExpr => {
            let raw = t.bare_text(node);
            let path: String = raw.chars().filter(|c| !c.is_whitespace()).collect();
            let first = path.split('.').next().unwrap_or("");
            if locals.contains(first) {
                return None;
            }
            if let Some(psid) = design.instance(inst_id).resolve_lexical(scope_prefix, first) {
                if matches!(design.symbol(psid).ty, RtlType::Interface { .. }) {
                    if let Some((iface_id, _)) = resolve_interface_port(trees, design, inst_id, psid) {
                        let rest = path.strip_prefix(first)?.strip_prefix('.')?;
                        return design.resolve_hierarchical(iface_id, "", rest);
                    }
                }
            }
            design.resolve_hierarchical(inst_id, scope_prefix, &path)
        }
        _ => None,
    }
}

#[allow(clippy::too_many_arguments)]
fn record_proc_lhs_write(
    trees: &[Tree],
    design: &ElaboratedDesign,
    inst_id: InstanceId,
    scope_prefix: &str,
    locals: &FxSet<String>,
    t: &Tree,
    lhs: NodeId,
    indexed: bool,
    mode: ProcScanMode,
    candidates: &FxSet<SymbolId>,
    disqualified: &mut FxSet<SymbolId>,
    clocked_writers: &mut FxMap<SymbolId, FxSet<(InstanceId, usize)>>,
) {
    match t.kind(lhs) {
        SyntaxKind::ParenExpr => {
            for c in t.children(lhs).filter(|&k| t.kind(k) != SyntaxKind::Attribute) {
                record_proc_lhs_write(
                    trees,
                    design,
                    inst_id,
                    scope_prefix,
                    locals,
                    t,
                    c,
                    indexed,
                    mode,
                    candidates,
                    disqualified,
                    clocked_writers,
                );
            }
        }
        SyntaxKind::ConcatExpr => {
            if is_streaming_concat_node(t, lhs) {
                let mut braces = 0u32;
                let mut in_with = false;
                for ch in &t.node(lhs).children {
                    match *ch {
                        Child::Token(i) => match &*t.tokens[i as usize].text {
                            "{" => braces += 1,
                            "," if braces >= 2 => in_with = false,
                            "with" if braces >= 2 => in_with = true,
                            _ => {}
                        },
                        Child::Node(c) if braces >= 2 && !in_with && t.kind(c) != SyntaxKind::Attribute => {
                            record_proc_lhs_write(
                                trees,
                                design,
                                inst_id,
                                scope_prefix,
                                locals,
                                t,
                                c,
                                in_with,
                                mode,
                                candidates,
                                disqualified,
                                clocked_writers,
                            );
                        }
                        _ => {}
                    }
                }
                return;
            }
            for c in t.children(lhs).filter(|&k| t.kind(k) != SyntaxKind::Attribute) {
                record_proc_lhs_write(
                    trees,
                    design,
                    inst_id,
                    scope_prefix,
                    locals,
                    t,
                    c,
                    false,
                    mode,
                    candidates,
                    disqualified,
                    clocked_writers,
                );
            }
        }
        SyntaxKind::SelectExpr => {
            if let Some(base) = t.children(lhs).find(|&k| t.kind(k) != SyntaxKind::Attribute) {
                record_proc_lhs_write(
                    trees,
                    design,
                    inst_id,
                    scope_prefix,
                    locals,
                    t,
                    base,
                    true,
                    mode,
                    candidates,
                    disqualified,
                    clocked_writers,
                );
            }
        }
        SyntaxKind::NameExpr | SyntaxKind::MemberExpr => {
            if let Some(sid) = resolve_cst_ref_sym(trees, design, inst_id, scope_prefix, locals, t, lhs) {
                if candidates.contains(&sid) {
                    if !indexed {
                        disqualified.insert(sid);
                    } else {
                        match mode {
                            ProcScanMode::Comb => {
                                disqualified.insert(sid);
                            }
                            ProcScanMode::Clocked(blk) => {
                                clocked_writers.entry(sid).or_default().insert(blk);
                            }
                            ProcScanMode::Initial => {}
                        }
                    }
                } else if t.kind(lhs) == SyntaxKind::MemberExpr {
                    if let Some(base) = t.children(lhs).find(|&k| t.kind(k) != SyntaxKind::Attribute) {
                        record_proc_lhs_write(
                            trees,
                            design,
                            inst_id,
                            scope_prefix,
                            locals,
                            t,
                            base,
                            indexed,
                            mode,
                            candidates,
                            disqualified,
                            clocked_writers,
                        );
                    }
                }
            } else if t.kind(lhs) == SyntaxKind::MemberExpr {
                if let Some(base) = t.children(lhs).find(|&k| t.kind(k) != SyntaxKind::Attribute) {
                    record_proc_lhs_write(
                        trees,
                        design,
                        inst_id,
                        scope_prefix,
                        locals,
                        t,
                        base,
                        indexed,
                        mode,
                        candidates,
                        disqualified,
                        clocked_writers,
                    );
                }
            }
        }
        _ => {}
    }
}

#[allow(clippy::too_many_arguments)]
fn prescan_proc_node(
    trees: &[Tree],
    design: &ElaboratedDesign,
    inst_id: InstanceId,
    scope_prefix: &str,
    tree_idx: usize,
    node: NodeId,
    parent: Option<(NodeId, bool /* is_select_base */, bool /* in_sys_query */)>,
    mode: ProcScanMode,
    locals: &mut FxSet<String>,
    visited_subs: &mut FxSet<(usize, NodeId)>,
    candidates: &FxSet<SymbolId>,
    disqualified: &mut FxSet<SymbolId>,
    clocked_writers: &mut FxMap<SymbolId, FxSet<(InstanceId, usize)>>,
) {
    let t = &trees[tree_idx];
    let kind = t.kind(node);
    let in_sys_query = parent.is_some_and(|(_, _, q)| q);

    match kind {
        SyntaxKind::SeqBlock => {
            let saved = locals.clone();
            for c in t.children(node) {
                prescan_proc_node(
                    trees,
                    design,
                    inst_id,
                    scope_prefix,
                    tree_idx,
                    c,
                    Some((node, false, in_sys_query)),
                    mode,
                    locals,
                    visited_subs,
                    candidates,
                    disqualified,
                    clocked_writers,
                );
            }
            *locals = saved;
            return;
        }
        SyntaxKind::DataDecl | SyntaxKind::ParamDecl => {
            for decl in t.children(node).filter(|&c| t.kind(c) == SyntaxKind::Declarator) {
                for c in t.children(decl) {
                    if t.kind(c) != SyntaxKind::Name && t.kind(c) != SyntaxKind::Dim {
                        prescan_proc_node(
                            trees,
                            design,
                            inst_id,
                            scope_prefix,
                            tree_idx,
                            c,
                            Some((decl, false, in_sys_query)),
                            mode,
                            locals,
                            visited_subs,
                            candidates,
                            disqualified,
                            clocked_writers,
                        );
                    }
                }
                if let Some(nm_node) = t.child(decl, SyntaxKind::Name) {
                    let raw = t.bare_text(nm_node);
                    let nm = raw.trim().strip_prefix('\\').unwrap_or(raw.trim()).to_string();
                    if !nm.is_empty() {
                        locals.insert(nm);
                    }
                }
            }
            return;
        }
        SyntaxKind::LoopStmt => {
            let saved = locals.clone();
            if own_first_tok(t, node) == Some("foreach") {
                let mut inner: Vec<&str> = Vec::new();
                let mut paren_depth = 0usize;
                let mut started = false;
                for ch in &t.node(node).children {
                    if let Child::Token(ti) = *ch {
                        let tk = &t.tokens[ti as usize];
                        if tk.kind.is_trivia() {
                            continue;
                        }
                        let txt = &*tk.text;
                        if !started {
                            if txt == "(" {
                                started = true;
                                paren_depth = 1;
                            }
                            continue;
                        }
                        match txt {
                            "(" => {
                                paren_depth += 1;
                                inner.push(txt);
                            }
                            ")" => {
                                paren_depth -= 1;
                                if paren_depth == 0 {
                                    break;
                                }
                                inner.push(txt);
                            }
                            _ => inner.push(txt),
                        }
                    }
                }
                if let Some(close) = inner.iter().rposition(|&x| x == "]") {
                    if let Some(open) = inner[..close].iter().rposition(|&x| x == "[") {
                        for &txt in &inner[open + 1..close] {
                            if txt != "," {
                                locals.insert(txt.strip_prefix('\\').unwrap_or(txt).to_string());
                            }
                        }
                    }
                }
            }
            for c in t.children(node) {
                prescan_proc_node(
                    trees,
                    design,
                    inst_id,
                    scope_prefix,
                    tree_idx,
                    c,
                    Some((node, false, in_sys_query)),
                    mode,
                    locals,
                    visited_subs,
                    candidates,
                    disqualified,
                    clocked_writers,
                );
            }
            *locals = saved;
            return;
        }
        SyntaxKind::BinaryExpr => {
            let kids: Vec<NodeId> = t.children(node).filter(|&c| t.kind(c) != SyntaxKind::Attribute).collect();
            let op = t
                .node(node)
                .children
                .iter()
                .find_map(|c| match *c {
                    Child::Token(i) if !t.tokens[i as usize].kind.is_trivia() => Some(&*t.tokens[i as usize].text),
                    _ => None,
                })
                .unwrap_or("");
            let is_assign = matches!(
                op,
                "=" | "<=" | "+=" | "-=" | "*=" | "/=" | "%=" | "&=" | "|=" | "^=" | "<<=" | ">>=" | "<<<=" | ">>>="
            );
            if is_assign && kids.len() == 2 {
                // Blocking (`=`) and compound (`+=`, ...) writes in clocked blocks require
                // read-after-write forwarding within the same cycle, so disqualify them from
                // word-level `Memory` (which models NBA read-old-data semantics) to scalarize
                // into `ObjSlot::Elems`.
                let write_mode =
                    if matches!(mode, ProcScanMode::Clocked(_)) && op != "<=" { ProcScanMode::Comb } else { mode };
                record_proc_lhs_write(
                    trees,
                    design,
                    inst_id,
                    scope_prefix,
                    locals,
                    t,
                    kids[0],
                    false,
                    write_mode,
                    candidates,
                    disqualified,
                    clocked_writers,
                );
            }
        }
        SyntaxKind::PrefixExpr | SyntaxKind::PostfixExpr => {
            let op = own_first_tok(t, node).unwrap_or("");
            if matches!(op, "++" | "--") {
                if let Some(arg) = t.children(node).find(|&c| t.kind(c) != SyntaxKind::Attribute) {
                    let write_mode = if matches!(mode, ProcScanMode::Clocked(_)) { ProcScanMode::Comb } else { mode };
                    record_proc_lhs_write(
                        trees,
                        design,
                        inst_id,
                        scope_prefix,
                        locals,
                        t,
                        arg,
                        false,
                        write_mode,
                        candidates,
                        disqualified,
                        clocked_writers,
                    );
                }
            }
        }
        SyntaxKind::NameExpr | SyntaxKind::MemberExpr => {
            let is_select_base = parent.is_some_and(|(_, sb, _)| sb);
            let parent_is_member = parent.is_some_and(|(p, _, _)| t.kind(p) == SyntaxKind::MemberExpr);
            if !is_select_base && !parent_is_member && !in_sys_query {
                if let Some(sid) = resolve_cst_ref_sym(trees, design, inst_id, scope_prefix, locals, t, node) {
                    if candidates.contains(&sid) {
                        disqualified.insert(sid);
                    }
                }
            }
            if kind == SyntaxKind::MemberExpr {
                return;
            }
        }
        SyntaxKind::CallExpr => {
            let callee_opt =
                t.children(node).find(|&c| !matches!(t.kind(c), SyntaxKind::ArgList | SyntaxKind::Attribute));
            let callee_txt = callee_opt.map(|c| t.bare_text(c)).unwrap_or_default();
            let callee_trimmed = callee_txt.trim();
            let is_sys_query = matches!(
                callee_trimmed,
                "$bits"
                    | "$size"
                    | "$left"
                    | "$right"
                    | "$low"
                    | "$high"
                    | "$increment"
                    | "$dimensions"
                    | "$unpacked_dimensions"
                    | "$typename"
            );
            if !callee_trimmed.starts_with('$') {
                if let Some(callee_n) = callee_opt {
                    if let Some((sub_kind, sub_tree, sub_decl, sub_inst_opt, sub_prefix)) =
                        resolve_call_target_in_scope(trees, design, inst_id, scope_prefix, t, callee_n)
                    {
                        if sub_kind != ElabItemKind::DpiImport {
                            let sub_inst = sub_inst_opt.unwrap_or(inst_id);
                            let is_task = sub_kind == ElabItemKind::TaskDecl;
                            let formals = sv_semantic::expr::extract_subroutine_formals(&trees[sub_tree], sub_decl);
                            if let Some(al) = t.child(node, SyntaxKind::ArgList) {
                                let args: Vec<NodeId> = t
                                    .children(al)
                                    .filter(|&c| t.kind(c) != SyntaxKind::Attribute)
                                    .filter_map(|c| {
                                        if t.kind(c) == SyntaxKind::Arg {
                                            t.children(c).find(|&k| t.kind(k) != SyntaxKind::Attribute)
                                        } else {
                                            Some(c)
                                        }
                                    })
                                    .collect();
                                for (idx, &arg_n) in args.iter().enumerate() {
                                    if let Some(f) = formals.get(idx) {
                                        if f.dir != PortDir::Input {
                                            let write_mode = if matches!(mode, ProcScanMode::Clocked(_)) {
                                                ProcScanMode::Comb
                                            } else {
                                                mode
                                            };
                                            record_proc_lhs_write(
                                                trees,
                                                design,
                                                inst_id,
                                                scope_prefix,
                                                locals,
                                                t,
                                                arg_n,
                                                false,
                                                write_mode,
                                                candidates,
                                                disqualified,
                                                clocked_writers,
                                            );
                                        }
                                    }
                                }
                            }
                            if visited_subs.insert((sub_tree, sub_decl)) {
                                let mut sub_locals: FxSet<String> = formals.into_iter().map(|f| f.name).collect();
                                let sub_mode = if is_task { mode } else { ProcScanMode::Comb };
                                for c in trees[sub_tree].children(sub_decl) {
                                    if !matches!(
                                        trees[sub_tree].kind(c),
                                        SyntaxKind::PortList | SyntaxKind::Name | SyntaxKind::DataType
                                    ) {
                                        prescan_proc_node(
                                            trees,
                                            design,
                                            sub_inst,
                                            &sub_prefix,
                                            sub_tree,
                                            c,
                                            None,
                                            sub_mode,
                                            &mut sub_locals,
                                            visited_subs,
                                            candidates,
                                            disqualified,
                                            clocked_writers,
                                        );
                                    }
                                }
                                visited_subs.remove(&(sub_tree, sub_decl));
                            }
                        }
                    }
                }
            }
            for c in t.children(node) {
                if Some(c) == callee_opt {
                    continue;
                }
                prescan_proc_node(
                    trees,
                    design,
                    inst_id,
                    scope_prefix,
                    tree_idx,
                    c,
                    Some((node, false, in_sys_query || is_sys_query)),
                    mode,
                    locals,
                    visited_subs,
                    candidates,
                    disqualified,
                    clocked_writers,
                );
            }
            return;
        }
        _ => {}
    }

    let first_non_attr = if kind == SyntaxKind::SelectExpr {
        t.children(node).find(|&c| t.kind(c) != SyntaxKind::Attribute)
    } else {
        None
    };
    for c in t.children(node) {
        let is_sb = Some(c) == first_non_attr;
        prescan_proc_node(
            trees,
            design,
            inst_id,
            scope_prefix,
            tree_idx,
            c,
            Some((node, is_sb, in_sys_query)),
            mode,
            locals,
            visited_subs,
            candidates,
            disqualified,
            clocked_writers,
        );
    }
}
