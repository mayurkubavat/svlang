//! Named SVA `sequence`/`property`/`let` expansion, local-variable flow
//! analysis, match-item binding, and multi-clock validation.
//!
//! # Responsibilities
//!
//! - Resolving named `sequence`, `property`, and `let` declarations across
//!   lexical generate scopes, instances, packages, and `$unit` ([`SvaDeclTarget`]).
//! - Expanding formal arguments (positional, named, defaulted) with recursion
//!   depth limits (`MAX_SVA_EXPAND_DEPTH`).
//! - Binding SVA local variable declarations and sequence match items, and
//!   verifying definite-assignment flow and IEEE 1800-2023 §16.13 multi-clock rules.

use sv_syntax::{NodeId, SyntaxKind, Tree};

use crate::elab_ir::{ElabItemKind, InstanceId};
use crate::expr::{BinaryOp, ExprId, ExprKind, LocalBinding, LocalId};
use crate::fx::FxMap;
use crate::RtlType;
use sv_ir::cval::CVal;
use sv_ir::Loc;

use super::{
    ActualSubst, CycleRange, MatchItemBindings, PropExpr, SeqExpr, SvaBindCtx, SvaBinder, SvaClock, SvaMatchCall,
    SvaValue, MAX_SVA_EXPAND_DEPTH,
};

/// Resolved named `sequence`, `property`, or `let` declaration target.
pub(super) struct SvaDeclTarget {
    /// Declaration item kind (`SequenceDecl`, `PropertyDecl`, or `LetDecl`).
    pub kind: ElabItemKind,
    /// CST tree index holding `node`.
    pub tree_idx: usize,
    /// Declaration CST node.
    pub node: NodeId,
    /// Lexical generate scope prefix where the declaration lives.
    pub scope_prefix: String,
    /// Generate constants visible at the declaration site.
    pub gen_consts: Vec<(String, CVal)>,
    /// Enclosing package name (or `"$unit"`), if declared in a package.
    pub pkg: Option<String>,
}

impl<'a> SvaBinder<'a> {
    /// Resolves a named `sequence`, `property`, or `let` declaration in lexical, package, or `$unit` scope.
    pub(super) fn find_sva_decl(
        &self,
        inst_id: InstanceId,
        scope_prefix: &str,
        explicit_pkg: Option<&str>,
        ident: &str,
    ) -> Option<SvaDeclTarget> {
        let is_sva_kind = |k: ElabItemKind| {
            matches!(k, ElabItemKind::SequenceDecl | ElabItemKind::PropertyDecl | ElabItemKind::LetDecl)
        };
        let pkg_consts_of = |p: &crate::elab_ir::PackageScope| -> Vec<(String, CVal)> {
            let mut out = Vec::with_capacity(p.params.len() + p.enum_consts.len());
            for (nm, cv, _, _) in &p.params {
                out.push((nm.clone(), cv.clone()));
            }
            for (nm, cv, _) in &p.enum_consts {
                out.push((nm.clone(), cv.clone()));
            }
            out
        };

        let pkg_target =
            |kind: ElabItemKind, tree_idx: usize, node: NodeId, p: &crate::elab_ir::PackageScope, pkg: String| {
                SvaDeclTarget {
                    kind,
                    tree_idx,
                    node,
                    scope_prefix: String::new(),
                    gen_consts: pkg_consts_of(p),
                    pkg: Some(pkg),
                }
            };

        if let Some(pkg_name) = explicit_pkg {
            let p = if pkg_name == "$unit" { &self.design.unit_scope } else { self.design.packages.get(pkg_name)? };
            for &(ref nm, k, tr, nd, _) in &p.subroutines {
                if is_sva_kind(k) && nm == ident {
                    return Some(pkg_target(k, tr, nd, p, pkg_name.to_string()));
                }
            }
            return None;
        }

        if let Some(cur_p) = &self.cur_pkg {
            if let Some(p) = (cur_p == "$unit")
                .then_some(&self.design.unit_scope)
                .or_else(|| self.design.packages.get(cur_p.as_str()))
            {
                for &(ref nm, k, tr, nd, _) in &p.subroutines {
                    if is_sva_kind(k) && nm == ident {
                        return Some(pkg_target(k, tr, nd, p, cur_p.clone()));
                    }
                }
                for (imp_pkg, imp_item) in &p.imports {
                    if imp_item.as_deref().is_none_or(|x| x == ident) {
                        if let Some(ip) = self.design.packages.get(imp_pkg) {
                            for &(ref nm, k, tr, nd, _) in &ip.subroutines {
                                if is_sva_kind(k) && nm == ident {
                                    return Some(pkg_target(k, tr, nd, ip, imp_pkg.clone()));
                                }
                            }
                        }
                    }
                }
            }
        } else {
            let inst = self.design.instance(inst_id);
            let mut prefix = scope_prefix;
            loop {
                for item in &inst.items {
                    if item.scope_prefix != prefix {
                        continue;
                    }
                    if is_sva_kind(item.kind)
                        && Self::decl_name(self.tree(item.tree), item.node).as_deref() == Some(ident)
                    {
                        return Some(SvaDeclTarget {
                            kind: item.kind,
                            tree_idx: item.tree,
                            node: item.node,
                            scope_prefix: item.scope_prefix.clone(),
                            gen_consts: item.gen_consts.clone(),
                            pkg: None,
                        });
                    }
                }
                for (sp, imp_pkg, imp_item) in &inst.imports {
                    if sp == prefix && imp_item.as_deref().is_none_or(|x| x == ident) {
                        if let Some(p) = self.design.packages.get(imp_pkg) {
                            for &(ref nm, k, tr, nd, _) in &p.subroutines {
                                if is_sva_kind(k) && nm == ident {
                                    return Some(pkg_target(k, tr, nd, p, imp_pkg.clone()));
                                }
                            }
                        }
                    }
                }
                if prefix.is_empty() {
                    break;
                }
                prefix = match prefix.rfind('.') {
                    Some(i) => &prefix[..i],
                    None => "",
                };
            }
        }

        for &(ref nm, k, tr, nd, _) in &self.design.unit_scope.subroutines {
            if is_sva_kind(k) && nm == ident {
                return Some(pkg_target(k, tr, nd, &self.design.unit_scope, "$unit".to_string()));
            }
        }
        for (imp_pkg, imp_item) in &self.design.unit_scope.imports {
            if imp_item.as_deref().is_none_or(|x| x == ident) {
                if let Some(p) = self.design.packages.get(imp_pkg) {
                    for &(ref nm, k, tr, nd, _) in &p.subroutines {
                        if is_sva_kind(k) && nm == ident {
                            return Some(pkg_target(k, tr, nd, p, imp_pkg.clone()));
                        }
                    }
                }
            }
        }
        None
    }

