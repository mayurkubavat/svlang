//! Function/task calls, `let` expansion, system functions, and subroutine
//! signature extraction for [`ExprBinder`].
//!
//! # Responsibilities
//!
//! - Binding user function calls, named/positional argument mapping
//!   ([`parse_arg_list_slots`], [`resolve_call_arg_map`]), and IEEE 1800 `let`
//!   macro-like expressions with cycle guards.
//! - Resolving built-in system functions (`$clog2`, `$bits`, `$size`, `$signed`,
//!   `$countones`, `$onehot`, SVA sampled-value functions, etc.).
//! - Resolving subroutine parameter/return `DataType` CST nodes into [`RtlType`].

use sv_syntax::{NodeId, SyntaxKind, Tree};

use crate::elab_ir::{
    ElabItemKind, ElaboratedDesign, FieldDefault, InstanceId, PackedField, PortDir, RtlType, SymbolId,
};
use crate::fx::FxMap;
use sv_ir::cval::{range_len_u32, CVal, MAX_ARRAY_ELEMS, MAX_BIT_WIDTH, MAX_SVA_CYCLES};
use sv_ir::Loc;

use super::ir::{cval_pos_u32, eval_bit_sysfunc, eval_clog2, eval_countbits, query_type_bounds, total_type_bits};
use super::{ExprBinder, ExprDiag, ExprId, ExprKind, SampledKind, SysFunc};

/// A packed struct or union member while its layout is computed: name, type, bit width and
/// the declared range of a one-dimensional packed vector member.
type RawMember = (String, RtlType, u32, Option<(i128, i128)>);

impl<'a> ExprBinder<'a> {
    pub(super) fn bind_call(
        &mut self,
        tree_idx: usize,
        node: NodeId,
        kids: &[NodeId],
        ctx: Option<(u32, bool, bool)>,
        loc: Loc,
    ) -> Option<ExprId> {
        let callee_node = *kids.first()?;
        let t = self.tree(tree_idx);
        let al = t.child(node, SyntaxKind::ArgList);
        let slots = parse_arg_list_slots(t, al);

        // Method call on an enum (`e.first()`, `e.last()`, `e.num()`, `e.next()`, `e.prev()`).
        if t.kind(callee_node) == SyntaxKind::MemberExpr {
            let mkids = Self::expr_kids(t, callee_node);
            let mname = t.own_token_texts(callee_node).last()?;
            if slots.is_empty() && matches!(mname, "first" | "last" | "num" | "next" | "prev") {
                return self.bind_member(tree_idx, callee_node, &mkids, ctx, loc);
            }
        }

        // Hierarchical function call (`u0.fn(x)`, `top.fn(x)`, `$root.top.fn(x)`, `g[0].fn(x)`).
        if t.kind(callee_node) == SyntaxKind::MemberExpr {
            if let Some(hier_path) = self.eval_hier_path(tree_idx, callee_node) {
                match self.design.resolve_hierarchical_subroutine(self.inst_id, self.scope_prefix, &hier_path) {
                    Some((ElabItemKind::DpiImport, fn_tree, fn_node, _, _)) => {
                        let what = dpi_import_kind(self.tree(fn_tree), fn_node);
                        self.unsup(
                            loc,
                            format!("DPI-C import {what} '{hier_path}' is not supported in RTL/formal lowering"),
                        );
                        return None;
                    }
                    Some((ElabItemKind::FunctionDecl, fn_tree, fn_node, fn_inst, fn_scope_prefix)) => {
                        let formals = extract_subroutine_formals(self.tree(fn_tree), fn_node);
                        let formal_names: Vec<&str> = formals.iter().map(|f| f.name.as_str()).collect();
                        let callee_desc = format!("function '{hier_path}'");
                        let mapped = resolve_call_arg_map(&slots, &formal_names, &callee_desc, loc, &mut self.diags)?;
                        let mut bound_args = Vec::with_capacity(formals.len());
                        for (i, formal) in formals.iter().enumerate() {
                            let fty = self.resolve_subroutine_dtype(
                                fn_tree,
                                formal.dtype,
                                formal.decl,
                                fn_inst,
                                &fn_scope_prefix,
                            )?;
                            if let Some(arg_n) = mapped[i] {
                                let b = self.bind_assigned(tree_idx, arg_n, &fty)?;
                                bound_args.push(b);
                            } else if let Some(def_n) = formal.default_expr {
                                let b = self.bind_assigned(fn_tree, def_n, &fty)?;
                                bound_args.push(b);
                            } else {
                                self.err(loc, format!("missing argument '{}' in call to '{hier_path}'", formal.name));
                                return None;
                            }
                        }
                        let ret_ty = self.resolve_function_return_type(fn_tree, fn_node, fn_inst, &fn_scope_prefix)?;
                        let id = self.arena.alloc(
                            ExprKind::FuncCall {
                                callee: (fn_tree, fn_node),
                                callee_inst: fn_inst,
                                callee_scope_prefix: fn_scope_prefix,
                                name: hier_path,
                                args: bound_args,
                            },
                            ret_ty,
                            None,
                            loc,
                        );
                        return Some(self.apply_ctx(id, ctx, ctx.is_some(), loc));
                    }
                    _ => {}
                }
            }
        }

        let (pkg, callee_name) = match t.kind(callee_node) {
            SyntaxKind::NameExpr => {
                let raw = t.bare_text(callee_node);
                (None, raw.trim().strip_prefix('\\').unwrap_or(raw.trim()).to_string())
            }
            SyntaxKind::ScopedExpr => {
                let toks: Vec<&str> =
                    t.token_range(callee_node).into_iter().map(|ti| &*t.tokens[ti as usize].text).collect();
                if let [p, "::", nm] = toks.as_slice() {
                    (Some((*p).to_string()), nm.strip_prefix('\\').unwrap_or(nm).to_string())
                } else {
                    self.err(loc, format!("unsupported call target '{}'", t.bare_text(callee_node)));
                    return None;
                }
            }
            _ => {
                self.err(loc, format!("unsupported call target '{}'", t.bare_text(callee_node)));
                return None;
            }
        };

        if callee_name.starts_with('$') {
            return self.bind_syscall(tree_idx, &callee_name, &slots, ctx, loc);
        }

        // Parameterized `let` call (`let clamp(x) = ...;`) before function lookup.
        if let Some((lt_tree, lt_node, lt_inst, lt_prefix, lt_consts)) =
            self.resolve_let_decl(pkg.as_deref(), &callee_name)
        {
            return self.expand_let_decl(lt_tree, lt_node, lt_inst, &lt_prefix, &lt_consts, tree_idx, al, ctx, loc);
        }

        // User-defined `function` call (in current instance/generate scope, package import, or `$unit`).
        let resolved = match (&pkg, enclosing_package(self.tree(tree_idx), node)) {
            (None, Some(home)) => self.design.resolve_subroutine_in_package(&home, &callee_name),
            _ => self.design.resolve_subroutine(self.inst_id, self.scope_prefix, pkg.as_deref(), &callee_name),
        };
        let (fn_tree, fn_node, fn_inst, fn_scope_prefix) = match resolved {
            Some((ElabItemKind::FunctionDecl, tr, nd, inst_opt, sp)) => (tr, nd, inst_opt, sp),
            Some((ElabItemKind::DpiImport, tr, nd, _, _)) => {
                let what = dpi_import_kind(self.tree(tr), nd);
                let target = pkg.as_deref().map_or_else(|| callee_name.clone(), |p| format!("{p}::{callee_name}"));
                self.unsup(loc, format!("DPI-C import {what} '{target}' is not supported in RTL/formal lowering"));
                return None;
            }
            _ => {
                self.err(loc, format!("undeclared function '{callee_name}'"));
                return None;
            }
        };

        // Determine return type and formal port types of `fn_node`.
        let formals = extract_subroutine_formals(self.tree(fn_tree), fn_node);
        let formal_names: Vec<&str> = formals.iter().map(|f| f.name.as_str()).collect();
        let callee_desc = format!("function '{callee_name}'");
        let mapped = resolve_call_arg_map(&slots, &formal_names, &callee_desc, loc, &mut self.diags)?;

        let mut bound_args = Vec::with_capacity(formals.len());
        for (i, formal) in formals.iter().enumerate() {
            let fty = self.resolve_subroutine_dtype(fn_tree, formal.dtype, formal.decl, fn_inst, &fn_scope_prefix)?;
            if let Some(arg_n) = mapped[i] {
                let b = self.bind_assigned(tree_idx, arg_n, &fty)?;
                bound_args.push(b);
            } else if let Some(def_n) = formal.default_expr {
                let b = self.bind_assigned(fn_tree, def_n, &fty)?;
                bound_args.push(b);
            } else {
                self.err(loc, format!("missing argument '{}' in call to '{callee_name}'", formal.name));
                return None;
            }
        }

        let ret_ty = self.resolve_function_return_type(fn_tree, fn_node, fn_inst, &fn_scope_prefix)?;
        let id = self.arena.alloc(
            ExprKind::FuncCall {
                callee: (fn_tree, fn_node),
                callee_inst: fn_inst,
                callee_scope_prefix: fn_scope_prefix,
                name: callee_name,
                args: bound_args,
            },
            ret_ty,
            None,
            loc,
        );
        Some(self.apply_ctx(id, ctx, ctx.is_some(), loc))
    }