    /// Instantiates a resolved `sequence`, `property`, or `let` declaration with actual arguments.
    pub(super) fn expand_sva_decl(
        &mut self,
        target: SvaDeclTarget,
        call_ctx: SvaBindCtx<'_>,
        arg_list: Option<NodeId>,
    ) -> Option<SvaValue> {
        let SvaDeclTarget {
            kind: decl_kind,
            tree_idx: d_tree,
            node: d_node,
            scope_prefix: d_prefix_owned,
            gen_consts: d_consts_owned,
            pkg: d_pkg,
        } = target;
        let d_prefix = d_prefix_owned.as_str();
        let d_consts = d_consts_owned.as_slice();
        let SvaBindCtx { tree_idx: call_tree, inst_id, depth, .. } = call_ctx;
        let loc = self.loc_of(d_tree, d_node);
        if depth >= MAX_SVA_EXPAND_DEPTH {
            self.err(loc, "recursive sequence/property instantiation exceeds maximum depth (32)");
            return None;
        }
        let call_loc = arg_list.map(|al| self.loc_of(call_tree, al)).unwrap_or(loc);
        let dt = self.tree(d_tree);
        let formals = extract_sva_formals(dt, d_node);
        let slots = crate::expr::parse_arg_list_slots(self.tree(call_tree), arg_list);
        let formal_names: Vec<&str> = formals.iter().map(|(n, _)| n.as_str()).collect();
        let callee_desc = match decl_kind {
            ElabItemKind::SequenceDecl => "sequence",
            ElabItemKind::PropertyDecl => "property",
            _ => "'let' construct",
        };
        let mapped = crate::expr::resolve_call_arg_map(&slots, &formal_names, callee_desc, call_loc, &mut self.diags)?;

        let mut next_substs = FxMap::default();
        for (pos, (fname, default_node)) in formals.iter().enumerate() {
            if let Some(act_node) = mapped[pos] {
                let bound = self.bind_actual_arg(act_node, call_ctx.deeper())?;
                next_substs.insert(fname.clone(), bound);
            } else if let Some(def_node) = *default_node {
                let saved_pkg = std::mem::replace(&mut self.cur_pkg, d_pkg.clone());
                let empty = FxMap::default();
                let def_ctx = SvaBindCtx {
                    tree_idx: d_tree,
                    inst_id,
                    scope_prefix: d_prefix,
                    gen_consts: d_consts,
                    substs: &empty,
                    depth: depth + 1,
                };
                let bound_opt = self.bind_actual_arg(def_node, def_ctx);
                self.cur_pkg = saved_pkg;
                next_substs.insert(fname.clone(), bound_opt?);
            } else {
                self.err(call_loc, format!("missing actual argument for formal '{fname}' in SVA instantiation"));
                return None;
            }
        }

        let saved_pkg = std::mem::replace(&mut self.cur_pkg, d_pkg);
        let saved_locals = self.extra_local_decls.clone();
        let saved_active = self.active_sva_local_ids.clone();
        let res = (|| -> Option<SvaValue> {
            let dt = self.tree(d_tree);
            if decl_kind == ElabItemKind::LetDecl {
                let body_expr = Self::expr_kids(dt, d_node)
                    .into_iter()
                    .rfind(|&c| !matches!(dt.kind(c), SyntaxKind::Name | SyntaxKind::PortList))?;
                let b = self.bind_bool_expr(d_tree, body_expr, inst_id, d_prefix, d_consts, &next_substs)?;
                return Some(SvaValue::Seq(SeqExpr::Bool(b)));
            }

            let data_decls: Vec<NodeId> = dt.children(d_node).filter(|&c| dt.kind(c) == SyntaxKind::DataDecl).collect();
            for dd in data_decls {
                self.bind_sva_data_decl(d_tree, dd, inst_id, d_prefix, d_consts, &next_substs)?;
            }

            let dt = self.tree(d_tree);
            let Some(prop_spec) = dt.child(d_node, SyntaxKind::PropertyExpr) else {
                self.err(loc, "empty sequence/property declaration body");
                return None;
            };
            let body_ctx = SvaBindCtx {
                tree_idx: d_tree,
                inst_id,
                scope_prefix: d_prefix,
                gen_consts: d_consts,
                substs: &next_substs,
                depth: depth + 1,
            };
            let (clk, dis, prop) = self.bind_property_spec(prop_spec, body_ctx)?;
            if decl_kind == ElabItemKind::SequenceDecl {
                if dis.is_some() {
                    self.err(loc, "`disable iff` is only legal at the top level of a property");
                    return None;
                }
                let PropExpr::Seq(mut s) = prop else {
                    self.err(loc, "property operator is illegal inside a sequence declaration");
                    return None;
                };
                if let Some(clock) = clk {
                    s = SeqExpr::Clocked { clock, seq: Box::new(s) };
                }
                return Some(SvaValue::Seq(s));
            }
            let mut p = prop;
            if let Some(clock) = clk {
                p = PropExpr::Clocked { clock, prop: Box::new(p) };
            }
            Some(SvaValue::Prop { prop: p, disable_iff: dis })
        })();
        self.extra_local_decls = saved_locals;
        self.active_sva_local_ids = saved_active;
        self.cur_pkg = saved_pkg;
        res
    }

    fn bind_sva_data_decl(
        &mut self,
        tree_idx: usize,
        stmt: NodeId,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        substs: &FxMap<String, ActualSubst>,
    ) -> Option<()> {
        let t = self.tree(tree_idx);
        let explicit_dt = t.child(stmt, SyntaxKind::DataType);
        let decls: Vec<NodeId> = t.children(stmt).filter(|&c| t.kind(c) == SyntaxKind::Declarator).collect();
        let loc = self.loc_of(tree_idx, stmt);
        for decl in decls {
            let t = self.tree(tree_idx);
            let Some(nm_node) = t.child(decl, SyntaxKind::Name) else { continue };
            let Some(&tok) = t.token_range(nm_node).last() else { continue };
            let raw = &*t.tokens[tok as usize].text;
            let name = raw.strip_prefix('\\').unwrap_or(raw).to_string();
            let init_node = t
                .children(decl)
                .find(|&c| !matches!(t.kind(c), SyntaxKind::Name | SyntaxKind::Dim | SyntaxKind::Attribute));

            let (ty, packed_bounds) = {
                let mut binder = self.make_expr_binder(inst_id, scope_prefix, gen_consts, substs);
                let resolved =
                    binder.resolve_subroutine_dtype(tree_idx, explicit_dt, Some(decl), Some(inst_id), scope_prefix);
                let pbounds = match (&resolved, explicit_dt) {
                    (Some(RtlType::Integral { .. }), Some(dt_n)) => {
                        let bt = binder.tree(tree_idx);
                        let pdims: Vec<NodeId> = bt.children(dt_n).filter(|&c| bt.kind(c) == SyntaxKind::Dim).collect();
                        if pdims.len() == 1 {
                            binder.eval_dim_bounds(tree_idx, pdims[0])
                        } else {
                            None
                        }
                    }
                    _ => None,
                };
                let diags = std::mem::take(&mut binder.diags);
                self.diags.extend(diags);
                (resolved?, pbounds)
            };
            if ty.integral_shape().is_none() {
                self.unsup(loc, format!("non-integral SVA local variable '{name}' is not supported"));
                return None;
            }
            let init_expr = if let Some(in_n) = init_node {
                let (w, s, four) = ty.integral_shape()?;
                let raw_e = self.bind_self_expr(tree_idx, in_n, inst_id, scope_prefix, gen_consts, substs)?;
                Some(self.arena.coerce(raw_e, w, s, four, loc))
            } else {
                None
            };
            let lid = LocalId(self.next_sva_local_id);
            self.next_sva_local_id += 1;
            self.cur_sva_locals.push((lid, ty.clone(), init_expr));
            self.active_sva_local_ids.insert(lid);
            self.extra_local_decls.insert(name, LocalBinding { id: lid, ty, packed_bounds, cval: None });
        }
        Some(())
    }

    pub(super) fn bind_sva_match_items(
        &mut self,
        tree_idx: usize,
        items: &[NodeId],
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        substs: &FxMap<String, ActualSubst>,
    ) -> Option<MatchItemBindings> {
        let mut assigns = Vec::with_capacity(items.len());
        let mut calls = Vec::new();
        for &item in items {
            let loc = self.loc_of(tree_idx, item);
            let t = self.tree(tree_idx);
            let kind = t.kind(item);
            // IEEE 1800-2023 §16.11 sequence match-item subroutine / system task call.
            if kind == SyntaxKind::CallExpr {
                let kids: Vec<NodeId> = t.children(item).filter(|&c| t.kind(c) != SyntaxKind::Attribute).collect();
                let callee = kids.first().map(|&c| t.bare_text(c).trim().to_string()).unwrap_or_default();
                let mut bound_args = Vec::new();
                if let Some(arg_list) = t.child(item, SyntaxKind::ArgList) {
                    let arg_nodes: Vec<NodeId> = t
                        .children(arg_list)
                        .filter(|&c| t.kind(c) != SyntaxKind::Attribute)
                        .filter_map(|c| {
                            if t.kind(c) == SyntaxKind::Arg {
                                t.children(c).find(|&k| t.kind(k) != SyntaxKind::Attribute)
                            } else {
                                Some(c)
                            }
                        })
                        .collect();
                    for an in arg_nodes {
                        let at = self.tree(tree_idx);
                        let raw = at.bare_text(an);
                        let trimmed = raw.trim();
                        if trimmed.starts_with('"') {
                            continue;
                        }
                        let ae = self.bind_self_expr(tree_idx, an, inst_id, scope_prefix, gen_consts, substs)?;
                        bound_args.push(ae);
                    }
                }
                calls.push(SvaMatchCall { callee, args: bound_args });
                continue;
            }
            let kids = Self::expr_kids(t, item);
            let own: Vec<&str> = t.own_token_texts(item).collect();
            let Some(&lhs_node) = kids.first() else {
                self.err(loc, "invalid SVA sequence match item");
                return None;
            };
            if t.kind(lhs_node) != SyntaxKind::NameExpr {
                self.unsup(loc, "SVA match-item target must be a local variable identifier");
                return None;
            }
            let raw_lhs = t.bare_text(lhs_node);
            let vname = raw_lhs.trim().strip_prefix('\\').unwrap_or(raw_lhs.trim());
            let Some(lb) = self.extra_local_decls.get(vname).cloned() else {
                self.err(loc, format!("SVA match-item target '{vname}' is not a declared SVA local variable"));
                return None;
            };
            if !self.active_sva_local_ids.contains(&lb.id) {
                self.err(loc, format!("SVA match-item target '{vname}' is not a modifiable SVA local variable"));
                return None;
            }
            let (w, signed, four) = lb.ty.integral_shape()?;
            match kind {
                SyntaxKind::PostfixExpr | SyntaxKind::PrefixExpr
                    if own.first().is_some_and(|op| matches!(*op, "++" | "--")) =>
                {
                    let op = if own[0] == "++" { BinaryOp::Add } else { BinaryOp::Sub };
                    let cur = self.arena.alloc(ExprKind::Local(lb.id), lb.ty.clone(), None, loc);
                    let one = self.arena.alloc_const(CVal::new(w, signed, 1), four, loc);
                    let sum = self.arena.alloc(ExprKind::Binary { op, lhs: cur, rhs: one }, lb.ty.clone(), None, loc);
                    assigns.push((lb.id, sum));
                }
                SyntaxKind::BinaryExpr if kids.len() == 2 && !own.is_empty() => {
                    let op_tok = own[0];
                    let rhs_raw = self.bind_self_expr(tree_idx, kids[1], inst_id, scope_prefix, gen_consts, substs)?;
                    if op_tok == "=" {
                        let coerced = self.arena.coerce(rhs_raw, w, signed, four, loc);
                        assigns.push((lb.id, coerced));
                    } else {
                        let bin_op = match op_tok {
                            "+=" => BinaryOp::Add,
                            "-=" => BinaryOp::Sub,
                            "*=" => BinaryOp::Mul,
                            "/=" => BinaryOp::Div,
                            "%=" => BinaryOp::Mod,
                            "&=" => BinaryOp::BitAnd,
                            "|=" => BinaryOp::BitOr,
                            "^=" => BinaryOp::BitXor,
                            "<<=" | "<<<=" => BinaryOp::Shl,
                            ">>=" => BinaryOp::LShr,
                            ">>>=" => BinaryOp::AShr,
                            _ => {
                                self.unsup(loc, format!("unsupported SVA match-item operator '{op_tok}'"));
                                return None;
                            }
                        };
                        let cur = self.arena.alloc(ExprKind::Local(lb.id), lb.ty.clone(), None, loc);
                        let rhs_c = if matches!(bin_op, BinaryOp::Shl | BinaryOp::LShr | BinaryOp::AShr) {
                            rhs_raw
                        } else {
                            self.arena.coerce(rhs_raw, w, signed, four, loc)
                        };
                        let res = self.arena.alloc(
                            ExprKind::Binary { op: bin_op, lhs: cur, rhs: rhs_c },
                            lb.ty.clone(),
                            None,
                            loc,
                        );
                        assigns.push((lb.id, res));
                    }
                }
                _ => {
                    self.unsup(loc, "unsupported SVA sequence match-item form");
                    return None;
                }
            }
        }
        Some((assigns, calls))
    }