    fn bind_clock_arg(&mut self, tree_idx: usize, c_node: NodeId) -> Option<(ExprId, Option<bool>)> {
        let t = self.tree(tree_idx);
        if t.kind(c_node) == SyntaxKind::TimingControl {
            if let Some(ev) = t.children(c_node).find(|&k| t.kind(k) == SyntaxKind::EventExpr) {
                let inner = t.child(ev, SyntaxKind::EventExpr).unwrap_or(ev);
                let own: Vec<&str> = t.own_token_texts(inner).collect();
                let posedge = if own.contains(&"posedge") {
                    Some(true)
                } else if own.contains(&"negedge") {
                    Some(false)
                } else {
                    None
                };
                let sig = *Self::expr_kids(t, inner).first()?;
                return Some((self.bind_self(tree_idx, sig)?, posedge));
            }
            if let Some(ne) = t.child(c_node, SyntaxKind::NameExpr) {
                return Some((self.bind_self(tree_idx, ne)?, None));
            }
        }
        Some((self.bind_self(tree_idx, c_node)?, None))
    }

    #[allow(clippy::type_complexity)]
    pub(super) fn resolve_let_decl(
        &self,
        pkg: Option<&str>,
        name: &str,
    ) -> Option<(usize, NodeId, InstanceId, String, Vec<(String, CVal)>)> {
        let decl_matches = |t: &Tree, nd: NodeId| -> bool {
            let Some(nm_n) = t.child(nd, SyntaxKind::Name) else { return false };
            let Some(&last) = t.token_range(nm_n).last() else { return false };
            let raw = &*t.tokens[last as usize].text;
            raw.strip_prefix('\\').unwrap_or(raw) == name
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
        if let Some(pkg_name) = pkg {
            let p = if pkg_name == "$unit" { &self.design.unit_scope } else { self.design.packages.get(pkg_name)? };
            for &(ref nm, k, tr, nd, _) in &p.subroutines {
                if k == ElabItemKind::LetDecl && nm == name {
                    return Some((tr, nd, self.inst_id, String::new(), pkg_consts_of(p)));
                }
            }
            return None;
        }
        let inst = self.design.instance(self.inst_id);
        let mut prefix = self.scope_prefix;
        loop {
            for item in &inst.items {
                if item.kind == ElabItemKind::LetDecl
                    && item.scope_prefix == prefix
                    && decl_matches(self.tree(item.tree), item.node)
                {
                    return Some((
                        item.tree,
                        item.node,
                        self.inst_id,
                        item.scope_prefix.clone(),
                        item.gen_consts.clone(),
                    ));
                }
            }
            for (sp, imp_pkg, imp_item) in &inst.imports {
                if sp == prefix && imp_item.as_deref().is_none_or(|x| x == name) {
                    if let Some(p) = self.design.packages.get(imp_pkg) {
                        for &(ref nm, k, tr, nd, _) in &p.subroutines {
                            if k == ElabItemKind::LetDecl && nm == name {
                                return Some((tr, nd, self.inst_id, String::new(), pkg_consts_of(p)));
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
        for &(ref nm, k, tr, nd, _) in &self.design.unit_scope.subroutines {
            if k == ElabItemKind::LetDecl && nm == name {
                return Some((tr, nd, self.inst_id, String::new(), pkg_consts_of(&self.design.unit_scope)));
            }
        }
        for (imp_pkg, imp_item) in &self.design.unit_scope.imports {
            if imp_item.as_deref().is_none_or(|x| x == name) {
                if let Some(p) = self.design.packages.get(imp_pkg) {
                    for &(ref nm, k, tr, nd, _) in &p.subroutines {
                        if k == ElabItemKind::LetDecl && nm == name {
                            return Some((tr, nd, self.inst_id, String::new(), pkg_consts_of(p)));
                        }
                    }
                }
            }
        }
        None
    }

    #[allow(clippy::too_many_arguments)]
    pub(super) fn expand_let_decl(
        &mut self,
        lt_tree: usize,
        lt_node: NodeId,
        lt_inst: InstanceId,
        lt_prefix: &str,
        lt_consts: &[(String, CVal)],
        call_tree: usize,
        arg_list: Option<NodeId>,
        ctx: Option<(u32, bool, bool)>,
        loc: Loc,
    ) -> Option<ExprId> {
        if self.let_depth >= 32 {
            self.err(loc, "recursive 'let' expansion exceeds maximum depth (32)");
            return None;
        }
        let dt = self.tree(lt_tree);
        // Extract formals `(name, optional_dtype, decl, default_expr)` from `PortList` if present.
        let mut formals: Vec<(String, Option<NodeId>, NodeId, Option<NodeId>)> = Vec::new();
        if let Some(pl) = dt.child(lt_node, SyntaxKind::PortList) {
            let mut cur_dt: Option<NodeId> = None;
            for p in dt.children(pl).filter(|&c| dt.kind(c) == SyntaxKind::Port) {
                if let Some(pdt) = dt.child(p, SyntaxKind::DataType) {
                    let is_untyped =
                        dt.token_range(pdt).into_iter().all(|ti| &*dt.tokens[ti as usize].text == "untyped");
                    cur_dt = if is_untyped { None } else { Some(pdt) };
                }
                for d in dt.children(p).filter(|&c| dt.kind(c) == SyntaxKind::Declarator) {
                    let Some(nm_n) = dt.child(d, SyntaxKind::Name) else { continue };
                    let Some(&last) = dt.token_range(nm_n).last() else { continue };
                    let raw = &*dt.tokens[last as usize].text;
                    let fname = raw.strip_prefix('\\').unwrap_or(raw).to_string();
                    let def = dt
                        .children(d)
                        .find(|&c| !matches!(dt.kind(c), SyntaxKind::Name | SyntaxKind::Dim | SyntaxKind::Attribute));
                    formals.push((fname, cur_dt, d, def));
                }
            }
        }

        let slots = parse_arg_list_slots(self.tree(call_tree), arg_list);
        let formal_names: Vec<&str> = formals.iter().map(|(n, _, _, _)| n.as_str()).collect();
        let mapped = resolve_call_arg_map(&slots, &formal_names, "'let' construct", loc, &mut self.diags)?;

        let mut substs = FxMap::default();
        for (pos, (fname, fdt, fdecl, def_node)) in formals.iter().enumerate() {
            let formal_ty = match *fdt {
                Some(dt_node) => Some(self.resolve_subroutine_dtype(
                    lt_tree,
                    Some(dt_node),
                    Some(*fdecl),
                    Some(lt_inst),
                    lt_prefix,
                )?),
                None => None,
            };
            if let Some(act_e) = mapped[pos] {
                let bound = match &formal_ty {
                    Some(fty) => self.bind_assigned(call_tree, act_e, fty)?,
                    None => self.bind_untyped_actual(call_tree, act_e)?,
                };
                substs.insert(fname.clone(), bound);
            } else if let Some(def_e) = *def_node {
                let mut def_binder =
                    ExprBinder::new(self.trees, self.design, lt_inst, lt_prefix, lt_consts, self.arena);
                def_binder.extra_tree = self.extra_tree;
                def_binder.let_depth = self.let_depth + 1;
                let bound_opt = match &formal_ty {
                    Some(fty) => def_binder.bind_assigned(lt_tree, def_e, fty),
                    None => def_binder.bind_untyped_actual(lt_tree, def_e),
                };
                self.diags.extend(def_binder.diags);
                substs.insert(fname.clone(), bound_opt?);
            } else {
                self.err(loc, format!("missing actual argument for 'let' formal '{fname}'"));
                return None;
            }
        }

        let body_expr = Self::expr_kids(self.tree(lt_tree), lt_node)
            .into_iter()
            .rfind(|&c| !matches!(self.tree(lt_tree).kind(c), SyntaxKind::Name | SyntaxKind::PortList))?;
        let mut let_binder = ExprBinder::new(self.trees, self.design, lt_inst, lt_prefix, lt_consts, self.arena);
        let_binder.extra_tree = self.extra_tree;
        let_binder.expr_substs = substs;
        let_binder.let_depth = self.let_depth + 1;
        let res = let_binder.bind_node(lt_tree, body_expr, ctx);
        self.diags.extend(let_binder.diags);
        let id = res?;
        Some(self.apply_ctx(id, ctx, ctx.is_some(), loc))
    }

    /// Resolves the [`RtlType`] of a subroutine formal port or local variable declaration,
    /// combining an optional `DataType` node with any unpacked `Dim` nodes on `decl`.
    ///
    /// Returns `None` and records an [`ExprDiag`] in `self.diags` when the type is unknown,
    /// non-synthesizable, or has invalid or out-of-bounds dimensions.
    pub fn resolve_subroutine_dtype(
        &mut self,
        tree_idx: usize,
        dtype: Option<NodeId>,
        decl: Option<NodeId>,
        owner_inst: Option<InstanceId>,
        owner_prefix: &str,
    ) -> Option<RtlType> {
        let base = match dtype {
            None => RtlType::Integral { width: 1, signed: false, four_state: true },
            Some(dt) => self.eval_simple_dtype(tree_idx, dt, owner_inst, owner_prefix)?,
        };
        if let Some(d) = decl {
            let t = self.tree(tree_idx);
            let udims: Vec<NodeId> = t.children(d).filter(|&c| t.kind(c) == SyntaxKind::Dim).collect();
            if !udims.is_empty() {
                let mut bounds = Vec::with_capacity(udims.len());
                let mut total_elems: u32 = 1;
                for dim in udims {
                    let dloc = self.loc_of(tree_idx, dim);
                    let Some((l, r)) = self.eval_dim_bounds(tree_idx, dim) else {
                        self.err(dloc, "unpacked array dimension requires positive constant bounds");
                        return None;
                    };
                    let Some(len) = range_len_u32(l, r, MAX_ARRAY_ELEMS) else {
                        self.err(dloc, "unpacked array dimension exceeds maximum element count");
                        return None;
                    };
                    let Some(next_elems) = total_elems.checked_mul(len).filter(|&n| n <= MAX_ARRAY_ELEMS) else {
                        self.err(dloc, "unpacked array exceeds maximum element count");
                        return None;
                    };
                    total_elems = next_elems;
                    bounds.push((l, r));
                }
                return Some(RtlType::UnpackedArray { elem: Box::new(base), dims: bounds });
            }
        }
        Some(base)
    }

    /// Resolves the return [`RtlType`] of a `FunctionDecl` CST node.
    ///
    /// Returns `None` and records an [`ExprDiag`] in `self.diags` when the return type is unknown,
    /// non-synthesizable, or has invalid dimensions.
    pub fn resolve_function_return_type(
        &mut self,
        tree_idx: usize,
        fn_node: NodeId,
        owner_inst: Option<InstanceId>,
        owner_prefix: &str,
    ) -> Option<RtlType> {
        let t = self.tree(tree_idx);
        let Some(rt) = t.child(fn_node, SyntaxKind::ReturnType) else {
            return Some(RtlType::Integral { width: 1, signed: false, four_state: true });
        };
        if t.bare_text(rt).trim() == "void" {
            return Some(RtlType::Void);
        }
        match t.child(rt, SyntaxKind::DataType) {
            Some(dt) => self.eval_simple_dtype(tree_idx, dt, owner_inst, owner_prefix),
            None => {
                let signed = t.own_token_texts(rt).any(|s| s == "signed");
                let dims: Vec<NodeId> = t.children(rt).filter(|&c| t.kind(c) == SyntaxKind::Dim).collect();
                let mut w = 1u32;
                for d in dims {
                    let dloc = self.loc_of(tree_idx, d);
                    let Some((l, r)) = self.eval_dim_bounds(tree_idx, d) else {
                        self.err(dloc, "packed return dimension requires constant bounds");
                        return None;
                    };
                    let Some(cnt) = range_len_u32(l, r, MAX_BIT_WIDTH) else {
                        self.err(dloc, "packed return dimension exceeds maximum bit width");
                        return None;
                    };
                    let Some(next_w) = w.checked_mul(cnt).filter(|&n| n <= MAX_BIT_WIDTH) else {
                        self.err(dloc, "packed return type exceeds maximum bit width");
                        return None;
                    };
                    w = next_w;
                }
                Some(RtlType::Integral { width: w, signed, four_state: true })
            }
        }
    }

    fn leaf_is_integral(mut ty: &RtlType) -> bool {
        while let RtlType::UnpackedArray { elem, .. } = ty {
            ty = elem;
        }
        matches!(ty, RtlType::Integral { .. })
    }

    /// Resolves 1-D packed vector bounds `(left, right)` for a CST `DataType` node `dtype`
    /// whose resolved [`RtlType`] is `resolved_ty`, supporting inline ranges (`logic [63:6]`,
    /// `logic [6:63]`) and `typedef`-backed packed ranges (`typedef logic [63:6] addr_t`).
    pub fn resolve_dtype_packed_bounds(
        &mut self,
        tree_idx: usize,
        dtype: Option<NodeId>,
        resolved_ty: &RtlType,
        owner_inst: Option<InstanceId>,
        owner_prefix: &str,
    ) -> Option<(i128, i128)> {
        if !Self::leaf_is_integral(resolved_ty) {
            return None;
        }
        let dt = dtype?;
        let pdims: Vec<NodeId> = {
            let t = self.tree(tree_idx);
            t.children(dt).filter(|&c| t.kind(c) == SyntaxKind::Dim).collect()
        };
        if pdims.len() == 1 {
            return self.eval_dim_bounds(tree_idx, pdims[0]);
        }
        if !pdims.is_empty() {
            return None;
        }
        let t = self.tree(tree_idx);
        let head: Vec<&str> =
            t.token_range(dt).into_iter().map(|ti| &*t.tokens[ti as usize].text).take_while(|x| *x != "[").collect();
        let inst = owner_inst.unwrap_or(self.inst_id);
        match head.as_slice() {
            [pkg, "::", nm] => self.design.resolve_named_type_bounds(inst, owner_prefix, Some(pkg), nm),
            [nm] => {
                if self.local_typedefs.contains_key(*nm) {
                    return self.local_typedef_bounds.get(*nm).copied();
                }
                match enclosing_package(t, dt) {
                    Some(pkg) => self.design.resolve_type_bounds_in_package(&pkg, nm),
                    None => self.design.resolve_named_type_bounds(inst, owner_prefix, None, nm),
                }
            }
            _ => None,
        }
    }

    /// Resolves 1-D packed vector bounds `(left, right)` for a `FunctionDecl` return type,
    /// supporting explicit `DataType` returns (`function logic [63:6] f(...)`, `typedef` returns)
    /// and implicit vector returns (`function [63:6] f(...)`).
    pub fn resolve_function_return_packed_bounds(
        &mut self,
        tree_idx: usize,
        fn_node: NodeId,
        resolved_ty: &RtlType,
        owner_inst: Option<InstanceId>,
        owner_prefix: &str,
    ) -> Option<(i128, i128)> {
        if !Self::leaf_is_integral(resolved_ty) {
            return None;
        }
        let rt = self.tree(tree_idx).child(fn_node, SyntaxKind::ReturnType)?;
        if let Some(dt) = self.tree(tree_idx).child(rt, SyntaxKind::DataType) {
            return self.resolve_dtype_packed_bounds(tree_idx, Some(dt), resolved_ty, owner_inst, owner_prefix);
        }
        let dims: Vec<NodeId> = {
            let t = self.tree(tree_idx);
            t.children(rt).filter(|&c| t.kind(c) == SyntaxKind::Dim).collect()
        };
        if dims.len() == 1 {
            self.eval_dim_bounds(tree_idx, dims[0])
        } else {
            None
        }
    }

    /// Evaluates a CST `DataType` node inside `(owner_inst, owner_prefix)` into an [`RtlType`],
    /// supporting built-in integer/vector keywords, inline packed and unpacked `struct`/`union`
    /// types, and scoped or lexical `typedef`s.
    ///
    /// Returns `None` and records an [`ExprDiag`] in `self.diags` on unknown, invalid, or
    /// non-synthesizable types instead of falling back to 1-bit `logic`.
    pub fn eval_simple_dtype(
        &mut self,
        tree_idx: usize,
        dt: NodeId,
        owner_inst: Option<InstanceId>,
        owner_prefix: &str,
    ) -> Option<RtlType> {
        let loc = self.loc_of(tree_idx, dt);
        let t = self.tree(tree_idx);
        let own: Vec<&str> = t.own_token_texts(dt).collect();
        if own.first() == Some(&"void") {
            return Some(RtlType::Void);
        }
        let pdims: Vec<NodeId> = t.children(dt).filter(|&c| t.kind(c) == SyntaxKind::Dim).collect();

        // Inline `struct` / `union` (packed or unpacked).
        if own.contains(&"struct") || own.contains(&"union") {
            let is_union = own.contains(&"union");
            let is_packed = own.contains(&"packed") || (is_union && own.contains(&"soft"));
            let signed = own.contains(&"signed") && !own.contains(&"unsigned");
            let members: Vec<NodeId> = t.children(dt).filter(|&c| t.kind(c) == SyntaxKind::DataDecl).collect();
            if is_packed {
                let mut raw_members: Vec<RawMember> = Vec::new();
                for m in members {
                    let mdt = self.tree(tree_idx).child(m, SyntaxKind::DataType);
                    // The member's own range, when its type is written with one packed dimension.
                    let mdims: Vec<NodeId> = match mdt {
                        Some(dt) => self
                            .tree(tree_idx)
                            .children(dt)
                            .filter(|&c| self.tree(tree_idx).kind(c) == SyntaxKind::Dim)
                            .collect(),
                        None => Vec::new(),
                    };
                    let mbounds = match mdims.as_slice() {
                        [dim] => self.eval_dim_bounds(tree_idx, *dim),
                        _ => None,
                    };
                    let decls: Vec<NodeId> = self
                        .tree(tree_idx)
                        .children(m)
                        .filter(|&c| self.tree(tree_idx).kind(c) == SyntaxKind::Declarator)
                        .collect();
                    for d in decls {
                        let Some(nm_n) = self.tree(tree_idx).child(d, SyntaxKind::Name) else { continue };
                        let Some(&last) = self.tree(tree_idx).token_range(nm_n).last() else { continue };
                        let raw = &*self.tree(tree_idx).tokens[last as usize].text;
                        let fname = raw.strip_prefix('\\').unwrap_or(raw).to_string();
                        let fty = self.resolve_subroutine_dtype(tree_idx, mdt, Some(d), owner_inst, owner_prefix)?;
                        let Some(fw) = fty.bit_width() else {
                            self.err(loc, format!("member '{fname}' inside packed struct/union must be packed"));
                            return None;
                        };
                        raw_members.push((fname, fty, fw, mbounds));
                    }
                }
                let total = if is_union {
                    raw_members.iter().map(|(_, _, w, _)| *w).max().unwrap_or(1).max(1)
                } else {
                    let mut sum = 0u32;
                    for (_, _, w, _) in &raw_members {
                        let Some(next) = sum.checked_add(*w).filter(|&n| n <= MAX_BIT_WIDTH) else {
                            self.err(loc, "packed struct exceeds maximum bit width");
                            return None;
                        };
                        sum = next;
                    }
                    sum.max(1)
                };
                let four_state = raw_members.iter().any(|(_, ft, _, _)| ft.is_four_state());
                let mut cursor = total;
                let fields: Vec<PackedField> = raw_members
                    .into_iter()
                    .map(|(fname, fty, w, bounds)| {
                        let lo = if is_union {
                            0
                        } else {
                            cursor = cursor.saturating_sub(w);
                            cursor
                        };
                        PackedField { name: fname, lo, width: w, ty: fty, bounds }
                    })
                    .collect();
                let sty = if is_union {
                    RtlType::PackedUnion { name: None, width: total, signed, four_state, fields }
                } else {
                    RtlType::PackedStruct { name: None, width: total, signed, four_state, fields }
                };
                return self.wrap_dtype_packed_dims(tree_idx, sty, &pdims);
            }
            if !pdims.is_empty() {
                self.err(loc, "packed dimensions are illegal on an unpacked struct or union");
                return None;
            }
            let mut fields = Vec::new();
            let mut defaults = Vec::new();
            for m in members {
                let mdt = self.tree(tree_idx).child(m, SyntaxKind::DataType);
                let decls: Vec<NodeId> = self
                    .tree(tree_idx)
                    .children(m)
                    .filter(|&c| self.tree(tree_idx).kind(c) == SyntaxKind::Declarator)
                    .collect();
                for d in decls {
                    let Some(nm_n) = self.tree(tree_idx).child(d, SyntaxKind::Name) else { continue };
                    let Some(&last) = self.tree(tree_idx).token_range(nm_n).last() else { continue };
                    let raw = &*self.tree(tree_idx).tokens[last as usize].text;
                    let fname = raw.strip_prefix('\\').unwrap_or(raw).to_string();
                    let fty = self.resolve_subroutine_dtype(tree_idx, mdt, Some(d), owner_inst, owner_prefix)?;
                    let def = if !is_union {
                        self.tree(tree_idx)
                            .children(d)
                            .find(|&c| !matches!(self.tree(tree_idx).kind(c), SyntaxKind::Name | SyntaxKind::Dim))
                            .map(|init_n| FieldDefault { expr: (tree_idx, init_n), cval: None })
                    } else {
                        None
                    };
                    fields.push((fname, fty));
                    defaults.push(def);
                }
            }
            if defaults.iter().all(|d| d.is_none()) {
                defaults.clear();
            }
            return Some(RtlType::UnpackedStruct { name: None, is_union, fields, defaults });
        }

        if let Some(&bad) =
            own.iter().find(|tok| matches!(**tok, "real" | "shortreal" | "realtime" | "string" | "chandle" | "event"))
        {
            self.err(loc, format!("non-synthesizable type '{bad}'"));
            return None;
        }

        let kw = own
            .iter()
            .find(|tok| {
                matches!(**tok, "logic" | "reg" | "bit" | "int" | "integer" | "byte" | "shortint" | "longint" | "time")
            })
            .copied();
        let head: Vec<&str> =
            t.token_range(dt).into_iter().map(|ti| &*t.tokens[ti as usize].text).take_while(|x| *x != "[").collect();
        let implicit = kw.is_none()
            && head.iter().all(|x| matches!(*x, "signed" | "unsigned" | "var" | "automatic" | "static"))
            && (!head.is_empty() || !pdims.is_empty());
        if kw.is_some() || implicit {
            let four_state = !matches!(kw, Some("bit" | "int" | "byte" | "shortint" | "longint"));
            let def_signed = matches!(kw, Some("int" | "integer" | "byte" | "shortint" | "longint"));
            let signed = if own.contains(&"unsigned") {
                false
            } else if own.contains(&"signed") {
                true
            } else {
                def_signed
            };
            let w: u32 = match kw {
                Some("int" | "integer") => 32,
                Some("byte") => 8,
                Some("shortint") => 16,
                Some("longint" | "time") => 64,
                _ => 1,
            };
            if pdims.is_empty() {
                return Some(RtlType::Integral { width: w, signed, four_state });
            }
            if w == 1 && pdims.len() == 1 {
                let dloc = self.loc_of(tree_idx, pdims[0]);
                let Some((l, r)) = self.eval_dim_bounds(tree_idx, pdims[0]) else {
                    self.err(dloc, "packed dimension requires constant bounds");
                    return None;
                };
                let Some(width) = range_len_u32(l, r, MAX_BIT_WIDTH) else {
                    self.err(dloc, "packed vector exceeds maximum bit width");
                    return None;
                };
                return Some(RtlType::Integral { width, signed, four_state });
            }
            let (inner, outer_dims) = if w == 1 {
                let last = pdims[pdims.len() - 1];
                let dloc = self.loc_of(tree_idx, last);
                let Some((l, r)) = self.eval_dim_bounds(tree_idx, last) else {
                    self.err(dloc, "packed dimension requires constant bounds");
                    return None;
                };
                let Some(iw) = range_len_u32(l, r, MAX_BIT_WIDTH) else {
                    self.err(dloc, "packed vector exceeds maximum bit width");
                    return None;
                };
                (RtlType::Integral { width: iw, signed: false, four_state }, &pdims[..pdims.len() - 1])
            } else {
                (RtlType::Integral { width: w, signed: false, four_state }, pdims.as_slice())
            };
            let mut wrapped = self.wrap_dtype_packed_dims(tree_idx, inner, outer_dims)?;
            if signed {
                if let RtlType::PackedArray { signed: s, .. } = &mut wrapped {
                    *s = true;
                }
            }
            return Some(wrapped);
        }

        let inst = owner_inst.unwrap_or(self.inst_id);
        let base_opt = match head.as_slice() {
            [pkg, "::", nm] => self.design.resolve_named_type(inst, owner_prefix, Some(pkg), nm).cloned(),
            [nm] => self.local_typedefs.get(*nm).cloned().or_else(|| match enclosing_package(t, dt) {
                Some(pkg) => self.design.resolve_type_in_package(&pkg, nm).cloned(),
                None => self.design.resolve_named_type(inst, owner_prefix, None, nm).cloned(),
            }),
            _ => None,
        };
        let Some(base_ty) = base_opt else {
            self.err(loc, format!("unknown or unsupported type '{}'", self.tree(tree_idx).bare_text(dt).trim()));
            return None;
        };
        if let RtlType::NonSynthesizable(reason) = &base_ty {
            self.err(loc, format!("non-synthesizable type '{reason}'"));
            return None;
        }
        self.wrap_dtype_packed_dims(tree_idx, base_ty, &pdims)
    }

    fn wrap_dtype_packed_dims(&mut self, tree_idx: usize, mut cur: RtlType, dims: &[NodeId]) -> Option<RtlType> {
        if dims.is_empty() {
            return Some(cur);
        }
        let loc = self.loc_of(tree_idx, dims[0]);
        if !cur.is_packed() {
            self.err(loc, "packed dimensions require a packed element type");
            return None;
        }
        for &d in dims.iter().rev() {
            let dloc = self.loc_of(tree_idx, d);
            let Some((left, right)) = self.eval_dim_bounds(tree_idx, d) else {
                self.err(dloc, "packed dimension requires constant bounds");
                return None;
            };
            let Some(cnt) = range_len_u32(left, right, MAX_ARRAY_ELEMS) else {
                self.err(dloc, "packed array dimension exceeds maximum element count");
                return None;
            };
            let elem_w = cur.bit_width().unwrap_or(1);
            let Some(width) = elem_w.checked_mul(cnt).filter(|w| (1..=MAX_BIT_WIDTH).contains(w)) else {
                self.err(dloc, "packed array exceeds maximum bit width");
                return None;
            };
            let four_state = cur.is_four_state();
            cur = RtlType::PackedArray { elem: Box::new(cur), left, right, width, signed: false, four_state };
        }
        Some(cur)
    }

    /// Evaluates a CST `Dim` node (`[msb:lsb]` or unpacked size `[N]`) to constant `(left, right)` bounds.
    ///
    /// Returns `None` when the dimension is unsized, non-constant, contains `x`/`z` bits, or has a
    /// non-positive single-number size.
    pub fn eval_dim_bounds(&mut self, tree_idx: usize, dim: NodeId) -> Option<(i128, i128)> {
        let kids = Self::expr_kids(self.tree(tree_idx), dim);
        match kids.as_slice() {
            [a, b] => {
                let ea = self.bind_self(tree_idx, *a)?;
                let eb = self.bind_self(tree_idx, *b)?;
                let ca = self.arena.get(ea).cval.as_ref()?;
                let cb = self.arena.get(eb).cval.as_ref()?;
                Some((ca.to_i128()?, cb.to_i128()?))
            }
            [n] => {
                let en = self.bind_self(tree_idx, *n)?;
                let cn = self.arena.get(en).cval.as_ref()?;
                let sz = cn.to_i128()?;
                (sz > 0).then_some((0, sz - 1))
            }
            _ => None,
        }
    }

    pub(super) fn bind_syscall(
        &mut self,
        tree_idx: usize,
        name: &str,
        slots: &[CallArgSlot],
        ctx: Option<(u32, bool, bool)>,
        loc: Loc,
    ) -> Option<ExprId> {
        for slot in slots {
            match slot {
                CallArgSlot::Named { .. } | CallArgSlot::Wildcard => {
                    self.err(loc, format!("named or wildcard arguments are illegal in call to {name}"));
                    return None;
                }
                CallArgSlot::EmptyPositional if name != "$past" => {
                    self.err(loc, format!("empty argument is illegal in call to {name}"));
                    return None;
                }
                _ => {}
            }
        }
        let pos_arg = |i: usize| -> Option<NodeId> {
            match slots.get(i)? {
                CallArgSlot::Positional(n) => Some(*n),
                _ => None,
            }
        };
        match name {
            "$signed" | "$unsigned" => {
                if slots.len() != 1 {
                    self.err(loc, format!("{name} expects 1 argument, got {}", slots.len()));
                    return None;
                }
                let a0 = pos_arg(0)?;
                let inner = self.bind_self(tree_idx, a0)?;
                let Some((w, _, four)) = self.arena.get(inner).ty.integral_shape() else {
                    self.err(loc, format!("argument of {name} must be integral"));
                    return None;
                };
                let signed = name == "$signed";
                let coerced = self.arena.coerce(inner, w, signed, four, loc);
                Some(self.apply_ctx(coerced, ctx, ctx.is_some(), loc))
            }
            "$clog2" => {
                if slots.len() != 1 {
                    self.err(loc, format!("$clog2 expects 1 argument, got {}", slots.len()));
                    return None;
                }
                let a0 = pos_arg(0)?;
                let inner = self.bind_self(tree_idx, a0)?;
                if let Some(cv) = self.arena.get(inner).cval.clone() {
                    let val = eval_clog2(&cv);
                    let id = self.arena.alloc_const(val, true, loc);
                    return Some(self.apply_ctx(id, ctx, ctx.is_some(), loc));
                }
                let id = self.arena.alloc(
                    ExprKind::SysCall { func: SysFunc::Clog2, args: vec![inner] },
                    RtlType::Integral { width: 32, signed: true, four_state: true },
                    None,
                    loc,
                );
                Some(self.apply_ctx(id, ctx, ctx.is_some(), loc))
            }
            "$bits" => {
                if slots.len() != 1 {
                    self.err(loc, format!("$bits expects 1 argument, got {}", slots.len()));
                    return None;
                }
                let a0 = pos_arg(0)?;
                let bits = if let Some(ty) = self.resolve_cast_data_type(tree_idx, a0) {
                    total_type_bits(&ty)
                } else {
                    let inner = self.bind_self(tree_idx, a0)?;
                    total_type_bits(&self.arena.get(inner).ty)
                };
                let Some(bits) = bits else {
                    self.err(loc, "cannot compute $bits of unsized/non-synthesizable argument");
                    return None;
                };
                let id = self.arena.alloc_const(CVal::new(32, true, bits as i128), true, loc);
                Some(self.apply_ctx(id, ctx, ctx.is_some(), loc))
            }
            "$size" | "$high" | "$low" | "$left" | "$right" | "$increment" => {
                if slots.is_empty() || slots.len() > 2 {
                    self.err(loc, format!("{name} expects 1 or 2 arguments, got {}", slots.len()));
                    return None;
                }
                let a0 = pos_arg(0)?;
                let dim_num: usize = if let Some(dnode) = pos_arg(1) {
                    let de = self.bind_self(tree_idx, dnode)?;
                    let Some(dc) = self.arena.get(de).cval.clone() else {
                        self.err(loc, format!("{name} dimension argument must be a constant expression"));
                        return None;
                    };
                    let Some(d) = cval_pos_u32(&dc, MAX_ARRAY_ELEMS) else {
                        self.err(loc, format!("{name} dimension argument must be a positive integer"));
                        return None;
                    };
                    d as usize
                } else {
                    1
                };
                let bounds_opt = if let Some(ty) = self.resolve_cast_data_type(tree_idx, a0) {
                    query_type_bounds(&ty, None, dim_num)
                } else {
                    let inner = self.bind_self(tree_idx, a0)?;
                    let pb = Some(self.base_packed_bounds(inner));
                    query_type_bounds(&self.arena.get(inner).ty, pb, dim_num)
                };
                let Some((left, right)) = bounds_opt else {
                    self.err(loc, format!("dimension {dim_num} is out of range for {name}"));
                    return None;
                };
                let v = match name {
                    "$left" => left,
                    "$right" => right,
                    "$low" => left.min(right),
                    "$high" => left.max(right),
                    "$increment" => {
                        if left >= right {
                            1
                        } else {
                            -1
                        }
                    }
                    _ => {
                        let Some(sz) = left.abs_diff(right).checked_add(1).and_then(|u| i128::try_from(u).ok()) else {
                            self.err(loc, format!("{name} dimension size overflows integer range"));
                            return None;
                        };
                        sz
                    }
                };
                let id = self.arena.alloc_const(CVal::new(32, true, v), true, loc);
                Some(self.apply_ctx(id, ctx, ctx.is_some(), loc))
            }
            "$anyseq" | "$anyconst" => {
                if !slots.is_empty() {
                    self.err(loc, format!("{name} expects 0 arguments, got {}", slots.len()));
                    return None;
                }
                let (w, s, _) = ctx.unwrap_or((1, false, false));
                let func = if name == "$anyseq" { SysFunc::AnySeq } else { SysFunc::AnyConst };
                let id = self.arena.alloc(
                    ExprKind::SysCall { func, args: Vec::new() },
                    RtlType::Integral { width: w.max(1), signed: s, four_state: false },
                    None,
                    loc,
                );
                Some(self.apply_ctx(id, ctx, ctx.is_some(), loc))
            }
            "$countbits" => {
                if slots.len() < 2 {
                    self.err(loc, format!("$countbits expects at least 2 arguments, got {}", slots.len()));
                    return None;
                }
                let a0 = pos_arg(0)?;
                let inner = self.bind_self(tree_idx, a0)?;
                if self.arena.get(inner).ty.integral_shape().is_none() {
                    self.err(loc, "first argument of $countbits must be integral/packed");
                    return None;
                }
                let ctrl_ty = RtlType::Integral { width: 1, signed: false, four_state: true };
                let mut args = Vec::with_capacity(slots.len());
                args.push(inner);
                for i in 1..slots.len() {
                    let ai = pos_arg(i)?;
                    let ctrl = self.bind_assigned(tree_idx, ai, &ctrl_ty)?;
                    args.push(ctrl);
                }
                let cval = if let Some(expr_cv) = &self.arena.get(inner).cval {
                    let mut ctrl_bits = Vec::with_capacity(args.len() - 1);
                    let mut all_const = true;
                    for &ca in &args[1..] {
                        if let Some(ccv) = &self.arena.get(ca).cval {
                            ctrl_bits.push(ccv.bit_state(0));
                        } else {
                            all_const = false;
                            break;
                        }
                    }
                    all_const.then(|| eval_countbits(expr_cv, &ctrl_bits))
                } else {
                    None
                };
                let ret_ty = RtlType::Integral { width: 32, signed: true, four_state: false };
                let id = self.arena.alloc(ExprKind::SysCall { func: SysFunc::CountBits, args }, ret_ty, cval, loc);
                Some(self.apply_ctx(id, ctx, ctx.is_some(), loc))
            }
            "$countones" | "$onehot" | "$onehot0" | "$isunknown" => {
                if slots.len() != 1 {
                    self.err(loc, format!("{name} expects 1 argument, got {}", slots.len()));
                    return None;
                }
                let a0 = pos_arg(0)?;
                let inner = self.bind_self(tree_idx, a0)?;
                if self.arena.get(inner).ty.integral_shape().is_none() {
                    self.err(loc, format!("argument of {name} must be integral/packed"));
                    return None;
                };
                let (func, ret_ty) = match name {
                    "$countones" => {
                        (SysFunc::CountOnes, RtlType::Integral { width: 32, signed: true, four_state: false })
                    }
                    "$onehot" => (SysFunc::OneHot, RtlType::Integral { width: 1, signed: false, four_state: false }),
                    "$onehot0" => (SysFunc::OneHot0, RtlType::Integral { width: 1, signed: false, four_state: false }),
                    _ => (SysFunc::IsUnknown, RtlType::Integral { width: 1, signed: false, four_state: false }),
                };
                let cval = self.arena.get(inner).cval.as_ref().map(|cv| eval_bit_sysfunc(func, cv));
                let id = self.arena.alloc(ExprKind::SysCall { func, args: vec![inner] }, ret_ty, cval, loc);
                Some(self.apply_ctx(id, ctx, ctx.is_some(), loc))
            }
            "$past" | "$rose" | "$fell" | "$stable" | "$changed" | "$sampled" => {
                let max_args = match name {
                    "$sampled" => 1,
                    "$past" => 4,
                    _ => 2,
                };
                if slots.is_empty() || slots.len() > max_args {
                    self.err(loc, format!("{name} expects at most {max_args} arguments, got {}", slots.len()));
                    return None;
                }
                let Some(a0) = pos_arg(0) else {
                    self.err(loc, format!("missing primary expression argument in {name}"));
                    return None;
                };
                let expr = self.bind_self(tree_idx, a0)?;
                let Some((w, s, four)) = self.arena.get(expr).ty.integral_shape() else {
                    self.err(loc, format!("argument of {name} must be integral/packed"));
                    return None;
                };
                let mut depth = if name == "$sampled" { 0u32 } else { 1u32 };
                let mut gate = None;
                let mut clock = None;
                let mut clock_posedge = None;
                if name == "$past" {
                    if let Some(n_node) = pos_arg(1) {
                        let ne = self.bind_self(tree_idx, n_node)?;
                        let Some(nc) = self.arena.get(ne).cval.clone() else {
                            self.err(loc, "$past cycle count must be a constant integer");
                            return None;
                        };
                        let Some(d) = cval_pos_u32(&nc, MAX_SVA_CYCLES) else {
                            self.err(loc, "$past cycle count must be a positive integer within maximum cycle limit");
                            return None;
                        };
                        depth = d;
                    }
                    if let Some(g_node) = pos_arg(2) {
                        gate = Some(self.bind_condition(tree_idx, g_node)?);
                    }
                    if let Some(c_node) = pos_arg(3) {
                        let (ce, cp) = self.bind_clock_arg(tree_idx, c_node)?;
                        clock = Some(ce);
                        clock_posedge = cp;
                    }
                } else if let Some(c_node) = pos_arg(1) {
                    let (ce, cp) = self.bind_clock_arg(tree_idx, c_node)?;
                    clock = Some(ce);
                    clock_posedge = cp;
                }
                let kind = match name {
                    "$sampled" => SampledKind::Sampled,
                    "$past" => SampledKind::Past,
                    "$rose" => SampledKind::Rose,
                    "$fell" => SampledKind::Fell,
                    "$stable" => SampledKind::Stable,
                    _ => SampledKind::Changed,
                };
                let ret_ty = match kind {
                    SampledKind::Past | SampledKind::Sampled => {
                        RtlType::Integral { width: w, signed: s, four_state: four }
                    }
                    _ => RtlType::Integral { width: 1, signed: false, four_state: false },
                };
                let id = self.arena.alloc(
                    ExprKind::Sampled { kind, expr, depth, gate, clock, clock_posedge },
                    ret_ty,
                    None,
                    loc,
                );
                Some(self.apply_ctx(id, ctx, ctx.is_some(), loc))
            }
            _ => {
                self.unsup(loc, format!("unsupported system function '{name}' in RTL expression"));
                None
            }
        }
    }
}

/// Formal port descriptor extracted from a CST `FunctionDecl` or `TaskDecl`.
#[derive(Clone, Debug)]
pub struct SubroutineFormal {
    /// Formal parameter name.
    pub name: String,
    /// Port direction (`input` by default).
    pub dir: PortDir,
    /// Optional `DataType` CST node.
    pub dtype: Option<NodeId>,
    /// Declarator CST node.
    pub decl: Option<NodeId>,
    /// Optional default value expression CST node.
    pub default_expr: Option<NodeId>,
}

/// The package whose declaration holds `node`, if it is inside one.
pub fn enclosing_package(t: &Tree, node: NodeId) -> Option<String> {
    let (first, _) = t.token_bounds(node)?;
    t.children(t.root).filter(|&c| t.kind(c) == SyntaxKind::PackageDecl).find_map(|p| {
        let (lo, hi) = t.token_bounds(p)?;
        if !(lo <= first && first <= hi) {
            return None;
        }
        // Items inside a `checker` declared in a package resolve against the elaborated checker instance.
        let in_checker = t
            .children(p)
            .filter(|&c| t.kind(c) == SyntaxKind::CheckerDecl)
            .any(|chk| t.token_bounds(chk).is_some_and(|(clo, chi)| clo <= first && first <= chi));
        if in_checker {
            return None;
        }
        t.child(p, SyntaxKind::Name).map(|n| t.bare_text(n).trim().to_string())
    })
}

/// Returns `"task"` or `"function"` for a `DpiImport` CST node.
pub fn dpi_import_kind(t: &Tree, decl: NodeId) -> &'static str {
    if t.own_token_texts(decl).any(|tok| tok == "task") {
        "task"
    } else {
        "function"
    }
}

/// Returns the unqualified name of a `FunctionDecl`, `TaskDecl`, or `DpiImport`.
pub fn subroutine_decl_name(t: &Tree, decl: NodeId) -> Option<String> {
    let n = t.child(decl, SyntaxKind::Name)?;
    let last = *t.token_range(n).last()?;
    let raw = &*t.tokens[last as usize].text;
    Some(raw.strip_prefix('\\').unwrap_or(raw).to_string())
}

/// Extracts all formal arguments (header `PortList` or body port declarations) of a `FunctionDecl` or `TaskDecl`.
pub fn extract_subroutine_formals(t: &Tree, decl: NodeId) -> Vec<SubroutineFormal> {
    let mut out = Vec::new();
    if let Some(pl) = t.child(decl, SyntaxKind::PortList) {
        let mut cur_dir = PortDir::Input;
        let mut cur_dt: Option<NodeId> = None;
        for p in t.children(pl).filter(|&p| t.kind(p) == SyntaxKind::Port) {
            let own: Vec<&str> = t
                .node(p)
                .children
                .iter()
                .filter_map(|c| match *c {
                    sv_syntax::Child::Token(i) if !t.tokens[i as usize].kind.is_trivia() => {
                        Some(&*t.tokens[i as usize].text)
                    }
                    _ => None,
                })
                .collect();
            let dir_tok = own.iter().find_map(|&tok| match tok {
                "input" => Some(PortDir::Input),
                "output" => Some(PortDir::Output),
                "inout" => Some(PortDir::Inout),
                "ref" => Some(PortDir::Ref),
                _ => None,
            });
            let dt = t.child(p, SyntaxKind::DataType);
            if dir_tok.is_some() || dt.is_some() {
                if let Some(d) = dir_tok {
                    cur_dir = d;
                }
                cur_dt = dt;
            }
            for d in t.children(p).filter(|&c| t.kind(c) == SyntaxKind::Declarator) {
                let Some(nm_node) = t.child(d, SyntaxKind::Name) else { continue };
                let Some(&tok) = t.token_range(nm_node).last() else { continue };
                let raw = &*t.tokens[tok as usize].text;
                let name = raw.strip_prefix('\\').unwrap_or(raw).to_string();
                let default_expr = t
                    .children(d)
                    .find(|&c| !matches!(t.kind(c), SyntaxKind::Name | SyntaxKind::Dim | SyntaxKind::Attribute));
                out.push(SubroutineFormal { name, dir: cur_dir, dtype: cur_dt, decl: Some(d), default_expr });
            }
        }
        return out;
    }
    // Non-header body port declarations (`input [7:0] a;`).
    if let Some(body) = t.child(decl, SyntaxKind::Body) {
        for item in t.children(body).filter(|&c| t.kind(c) == SyntaxKind::DataDecl) {
            let own: Vec<&str> = t
                .node(item)
                .children
                .iter()
                .filter_map(|c| match *c {
                    sv_syntax::Child::Token(i) if !t.tokens[i as usize].kind.is_trivia() => {
                        Some(&*t.tokens[i as usize].text)
                    }
                    _ => None,
                })
                .collect();
            let Some(dir) = own.first().and_then(|&tok| match tok {
                "input" => Some(PortDir::Input),
                "output" => Some(PortDir::Output),
                "inout" => Some(PortDir::Inout),
                "ref" => Some(PortDir::Ref),
                _ => None,
            }) else {
                continue;
            };
            let dt = t.child(item, SyntaxKind::DataType);
            for d in t.children(item).filter(|&c| t.kind(c) == SyntaxKind::Declarator) {
                let Some(nm_node) = t.child(d, SyntaxKind::Name) else { continue };
                let Some(&tok) = t.token_range(nm_node).last() else { continue };
                let raw = &*t.tokens[tok as usize].text;
                let name = raw.strip_prefix('\\').unwrap_or(raw).to_string();
                let default_expr = t
                    .children(d)
                    .find(|&c| !matches!(t.kind(c), SyntaxKind::Name | SyntaxKind::Dim | SyntaxKind::Attribute));
                out.push(SubroutineFormal { name, dir, dtype: dt, decl: Some(d), default_expr });
            }
        }
    }
    out
}

/// Resolves an interface port [`SymbolId`] inside `inst_id` up through parent `PortConn`s to its
/// concrete [`InstanceId`] (interface instance) and optional modport name.
pub fn resolve_interface_port(
    trees: &[Tree],
    design: &ElaboratedDesign,
    inst_id: InstanceId,
    port_sym: SymbolId,
) -> Option<(InstanceId, Option<String>)> {
    let inst = design.instance(inst_id);
    let parent_id = inst.parent?;
    let sym = design.symbol(port_sym);
    let declared_mp = match &sym.ty {
        RtlType::Interface { modport, .. } => modport.clone(),
        _ => None,
    };
    let port_pos = inst.ports.iter().position(|&p| p == port_sym)?;
    let conn = inst
        .port_conns
        .iter()
        .find(|c| c.port_name.as_deref() == Some(sym.name.as_str()))
        .or_else(|| inst.port_conns.iter().find(|c| c.port_name.is_none() && !c.wildcard && c.arg_index == port_pos))
        .or_else(|| inst.port_conns.iter().find(|c| c.wildcard));

    let (actual_text, scope_prefix) = match conn {
        Some(c) if c.implicit_named || c.wildcard => (sym.name.clone(), c.scope_prefix.clone()),
        Some(c) => {
            let (tr, nd) = c.expr?;
            let t = trees.get(tr)?;
            (t.bare_text(nd).trim().to_string(), c.scope_prefix.clone())
        }
        None => return None,
    };

    // Resolve `bus_i`, `bus_i.master`, or parent interface port `parent_bus`.
    if let Some(child_iface) = design.resolve_instance(parent_id, &scope_prefix, &actual_text) {
        return Some((child_iface, declared_mp));
    }
    if let Some((base_name, mp_name)) = actual_text.rsplit_once('.') {
        if let Some(child_iface) = design.resolve_instance(parent_id, &scope_prefix, base_name) {
            return Some((child_iface, declared_mp.or_else(|| Some(mp_name.to_string()))));
        }
    }
    let parent_inst = design.instance(parent_id);
    if let Some(psym) = parent_inst.resolve_lexical(&scope_prefix, &actual_text) {
        let (target, pmp) = resolve_interface_port(trees, design, parent_id, psym)?;
        return Some((target, declared_mp.or(pmp)));
    }
    None
}

/// Parsed argument slot from a CST `ArgList` (positional, omitted, named, or `.*`).
#[doc(hidden)]
#[derive(Clone, Debug)]
pub enum CallArgSlot {
    /// Positional actual expression node.
    Positional(NodeId),
    /// Explicitly omitted positional argument (`f(, b)`), resolved to the formal's default.
    EmptyPositional,
    /// Named actual argument `.name(expr)` (or `.name()` when `expr` is `None`).
    Named {
        /// Formal parameter name referenced by `.name(...)`.
        name: String,
        /// Optional actual expression CST node.
        expr: Option<NodeId>,
    },
    /// Wildcard argument connection `.*`.
    Wildcard,
}

/// Parses a CST `ArgList` node into ordered [`CallArgSlot`] entries.
#[doc(hidden)]
pub fn parse_arg_list_slots(t: &Tree, arg_list: Option<NodeId>) -> Vec<CallArgSlot> {
    let Some(al) = arg_list else { return Vec::new() };
    let mut out = Vec::new();
    let mut saw_any_content = false;
    let mut slot_has_arg = false;
    for ch in &t.node(al).children {
        match *ch {
            sv_syntax::Child::Token(ti) => {
                let tok = &t.tokens[ti as usize];
                if tok.kind.is_trivia() {
                    continue;
                }
                match &*tok.text {
                    "," => {
                        if !slot_has_arg {
                            out.push(CallArgSlot::EmptyPositional);
                        }
                        saw_any_content = true;
                        slot_has_arg = false;
                    }
                    ")" if saw_any_content && !slot_has_arg => {
                        out.push(CallArgSlot::EmptyPositional);
                    }
                    _ => {}
                }
            }
            sv_syntax::Child::Node(c) => {
                if t.kind(c) == SyntaxKind::Attribute {
                    continue;
                }
                saw_any_content = true;
                slot_has_arg = true;
                if t.kind(c) == SyntaxKind::Arg {
                    let own: Vec<&str> = t
                        .node(c)
                        .children
                        .iter()
                        .filter_map(|sub| match *sub {
                            sv_syntax::Child::Token(i) if !t.tokens[i as usize].kind.is_trivia() => {
                                Some(&*t.tokens[i as usize].text)
                            }
                            _ => None,
                        })
                        .collect();
                    let val_node =
                        t.children(c).find(|&k| !matches!(t.kind(k), SyntaxKind::Name | SyntaxKind::Attribute));
                    if own.first() == Some(&".*") || (own.first() == Some(&".") && own.get(1) == Some(&"*")) {
                        out.push(CallArgSlot::Wildcard);
                    } else if own.first() == Some(&".") {
                        let raw_nm = t
                            .child(c, SyntaxKind::Name)
                            .and_then(|n| t.token_range(n).last().map(|&ti| &*t.tokens[ti as usize].text))
                            .or_else(|| own.get(1).copied().filter(|&s| s != "(" && s != ")"))
                            .unwrap_or("");
                        let name = raw_nm.strip_prefix('\\').unwrap_or(raw_nm).to_string();
                        out.push(CallArgSlot::Named { name, expr: val_node });
                    } else if let Some(vn) = val_node {
                        out.push(CallArgSlot::Positional(vn));
                    } else {
                        out.push(CallArgSlot::EmptyPositional);
                    }
                } else {
                    out.push(CallArgSlot::Positional(c));
                }
            }
        }
    }
    out
}

#[doc(hidden)]
pub fn resolve_call_arg_map(
    slots: &[CallArgSlot],
    formal_names: &[&str],
    callee_desc: &str,
    loc: Loc,
    diags: &mut Vec<ExprDiag>,
) -> Option<Vec<Option<NodeId>>> {
    let mut mapped: Vec<Option<NodeId>> = vec![None; formal_names.len()];
    let mut assigned = vec![false; formal_names.len()];
    let mut seen_named = false;
    for (idx, slot) in slots.iter().enumerate() {
        match slot {
            CallArgSlot::Wildcard => {
                diags.push(ExprDiag {
                    loc,
                    message: format!("wildcard '.*' argument is illegal in call to {callee_desc}"),
                    unsupported: false,
                });
                return None;
            }
            CallArgSlot::EmptyPositional => {
                diags.push(ExprDiag {
                    loc,
                    message: format!("empty positional argument is illegal in call to {callee_desc}"),
                    unsupported: false,
                });
                return None;
            }
            CallArgSlot::Positional(e) => {
                if seen_named {
                    diags.push(ExprDiag {
                        loc,
                        message: format!("positional argument cannot follow named argument in call to {callee_desc}"),
                        unsupported: false,
                    });
                    return None;
                }
                if idx >= formal_names.len() {
                    diags.push(ExprDiag {
                        loc,
                        message: format!(
                            "too many arguments in call to {callee_desc}: expected at most {}, got {}",
                            formal_names.len(),
                            slots.len()
                        ),
                        unsupported: false,
                    });
                    return None;
                }
                assigned[idx] = true;
                mapped[idx] = Some(*e);
            }
            CallArgSlot::Named { name, expr } => {
                seen_named = true;
                let Some(pos) = formal_names.iter().position(|&fnm| fnm == name) else {
                    diags.push(ExprDiag {
                        loc,
                        message: format!("unknown formal argument '.{name}' in call to {callee_desc}"),
                        unsupported: false,
                    });
                    return None;
                };
                if assigned[pos] {
                    diags.push(ExprDiag {
                        loc,
                        message: format!("duplicate argument for formal '{name}' in call to {callee_desc}"),
                        unsupported: false,
                    });
                    return None;
                }
                assigned[pos] = true;
                mapped[pos] = *expr;
            }
        }
    }
    Some(mapped)
}