    fn exprs_equal(&self, a: ExprId, b: ExprId) -> bool {
        if a == b {
            return true;
        }
        match (&self.arena.get(a).kind, &self.arena.get(b).kind) {
            (ExprKind::Symbol(x), ExprKind::Symbol(y)) => x == y,
            (ExprKind::Local(x), ExprKind::Local(y)) => x == y,
            (ExprKind::Const(x), ExprKind::Const(y)) => x == y,
            (ExprKind::UnbasedUnsized(x), ExprKind::UnbasedUnsized(y)) => x == y,
            (ExprKind::Unary { op: o1, arg: a1 }, ExprKind::Unary { op: o2, arg: a2 }) => {
                o1 == o2 && self.exprs_equal(*a1, *a2)
            }
            (ExprKind::Binary { op: o1, lhs: l1, rhs: r1 }, ExprKind::Binary { op: o2, lhs: l2, rhs: r2 }) => {
                o1 == o2 && self.exprs_equal(*l1, *l2) && self.exprs_equal(*r1, *r2)
            }
            (
                ExprKind::Cond { cond: c1, then_val: t1, else_val: e1 },
                ExprKind::Cond { cond: c2, then_val: t2, else_val: e2 },
            ) => self.exprs_equal(*c1, *c2) && self.exprs_equal(*t1, *t2) && self.exprs_equal(*e1, *e2),
            (ExprKind::Inside { expr: e1, items: i1 }, ExprKind::Inside { expr: e2, items: i2 }) => {
                self.exprs_equal(*e1, *e2)
                    && i1.len() == i2.len()
                    && i1.iter().zip(i2).all(|(x, y)| match (x, y) {
                        (crate::expr::InsideItem::Single(u), crate::expr::InsideItem::Single(v)) => {
                            self.exprs_equal(*u, *v)
                        }
                        (crate::expr::InsideItem::Range(l1, h1), crate::expr::InsideItem::Range(l2, h2)) => {
                            self.exprs_equal(*l1, *l2) && self.exprs_equal(*h1, *h2)
                        }
                        _ => false,
                    })
            }
            (ExprKind::Concat(p1), ExprKind::Concat(p2)) => {
                p1.len() == p2.len() && p1.iter().zip(p2).all(|(&x, &y)| self.exprs_equal(x, y))
            }
            (ExprKind::Replicate { count: c1, expr: e1 }, ExprKind::Replicate { count: c2, expr: e2 }) => {
                c1 == c2 && self.exprs_equal(*e1, *e2)
            }
            (
                ExprKind::Member { base: b1, field: f1, packed_slice: p1 },
                ExprKind::Member { base: b2, field: f2, packed_slice: p2 },
            ) => f1 == f2 && p1 == p2 && self.exprs_equal(*b1, *b2),
            (
                ExprKind::BitSelect { base: b1, index: i1, bounds: bn1, elem_width: w1 },
                ExprKind::BitSelect { base: b2, index: i2, bounds: bn2, elem_width: w2 },
            ) => bn1 == bn2 && w1 == w2 && self.exprs_equal(*b1, *b2) && self.exprs_equal(*i1, *i2),
            (
                ExprKind::PartSelect { base: b1, msb: m1, lsb: l1, bounds: bn1, elem_width: w1 },
                ExprKind::PartSelect { base: b2, msb: m2, lsb: l2, bounds: bn2, elem_width: w2 },
            ) => m1 == m2 && l1 == l2 && bn1 == bn2 && w1 == w2 && self.exprs_equal(*b1, *b2),
            (
                ExprKind::IndexedPartSelect {
                    base: b1,
                    base_idx: i1,
                    width: w1,
                    ascending: a1,
                    bounds: bn1,
                    elem_width: ew1,
                },
                ExprKind::IndexedPartSelect {
                    base: b2,
                    base_idx: i2,
                    width: w2,
                    ascending: a2,
                    bounds: bn2,
                    elem_width: ew2,
                },
            ) => {
                w1 == w2
                    && a1 == a2
                    && bn1 == bn2
                    && ew1 == ew2
                    && self.exprs_equal(*b1, *b2)
                    && self.exprs_equal(*i1, *i2)
            }
            (
                ExprKind::ArrayIndex { base: b1, index: i1, dim: d1 },
                ExprKind::ArrayIndex { base: b2, index: i2, dim: d2 },
            ) => d1 == d2 && self.exprs_equal(*b1, *b2) && self.exprs_equal(*i1, *i2),
            (
                ExprKind::Resize { arg: a1, width: w1, signed: s1 },
                ExprKind::Resize { arg: a2, width: w2, signed: s2 },
            ) => w1 == w2 && s1 == s2 && self.exprs_equal(*a1, *a2),
            (ExprKind::CastSign { arg: a1, signed: s1 }, ExprKind::CastSign { arg: a2, signed: s2 }) => {
                s1 == s2 && self.exprs_equal(*a1, *a2)
            }
            (
                ExprKind::CastFourState { arg: a1, four_state: f1 },
                ExprKind::CastFourState { arg: a2, four_state: f2 },
            ) => f1 == f2 && self.exprs_equal(*a1, *a2),
            (ExprKind::SysCall { func: f1, args: a1 }, ExprKind::SysCall { func: f2, args: a2 }) => {
                f1 == f2 && a1.len() == a2.len() && a1.iter().zip(a2).all(|(&x, &y)| self.exprs_equal(x, y))
            }
            (
                ExprKind::Sampled { kind: k1, expr: e1, depth: d1, gate: g1, clock: c1, clock_posedge: cp1 },
                ExprKind::Sampled { kind: k2, expr: e2, depth: d2, gate: g2, clock: c2, clock_posedge: cp2 },
            ) => {
                k1 == k2
                    && d1 == d2
                    && cp1 == cp2
                    && self.exprs_equal(*e1, *e2)
                    && self.opt_exprs_equal(*g1, *g2)
                    && self.opt_exprs_equal(*c1, *c2)
            }
            (
                ExprKind::FuncCall { callee: c1, callee_inst: ci1, callee_scope_prefix: sp1, name: n1, args: a1 },
                ExprKind::FuncCall { callee: c2, callee_inst: ci2, callee_scope_prefix: sp2, name: n2, args: a2 },
            ) => {
                c1 == c2
                    && ci1 == ci2
                    && sp1 == sp2
                    && n1 == n2
                    && a1.len() == a2.len()
                    && a1.iter().zip(a2).all(|(&x, &y)| self.exprs_equal(x, y))
            }
            (ExprKind::AssignPattern(e1), ExprKind::AssignPattern(e2)) => {
                e1.len() == e2.len()
                    && e1.iter().zip(e2).all(|((k1, x1), (k2, x2))| k1 == k2 && self.exprs_equal(*x1, *x2))
            }
            (
                ExprKind::Tagged { member: m1, tag_index: t1, value: v1 },
                ExprKind::Tagged { member: m2, tag_index: t2, value: v2 },
            ) => m1 == m2 && t1 == t2 && self.opt_exprs_equal(*v1, *v2),
            (
                ExprKind::Matches { expr: e1, tagged_member: m1, guard: g1 },
                ExprKind::Matches { expr: e2, tagged_member: m2, guard: g2 },
            ) => m1 == m2 && self.exprs_equal(*e1, *e2) && self.opt_exprs_equal(*g1, *g2),
            _ => false,
        }
    }

    fn opt_exprs_equal(&self, a: Option<ExprId>, b: Option<ExprId>) -> bool {
        match (a, b) {
            (None, None) => true,
            (Some(x), Some(y)) => self.exprs_equal(x, y),
            _ => false,
        }
    }

    fn clocks_differ(&self, a: &SvaClock, b: &SvaClock) -> bool {
        a.edge != b.edge || !self.exprs_equal(a.signal, b.signal) || !self.opt_exprs_equal(a.iff, b.iff)
    }

    pub(super) fn seq_leading_clock<'b>(&self, seq: &'b SeqExpr) -> Option<&'b SvaClock> {
        match seq {
            SeqExpr::Clocked { clock, .. } => Some(clock),
            SeqExpr::MatchItems { seq: inner, .. }
            | SeqExpr::Repeat { seq: inner, .. }
            | SeqExpr::FirstMatch(inner)
            | SeqExpr::Throughout { seq: inner, .. } => self.seq_leading_clock(inner),
            SeqExpr::Fusion(l, _) | SeqExpr::Delay { lhs: Some(l), .. } => self.seq_leading_clock(l),
            SeqExpr::And(a, b) | SeqExpr::Or(a, b) | SeqExpr::Intersect(a, b) | SeqExpr::Within(a, b) => {
                match (self.seq_leading_clock(a), self.seq_leading_clock(b)) {
                    (Some(ca), Some(cb)) if !self.clocks_differ(ca, cb) => Some(ca),
                    _ => None,
                }
            }
            _ => None,
        }
    }

    fn seq_trailing_clock<'b>(&self, seq: &'b SeqExpr, cur: Option<&'b SvaClock>) -> Option<&'b SvaClock> {
        match seq {
            SeqExpr::Clocked { clock, seq: inner } => self.seq_trailing_clock(inner, Some(clock)),
            SeqExpr::MatchItems { seq: inner, .. }
            | SeqExpr::Repeat { seq: inner, .. }
            | SeqExpr::FirstMatch(inner)
            | SeqExpr::Throughout { seq: inner, .. } => self.seq_trailing_clock(inner, cur),
            SeqExpr::Fusion(l, r) | SeqExpr::Delay { lhs: Some(l), rhs: r, .. } => {
                let lc = self.seq_trailing_clock(l, cur);
                self.seq_trailing_clock(r, lc)
            }
            SeqExpr::Delay { lhs: None, rhs, .. } => self.seq_trailing_clock(rhs, cur),
            SeqExpr::And(a, b) | SeqExpr::Or(a, b) | SeqExpr::Intersect(a, b) | SeqExpr::Within(a, b) => {
                match (self.seq_trailing_clock(a, cur), self.seq_trailing_clock(b, cur)) {
                    (Some(ca), Some(cb)) if !self.clocks_differ(ca, cb) => Some(ca),
                    _ => cur,
                }
            }
            _ => cur,
        }
    }

    /// Validates IEEE 1800-2023 §16.13 multi-clock sequence and property rules.
    fn validate_multiclock_seq(&mut self, seq: &SeqExpr, cur_clk: Option<&SvaClock>, loc: Loc) -> bool {
        match seq {
            SeqExpr::Bool(_) => true,
            SeqExpr::Clocked { clock, seq: inner } => self.validate_multiclock_seq(inner, Some(clock), loc),
            SeqExpr::Repeat { seq: inner, .. }
            | SeqExpr::FirstMatch(inner)
            | SeqExpr::MatchItems { seq: inner, .. } => self.validate_multiclock_seq(inner, cur_clk, loc),
            SeqExpr::Fusion(l, r) => {
                if !self.validate_multiclock_seq(l, cur_clk, loc) {
                    return false;
                }
                let l_end = self.seq_trailing_clock(l, cur_clk);
                let r_start = self.seq_leading_clock(r);
                if let (Some(c1), Some(c2)) = (l_end, r_start) {
                    if self.clocks_differ(c1, c2) {
                        self.err(
                            loc,
                            "multi-clock sequence concatenation requires '##1', not '##0' (IEEE 1800-2023 §16.13.1)",
                        );
                        return false;
                    }
                }
                self.validate_multiclock_seq(r, l_end, loc)
            }
            SeqExpr::Delay { range, lhs, rhs } => {
                let eff_clk = if let Some(l) = lhs {
                    if !self.validate_multiclock_seq(l, cur_clk, loc) {
                        return false;
                    }
                    let l_end = self.seq_trailing_clock(l, cur_clk);
                    let r_start = self.seq_leading_clock(rhs);
                    if let (Some(c1), Some(c2)) = (l_end, r_start) {
                        if self.clocks_differ(c1, c2) && *range != CycleRange::exact(1) {
                            self.err(
                                loc,
                                "multi-clock sequence concatenation only allows '##1' delay between distinct clocks (IEEE 1800-2023 §16.13.1)",
                            );
                            return false;
                        }
                    }
                    l_end
                } else {
                    cur_clk
                };
                self.validate_multiclock_seq(rhs, eff_clk, loc)
            }
            SeqExpr::Intersect(a, b) | SeqExpr::Within(a, b) => {
                if !self.validate_multiclock_seq(a, cur_clk, loc) || !self.validate_multiclock_seq(b, cur_clk, loc) {
                    return false;
                }
                let ca = self.seq_leading_clock(a).or(cur_clk);
                let cb = self.seq_leading_clock(b).or(cur_clk);
                if let (Some(c1), Some(c2)) = (ca, cb) {
                    if self.clocks_differ(c1, c2) {
                        self.err(
                            loc,
                            "sequence operator cannot combine differently clocked sequences (IEEE 1800-2023 §16.13.1)",
                        );
                        return false;
                    }
                }
                true
            }
            SeqExpr::Throughout { seq: inner, .. } => {
                if let (Some(c1), Some(c2)) = (cur_clk, self.seq_leading_clock(inner)) {
                    if self.clocks_differ(c1, c2) {
                        self.err(loc, "sequence 'throughout' cannot span distinct clocks (IEEE 1800-2023 §16.13.1)");
                        return false;
                    }
                }
                self.validate_multiclock_seq(inner, cur_clk, loc)
            }
            SeqExpr::And(a, b) | SeqExpr::Or(a, b) => {
                self.validate_multiclock_seq(a, cur_clk, loc) && self.validate_multiclock_seq(b, cur_clk, loc)
            }
        }
    }

    pub(super) fn validate_multiclock_prop(&mut self, prop: &PropExpr, cur_clk: Option<&SvaClock>, loc: Loc) -> bool {
        match prop {
            PropExpr::Seq(s) | PropExpr::Strong(s) | PropExpr::Weak(s) => self.validate_multiclock_seq(s, cur_clk, loc),
            PropExpr::Clocked { clock, prop: inner } => self.validate_multiclock_prop(inner, Some(clock), loc),
            PropExpr::Not(inner) | PropExpr::AcceptOn { prop: inner, .. } => {
                self.validate_multiclock_prop(inner, cur_clk, loc)
            }
            PropExpr::Nexttime { prop: inner, .. } => {
                if cur_clk.is_none() {
                    self.err(
                        loc,
                        "temporal property operator 'nexttime' requires a leading clock (IEEE 1800-2023 §16.16.1)",
                    );
                    return false;
                }
                self.validate_multiclock_prop(inner, cur_clk, loc)
            }
            PropExpr::Always { prop: inner, .. } => {
                if cur_clk.is_none() {
                    self.err(
                        loc,
                        "temporal property operator 'always' requires a leading clock (IEEE 1800-2023 §16.16.1)",
                    );
                    return false;
                }
                self.validate_multiclock_prop(inner, cur_clk, loc)
            }
            PropExpr::Eventually { prop: inner, .. } => {
                if cur_clk.is_none() {
                    self.err(
                        loc,
                        "temporal property operator 'eventually' requires a leading clock (IEEE 1800-2023 §16.16.1)",
                    );
                    return false;
                }
                self.validate_multiclock_prop(inner, cur_clk, loc)
            }
            PropExpr::Until { lhs: a, rhs: b, .. } => {
                if cur_clk.is_none() {
                    self.err(
                        loc,
                        "temporal property operator 'until' requires a leading clock (IEEE 1800-2023 §16.16.1)",
                    );
                    return false;
                }
                self.validate_multiclock_prop(a, cur_clk, loc) && self.validate_multiclock_prop(b, cur_clk, loc)
            }
            PropExpr::And(a, b) | PropExpr::Or(a, b) | PropExpr::Implies(a, b) | PropExpr::Iff(a, b) => {
                self.validate_multiclock_prop(a, cur_clk, loc) && self.validate_multiclock_prop(b, cur_clk, loc)
            }
            PropExpr::OverlappedImplication { lhs, rhs }
            | PropExpr::NonOverlappedImplication { lhs, rhs }
            | PropExpr::FollowedBy { lhs, rhs, .. } => {
                if cur_clk.is_none() && self.seq_leading_clock(lhs).is_none() {
                    let op = match prop {
                        PropExpr::OverlappedImplication { .. } => "|->",
                        PropExpr::NonOverlappedImplication { .. } => "|=>",
                        _ => "#-#/#=#",
                    };
                    self.err(
                        loc,
                        format!("temporal property operator '{op}' requires a leading clock (IEEE 1800-2023 §16.16.1)"),
                    );
                    return false;
                }
                if !self.validate_multiclock_seq(lhs, cur_clk, loc) {
                    return false;
                }
                let next_clk = self.seq_trailing_clock(lhs, cur_clk);
                self.validate_multiclock_prop(rhs, next_clk, loc)
            }
            PropExpr::IfElse { then_prop, else_prop, .. } => {
                self.validate_multiclock_prop(then_prop, cur_clk, loc)
                    && else_prop.as_ref().is_none_or(|e| self.validate_multiclock_prop(e, cur_clk, loc))
            }
        }
    }

    fn collect_expr_locals(&self, eid: ExprId, out: &mut Vec<LocalId>) {
        let e = self.arena.get(eid);
        match &e.kind {
            ExprKind::Local(lid) => out.push(*lid),
            ExprKind::Unary { arg, .. }
            | ExprKind::Replicate { expr: arg, .. }
            | ExprKind::Member { base: arg, .. }
            | ExprKind::PartSelect { base: arg, .. }
            | ExprKind::Resize { arg, .. }
            | ExprKind::CastSign { arg, .. }
            | ExprKind::CastFourState { arg, .. } => self.collect_expr_locals(*arg, out),
            ExprKind::Binary { lhs, rhs, .. }
            | ExprKind::BitSelect { base: lhs, index: rhs, .. }
            | ExprKind::IndexedPartSelect { base: lhs, base_idx: rhs, .. }
            | ExprKind::ArrayIndex { base: lhs, index: rhs, .. } => {
                self.collect_expr_locals(*lhs, out);
                self.collect_expr_locals(*rhs, out);
            }
            ExprKind::Cond { cond, then_val, else_val } => {
                self.collect_expr_locals(*cond, out);
                self.collect_expr_locals(*then_val, out);
                self.collect_expr_locals(*else_val, out);
            }
            ExprKind::Concat(parts)
            | ExprKind::SysCall { args: parts, .. }
            | ExprKind::FuncCall { args: parts, .. } => {
                for &p in parts {
                    self.collect_expr_locals(p, out);
                }
            }
            ExprKind::Inside { expr, items } => {
                self.collect_expr_locals(*expr, out);
                for it in items {
                    match it {
                        crate::expr::InsideItem::Single(x) => self.collect_expr_locals(*x, out),
                        crate::expr::InsideItem::Range(l, h) => {
                            self.collect_expr_locals(*l, out);
                            self.collect_expr_locals(*h, out);
                        }
                    }
                }
            }
            ExprKind::Sampled { expr, gate, clock, .. } => {
                self.collect_expr_locals(*expr, out);
                if let Some(g) = gate {
                    self.collect_expr_locals(*g, out);
                }
                if let Some(c) = clock {
                    self.collect_expr_locals(*c, out);
                }
            }
            ExprKind::AssignPattern(entries) => {
                for (_, x) in entries {
                    self.collect_expr_locals(*x, out);
                }
            }
            ExprKind::Tagged { value, .. } => {
                if let Some(v) = value {
                    self.collect_expr_locals(*v, out);
                }
            }
            ExprKind::Matches { expr, guard, .. } => {
                self.collect_expr_locals(*expr, out);
                if let Some(g) = guard {
                    self.collect_expr_locals(*g, out);
                }
            }
            ExprKind::Const(_) | ExprKind::Symbol(_) | ExprKind::UnbasedUnsized(_) => {}
        }
    }

    fn check_expr_locals_assigned(
        &mut self,
        eid: ExprId,
        all_locals: &std::collections::HashSet<LocalId>,
        assigned: &std::collections::HashSet<LocalId>,
        loc: Loc,
    ) -> bool {
        let mut refs = Vec::new();
        self.collect_expr_locals(eid, &mut refs);
        for lid in refs {
            if all_locals.contains(&lid) && !assigned.contains(&lid) {
                self.err(loc, "SVA local variable is read before being assigned (IEEE 1800-2023 §16.10)");
                return false;
            }
        }
        true
    }

    fn check_seq_local_flow(
        &mut self,
        seq: &SeqExpr,
        all_locals: &std::collections::HashSet<LocalId>,
        assigned: &std::collections::HashSet<LocalId>,
        loc: Loc,
    ) -> Option<std::collections::HashSet<LocalId>> {
        match seq {
            SeqExpr::Bool(e) => {
                if !self.check_expr_locals_assigned(*e, all_locals, assigned, loc) {
                    return None;
                }
                Some(assigned.clone())
            }
            SeqExpr::Clocked { seq: inner, .. } | SeqExpr::FirstMatch(inner) => {
                self.check_seq_local_flow(inner, all_locals, assigned, loc)
            }
            SeqExpr::Repeat { range, seq: inner, .. } => {
                let after = self.check_seq_local_flow(inner, all_locals, assigned, loc)?;
                if range.min == 0 {
                    Some(assigned.clone())
                } else {
                    Some(after)
                }
            }
            SeqExpr::Throughout { cond, seq: inner } => {
                if !self.check_expr_locals_assigned(*cond, all_locals, assigned, loc) {
                    return None;
                }
                self.check_seq_local_flow(inner, all_locals, assigned, loc)
            }
            SeqExpr::MatchItems { seq: inner, assigns, calls } => {
                let mut cur = self.check_seq_local_flow(inner, all_locals, assigned, loc)?;
                for &(lid, rhs) in assigns {
                    if !self.check_expr_locals_assigned(rhs, all_locals, &cur, loc) {
                        return None;
                    }
                    cur.insert(lid);
                }
                for call in calls {
                    for &arg in &call.args {
                        if !self.check_expr_locals_assigned(arg, all_locals, &cur, loc) {
                            return None;
                        }
                    }
                }
                Some(cur)
            }
            SeqExpr::Fusion(a, b) | SeqExpr::Delay { lhs: Some(a), rhs: b, .. } => {
                let mid = self.check_seq_local_flow(a, all_locals, assigned, loc)?;
                self.check_seq_local_flow(b, all_locals, &mid, loc)
            }
            SeqExpr::Delay { lhs: None, rhs, .. } => self.check_seq_local_flow(rhs, all_locals, assigned, loc),
            SeqExpr::Or(a, b) => {
                let fa = self.check_seq_local_flow(a, all_locals, assigned, loc)?;
                let fb = self.check_seq_local_flow(b, all_locals, assigned, loc)?;
                Some(fa.intersection(&fb).copied().collect())
            }
            SeqExpr::And(a, b) | SeqExpr::Intersect(a, b) | SeqExpr::Within(a, b) => {
                let fa = self.check_seq_local_flow(a, all_locals, assigned, loc)?;
                let fb = self.check_seq_local_flow(b, all_locals, assigned, loc)?;
                Some(fa.union(&fb).copied().collect())
            }
        }
    }

    fn check_prop_local_flow(
        &mut self,
        prop: &PropExpr,
        all_locals: &std::collections::HashSet<LocalId>,
        assigned: &std::collections::HashSet<LocalId>,
        loc: Loc,
    ) -> bool {
        match prop {
            PropExpr::Seq(s) | PropExpr::Strong(s) | PropExpr::Weak(s) => {
                self.check_seq_local_flow(s, all_locals, assigned, loc).is_some()
            }
            PropExpr::Clocked { prop: inner, .. }
            | PropExpr::Not(inner)
            | PropExpr::Nexttime { prop: inner, .. }
            | PropExpr::Always { prop: inner, .. }
            | PropExpr::Eventually { prop: inner, .. } => self.check_prop_local_flow(inner, all_locals, assigned, loc),
            PropExpr::AcceptOn { cond, prop: inner, .. } => {
                self.check_expr_locals_assigned(*cond, all_locals, assigned, loc)
                    && self.check_prop_local_flow(inner, all_locals, assigned, loc)
            }
            PropExpr::And(a, b)
            | PropExpr::Or(a, b)
            | PropExpr::Implies(a, b)
            | PropExpr::Iff(a, b)
            | PropExpr::Until { lhs: a, rhs: b, .. } => {
                self.check_prop_local_flow(a, all_locals, assigned, loc)
                    && self.check_prop_local_flow(b, all_locals, assigned, loc)
            }
            PropExpr::OverlappedImplication { lhs, rhs }
            | PropExpr::NonOverlappedImplication { lhs, rhs }
            | PropExpr::FollowedBy { lhs, rhs, .. } => {
                let Some(mid) = self.check_seq_local_flow(lhs, all_locals, assigned, loc) else {
                    return false;
                };
                self.check_prop_local_flow(rhs, all_locals, &mid, loc)
            }
            PropExpr::IfElse { cond, then_prop, else_prop } => {
                self.check_expr_locals_assigned(*cond, all_locals, assigned, loc)
                    && self.check_prop_local_flow(then_prop, all_locals, assigned, loc)
                    && else_prop.as_ref().is_none_or(|e| self.check_prop_local_flow(e, all_locals, assigned, loc))
            }
        }
    }

    pub(super) fn validate_sva_local_flow(
        &mut self,
        prop: &PropExpr,
        sva_locals: &[(LocalId, RtlType, Option<ExprId>)],
        loc: Loc,
    ) -> bool {
        let all_locals: std::collections::HashSet<LocalId> = sva_locals.iter().map(|(id, _, _)| *id).collect();
        let mut assigned: std::collections::HashSet<LocalId> = std::collections::HashSet::new();
        for (lid, _, init_opt) in sva_locals {
            if let Some(init_e) = init_opt {
                if !self.check_expr_locals_assigned(*init_e, &all_locals, &assigned, loc) {
                    return false;
                }
                assigned.insert(*lid);
            }
        }
        self.check_prop_local_flow(prop, &all_locals, &assigned, loc)
    }

    /// Binds one actual argument passed to a `sequence`, `property`, or `checker` formal.
    pub(super) fn bind_actual_arg(&mut self, act_node: NodeId, ctx: SvaBindCtx<'_>) -> Option<ActualSubst> {
        let SvaBindCtx { tree_idx, inst_id, scope_prefix, gen_consts, substs, .. } = ctx;
        let t = self.tree(tree_idx);
        if t.kind(act_node) == SyntaxKind::SequenceExpr {
            let sva_val = self.bind_seq_or_prop(act_node, ctx)?;
            return Some(ActualSubst { expr_id: None, sva_val, unbounded_dollar: false });
        }
        // Check if `act_node` is `$`, a bare/scoped identifier referencing a formal parameter, or named sequence/property.
        if t.kind(act_node) == SyntaxKind::NameExpr {
            let raw = t.bare_text(act_node);
            let ident = raw.trim().strip_prefix('\\').unwrap_or(raw.trim());
            if ident == "$" {
                let loc = self.loc_of(tree_idx, act_node);
                let dummy = self.arena.alloc(
                    ExprKind::Const(CVal::new(1, false, 0)),
                    RtlType::Integral { width: 1, signed: false, four_state: false },
                    Some(CVal::new(1, false, 0)),
                    loc,
                );
                return Some(ActualSubst {
                    expr_id: None,
                    sva_val: SvaValue::Seq(SeqExpr::Bool(dummy)),
                    unbounded_dollar: true,
                });
            }
            if let Some(existing) = substs.get(ident) {
                return Some(existing.clone());
            }
            if self.find_sva_decl(inst_id, scope_prefix, None, ident).is_some() {
                let sva_val = self.bind_leaf_operand(act_node, ctx)?;
                return Some(ActualSubst { expr_id: None, sva_val, unbounded_dollar: false });
            }
        } else if t.kind(act_node) == SyntaxKind::ScopedExpr {
            let toks: Vec<&str> = t.token_range(act_node).into_iter().map(|ti| &*t.tokens[ti as usize].text).collect();
            if let [pkg, "::", raw] = toks.as_slice() {
                let ident = raw.strip_prefix('\\').unwrap_or(raw);
                if self.find_sva_decl(inst_id, scope_prefix, Some(pkg), ident).is_some() {
                    let sva_val = self.bind_leaf_operand(act_node, ctx)?;
                    return Some(ActualSubst { expr_id: None, sva_val, unbounded_dollar: false });
                }
            }
        }
        // Bind untyped expression (preserving `'0`/`'1`/`'x`/`'z` as `UnbasedUnsized` for context-determined uses)
        // alongside a 1-bit boolean view for direct `SeqExpr::Bool` usage.
        let (raw_expr, cond_expr, b_diags) = {
            let mut binder = self.make_expr_binder(inst_id, scope_prefix, gen_consts, substs);
            let raw_expr = binder.bind_untyped_actual(tree_idx, act_node);
            let cond_expr = binder.bind_condition(tree_idx, act_node);
            (raw_expr, cond_expr, binder.diags)
        };
        self.diags.extend(b_diags);
        let expr_id = raw_expr?;
        let bool_id = cond_expr?;
        Some(ActualSubst {
            expr_id: Some(expr_id),
            sva_val: SvaValue::Seq(SeqExpr::Bool(bool_id)),
            unbounded_dollar: false,
        })
    }
}

fn extract_sva_formals(t: &Tree, decl: NodeId) -> Vec<(String, Option<NodeId>)> {
    let mut out = Vec::new();
    let Some(pl) = t.child(decl, SyntaxKind::PortList) else { return out };
    for p in t.children(pl).filter(|&c| t.kind(c) == SyntaxKind::Port) {
        for d in t.children(p).filter(|&c| t.kind(c) == SyntaxKind::Declarator) {
            let Some(nm_node) = t.child(d, SyntaxKind::Name) else { continue };
            let Some(&last) = t.token_range(nm_node).last() else { continue };
            let raw = &*t.tokens[last as usize].text;
            let name = raw.strip_prefix('\\').unwrap_or(raw).to_string();
            let def = t
                .children(d)
                .find(|&c| !matches!(t.kind(c), SyntaxKind::Name | SyntaxKind::Dim | SyntaxKind::Attribute));
            out.push((name, def));
        }
    }
    out
}
