//! Bound, typed expression IR and IEEE 1800-2023 §11.6 / §11.8 binder.
//!
//! [`ExprBinder`] resolves every identifier fail-closed against an
//! [`ElaboratedDesign`] (local variables, generate constants, per-instance
//! symbols, interface ports/instances, enum constants, package imports, `$unit`,
//! and hierarchical paths), computes self-determined and context-determined
//! [`RtlType`]s, inserts explicit [`ExprKind::Resize`], [`ExprKind::CastSign`],
//! and [`ExprKind::CastFourState`] conversion nodes, and folds 4-state
//! constant subexpressions via [`CVal`] without collapsing `x`/`z` bits.
//!
//! # Submodules
//!
//! - `ir`: Dense [`ExprArena`], [`BoundExpr`], [`ExprKind`], operator enums,
//!   and pure constant/type helpers.
//! - `calls`: Subroutine/system calls, `let` expansion, and subroutine CST
//!   signature/type extraction.
//! - `patterns`: Assignment patterns (`'{...}`), `tagged` union expressions,
//!   and `matches` / `&&&` pattern bindings.

mod calls;
mod ir;
mod patterns;

pub use calls::{
    enclosing_package, extract_subroutine_formals, parse_arg_list_slots, resolve_call_arg_map, resolve_interface_port,
    subroutine_decl_name, CallArgSlot, SubroutineFormal,
};
pub use ir::{
    cval_nonneg_u32, is_streaming_concat_node, map_bit_offset, BinaryOp, BoundExpr, ExprArena, ExprDiag, ExprId,
    ExprKind, InsideItem, LocalBinding, LocalId, SampledKind, StreamingLhs, SysFunc, UnaryOp,
};

use sv_syntax::{NodeId, SyntaxKind, Tree};

use crate::elab_ir::{ElaboratedDesign, InstanceId, RtlType, SymbolId, SymbolKind};
use crate::expr_types::{
    assigned_shape, binary_shape, is_unbased_unsized_tok, literal_type, ARITH, ASSIGN, COMPARE, LOGICAL, SHIFT,
};
use crate::fx::FxMap;
use crate::Locator;
use sv_ir::cval::{range_len_u32, BitState, CVal, MAX_ARRAY_ELEMS, MAX_BIT_WIDTH};
use sv_ir::Loc;

use ir::{cval_pos_u32, fill_cval, slice_cval_bounds, types_assignment_compatible, StreamEntry};

/// Context-aware IEEE 1800 §11.6 / §11.8 expression binder for one elaborated scope.
pub struct ExprBinder<'a> {
    /// Parsed CST trees of the compilation.
    pub trees: &'a [Tree],
    /// Optional out-of-line CST tree at index `trees.len()` (e.g. `bind_property_in_scope` buffer).
    pub extra_tree: Option<&'a Tree>,
    /// Elaborated design arena.
    pub design: &'a ElaboratedDesign,
    /// Active elaborated instance.
    pub inst_id: InstanceId,
    /// Active lexical generate prefix (`""` or `"g[0]"`).
    pub scope_prefix: &'a str,
    /// Active generate-loop / generate-block constants `(name, CVal)`.
    pub gen_consts: &'a [(String, CVal)],
    /// Active procedural local variables (innermost frame wins).
    pub locals: FxMap<String, LocalBinding>,
    /// Pre-bound expression substitutions (e.g. parameterized SVA sequence/property arguments or `let`).
    pub expr_substs: FxMap<String, ExprId>,
    /// Active subroutine local `typedef`s.
    pub local_typedefs: FxMap<String, RtlType>,
    /// 1-D packed vector bounds for subroutine local `typedef`s.
    pub local_typedef_bounds: FxMap<String, (i128, i128)>,
    /// Shared expression arena.
    pub arena: &'a mut ExprArena,
    /// Collected fail-closed binding/typing diagnostics.
    pub diags: Vec<ExprDiag>,
    let_depth: usize,
    locator: Locator,
    /// Self-determined shapes already worked out, by `(tree, node)`. An operator asks for
    /// its operands' shapes before binding them, so without this a chain of `n` operators
    /// binds its first operand `2^n` times.
    self_shapes: FxMap<(usize, NodeId), (u32, bool, bool)>,
}

impl<'a> ExprBinder<'a> {
    /// Creates a new [`ExprBinder`] scoped to `(design, inst_id, scope_prefix)`.
    pub fn new(
        trees: &'a [Tree],
        design: &'a ElaboratedDesign,
        inst_id: InstanceId,
        scope_prefix: &'a str,
        gen_consts: &'a [(String, CVal)],
        arena: &'a mut ExprArena,
    ) -> Self {
        let locator = if design.files.is_empty() { Locator::default() } else { Locator::new(design.files.clone()) };
        Self {
            trees,
            extra_tree: None,
            design,
            inst_id,
            scope_prefix,
            gen_consts,
            locals: FxMap::default(),
            expr_substs: FxMap::default(),
            local_typedefs: FxMap::default(),
            local_typedef_bounds: FxMap::default(),
            arena,
            diags: Vec::new(),
            let_depth: 0,
            locator,
            self_shapes: FxMap::default(),
        }
    }

    /// Registers a procedural local variable (loop induction variable or subroutine local/arg).
    pub fn insert_local(&mut self, name: impl Into<String>, binding: LocalBinding) {
        self.locals.insert(name.into(), binding);
        self.self_shapes.clear();
    }

    /// Borrows CST tree `idx`, falling back to `extra_tree` when `idx == trees.len()`.
    ///
    /// # Panics
    ///
    /// Panics if `idx > self.trees.len()`, or if `idx == self.trees.len()` and `self.extra_tree` is `None`.
    #[inline]
    pub fn tree(&self, idx: usize) -> &'a Tree {
        if idx == self.trees.len() {
            self.extra_tree.expect("extra_tree index")
        } else {
            &self.trees[idx]
        }
    }

    /// Binds `node` in self-determined context.
    ///
    /// Returns `None` and records one or more diagnostics in `self.diags` on any binding or typing error.
    pub fn bind_self(&mut self, tree_idx: usize, node: NodeId) -> Option<ExprId> {
        let raw = self.bind_node(tree_idx, node, None)?;
        if let ExprKind::UnbasedUnsized(bs) = self.arena.get(raw).kind {
            let loc = self.arena.get(raw).loc;
            let four = matches!(bs, BitState::X | BitState::Z);
            return Some(self.arena.coerce(raw, 1, false, four, loc));
        }
        Some(raw)
    }

    /// Binds an untyped `let` or SVA actual expression without premature 1-bit coercion so
    /// unbased unsized fill literals (`'0`, `'1`, `'x`, `'z`) remain [`ExprKind::UnbasedUnsized`]
    /// until sized by an enclosing context-determined expression.
    ///
    /// Returns `None` and records diagnostics in `self.diags` on any binding or typing error.
    pub fn bind_untyped_actual(&mut self, tree_idx: usize, node: NodeId) -> Option<ExprId> {
        self.bind_node(tree_idx, node, None)
    }

    /// Binds `node` in a context of `(width, signed)` using IEEE 1800 context-determined sizing rules.
    ///
    /// Returns `None` and records one or more diagnostics in `self.diags` on any binding or typing error.
    pub fn bind_with_context(&mut self, tree_idx: usize, node: NodeId, width: u32, signed: bool) -> Option<ExprId> {
        let saved_diags = self.diags.len();
        let peek_four = self.peek_self_shape(tree_idx, node).map(|sh| sh.2).unwrap_or(false);
        if self.diags.len() > saved_diags {
            return None;
        }
        let loc = self.loc_of(tree_idx, node);
        let bound = self.bind_node(tree_idx, node, Some((width, signed, peek_four)))?;
        let Some((_, _, b_four)) = self.arena.get(bound).ty.integral_shape() else {
            self.err(loc, "expression in integral context must be integral or packed");
            return None;
        };
        Some(self.arena.coerce(bound, width, signed, b_four, loc))
    }

    /// Binds `node` as an RHS assigned to `lhs_ty`, propagating `max(lhs_w, rhs_w)` with `rhs`'s
    /// signedness into context-determined operators before converting the result to `lhs_ty`.
    ///
    /// Returns `None` and records one or more diagnostics in `self.diags` on any binding or typing error.
    pub fn bind_assigned(&mut self, tree_idx: usize, mut node: NodeId, lhs_ty: &RtlType) -> Option<ExprId> {
        let loc = self.loc_of(tree_idx, node);
        match lhs_ty {
            RtlType::NonSynthesizable(reason) => {
                self.err(loc, format!("cannot assign to non-synthesizable type '{reason}'"));
                return None;
            }
            RtlType::Void | RtlType::Event | RtlType::Interface { .. } => {
                self.err(loc, "invalid assignment target type");
                return None;
            }
            _ => {}
        }
        while self.tree(tree_idx).kind(node) == SyntaxKind::ParenExpr {
            let Some(inner) = Self::expr_kids(self.tree(tree_idx), node).into_iter().next() else {
                break;
            };
            node = inner;
        }
        if self.tree(tree_idx).kind(node) == SyntaxKind::AssignPattern {
            return self.bind_assign_pattern(tree_idx, node, Some(lhs_ty));
        }
        if self.tree(tree_idx).kind(node) == SyntaxKind::TaggedExpr {
            return self.bind_tagged(tree_idx, node, Some(lhs_ty), loc);
        }
        if is_streaming_concat_node(self.tree(tree_idx), node) {
            return self.bind_streaming_assigned(tree_idx, node, lhs_ty, false, loc);
        }
        if self.tree(tree_idx).kind(node) == SyntaxKind::CondExpr
            && (lhs_ty.integral_shape().is_none() || Self::contains_untyped_assign_pattern(self.tree(tree_idx), node))
        {
            let kids = Self::expr_kids(self.tree(tree_idx), node);
            let (c_node, t_node, e_node) = (*kids.first()?, *kids.get(1)?, *kids.get(2)?);
            let cond = self.bind_condition(tree_idx, c_node)?;
            let then_val = self.bind_assigned(tree_idx, t_node, lhs_ty)?;
            let else_val = self.bind_assigned(tree_idx, e_node, lhs_ty)?;
            let cval = match &self.arena.get(cond).cval {
                Some(cc) => match cc.truth() {
                    Some(true) => self.arena.get(then_val).cval.clone(),
                    Some(false) => self.arena.get(else_val).cval.clone(),
                    None => match (&self.arena.get(then_val).cval, &self.arena.get(else_val).cval) {
                        (Some(a), Some(b)) => Some(CVal::merge(a, b)),
                        _ => None,
                    },
                },
                None => None,
            };
            return Some(self.arena.alloc(ExprKind::Cond { cond, then_val, else_val }, lhs_ty.clone(), cval, loc));
        }
        let Some(lhs_shape) = lhs_ty.integral_shape() else {
            let rhs = self.bind_self(tree_idx, node)?;
            let rhs_ty = &self.arena.get(rhs).ty;
            if !types_assignment_compatible(lhs_ty, rhs_ty) {
                self.err(loc, "incompatible types in unpacked aggregate assignment");
                return None;
            }
            return Some(rhs);
        };
        let is_unbased = self.is_unbased_literal(tree_idx, node);
        let rhs_self = if Self::needs_target_type(self.tree(tree_idx), node) {
            lhs_shape
        } else {
            let saved_diags = self.diags.len();
            let peek = self.peek_self_shape(tree_idx, node);
            if self.diags.len() > saved_diags {
                return None;
            }
            peek.unwrap_or(lhs_shape)
        };
        let ctx = assigned_shape(lhs_shape, rhs_self, is_unbased);
        let bound = self.bind_node(tree_idx, node, Some(ctx))?;
        if self.arena.get(bound).ty.integral_shape().is_none() {
            self.err(loc, "cannot assign unpacked aggregate value to integral target");
            return None;
        }
        Some(self.arena.coerce(bound, lhs_shape.0, lhs_shape.1, lhs_shape.2, loc))
    }

    /// Binds `node` and converts it to a 1-bit condition expression (`expr != 0` when multi-bit).
    ///
    /// Returns `None` and records one or more diagnostics in `self.diags` on any binding or typing error.
    pub fn bind_condition(&mut self, tree_idx: usize, node: NodeId) -> Option<ExprId> {
        let raw = self.bind_self(tree_idx, node)?;
        let loc = self.arena.get(raw).loc;
        let Some((w, _, four)) = self.arena.get(raw).ty.integral_shape() else {
            self.err(loc, "condition expression must be integral or packed");
            return None;
        };
        if w == 1 {
            return Some(raw);
        }
        let cv = self.arena.get(raw).cval.as_ref().and_then(|c| CVal::eval_unary("|", c.clone()));
        Some(self.arena.alloc(
            ExprKind::Unary { op: UnaryOp::RedOr, arg: raw },
            RtlType::Integral { width: 1, signed: false, four_state: four },
            cv,
            loc,
        ))
    }

    /// Computes the 1-based source [`Loc`] (indexing `design.files`) of CST `node`.
    pub fn loc_of(&mut self, tree_idx: usize, node: NodeId) -> Loc {
        let t = self.tree(tree_idx);
        let Some((tok, _)) = t.token_bounds(node) else {
            return Loc::default();
        };
        self.locator.loc(tree_idx, t, tok)
    }

    pub(super) fn err(&mut self, loc: Loc, msg: impl Into<String>) {
        self.diags.push(ExprDiag { loc, message: msg.into(), unsupported: false });
    }

    pub(super) fn unsup(&mut self, loc: Loc, msg: impl Into<String>) {
        self.diags.push(ExprDiag { loc, message: msg.into(), unsupported: true });
    }

    fn is_unbased_literal(&self, tree_idx: usize, mut node: NodeId) -> bool {
        let t = self.tree(tree_idx);
        while t.kind(node) == SyntaxKind::ParenExpr {
            let Some(inner) = Self::expr_kids(t, node).into_iter().next() else { return false };
            node = inner;
        }
        if t.kind(node) == SyntaxKind::NameExpr {
            let raw = t.bare_text(node);
            let ident = raw.trim().strip_prefix('\\').unwrap_or(raw.trim());
            if let Some(&sub_id) = self.expr_substs.get(ident) {
                return matches!(self.arena.get(sub_id).kind, ExprKind::UnbasedUnsized(_));
            }
            return false;
        }
        if t.kind(node) != SyntaxKind::Literal {
            return false;
        }
        t.token_bounds(node).is_some_and(|(lo, _)| is_unbased_unsized_tok(&t.tokens[lo as usize].text))
    }

    pub(super) fn expr_kids(t: &Tree, node: NodeId) -> Vec<NodeId> {
        t.children(node).filter(|&c| t.kind(c) != SyntaxKind::Attribute).collect()
    }

    /// Returns `true` when `node` has no self-determined type of its own and requires a
    /// target type from its surrounding context: an untyped assignment pattern `'{...}`,
    /// or a conditional expression whose **both** branches require a target type (peeling
    /// parentheses).
    pub fn needs_target_type(t: &Tree, mut node: NodeId) -> bool {
        while t.kind(node) == SyntaxKind::ParenExpr {
            let Some(inner) = Self::expr_kids(t, node).into_iter().next() else { return false };
            node = inner;
        }
        match t.kind(node) {
            SyntaxKind::AssignPattern => true,
            SyntaxKind::CondExpr => {
                let kids = Self::expr_kids(t, node);
                kids.get(1).is_some_and(|&n| Self::needs_target_type(t, n))
                    && kids.get(2).is_some_and(|&n| Self::needs_target_type(t, n))
            }
            SyntaxKind::CastExpr => {
                let kids = Self::expr_kids(t, node);
                let is_sign_or_const =
                    kids.first().is_some_and(|&n| matches!(t.bare_text(n).trim(), "signed" | "unsigned" | "const"));
                is_sign_or_const && kids.get(1).is_some_and(|&n| Self::needs_target_type(t, n))
            }
            _ => false,
        }
    }

    /// Returns `true` when `node` is or contains an untyped assignment pattern `'{...}`
    /// (possibly parenthesized or inside either branch of a conditional expression) that
    /// should receive top-down assignment-context typing.
    pub fn contains_untyped_assign_pattern(t: &Tree, mut node: NodeId) -> bool {
        while t.kind(node) == SyntaxKind::ParenExpr {
            let Some(inner) = Self::expr_kids(t, node).into_iter().next() else { return false };
            node = inner;
        }
        match t.kind(node) {
            SyntaxKind::AssignPattern => true,
            SyntaxKind::CondExpr => {
                let kids = Self::expr_kids(t, node);
                kids.get(1).is_some_and(|&n| Self::contains_untyped_assign_pattern(t, n))
                    || kids.get(2).is_some_and(|&n| Self::contains_untyped_assign_pattern(t, n))
            }
            _ => false,
        }
    }

    /// Backward-compatible alias for [`Self::contains_untyped_assign_pattern`].
    pub fn has_untyped_assign_pattern(t: &Tree, node: NodeId) -> bool {
        Self::contains_untyped_assign_pattern(t, node)
    }

    /// Lightweight self-determined `(width, signed, four_state)` computation before context pushdown.
    pub fn peek_self_shape(&mut self, tree_idx: usize, node: NodeId) -> Option<(u32, bool, bool)> {
        if let Some(&shape) = self.self_shapes.get(&(tree_idx, node)) {
            return Some(shape);
        }
        let saved_len = self.arena.exprs.len();
        let saved_diags = self.diags.len();
        let bound_opt = self.bind_node(tree_idx, node, None);
        let res = bound_opt.and_then(|id| self.arena.get(id).ty.integral_shape());
        self.arena.exprs.truncate(saved_len);
        if bound_opt.is_some() {
            self.diags.truncate(saved_diags);
        }
        if let Some(shape) = res {
            self.self_shapes.insert((tree_idx, node), shape);
        }
        res
    }

    pub(super) fn bind_node(
        &mut self,
        tree_idx: usize,
        node: NodeId,
        ctx: Option<(u32, bool, bool)>,
    ) -> Option<ExprId> {
        let t = self.tree(tree_idx);
        let loc = self.loc_of(tree_idx, node);
        let kids = Self::expr_kids(t, node);
        match t.kind(node) {
            SyntaxKind::ParenExpr => {
                let inner = *kids.first()?;
                self.bind_node(tree_idx, inner, ctx)
            }
            SyntaxKind::Literal => self.bind_literal(tree_idx, node, ctx, loc),
            SyntaxKind::NameExpr => self.bind_name(tree_idx, node, ctx, loc),
            SyntaxKind::ScopedExpr => self.bind_scoped(tree_idx, node, ctx, loc),
            SyntaxKind::PrefixExpr => self.bind_prefix(tree_idx, node, &kids, ctx, loc),
            SyntaxKind::BinaryExpr => self.bind_binary(tree_idx, node, &kids, ctx, loc),
            SyntaxKind::CondExpr => self.bind_cond(tree_idx, &kids, ctx, loc),
            SyntaxKind::InsideExpr => self.bind_inside(tree_idx, node, &kids, ctx, loc),
            SyntaxKind::ConcatExpr => self.bind_concat(tree_idx, node, &kids, ctx, loc),
            SyntaxKind::SelectExpr => self.bind_select(tree_idx, node, &kids, ctx, loc),
            SyntaxKind::MemberExpr => self.bind_member(tree_idx, node, &kids, ctx, loc),
            SyntaxKind::CastExpr => self.bind_cast(tree_idx, node, &kids, ctx, loc),
            SyntaxKind::CallExpr => self.bind_call(tree_idx, node, &kids, ctx, loc),
            SyntaxKind::AssignPattern => self.bind_assign_pattern(tree_idx, node, None),
            SyntaxKind::TaggedExpr => self.bind_tagged(tree_idx, node, None, loc),
            SyntaxKind::MatchExpr => self.bind_matches(tree_idx, node, ctx, loc),
            SyntaxKind::PostfixExpr => {
                self.err(
                    loc,
                    "increment/decrement inside subexpression is not synthesizable; use as standalone statement",
                );
                None
            }
            SyntaxKind::TimedExpr => {
                self.unsup(loc, "intra-assignment timing control is not synthesizable in RTL");
                None
            }
            other => {
                self.unsup(loc, format!("unsupported expression construct '{other:?}'"));
                None
            }
        }
    }

    pub(super) fn apply_ctx(
        &mut self,
        id: ExprId,
        ctx: Option<(u32, bool, bool)>,
        propagates: bool,
        loc: Loc,
    ) -> ExprId {
        match ctx {
            Some((cw, cs, c4)) if propagates => self.arena.coerce(id, cw, cs, c4, loc),
            _ => id,
        }
    }

    fn bind_literal(
        &mut self,
        tree_idx: usize,
        node: NodeId,
        ctx: Option<(u32, bool, bool)>,
        loc: Loc,
    ) -> Option<ExprId> {
        let raw = self.tree(tree_idx).bare_text(node);
        let trimmed = raw.trim();
        if trimmed == "null" {
            self.err(loc, "'null' handle literal is not synthesizable in RTL");
            return None;
        }
        if is_unbased_unsized_tok(trimmed) {
            let bs = match trimmed.chars().nth(1).unwrap_or('0') {
                '1' => BitState::One,
                'x' | 'X' => BitState::X,
                'z' | 'Z' => BitState::Z,
                _ => BitState::Zero,
            };
            if let Some((cw, cs, c4)) = ctx {
                let cv = fill_cval(bs, cw, cs, c4);
                return Some(self.arena.alloc(
                    ExprKind::Const(cv.clone()),
                    RtlType::Integral { width: cw.max(1), signed: cs, four_state: c4 },
                    Some(cv),
                    loc,
                ));
            }
            let four = matches!(bs, BitState::X | BitState::Z);
            let cv = fill_cval(bs, 1, false, four);
            return Some(self.arena.alloc(
                ExprKind::UnbasedUnsized(bs),
                RtlType::Integral { width: 1, signed: false, four_state: four },
                Some(cv),
                loc,
            ));
        }
        let Some(ti) = literal_type(trimmed) else {
            self.err(loc, format!("invalid or unsupported literal '{trimmed}'"));
            return None;
        };
        if matches!(ti.text.as_str(), "real" | "realtime") {
            self.err(loc, format!("non-synthesizable {} literal '{trimmed}'", ti.text));
            return None;
        }
        let (w, s, four) = ti.integral?;
        let Some(parsed) = CVal::parse_literal(trimmed) else {
            self.err(loc, format!("cannot evaluate literal '{trimmed}'"));
            return None;
        };
        let cv = CVal::four(w.max(1), s, parsed.bits_v(), parsed.u);
        let cv = if four { cv } else { cv.two_state() };
        let id = self.arena.alloc(
            ExprKind::Const(cv.clone()),
            RtlType::Integral { width: w.max(1), signed: s, four_state: four },
            Some(cv),
            loc,
        );
        // Sized/unsized integer literals are self-determined unless coerced by caller, EXCEPT
        // when caller explicitly passed `ctx` to `coerce` — wait: in `bind_node`, `ctx` is passed
        // down to children of `+`, `?:`, etc., so leaf literals MUST be coerced to `ctx` if `ctx` is `Some`!
        Some(self.apply_ctx(id, ctx, ctx.is_some(), loc))
    }

    fn bind_name(&mut self, tree_idx: usize, node: NodeId, ctx: Option<(u32, bool, bool)>, loc: Loc) -> Option<ExprId> {
        let t = self.tree(tree_idx);
        let raw = t.bare_text(node);
        let ident = raw.trim().strip_prefix('\\').unwrap_or(raw.trim());
        if matches!(ident, "this" | "super" | "null") {
            self.err(loc, format!("class keyword '{ident}' is not synthesizable in RTL"));
            return None;
        }
        if ident.starts_with('$') && ident != "$" {
            return self.bind_syscall(tree_idx, ident, &[], ctx, loc);
        }

        // 0. Pre-bound expression substitution (SVA formal argument or `let` parameter).
        if let Some(&sub_id) = self.expr_substs.get(ident) {
            return Some(self.apply_ctx(sub_id, ctx, ctx.is_some(), loc));
        }

        // 0b. Untyped formal port on an elaborated `checker` instance (`checker c(q);`).
        if self.design.instance(self.inst_id).is_checker {
            if let Some((_, ub)) =
                self.design.instance(self.inst_id).checker_untyped.iter().find(|(n, _)| n == ident).cloned()
            {
                if !(ub.parent_inst == self.inst_id && ub.tree == tree_idx && ub.node == node) {
                    let sub_opt = {
                        let mut parent_binder = ExprBinder::new(
                            self.trees,
                            self.design,
                            ub.parent_inst,
                            &ub.scope_prefix,
                            &ub.gen_consts,
                            self.arena,
                        );
                        parent_binder.extra_tree = self.extra_tree;
                        let out = parent_binder.bind_node(ub.tree, ub.node, ctx);
                        self.diags.extend(parent_binder.diags);
                        out
                    };
                    let sub_id = sub_opt?;
                    return Some(self.apply_ctx(sub_id, ctx, ctx.is_some(), loc));
                }
            }
        }

        // 1. Procedural local variable (`for` loop variable or subroutine local/arg).
        if let Some(lb) = self.locals.get(ident).cloned() {
            if let RtlType::NonSynthesizable(reason) = &lb.ty {
                self.err(loc, format!("variable '{ident}' has non-synthesizable type '{reason}'"));
                return None;
            }
            let id = self.arena.alloc(ExprKind::Local(lb.id), lb.ty.clone(), lb.cval, loc);
            return Some(self.apply_ctx(id, ctx, ctx.is_some(), loc));
        }

        // A name written inside a package is looked up from that package, wherever the
        // code is used: a package function inlined into a module must not pick up the
        // module's signals or need the module's imports.
        if let Some(pkg) = enclosing_package(self.tree(tree_idx), node) {
            if let Some((cv, ty)) = self.design.resolve_const_in_package(&pkg, ident) {
                let (cv, ty) = (cv.clone(), ty.clone());
                let id = self.arena.alloc(ExprKind::Const(cv.clone()), ty, Some(cv), loc);
                return Some(self.apply_ctx(id, ctx, ctx.is_some(), loc));
            }
            if let Some((ty, tr, nd)) = self.design.resolve_scoped_array_param(&pkg, ident) {
                let ty = ty.clone();
                return self.bind_assigned(tr, nd, &ty);
            }
            self.err(loc, format!("undeclared identifier '{ident}'"));
            return None;
        }

        // 2. Active `genvar` / generate-scope constant.
        if let Some((_, cv)) = self.gen_consts.iter().find(|(n, _)| n == ident) {
            let cv = cv.clone();
            // Also check if there is an elaborated symbol in `inst` so typed parameter symbols keep their `RtlType`.
            let inst = self.design.instance(self.inst_id);
            if let Some(sid) = inst.resolve_lexical(self.scope_prefix, ident) {
                let sym = self.design.symbol(sid);
                if matches!(sym.kind, SymbolKind::Param { .. } | SymbolKind::Genvar) {
                    let ty = sym.ty.clone();
                    let val = sym.cval.clone().unwrap_or(cv);
                    let id = self.arena.alloc(ExprKind::Const(val.clone()), ty, Some(val), loc);
                    return Some(self.apply_ctx(id, ctx, ctx.is_some(), loc));
                }
            }
            let ty = RtlType::Integral { width: cv.w.max(1), signed: cv.s, four_state: !cv.known() };
            let id = self.arena.alloc(ExprKind::Const(cv.clone()), ty, Some(cv), loc);
            return Some(self.apply_ctx(id, ctx, ctx.is_some(), loc));
        }

        // 3. Per-instance lexical symbol (innermost generate prefix outward).
        let inst = self.design.instance(self.inst_id);
        if let Some(sid) = inst.resolve_lexical(self.scope_prefix, ident) {
            return self.finish_symbol_ref(sid, ctx, loc);
        }

        // 4. Per-instance enum constant.
        if let Some((cv, ty)) = inst.resolve_enum(self.scope_prefix, ident) {
            let cv = cv.clone();
            let ty = ty.clone();
            let id = self.arena.alloc(ExprKind::Const(cv.clone()), ty, Some(cv), loc);
            return Some(self.apply_ctx(id, ctx, ctx.is_some(), loc));
        }

        // 5. Imported package / `$unit` constant or enum value.
        if let Some((cv, ty)) = self.design.resolve_imported_const(self.inst_id, self.scope_prefix, ident) {
            let cv = cv.clone();
            let ty = ty.clone();
            let id = self.arena.alloc(ExprKind::Const(cv.clone()), ty, Some(cv), loc);
            return Some(self.apply_ctx(id, ctx, ctx.is_some(), loc));
        }

        if let Some((ty, tr, nd)) = self.design.resolve_imported_array_param(self.inst_id, self.scope_prefix, ident) {
            let ty = ty.clone();
            return self.bind_assigned(tr, nd, &ty);
        }

        // 6. Zero-arg (or all-default-arg) `let` declaration (`let do_push = push && !full;`).
        if let Some((lt_tree, lt_node, lt_inst, lt_prefix, lt_consts)) = self.resolve_let_decl(None, ident) {
            return self.expand_let_decl(lt_tree, lt_node, lt_inst, &lt_prefix, &lt_consts, tree_idx, None, ctx, loc);
        }

        // Fail-closed: NEVER invent an implicit net for an undeclared identifier!
        self.err(loc, format!("undeclared identifier '{ident}'"));
        None
    }

    fn finish_symbol_ref(&mut self, sid: SymbolId, ctx: Option<(u32, bool, bool)>, loc: Loc) -> Option<ExprId> {
        let sym = self.design.symbol(sid);
        if let RtlType::NonSynthesizable(reason) = &sym.ty {
            self.err(loc, format!("signal '{}' has non-synthesizable type '{reason}'", sym.full_path));
            return None;
        }
        let ty = sym.ty.clone();
        let id = match (&sym.kind, &sym.cval) {
            (SymbolKind::Param { .. } | SymbolKind::Genvar, Some(cv)) if ty.is_packed() => {
                self.arena.alloc(ExprKind::Const(cv.clone()), ty, Some(cv.clone()), loc)
            }
            _ => self.arena.alloc(ExprKind::Symbol(sid), ty, None, loc),
        };
        Some(self.apply_ctx(id, ctx, ctx.is_some(), loc))
    }

    fn bind_scoped(
        &mut self,
        tree_idx: usize,
        node: NodeId,
        ctx: Option<(u32, bool, bool)>,
        loc: Loc,
    ) -> Option<ExprId> {
        let t = self.tree(tree_idx);
        let toks: Vec<&str> = t.token_range(node).into_iter().map(|ti| &*t.tokens[ti as usize].text).collect();
        if let Some(val) = match toks.as_slice() {
            ["process", "::", k] | ["std", "::", "process", "::", k] => match *k {
                "FINISHED" => Some(0i128),
                "RUNNING" => Some(1),
                "WAITING" => Some(2),
                "SUSPENDED" => Some(3),
                "KILLED" => Some(4),
                _ => None,
            },
            _ => None,
        } {
            let cv = CVal::new(32, true, val);
            let ty = RtlType::Enum {
                name: Some("std::process::state".into()),
                width: 32,
                signed: true,
                four_state: false,
                variants: vec![
                    ("FINISHED".into(), CVal::new(32, true, 0)),
                    ("RUNNING".into(), CVal::new(32, true, 1)),
                    ("WAITING".into(), CVal::new(32, true, 2)),
                    ("SUSPENDED".into(), CVal::new(32, true, 3)),
                    ("KILLED".into(), CVal::new(32, true, 4)),
                ],
            };
            let id = self.arena.alloc(ExprKind::Const(cv.clone()), ty, Some(cv), loc);
            return Some(self.apply_ctx(id, ctx, ctx.is_some(), loc));
        }
        if let [pkg, "::", ident] = toks.as_slice() {
            let clean_ident = ident.strip_prefix('\\').unwrap_or(ident);
            if let Some((cv, ty)) = self.design.resolve_scoped_const(pkg, clean_ident) {
                let cv = cv.clone();
                let ty = ty.clone();
                let id = self.arena.alloc(ExprKind::Const(cv.clone()), ty, Some(cv), loc);
                return Some(self.apply_ctx(id, ctx, ctx.is_some(), loc));
            }
            if let Some((ty, tr, nd)) = self.design.resolve_scoped_array_param(pkg, clean_ident) {
                let ty = ty.clone();
                return self.bind_assigned(tr, nd, &ty);
            }
            if let Some((lt_tree, lt_node, lt_inst, lt_prefix, lt_consts)) =
                self.resolve_let_decl(Some(pkg), clean_ident)
            {
                return self
                    .expand_let_decl(lt_tree, lt_node, lt_inst, &lt_prefix, &lt_consts, tree_idx, None, ctx, loc);
            }
            self.err(loc, format!("undeclared scoped identifier '{pkg}::{clean_ident}'"));
            return None;
        }
        self.err(loc, format!("unsupported scoped expression '{}'", t.bare_text(node)));
        None
    }

    fn bind_prefix(
        &mut self,
        tree_idx: usize,
        node: NodeId,
        kids: &[NodeId],
        ctx: Option<(u32, bool, bool)>,
        loc: Loc,
    ) -> Option<ExprId> {
        let t = self.tree(tree_idx);
        let own: Vec<&str> = t.own_token_texts(node).collect();
        let op_str = *own.first()?;
        let arg_node = *kids.first()?;
        if matches!(op_str, "++" | "--") {
            self.err(
                loc,
                "prefix increment/decrement inside subexpression is not synthesizable; use as standalone statement",
            );
            return None;
        }
        match op_str {
            "+" | "-" | "~" => {
                let own_shape = self.peek_self_shape(tree_idx, arg_node)?;
                let target = ctx.unwrap_or(own_shape);
                let arg = self.bind_node(tree_idx, arg_node, Some(target))?;
                let arg = self.arena.coerce(arg, target.0, target.1, target.2, loc);
                let uop = match op_str {
                    "+" => return Some(arg),
                    "-" => UnaryOp::Neg,
                    _ => UnaryOp::BitNot,
                };
                let cval = self
                    .arena
                    .get(arg)
                    .cval
                    .as_ref()
                    .and_then(|c| CVal::eval_unary(op_str, c.clone()))
                    .map(|c| if target.2 { c } else { c.two_state() });
                Some(self.arena.alloc(
                    ExprKind::Unary { op: uop, arg },
                    RtlType::Integral { width: target.0, signed: target.1, four_state: target.2 },
                    cval,
                    loc,
                ))
            }
            "!" | "&" | "~&" | "|" | "~|" | "^" | "~^" | "^~" => {
                let arg = self.bind_self(tree_idx, arg_node)?;
                let Some((_, _, four)) = self.arena.get(arg).ty.integral_shape() else {
                    self.err(loc, format!("operand of '{op_str}' must be integral"));
                    return None;
                };
                let uop = match op_str {
                    "!" => UnaryOp::LogNot,
                    "&" => UnaryOp::RedAnd,
                    "~&" => UnaryOp::RedNand,
                    "|" => UnaryOp::RedOr,
                    "~|" => UnaryOp::RedNor,
                    "^" => UnaryOp::RedXor,
                    _ => UnaryOp::RedXnor,
                };
                let cval = self
                    .arena
                    .get(arg)
                    .cval
                    .as_ref()
                    .and_then(|c| CVal::eval_unary(op_str, c.clone()))
                    .map(|c| if four { c } else { c.two_state() });
                let id = self.arena.alloc(
                    ExprKind::Unary { op: uop, arg },
                    RtlType::Integral { width: 1, signed: false, four_state: four },
                    cval,
                    loc,
                );
                Some(self.apply_ctx(id, ctx, ctx.is_some(), loc))
            }
            _ => {
                self.err(loc, format!("unsupported prefix operator '{op_str}'"));
                None
            }
        }
    }

    fn bind_binary(
        &mut self,
        tree_idx: usize,
        node: NodeId,
        kids: &[NodeId],
        ctx: Option<(u32, bool, bool)>,
        loc: Loc,
    ) -> Option<ExprId> {
        let t = self.tree(tree_idx);
        let own: Vec<&str> = t.own_token_texts(node).collect();
        let op_str = *own.first()?;
        let (lhs_node, rhs_node) = (*kids.first()?, *kids.get(1)?);

        if ASSIGN.contains(&op_str) {
            self.err(loc, format!("assignment operator '{op_str}' inside expression is not synthesizable"));
            return None;
        }

        if COMPARE.contains(&op_str) {
            let lhs_pat = Self::needs_target_type(self.tree(tree_idx), lhs_node);
            let rhs_pat = Self::needs_target_type(self.tree(tree_idx), rhs_node);
            let (lhs, rhs, ls, rs) = if lhs_pat != rhs_pat {
                // IEEE 1800-2023 §10.9 & §11.4.5: propagate the peer operand's type to an
                // untyped assignment pattern operand in a comparison.
                let (l_id, r_id, peer_ty) = if rhs_pat {
                    let l = self.bind_self(tree_idx, lhs_node)?;
                    let ty = self.arena.get(l).ty.clone();
                    let r = self.bind_assigned(tree_idx, rhs_node, &ty)?;
                    (l, r, ty)
                } else {
                    let r = self.bind_self(tree_idx, rhs_node)?;
                    let ty = self.arena.get(r).ty.clone();
                    let l = self.bind_assigned(tree_idx, lhs_node, &ty)?;
                    (l, r, ty)
                };
                if let (Some(ls), Some(rs)) =
                    (self.arena.get(l_id).ty.integral_shape(), self.arena.get(r_id).ty.integral_shape())
                {
                    let op_ctx = binary_shape(ls, rs, false);
                    let l_coerced = self.arena.coerce(l_id, op_ctx.0, op_ctx.1, op_ctx.2, loc);
                    let r_coerced = self.arena.coerce(r_id, op_ctx.0, op_ctx.1, op_ctx.2, loc);
                    (l_coerced, r_coerced, ls, rs)
                } else if matches!(op_str, "==" | "!=" | "===" | "!==") {
                    return self.desugar_unpacked_eq(
                        l_id,
                        r_id,
                        &peer_ty,
                        matches!(op_str, "===" | "!=="),
                        matches!(op_str, "!=" | "!=="),
                        ctx,
                        loc,
                    );
                } else {
                    self.err(loc, format!("comparison operator '{op_str}' is illegal on unpacked aggregate type"));
                    return None;
                }
            } else {
                let d0 = self.diags.len();
                let ls_opt = self.peek_self_shape(tree_idx, lhs_node);
                if self.diags.len() > d0 {
                    return None;
                }
                let d1 = self.diags.len();
                let rs_opt = self.peek_self_shape(tree_idx, rhs_node);
                if self.diags.len() > d1 {
                    return None;
                }
                match (ls_opt, rs_opt) {
                    (Some(ls), Some(rs)) => {
                        let op_ctx = binary_shape(ls, rs, false);
                        let l_id = self.bind_node(tree_idx, lhs_node, Some(op_ctx))?;
                        let l_id = self.arena.coerce(l_id, op_ctx.0, op_ctx.1, op_ctx.2, loc);
                        let r_id = self.bind_node(tree_idx, rhs_node, Some(op_ctx))?;
                        let r_id = self.arena.coerce(r_id, op_ctx.0, op_ctx.1, op_ctx.2, loc);
                        (l_id, r_id, ls, rs)
                    }
                    (None, None) if matches!(op_str, "==" | "!=" | "===" | "!==") => {
                        let l_id = self.bind_self(tree_idx, lhs_node)?;
                        let r_id = self.bind_self(tree_idx, rhs_node)?;
                        let l_ty = self.arena.get(l_id).ty.clone();
                        let r_ty = self.arena.get(r_id).ty.clone();
                        if !types_assignment_compatible(&l_ty, &r_ty) {
                            self.err(loc, format!("incompatible unpacked aggregate types in '{op_str}' comparison"));
                            return None;
                        }
                        return self.desugar_unpacked_eq(
                            l_id,
                            r_id,
                            &l_ty,
                            matches!(op_str, "===" | "!=="),
                            matches!(op_str, "!=" | "!=="),
                            ctx,
                            loc,
                        );
                    }
                    (None, None) => {
                        self.err(loc, format!("comparison operator '{op_str}' is illegal on unpacked aggregate type"));
                        return None;
                    }
                    _ => {
                        self.err(loc, format!("cannot compare packed and unpacked types with '{op_str}'"));
                        return None;
                    }
                }
            };

            // Fail-closed rule for wildcard equality (`==?`, `!=?`): RHS must fold to a constant!
            if matches!(op_str, "==?" | "!=?") && self.arena.get(rhs).cval.is_none() {
                self.err(
                    loc,
                    format!("wildcard equality '{op_str}' requires a constant right-hand operand in synthesizable RTL"),
                );
                return None;
            }

            let four = !matches!(op_str, "===" | "!==") && (ls.2 || rs.2);
            let bop = match op_str {
                "==" => BinaryOp::Eq,
                "!=" => BinaryOp::Neq,
                "===" => BinaryOp::CaseEq,
                "!==" => BinaryOp::CaseNeq,
                "==?" => BinaryOp::WildEq,
                "!=?" => BinaryOp::WildNeq,
                "<" => BinaryOp::Lt,
                "<=" => BinaryOp::Le,
                ">" => BinaryOp::Gt,
                _ => BinaryOp::Ge,
            };
            let cval = match (&self.arena.get(lhs).cval, &self.arena.get(rhs).cval) {
                (Some(a), Some(b)) => {
                    CVal::eval_binary(op_str, a.clone(), b.clone()).map(|c| if four { c } else { c.two_state() })
                }
                _ => None,
            };
            let id = self.arena.alloc(
                ExprKind::Binary { op: bop, lhs, rhs },
                RtlType::Integral { width: 1, signed: false, four_state: four },
                cval,
                loc,
            );
            return Some(self.apply_ctx(id, ctx, ctx.is_some(), loc));
        }

        if LOGICAL.contains(&op_str) {
            let lhs = self.bind_condition(tree_idx, lhs_node)?;
            let rhs = self.bind_condition(tree_idx, rhs_node)?;
            let four = self.arena.get(lhs).ty.is_four_state() || self.arena.get(rhs).ty.is_four_state();
            let bop = match op_str {
                "&&" => BinaryOp::LogAnd,
                "||" => BinaryOp::LogOr,
                "->" => BinaryOp::LogImp,
                _ => BinaryOp::LogEqv,
            };
            let cval = match (&self.arena.get(lhs).cval, &self.arena.get(rhs).cval) {
                (Some(a), Some(b)) => {
                    CVal::eval_binary(op_str, a.clone(), b.clone()).map(|c| if four { c } else { c.two_state() })
                }
                _ => None,
            };
            let id = self.arena.alloc(
                ExprKind::Binary { op: bop, lhs, rhs },
                RtlType::Integral { width: 1, signed: false, four_state: four },
                cval,
                loc,
            );
            return Some(self.apply_ctx(id, ctx, ctx.is_some(), loc));
        }

        if SHIFT.contains(&op_str) {
            let ls = self.peek_self_shape(tree_idx, lhs_node)?;
            let self_sh = if op_str == "**" { (ls.0, ls.1, true) } else { ls };
            let target = match ctx {
                Some((cw, cs, c4)) => (cw, cs, c4 || (op_str == "**")),
                None => self_sh,
            };
            let lhs = self.bind_node(tree_idx, lhs_node, Some(target))?;
            let lhs = self.arena.coerce(lhs, target.0, target.1, target.2, loc);
            // RHS of shift / power is strictly self-determined per IEEE 1800 §11.6.1!
            let rhs = self.bind_self(tree_idx, rhs_node)?;
            if self.arena.get(rhs).ty.integral_shape().is_none() {
                self.err(loc, format!("shift/power amount of '{op_str}' must be integral"));
                return None;
            }
            let bop = match op_str {
                "<<" | "<<<" => BinaryOp::Shl,
                ">>" => BinaryOp::LShr,
                ">>>" => {
                    if target.1 {
                        BinaryOp::AShr
                    } else {
                        BinaryOp::LShr
                    }
                }
                _ => BinaryOp::Pow,
            };
            let cval = match (&self.arena.get(lhs).cval, &self.arena.get(rhs).cval) {
                (Some(a), Some(b)) => CVal::eval_binary(op_str, a.clone(), b.clone()).map(|c| {
                    let c = c.cast(target.0, target.1);
                    if target.2 {
                        c
                    } else {
                        c.two_state()
                    }
                }),
                _ => None,
            };
            let (mut bop, mut lhs) = (bop, lhs);
            if op_str == "**" && cval.is_none() && self.arena.get(rhs).cval.is_none() {
                // `2**n` is one shifted left by `n` (an address-range mask, a one-hot
                // decode). Only for an unsigned `n`: a negative exponent gives 0, which
                // a shift by the same bits read as unsigned does not.
                let base_is_two = self
                    .arena
                    .get(lhs)
                    .cval
                    .as_ref()
                    .is_some_and(|c| c.known() && c.two_state().v == crate::bigint::Int::from(2));
                let exp_unsigned = self.arena.get(rhs).ty.integral_shape().is_some_and(|(_, signed, _)| !signed);
                if !(base_is_two && exp_unsigned) {
                    self.unsup(loc, "exponentiation '**' with non-constant exponent is not synthesizable");
                    return None;
                }
                let one = CVal::new(target.0, target.1, 1);
                lhs = self.arena.alloc(
                    ExprKind::Const(one.clone()),
                    RtlType::Integral { width: target.0, signed: target.1, four_state: false },
                    Some(one),
                    loc,
                );
                bop = BinaryOp::Shl;
            }
            let out = self.arena.alloc(
                ExprKind::Binary { op: bop, lhs, rhs },
                RtlType::Integral { width: target.0, signed: target.1, four_state: target.2 },
                cval,
                loc,
            );
            return Some(match ctx {
                Some((cw, cs, c4)) => self.arena.coerce(out, cw, cs, c4, loc),
                None => out,
            });
        }

        if ARITH.contains(&op_str) {
            let ls = self.peek_self_shape(tree_idx, lhs_node)?;
            let rs = self.peek_self_shape(tree_idx, rhs_node)?;
            let force_four = matches!(op_str, "/" | "%");
            let own = binary_shape(ls, rs, force_four);
            let target = match ctx {
                Some((cw, cs, c4)) => (cw.max(own.0), cs, c4 || own.2),
                None => own,
            };
            let lhs = self.bind_node(tree_idx, lhs_node, Some(target))?;
            let lhs = self.arena.coerce(lhs, target.0, target.1, target.2, loc);
            let rhs = self.bind_node(tree_idx, rhs_node, Some(target))?;
            let rhs = self.arena.coerce(rhs, target.0, target.1, target.2, loc);
            let bop = match op_str {
                "+" => BinaryOp::Add,
                "-" => BinaryOp::Sub,
                "*" => BinaryOp::Mul,
                "/" => BinaryOp::Div,
                "%" => BinaryOp::Mod,
                "&" => BinaryOp::BitAnd,
                "|" => BinaryOp::BitOr,
                "^" => BinaryOp::BitXor,
                _ => BinaryOp::BitXnor,
            };
            let cval = match (&self.arena.get(lhs).cval, &self.arena.get(rhs).cval) {
                (Some(a), Some(b)) => CVal::eval_binary(op_str, a.clone(), b.clone()).map(|c| {
                    let c = c.cast(target.0, target.1);
                    if target.2 {
                        c
                    } else {
                        c.two_state()
                    }
                }),
                _ => None,
            };
            let out = self.arena.alloc(
                ExprKind::Binary { op: bop, lhs, rhs },
                RtlType::Integral { width: target.0, signed: target.1, four_state: target.2 },
                cval,
                loc,
            );
            return Some(match ctx {
                Some((cw, cs, c4)) => self.arena.coerce(out, cw, cs, c4, loc),
                None => out,
            });
        }

        self.err(loc, format!("unsupported binary operator '{op_str}'"));
        None
    }

    fn bind_cond(
        &mut self,
        tree_idx: usize,
        kids: &[NodeId],
        ctx: Option<(u32, bool, bool)>,
        loc: Loc,
    ) -> Option<ExprId> {
        let (c_node, t_node, e_node) = (*kids.first()?, *kids.get(1)?, *kids.get(2)?);
        let cond = self.bind_condition(tree_idx, c_node)?;
        let t_pat = Self::needs_target_type(self.tree(tree_idx), t_node);
        let e_pat = Self::needs_target_type(self.tree(tree_idx), e_node);
        if t_pat && e_pat {
            if let Some((cw, cs, c4)) = ctx {
                let target_ty = RtlType::Integral {
                    width: cw,
                    signed: cs,
                    four_state: c4 || self.arena.get(cond).ty.is_four_state(),
                };
                let then_val = self.bind_assigned(tree_idx, t_node, &target_ty)?;
                let else_val = self.bind_assigned(tree_idx, e_node, &target_ty)?;
                let cval = match &self.arena.get(cond).cval {
                    Some(cc) => match cc.truth() {
                        Some(true) => self.arena.get(then_val).cval.clone(),
                        Some(false) => self.arena.get(else_val).cval.clone(),
                        None => match (&self.arena.get(then_val).cval, &self.arena.get(else_val).cval) {
                            (Some(a), Some(b)) => {
                                let merged = CVal::merge(a, b);
                                Some(if target_ty.is_four_state() { merged } else { merged.two_state() })
                            }
                            _ => None,
                        },
                    },
                    None => None,
                };
                return Some(self.arena.alloc(ExprKind::Cond { cond, then_val, else_val }, target_ty, cval, loc));
            }
        }
        if t_pat != e_pat {
            // IEEE 1800-2023 §10.9 & §11.4.11: if one branch has a known type and the
            // other is an untyped assignment pattern, propagate the sibling branch's type.
            let (mut then_val, mut else_val, mut res_ty) = if e_pat {
                let tv = self.bind_self(tree_idx, t_node)?;
                let ty = self.arena.get(tv).ty.clone();
                let ev = self.bind_assigned(tree_idx, e_node, &ty)?;
                (tv, ev, ty)
            } else {
                let ev = self.bind_self(tree_idx, e_node)?;
                let ty = self.arena.get(ev).ty.clone();
                let tv = self.bind_assigned(tree_idx, t_node, &ty)?;
                (tv, ev, ty)
            };
            let promote_four = self.arena.get(cond).ty.is_four_state() || ctx.is_some_and(|c| c.2);
            if promote_four {
                if let Some((w, s, f4)) = res_ty.integral_shape() {
                    if !f4 {
                        then_val = self.arena.coerce(then_val, w, s, true, loc);
                        else_val = self.arena.coerce(else_val, w, s, true, loc);
                        res_ty = RtlType::Integral { width: w, signed: s, four_state: true };
                    }
                }
            }
            let cval = match &self.arena.get(cond).cval {
                Some(cc) => match cc.truth() {
                    Some(true) => self.arena.get(then_val).cval.clone(),
                    Some(false) => self.arena.get(else_val).cval.clone(),
                    None => match (&self.arena.get(then_val).cval, &self.arena.get(else_val).cval) {
                        (Some(a), Some(b)) => {
                            let merged = CVal::merge(a, b);
                            Some(if res_ty.is_four_state() { merged } else { merged.two_state() })
                        }
                        _ => None,
                    },
                },
                None => None,
            };
            let out = self.arena.alloc(ExprKind::Cond { cond, then_val, else_val }, res_ty, cval, loc);
            return Some(match ctx {
                Some((cw, cs, c4)) => self.arena.coerce(out, cw, cs, c4, loc),
                None => out,
            });
        }
        let d0 = self.diags.len();
        let ts = self.peek_self_shape(tree_idx, t_node);
        if self.diags.len() > d0 {
            return None;
        }
        let d1 = self.diags.len();
        let es = self.peek_self_shape(tree_idx, e_node);
        if self.diags.len() > d1 {
            return None;
        }
        if ts.is_some() != es.is_some() {
            self.err(loc, "incompatible packed and unpacked branch types in conditional expression");
            return None;
        }
        if let (Some(ts), Some(es)) = (ts, es) {
            let own = binary_shape(ts, es, false);
            let target = match ctx {
                Some((cw, cs, c4)) => (cw.max(own.0), cs, c4 || own.2 || self.arena.get(cond).ty.is_four_state()),
                None => (own.0, own.1, own.2 || self.arena.get(cond).ty.is_four_state()),
            };
            let then_val = self.bind_node(tree_idx, t_node, Some(target))?;
            let then_val = self.arena.coerce(then_val, target.0, target.1, target.2, loc);
            let else_val = self.bind_node(tree_idx, e_node, Some(target))?;
            let else_val = self.arena.coerce(else_val, target.0, target.1, target.2, loc);
            let cval = match &self.arena.get(cond).cval {
                Some(cc) => match cc.truth() {
                    Some(true) => self.arena.get(then_val).cval.clone(),
                    Some(false) => self.arena.get(else_val).cval.clone(),
                    None => match (&self.arena.get(then_val).cval, &self.arena.get(else_val).cval) {
                        (Some(a), Some(b)) => Some(CVal::merge(a, b)),
                        _ => None,
                    },
                },
                None => None,
            };
            let out = self.arena.alloc(
                ExprKind::Cond { cond, then_val, else_val },
                RtlType::Integral { width: target.0, signed: target.1, four_state: target.2 },
                cval,
                loc,
            );
            return Some(match ctx {
                Some((cw, cs, c4)) => self.arena.coerce(out, cw, cs, c4, loc),
                None => out,
            });
        }
        // Unpacked aggregate conditional (`cond ? struct_a : struct_b`).
        let then_val = self.bind_self(tree_idx, t_node)?;
        let else_val = self.bind_self(tree_idx, e_node)?;
        let res_ty = self.arena.get(then_val).ty.clone();
        let else_ty = &self.arena.get(else_val).ty;
        if !types_assignment_compatible(&res_ty, else_ty) {
            self.err(loc, "incompatible unpacked branch types in conditional expression");
            return None;
        }
        Some(self.arena.alloc(ExprKind::Cond { cond, then_val, else_val }, res_ty, None, loc))
    }

    fn extract_unpacked_elem(
        &mut self,
        base: ExprId,
        pos: usize,
        sv_idx: i128,
        dim: (i128, i128),
        elem_ty: &RtlType,
        loc: Loc,
    ) -> ExprId {
        if let ExprKind::AssignPattern(entries) = &self.arena.get(base).kind {
            if let Some((_, eid)) = entries.get(pos) {
                return *eid;
            }
        }
        let idx_cv = CVal::new(32, true, sv_idx);
        let idx_e = self.arena.alloc(
            ExprKind::Const(idx_cv.clone()),
            RtlType::Integral { width: 32, signed: true, four_state: false },
            Some(idx_cv),
            loc,
        );
        self.arena.alloc(ExprKind::ArrayIndex { base, index: idx_e, dim }, elem_ty.clone(), None, loc)
    }

    fn extract_unpacked_field(&mut self, base: ExprId, field: &str, field_ty: &RtlType, loc: Loc) -> ExprId {
        if let ExprKind::AssignPattern(entries) = &self.arena.get(base).kind {
            if let Some((_, eid)) = entries.iter().find(|(k, _)| k.as_deref() == Some(field)) {
                return *eid;
            }
        }
        self.arena.alloc(
            ExprKind::Member { base, field: field.to_string(), packed_slice: None },
            field_ty.clone(),
            None,
            loc,
        )
    }

    fn collect_aggregate_eq_terms(
        &mut self,
        lhs: ExprId,
        rhs: ExprId,
        ty: &RtlType,
        is_case: bool,
        loc: Loc,
        out: &mut Vec<ExprId>,
    ) -> Option<()> {
        if ty.integral_shape().is_some() {
            if out.len() >= MAX_ARRAY_ELEMS as usize {
                self.err(loc, "unpacked aggregate comparison exceeds maximum element count");
                return None;
            }
            let ls = self.arena.get(lhs).ty.integral_shape()?;
            let rs = self.arena.get(rhs).ty.integral_shape()?;
            let op_ctx = binary_shape(ls, rs, false);
            let lhs = self.arena.coerce(lhs, op_ctx.0, op_ctx.1, op_ctx.2, loc);
            let rhs = self.arena.coerce(rhs, op_ctx.0, op_ctx.1, op_ctx.2, loc);
            let four = !is_case && (ls.2 || rs.2);
            let bop = if is_case { BinaryOp::CaseEq } else { BinaryOp::Eq };
            let op_str = if is_case { "===" } else { "==" };
            let cval = match (&self.arena.get(lhs).cval, &self.arena.get(rhs).cval) {
                (Some(a), Some(b)) => {
                    CVal::eval_binary(op_str, a.clone(), b.clone()).map(|c| if four { c } else { c.two_state() })
                }
                _ => None,
            };
            let eq_id = self.arena.alloc(
                ExprKind::Binary { op: bop, lhs, rhs },
                RtlType::Integral { width: 1, signed: false, four_state: four },
                cval,
                loc,
            );
            out.push(eq_id);
            return Some(());
        }
        match ty {
            RtlType::UnpackedArray { elem, dims } if !dims.is_empty() => {
                let (l_left, l_right) = dims[0];
                let Some(cnt_u32) = range_len_u32(l_left, l_right, MAX_ARRAY_ELEMS) else {
                    self.err(loc, "unpacked array comparison exceeds maximum element count");
                    return None;
                };
                if out.len().saturating_add(cnt_u32 as usize) > MAX_ARRAY_ELEMS as usize {
                    self.err(loc, "unpacked array comparison exceeds maximum element count");
                    return None;
                }
                let (r_left, r_right) = match &self.arena.get(rhs).ty {
                    RtlType::UnpackedArray { dims: rdims, .. } if !rdims.is_empty() => rdims[0],
                    _ => (l_left, l_right),
                };
                let sub_ty = if dims.len() > 1 {
                    RtlType::UnpackedArray { elem: elem.clone(), dims: dims[1..].to_vec() }
                } else {
                    (**elem).clone()
                };
                for pos in 0..cnt_u32 as usize {
                    let l_idx = if l_left >= l_right { l_left - pos as i128 } else { l_left + pos as i128 };
                    let r_idx = if r_left >= r_right { r_left - pos as i128 } else { r_left + pos as i128 };
                    let le = self.extract_unpacked_elem(lhs, pos, l_idx, (l_left, l_right), &sub_ty, loc);
                    let re = self.extract_unpacked_elem(rhs, pos, r_idx, (r_left, r_right), &sub_ty, loc);
                    self.collect_aggregate_eq_terms(le, re, &sub_ty, is_case, loc, out)?;
                }
                Some(())
            }
            RtlType::UnpackedStruct { fields, .. } => {
                for (fname, fty) in fields {
                    let le = self.extract_unpacked_field(lhs, fname, fty, loc);
                    let re = self.extract_unpacked_field(rhs, fname, fty, loc);
                    self.collect_aggregate_eq_terms(le, re, fty, is_case, loc, out)?;
                }
                Some(())
            }
            _ => {
                self.err(loc, "unsupported unpacked aggregate type in equality comparison");
                None
            }
        }
    }

    fn fold_balanced_logical(&mut self, mut terms: Vec<ExprId>, op: BinaryOp, empty_val: bool, loc: Loc) -> ExprId {
        if terms.is_empty() {
            let cv = CVal::new(1, false, i128::from(empty_val));
            return self.arena.alloc(
                ExprKind::Const(cv.clone()),
                RtlType::Integral { width: 1, signed: false, four_state: false },
                Some(cv),
                loc,
            );
        }
        let op_str = if op == BinaryOp::LogAnd { "&&" } else { "||" };
        while terms.len() > 1 {
            let mut next = Vec::with_capacity(terms.len().div_ceil(2));
            let mut it = terms.into_iter();
            while let Some(a) = it.next() {
                if let Some(b) = it.next() {
                    let four = self.arena.get(a).ty.is_four_state() || self.arena.get(b).ty.is_four_state();
                    let cval = match (&self.arena.get(a).cval, &self.arena.get(b).cval) {
                        (Some(ca), Some(cb)) => {
                            CVal::eval_binary(op_str, ca.clone(), cb.clone())
                                .map(|c| if four { c } else { c.two_state() })
                        }
                        _ => None,
                    };
                    next.push(self.arena.alloc(
                        ExprKind::Binary { op, lhs: a, rhs: b },
                        RtlType::Integral { width: 1, signed: false, four_state: four },
                        cval,
                        loc,
                    ));
                } else {
                    next.push(a);
                }
            }
            terms = next;
        }
        terms[0]
    }

    #[allow(clippy::too_many_arguments)]
    fn desugar_unpacked_eq(
        &mut self,
        lhs: ExprId,
        rhs: ExprId,
        ty: &RtlType,
        is_case: bool,
        negate: bool,
        ctx: Option<(u32, bool, bool)>,
        loc: Loc,
    ) -> Option<ExprId> {
        let mut terms = Vec::new();
        self.collect_aggregate_eq_terms(lhs, rhs, ty, is_case, loc, &mut terms)?;
        let eq_tree = self.fold_balanced_logical(terms, BinaryOp::LogAnd, true, loc);
        let res = if negate {
            let four = !is_case && self.arena.get(eq_tree).ty.is_four_state();
            let cval = self.arena.get(eq_tree).cval.as_ref().and_then(|c| CVal::eval_unary("!", c.clone())).map(|c| {
                if four {
                    c
                } else {
                    c.two_state()
                }
            });
            self.arena.alloc(
                ExprKind::Unary { op: UnaryOp::LogNot, arg: eq_tree },
                RtlType::Integral { width: 1, signed: false, four_state: four },
                cval,
                loc,
            )
        } else {
            eq_tree
        };
        Some(self.apply_ctx(res, ctx, ctx.is_some(), loc))
    }

    fn bind_inside(
        &mut self,
        tree_idx: usize,
        _node: NodeId,
        kids: &[NodeId],
        ctx: Option<(u32, bool, bool)>,
        loc: Loc,
    ) -> Option<ExprId> {
        let lhs_node = *kids.first()?;
        let lhs_self = self.bind_self(tree_idx, lhs_node)?;
        let lhs_ty = self.arena.get(lhs_self).ty.clone();
        let range_items: Vec<NodeId> = {
            let t = self.tree(tree_idx);
            kids[1..]
                .iter()
                .flat_map(|&k| if t.kind(k) == SyntaxKind::RangeList { Self::expr_kids(t, k) } else { vec![k] })
                .collect()
        };
        let Some(lhs_shape) = lhs_ty.integral_shape() else {
            // Unpacked aggregate `inside { item1, item2, ... }`: OR of element-wise equalities.
            let mut terms = Vec::with_capacity(range_items.len());
            for &k in &range_items {
                if self.tree(tree_idx).kind(k) == SyntaxKind::OpenRange {
                    self.err(loc, "range '[lo:hi]' is illegal for unpacked aggregate 'inside' expression");
                    return None;
                }
                let item = if Self::contains_untyped_assign_pattern(self.tree(tree_idx), k) {
                    self.bind_assigned(tree_idx, k, &lhs_ty)?
                } else {
                    let it = self.bind_self(tree_idx, k)?;
                    if !types_assignment_compatible(&lhs_ty, &self.arena.get(it).ty) {
                        self.err(loc, "incompatible unpacked aggregate type in 'inside' item");
                        return None;
                    }
                    it
                };
                terms.push(self.desugar_unpacked_eq(lhs_self, item, &lhs_ty, false, false, None, loc)?);
            }
            let res = self.fold_balanced_logical(terms, BinaryOp::LogOr, false, loc);
            return Some(self.apply_ctx(res, ctx, ctx.is_some(), loc));
        };
        let mut max_shape = lhs_shape;
        for &k in &range_items {
            let (is_range, sub_nodes) = {
                let t = self.tree(tree_idx);
                if t.kind(k) == SyntaxKind::OpenRange {
                    (true, Self::expr_kids(t, k))
                } else {
                    (false, vec![k])
                }
            };
            let _ = is_range;
            for sub in sub_nodes {
                if Self::needs_target_type(self.tree(tree_idx), sub) {
                    continue;
                }
                if let Some(sh) = self.peek_self_shape(tree_idx, sub) {
                    max_shape = binary_shape(max_shape, sh, false);
                }
            }
        }
        let expr = if max_shape == lhs_shape {
            lhs_self
        } else {
            let e = self.bind_node(tree_idx, lhs_node, Some(max_shape))?;
            self.arena.coerce(e, max_shape.0, max_shape.1, max_shape.2, loc)
        };
        let mut items = Vec::new();
        for &k in &range_items {
            let is_range = self.tree(tree_idx).kind(k) == SyntaxKind::OpenRange;
            if is_range {
                let rkids = Self::expr_kids(self.tree(tree_idx), k);
                if rkids.len() == 2 {
                    let lo = if Self::needs_target_type(self.tree(tree_idx), rkids[0]) {
                        self.bind_assigned(tree_idx, rkids[0], &lhs_ty)?
                    } else {
                        self.bind_node(tree_idx, rkids[0], Some(max_shape))?
                    };
                    let lo = self.arena.coerce(lo, max_shape.0, max_shape.1, max_shape.2, loc);
                    let hi = if Self::needs_target_type(self.tree(tree_idx), rkids[1]) {
                        self.bind_assigned(tree_idx, rkids[1], &lhs_ty)?
                    } else {
                        self.bind_node(tree_idx, rkids[1], Some(max_shape))?
                    };
                    let hi = self.arena.coerce(hi, max_shape.0, max_shape.1, max_shape.2, loc);
                    items.push(InsideItem::Range(lo, hi));
                }
            } else {
                let it = if Self::needs_target_type(self.tree(tree_idx), k) {
                    self.bind_assigned(tree_idx, k, &lhs_ty)?
                } else {
                    self.bind_node(tree_idx, k, Some(max_shape))?
                };
                let it = self.arena.coerce(it, max_shape.0, max_shape.1, max_shape.2, loc);
                items.push(InsideItem::Single(it));
            }
        }
        // Fold constant `inside` when all items are constant.
        let cval = self.fold_inside(expr, &items);
        let id = self.arena.alloc(
            ExprKind::Inside { expr, items },
            RtlType::Integral { width: 1, signed: false, four_state: true },
            cval,
            loc,
        );
        Some(self.apply_ctx(id, ctx, ctx.is_some(), loc))
    }

    fn fold_inside(&self, expr: ExprId, items: &[InsideItem]) -> Option<CVal> {
        let ev = self.arena.get(expr).cval.as_ref()?;
        let mut any_unknown = false;
        for it in items {
            match it {
                InsideItem::Single(s) => {
                    let sv = self.arena.get(*s).cval.as_ref()?;
                    let m = CVal::eval_binary("==?", ev.clone(), sv.clone())?;
                    match m.truth() {
                        Some(true) => return Some(CVal::bool(true)),
                        Some(false) => {}
                        None => any_unknown = true,
                    }
                }
                InsideItem::Range(lo, hi) => {
                    let lv = self.arena.get(*lo).cval.as_ref()?;
                    let hv = self.arena.get(*hi).cval.as_ref()?;
                    let ge = CVal::eval_binary(">=", ev.clone(), lv.clone())?;
                    let le = CVal::eval_binary("<=", ev.clone(), hv.clone())?;
                    let both = CVal::eval_binary("&&", ge, le)?;
                    match both.truth() {
                        Some(true) => return Some(CVal::bool(true)),
                        Some(false) => {}
                        None => any_unknown = true,
                    }
                }
            }
        }
        Some(if any_unknown { CVal::all_x(1, false) } else { CVal::bool(false) })
    }

    fn bind_concat(
        &mut self,
        tree_idx: usize,
        node: NodeId,
        kids: &[NodeId],
        ctx: Option<(u32, bool, bool)>,
        loc: Loc,
    ) -> Option<ExprId> {
        let t = self.tree(tree_idx);
        let own: Vec<&str> = t.own_token_texts(node).collect();
        if own.iter().any(|tok| matches!(*tok, "<<" | ">>")) {
            return self.bind_streaming(tree_idx, node, kids, ctx, loc);
        }
        if kids.is_empty() {
            self.err(loc, "empty concatenation '{}' is illegal");
            return None;
        }
        let has_comma = own.contains(&",");
        // Replication `{N{a, b}}` has two children, no comma at outer level, and second child is `ConcatExpr`.
        if !has_comma && kids.len() == 2 && t.kind(kids[1]) == SyntaxKind::ConcatExpr {
            let count_expr = self.bind_self(tree_idx, kids[0])?;
            let Some(cnt_cval) = self.arena.get(count_expr).cval.clone() else {
                self.err(loc, "replication count must be a constant expression");
                return None;
            };
            let Some(count) = cval_nonneg_u32(&cnt_cval, MAX_ARRAY_ELEMS) else {
                self.err(loc, "replication count is negative, unknown, or exceeds maximum limit");
                return None;
            };
            if count == 0 {
                self.validate_zero_rep_concat(tree_idx, kids[1])?;
                self.err(loc, "zero replication count is only legal inside a non-empty concatenation");
                return None;
            }
            let inner = self.bind_self(tree_idx, kids[1])?;
            let Some((iw, _, ifour)) = self.arena.get(inner).ty.integral_shape() else {
                self.err(loc, "replicated operand must be integral/packed");
                return None;
            };
            let Some(total_w) = count.checked_mul(iw).filter(|w| (1..=MAX_BIT_WIDTH).contains(w)) else {
                self.err(loc, "replicated bit width exceeds maximum limit");
                return None;
            };
            let cval = self.arena.get(inner).cval.as_ref().map(|ic| {
                let mut acc = ic.clone();
                for _ in 1..count {
                    acc = CVal::concat(&acc, ic);
                }
                acc
            });
            let id = self.arena.alloc(
                ExprKind::Replicate { count, expr: inner },
                RtlType::Integral { width: total_w, signed: false, four_state: ifour },
                cval,
                loc,
            );
            return Some(self.apply_ctx(id, ctx, ctx.is_some(), loc));
        }

        // Concatenation `{a, b, ...}`: operands are strictly self-determined per IEEE 1800 §11.6.1.
        // Unbased unsized fill literals (`'0`, `'1`, `'x`, `'z`) have self-determined width 1 per §5.7.1.
        let mut elems = Vec::with_capacity(kids.len());
        let mut total_w = 0u32;
        let mut four = false;
        let mut all_const = true;
        for &k in kids {
            if self.try_zero_replication(tree_idx, k)? {
                continue;
            }
            let e = self.bind_self(tree_idx, k)?;
            let Some((ew, _, e4)) = self.arena.get(e).ty.integral_shape() else {
                self.err(loc, "concatenation operand must be integral or packed");
                return None;
            };
            let Some(next_w) = total_w.checked_add(ew).filter(|&w| w <= MAX_BIT_WIDTH) else {
                self.err(loc, "concatenation bit width exceeds maximum limit");
                return None;
            };
            total_w = next_w;
            four |= e4;
            all_const &= self.arena.get(e).cval.is_some();
            elems.push(e);
        }
        if elems.is_empty() {
            self.err(loc, "concatenation with only zero-width replications is illegal");
            return None;
        }
        let cval = if all_const {
            let mut it = elems.iter().filter_map(|&e| self.arena.get(e).cval.clone());
            let first = it.next()?;
            Some(it.fold(first, |acc, x| CVal::concat(&acc, &x)))
        } else {
            None
        };
        let id = self.arena.alloc(
            ExprKind::Concat(elems),
            RtlType::Integral { width: total_w.max(1), signed: false, four_state: four },
            cval,
            loc,
        );
        Some(self.apply_ctx(id, ctx, ctx.is_some(), loc))
    }

    /// A streaming concatenation of packed values used as a value: `{>>{a, b}}` is the
    /// IEEE 1800-2023 §11.4.14 streaming concatenation: `{>> {a, b}}` packs items MSB-first,
    /// while `{<< slice_size {a, b}}` cuts that stream into `slice_size`-bit blocks from the
    /// right (LSB) and reverses block order (`{<<{a}}` reverses bits, `{<< 8 {a}}` / `{<< byte {a}}`
    /// reverses bytes). Supports type/typedef slice sizes, fixed-size unpacked arrays/structs,
    /// and fixed `with [...]` array slice selections.
    fn bind_streaming(
        &mut self,
        tree_idx: usize,
        node: NodeId,
        kids: &[NodeId],
        ctx: Option<(u32, bool, bool)>,
        loc: Loc,
    ) -> Option<ExprId> {
        let id = self.bind_streaming_raw(tree_idx, node, kids, loc)?;
        Some(self.apply_ctx(id, ctx, ctx.is_some(), loc))
    }

    fn resolve_streaming_block_size(&mut self, tree_idx: usize, size_node: Option<NodeId>, loc: Loc) -> Option<u32> {
        let Some(n) = size_node else {
            return Some(1);
        };
        let t = self.tree(tree_idx);
        if t.kind(n) == SyntaxKind::DataType {
            let dt = self.resolve_subroutine_dtype(tree_idx, Some(n), None, Some(self.inst_id), self.scope_prefix);
            if let Some(bits) = dt.and_then(|d| d.total_bits()).filter(|&b| (1..=MAX_BIT_WIDTH).contains(&b)) {
                return Some(bits);
            }
            self.err(loc, "streaming slice size type must be a fixed-size bit-stream type");
            return None;
        }
        if let Some(dt) = self.resolve_cast_data_type(tree_idx, n) {
            if let Some(bits) = dt.total_bits().filter(|&b| (1..=MAX_BIT_WIDTH).contains(&b)) {
                return Some(bits);
            }
            self.err(loc, "streaming slice size type must be a fixed-size bit-stream type");
            return None;
        }
        let e = self.bind_self(tree_idx, n)?;
        match self.arena.get(e).cval.as_ref().and_then(|c| cval_pos_u32(c, MAX_BIT_WIDTH)) {
            Some(b) => Some(b),
            None => {
                self.err(loc, "streaming block size must be a positive constant or fixed-size type");
                None
            }
        }
    }

    /// Parses comma-separated `stream_expression [with [range]]` entries inside `{<< [sz] { ... }}`.
    fn parse_stream_entries(t: &Tree, node: NodeId, kids: &[NodeId]) -> (Option<NodeId>, Vec<StreamEntry>) {
        let mut braces = 0u32;
        let mut size_node = None;
        let mut entries: Vec<StreamEntry> = Vec::new();
        let mut cur_expr: Option<NodeId> = None;
        let mut in_with = false;
        let mut with_op: &'static str = "";
        let mut with_nodes: Vec<NodeId> = Vec::new();
        let flush = |cur_expr: &mut Option<NodeId>,
                     in_with: &mut bool,
                     with_op: &mut &'static str,
                     with_nodes: &mut Vec<NodeId>,
                     entries: &mut Vec<StreamEntry>| {
            if let Some(en) = cur_expr.take() {
                let w = if *in_with { Some((*with_op, std::mem::take(with_nodes))) } else { None };
                entries.push((en, w));
            }
            *in_with = false;
            *with_op = "";
            with_nodes.clear();
        };
        for c in &t.node(node).children {
            match *c {
                sv_syntax::Child::Token(i) => match &*t.tokens[i as usize].text {
                    "{" => braces += 1,
                    "}" if braces == 2 => {
                        flush(&mut cur_expr, &mut in_with, &mut with_op, &mut with_nodes, &mut entries);
                        braces = braces.saturating_sub(1);
                    }
                    "," if braces >= 2 => {
                        flush(&mut cur_expr, &mut in_with, &mut with_op, &mut with_nodes, &mut entries);
                    }
                    "with" if braces >= 2 => {
                        in_with = true;
                    }
                    ":" if braces >= 2 && in_with => with_op = ":",
                    "+:" if braces >= 2 && in_with => with_op = "+:",
                    "-:" if braces >= 2 && in_with => with_op = "-:",
                    _ => {}
                },
                sv_syntax::Child::Node(n) => {
                    if braces < 2 {
                        if kids.contains(&n) {
                            size_node = Some(n);
                        }
                    } else if in_with {
                        with_nodes.push(n);
                    } else if cur_expr.is_none() {
                        // `arr with [0:1]` is parsed as `SelectExpr(CallExpr(arr, WithClause), 0, 1)`.
                        if t.kind(n) == SyntaxKind::SelectExpr {
                            if let Some(first_c) = t.children(n).find(|&c| t.kind(c) != SyntaxKind::Attribute) {
                                if t.kind(first_c) == SyntaxKind::CallExpr
                                    && t.child(first_c, SyntaxKind::WithClause).is_some()
                                    && t.child(first_c, SyntaxKind::ArgList).is_none()
                                {
                                    let wc = t.child(first_c, SyntaxKind::WithClause).unwrap();
                                    if let Some(base_n) =
                                        t.children(first_c).find(|&c| c != wc && t.kind(c) != SyntaxKind::Attribute)
                                    {
                                        cur_expr = Some(base_n);
                                        in_with = true;
                                        for sch in &t.node(n).children {
                                            match *sch {
                                                sv_syntax::Child::Token(si) => match &*t.tokens[si as usize].text {
                                                    ":" => with_op = ":",
                                                    "+:" => with_op = "+:",
                                                    "-:" => with_op = "-:",
                                                    _ => {}
                                                },
                                                sv_syntax::Child::Node(sn)
                                                    if sn != first_c && t.kind(sn) != SyntaxKind::Attribute =>
                                                {
                                                    with_nodes.push(sn);
                                                }
                                                _ => {}
                                            }
                                        }
                                        continue;
                                    }
                                }
                            }
                        }
                        if t.kind(n) == SyntaxKind::CallExpr
                            && t.child(n, SyntaxKind::WithClause).is_some()
                            && t.child(n, SyntaxKind::ArgList).is_none()
                        {
                            let wc = t.child(n, SyntaxKind::WithClause).unwrap();
                            if let Some(base_n) = t.children(n).find(|&c| c != wc && t.kind(c) != SyntaxKind::Attribute)
                            {
                                cur_expr = Some(base_n);
                                in_with = true;
                                for wch in &t.node(wc).children {
                                    match *wch {
                                        sv_syntax::Child::Token(wi) => match &*t.tokens[wi as usize].text {
                                            ":" => with_op = ":",
                                            "+:" => with_op = "+:",
                                            "-:" => with_op = "-:",
                                            _ => {}
                                        },
                                        sv_syntax::Child::Node(wn) if t.kind(wn) != SyntaxKind::Attribute => {
                                            with_nodes.push(wn);
                                        }
                                        _ => {}
                                    }
                                }
                            } else {
                                cur_expr = Some(n);
                            }
                        } else {
                            cur_expr = Some(n);
                        }
                    }
                }
            }
        }
        flush(&mut cur_expr, &mut in_with, &mut with_op, &mut with_nodes, &mut entries);
        (size_node, entries)
    }

    /// Flattens a packed or fixed-size unpacked (`UnpackedArray` / `UnpackedStruct`) expression into a packed bit-stream.
    fn pack_bitstream_expr(&mut self, eid: ExprId, loc: Loc) -> Option<ExprId> {
        let ty = self.arena.get(eid).ty.clone();
        if ty.integral_shape().is_some() {
            return Some(eid);
        }
        match ty {
            RtlType::UnpackedArray { elem, dims } if !dims.is_empty() => {
                let (left, right) = dims[0];
                let step: i128 = if left <= right { 1 } else { -1 };
                let count = left.abs_diff(right).checked_add(1).and_then(|n| u32::try_from(n).ok())?;
                if count == 0 || count > MAX_ARRAY_ELEMS {
                    self.err(loc, "streaming unpacked array dimension exceeds maximum element limit");
                    return None;
                }
                let sub_ty = if dims.len() == 1 {
                    (*elem).clone()
                } else {
                    RtlType::UnpackedArray { elem, dims: dims[1..].to_vec() }
                };
                let mut parts = Vec::with_capacity(count as usize);
                let mut total_w = 0u32;
                let mut four = false;
                let mut all_const = true;
                let mut idx = left;
                for _ in 0..count {
                    let idx_eid = self.arena.alloc_const(CVal::new(32, true, idx), false, loc);
                    let elem_eid = self.arena.alloc(
                        ExprKind::ArrayIndex { base: eid, index: idx_eid, dim: (left, right) },
                        sub_ty.clone(),
                        None,
                        loc,
                    );
                    let packed_elem = self.pack_bitstream_expr(elem_eid, loc)?;
                    let (ew, _, e4) = self.arena.get(packed_elem).ty.integral_shape()?;
                    total_w = total_w.checked_add(ew).filter(|&w| w <= MAX_BIT_WIDTH)?;
                    four |= e4;
                    all_const &= self.arena.get(packed_elem).cval.is_some();
                    parts.push(packed_elem);
                    idx += step;
                }
                let cval = if all_const {
                    let mut it = parts.iter().map(|&p| self.arena.get(p).cval.clone());
                    let first = it.next()??;
                    it.try_fold(first, |acc, v| Some(CVal::concat(&acc, &v?)))
                } else {
                    None
                };
                Some(self.arena.alloc(
                    ExprKind::Concat(parts),
                    RtlType::Integral { width: total_w, signed: false, four_state: four },
                    cval,
                    loc,
                ))
            }
            RtlType::UnpackedStruct { is_union: false, fields, .. } if !fields.is_empty() => {
                let mut parts = Vec::with_capacity(fields.len());
                let mut total_w = 0u32;
                let mut four = false;
                let mut all_const = true;
                for (fname, fty) in fields {
                    let f_eid = self.arena.alloc(
                        ExprKind::Member { base: eid, field: fname, packed_slice: None },
                        fty,
                        None,
                        loc,
                    );
                    let packed_f = self.pack_bitstream_expr(f_eid, loc)?;
                    let (fw, _, f4) = self.arena.get(packed_f).ty.integral_shape()?;
                    total_w = total_w.checked_add(fw).filter(|&w| w <= MAX_BIT_WIDTH)?;
                    four |= f4;
                    all_const &= self.arena.get(packed_f).cval.is_some();
                    parts.push(packed_f);
                }
                let cval = if all_const {
                    let mut it = parts.iter().map(|&p| self.arena.get(p).cval.clone());
                    let first = it.next()??;
                    it.try_fold(first, |acc, v| Some(CVal::concat(&acc, &v?)))
                } else {
                    None
                };
                Some(self.arena.alloc(
                    ExprKind::Concat(parts),
                    RtlType::Integral { width: total_w, signed: false, four_state: four },
                    cval,
                    loc,
                ))
            }
            _ => {
                self.unsup(loc, "streaming concatenation of dynamically-sized or union value is not supported in RTL netlist lowering");
                None
            }
        }
    }

    fn bind_stream_item_with_range(
        &mut self,
        tree_idx: usize,
        base_eid: ExprId,
        op: &str,
        wnodes: &[NodeId],
        loc: Loc,
    ) -> Option<ExprId> {
        let base_ty = self.arena.get(base_eid).ty.clone();
        let RtlType::UnpackedArray { elem, dims } = base_ty else {
            self.unsup(loc, "streaming 'with [...]' selection requires an unpacked array operand");
            return None;
        };
        if dims.is_empty() {
            return None;
        }
        let (left, right) = dims[0];
        let eval_const_i128 = |this: &mut Self, n: NodeId| -> Option<i128> {
            let e = this.bind_self(tree_idx, n)?;
            let cv = this.arena.get(e).cval.as_ref()?;
            cv.known().then(|| cv.i())
        };
        let (sel_l, sel_r) = match (op, wnodes) {
            ("", &[idx_n]) => {
                let Some(idx) = eval_const_i128(self, idx_n) else {
                    self.unsup(loc, "streaming 'with [...]' selection with non-constant bounds is not supported in RTL netlist lowering");
                    return None;
                };
                (idx, idx)
            }
            (":", &[a, b]) => {
                let (Some(av), Some(bv)) = (eval_const_i128(self, a), eval_const_i128(self, b)) else {
                    self.unsup(loc, "streaming 'with [...]' selection with non-constant bounds is not supported in RTL netlist lowering");
                    return None;
                };
                (av, bv)
            }
            ("+:" | "-:", &[a, b]) => {
                let (Some(av), Some(wv)) = (eval_const_i128(self, a), eval_const_i128(self, b)) else {
                    self.unsup(loc, "streaming 'with [...]' selection with non-constant bounds is not supported in RTL netlist lowering");
                    return None;
                };
                if wv <= 0 {
                    self.err(loc, "streaming 'with' slice width must be positive");
                    return None;
                }
                if op == "+:" {
                    (av, av + wv - 1)
                } else {
                    (av, av - wv + 1)
                }
            }
            _ => {
                self.err(loc, "malformed 'with [...]' range in streaming concatenation");
                return None;
            }
        };
        let lo_b = left.min(right);
        let hi_b = left.max(right);
        if sel_l < lo_b || sel_l > hi_b || sel_r < lo_b || sel_r > hi_b {
            self.err(loc, "streaming 'with [...]' range is out of bounds for unpacked array");
            return None;
        }
        let step: i128 = if sel_l <= sel_r { 1 } else { -1 };
        let count = sel_l.abs_diff(sel_r).checked_add(1).and_then(|n| u32::try_from(n).ok())?;
        let sub_ty =
            if dims.len() == 1 { (*elem).clone() } else { RtlType::UnpackedArray { elem, dims: dims[1..].to_vec() } };
        let mut parts = Vec::with_capacity(count as usize);
        let mut total_w = 0u32;
        let mut four = false;
        let mut idx = sel_l;
        for _ in 0..count {
            let idx_eid = self.arena.alloc_const(CVal::new(32, true, idx), false, loc);
            let elem_eid = self.arena.alloc(
                ExprKind::ArrayIndex { base: base_eid, index: idx_eid, dim: (left, right) },
                sub_ty.clone(),
                None,
                loc,
            );
            let packed_elem = self.pack_bitstream_expr(elem_eid, loc)?;
            let (ew, _, e4) = self.arena.get(packed_elem).ty.integral_shape()?;
            total_w = total_w.checked_add(ew).filter(|&w| w <= MAX_BIT_WIDTH)?;
            four |= e4;
            parts.push(packed_elem);
            idx += step;
        }
        Some(self.arena.alloc(
            ExprKind::Concat(parts),
            RtlType::Integral { width: total_w, signed: false, four_state: four },
            None,
            loc,
        ))
    }

    fn bind_streaming_raw(&mut self, tree_idx: usize, node: NodeId, kids: &[NodeId], loc: Loc) -> Option<ExprId> {
        let t = self.tree(tree_idx);
        let own: Vec<&str> = t.own_token_texts(node).collect();
        let reverse = own.contains(&"<<");
        let (size_node, entries) = Self::parse_stream_entries(t, node, kids);
        let block = self.resolve_streaming_block_size(tree_idx, size_node, loc)?;
        if entries.is_empty() {
            self.err(loc, "empty concatenation '{}' is illegal");
            return None;
        }
        let mut elems = Vec::with_capacity(entries.len());
        let (mut width, mut four) = (0u32, false);
        for (item_node, with_spec) in entries {
            let raw_e = self.bind_self(tree_idx, item_node)?;
            let e = match with_spec {
                Some((op, wnodes)) => self.bind_stream_item_with_range(tree_idx, raw_e, op, &wnodes, loc)?,
                None => self.pack_bitstream_expr(raw_e, loc)?,
            };
            let (ew, _, e4) = self.arena.get(e).ty.integral_shape()?;
            let Some(next) = width.checked_add(ew).filter(|&w| w <= MAX_BIT_WIDTH) else {
                self.err(loc, "concatenation bit width exceeds maximum limit");
                return None;
            };
            width = next;
            four |= e4;
            elems.push(e);
        }
        let fold = |this: &Self, parts: &[ExprId]| -> Option<CVal> {
            let mut vals = parts.iter().map(|&e| this.arena.get(e).cval.clone());
            let first = vals.next()??;
            vals.try_fold(first, |acc, v| Some(CVal::concat(&acc, &v?)))
        };
        let ty = RtlType::Integral { width, signed: false, four_state: four };
        let cval = fold(self, &elems);
        let stream = self.arena.alloc(ExprKind::Concat(elems), ty.clone(), cval, loc);
        if !reverse || block >= width {
            return Some(stream);
        }
        // Blocks from the right; the rightmost becomes the leftmost.
        let stream_cval = self.arena.get(stream).cval.clone();
        let mut blocks = Vec::new();
        let mut lo = 0u32;
        while lo < width {
            let w = block.min(width - lo);
            let cv = stream_cval.as_ref().map(|c| c.slice(lo, w, false));
            blocks.push(self.arena.alloc(
                ExprKind::PartSelect {
                    base: stream,
                    msb: i128::from(lo + w - 1),
                    lsb: i128::from(lo),
                    bounds: (i128::from(width - 1), 0),
                    elem_width: 1,
                },
                RtlType::Integral { width: w, signed: false, four_state: four },
                cv,
                loc,
            ));
            lo += w;
        }
        let cval = fold(self, &blocks);
        Some(self.arena.alloc(ExprKind::Concat(blocks), ty, cval, loc))
    }

    /// Unpacks a packed bit-stream expression `packed_eid` (`[total_bits-1:0]`) from `[hi_cursor-1 : hi_cursor-ty_bits]`
    /// into target `ty` (packed integral/struct/enum or fixed-size `UnpackedArray`/`UnpackedStruct`).
    fn unpack_bitstream_into_type(
        &mut self,
        packed_eid: ExprId,
        total_bits: u32,
        hi_cursor: &mut u32,
        ty: &RtlType,
        loc: Loc,
    ) -> Option<ExprId> {
        if let Some((w, s, f4)) = ty.integral_shape() {
            let lo = hi_cursor.checked_sub(w)?;
            let hi = *hi_cursor - 1;
            *hi_cursor = lo;
            let base_cval = self.arena.get(packed_eid).cval.clone();
            let src_f4 = self.arena.get(packed_eid).ty.is_four_state();
            let sliced = if lo == 0 && w == total_bits {
                packed_eid
            } else {
                let cv = base_cval.map(|c| c.slice(lo, w, false));
                self.arena.alloc(
                    ExprKind::PartSelect {
                        base: packed_eid,
                        msb: i128::from(hi),
                        lsb: i128::from(lo),
                        bounds: (i128::from(total_bits - 1), 0),
                        elem_width: 1,
                    },
                    RtlType::Integral { width: w, signed: false, four_state: src_f4 },
                    cv,
                    loc,
                )
            };
            let coerced = self.arena.coerce(sliced, w, s, f4, loc);
            self.arena.exprs[coerced.0 as usize].ty = ty.clone();
            return Some(coerced);
        }
        match ty {
            RtlType::UnpackedArray { elem, dims } if !dims.is_empty() => {
                let (left, right) = dims[0];
                let count = left.abs_diff(right).checked_add(1).and_then(|n| u32::try_from(n).ok())?;
                let sub_ty = if dims.len() == 1 {
                    (**elem).clone()
                } else {
                    RtlType::UnpackedArray { elem: elem.clone(), dims: dims[1..].to_vec() }
                };
                let mut items = Vec::with_capacity(count as usize);
                for _ in 0..count {
                    let sub = self.unpack_bitstream_into_type(packed_eid, total_bits, hi_cursor, &sub_ty, loc)?;
                    items.push((None, sub));
                }
                Some(self.arena.alloc(ExprKind::AssignPattern(items), ty.clone(), None, loc))
            }
            RtlType::UnpackedStruct { is_union: false, fields, .. } if !fields.is_empty() => {
                let mut items = Vec::with_capacity(fields.len());
                for (fname, fty) in fields {
                    let sub = self.unpack_bitstream_into_type(packed_eid, total_bits, hi_cursor, fty, loc)?;
                    items.push((Some(fname.clone()), sub));
                }
                Some(self.arena.alloc(ExprKind::AssignPattern(items), ty.clone(), None, loc))
            }
            _ => {
                self.err(loc, "streaming concatenation target must be a fixed-size bit-stream type");
                None
            }
        }
    }

    fn bind_streaming_assigned(
        &mut self,
        tree_idx: usize,
        mut node: NodeId,
        target_ty: &RtlType,
        exact_cast: bool,
        loc: Loc,
    ) -> Option<ExprId> {
        while self.tree(tree_idx).kind(node) == SyntaxKind::ParenExpr {
            let inner = Self::expr_kids(self.tree(tree_idx), node).into_iter().next()?;
            node = inner;
        }
        let kids = Self::expr_kids(self.tree(tree_idx), node);
        let stream_eid = self.bind_streaming_raw(tree_idx, node, &kids, loc)?;
        let (sw, _, s4) = self.arena.get(stream_eid).ty.integral_shape()?;
        let Some(target_bits) = target_ty.total_bits() else {
            self.err(loc, "streaming concatenation target must be a fixed-size bit-stream type");
            return None;
        };
        if exact_cast && sw != target_bits {
            self.err(
                loc,
                format!("bit-stream cast requires matching bit widths ({sw}-bit stream vs {target_bits}-bit target)"),
            );
            return None;
        }
        if sw > target_bits {
            self.err(loc, format!("stream of {sw} bits is wider than its {target_bits}-bit target"));
            return None;
        }
        let aligned = if sw < target_bits {
            // IEEE 1800-2023 §11.4.14.2: left-align stream and right-pad with zeros.
            let pad_w = target_bits - sw;
            let zero_cv = CVal::new(pad_w, false, 0);
            let zero_eid = self.arena.alloc_const(zero_cv.clone(), s4, loc);
            let cval = self.arena.get(stream_eid).cval.as_ref().map(|sc| CVal::concat(sc, &zero_cv));
            self.arena.alloc(
                ExprKind::Concat(vec![stream_eid, zero_eid]),
                RtlType::Integral { width: target_bits, signed: false, four_state: s4 },
                cval,
                loc,
            )
        } else {
            stream_eid
        };
        let mut hi_cursor = target_bits;
        self.unpack_bitstream_into_type(aligned, target_bits, &mut hi_cursor, target_ty, loc)
    }

    /// Binds an LHS streaming concatenation (`{>> {a, b}} = rhs` or `{<< slice_size {a, b}} = rhs`).
    pub fn bind_streaming_lhs(&mut self, tree_idx: usize, mut node: NodeId) -> Option<StreamingLhs> {
        while self.tree(tree_idx).kind(node) == SyntaxKind::ParenExpr {
            let inner = Self::expr_kids(self.tree(tree_idx), node).into_iter().next()?;
            node = inner;
        }
        let t = self.tree(tree_idx);
        let loc = self.loc_of(tree_idx, node);
        let own: Vec<&str> = t.own_token_texts(node).collect();
        let reverse = own.contains(&"<<");
        let kids = Self::expr_kids(t, node);
        let (size_node, entries) = Self::parse_stream_entries(t, node, &kids);
        let block = self.resolve_streaming_block_size(tree_idx, size_node, loc)?;
        if entries.is_empty() {
            self.err(loc, "empty concatenation '{}' is illegal");
            return None;
        }
        let mut parts = Vec::new();
        let mut total_width = 0u32;
        let mut four_state = false;
        for (item_node, with_spec) in entries {
            let raw_lhs = self.bind_self(tree_idx, item_node)?;
            let expanded = match with_spec {
                Some((op, wnodes)) => {
                    let sliced = self.bind_stream_item_with_range(tree_idx, raw_lhs, op, &wnodes, loc)?;
                    match &self.arena.get(sliced).kind {
                        ExprKind::Concat(sub) => sub.clone(),
                        _ => vec![sliced],
                    }
                }
                None => {
                    let packed = self.pack_bitstream_expr(raw_lhs, loc)?;
                    Self::collect_flattened_lhs_leaves(self.arena, packed)
                }
            };
            for p in expanded {
                let Some((pw, _, p4)) = self.arena.get(p).ty.integral_shape() else {
                    self.err(loc, "LHS streaming concatenation target must resolve to integral/packed elements");
                    return None;
                };
                let Some(next) = total_width.checked_add(pw).filter(|&w| w <= MAX_BIT_WIDTH) else {
                    self.err(loc, "LHS streaming concatenation bit width exceeds maximum limit");
                    return None;
                };
                total_width = next;
                four_state |= p4;
                parts.push(p);
            }
        }
        Some(StreamingLhs { parts, total_width, reverse_block: reverse.then_some(block), four_state, loc })
    }

    fn collect_flattened_lhs_leaves(arena: &ExprArena, eid: ExprId) -> Vec<ExprId> {
        match &arena.get(eid).kind {
            ExprKind::Concat(sub) => {
                let mut out = Vec::new();
                for &s in sub {
                    out.extend(Self::collect_flattened_lhs_leaves(arena, s));
                }
                out
            }
            _ => vec![eid],
        }
    }

    /// Checks whether `k` is a replication `{0{inner}}`. When `k` is a replication with count `0`,
    /// validates `inner` so inner errors still surface and returns `Some(true)`. Returns `Some(false)`
    /// when `k` is not a zero-count replication, or `None` when a replication error occurred.
    fn try_zero_replication(&mut self, tree_idx: usize, k: NodeId) -> Option<bool> {
        let t = self.tree(tree_idx);
        if t.kind(k) != SyntaxKind::ConcatExpr {
            return Some(false);
        }
        let own: Vec<&str> = t.own_token_texts(k).collect();
        let kids = Self::expr_kids(t, k);
        if own.contains(&",") || kids.len() != 2 || t.kind(kids[1]) != SyntaxKind::ConcatExpr {
            return Some(false);
        }
        let saved_len = self.arena.exprs.len();
        let count_expr = self.bind_self(tree_idx, kids[0])?;
        let Some(cnt_cval) = self.arena.get(count_expr).cval.clone() else {
            let kloc = self.loc_of(tree_idx, k);
            self.err(kloc, "replication count must be a constant expression");
            return None;
        };
        let Some(count) = cval_nonneg_u32(&cnt_cval, MAX_ARRAY_ELEMS) else {
            let kloc = self.loc_of(tree_idx, k);
            self.err(kloc, "replication count is negative, unknown, or exceeds maximum limit");
            return None;
        };
        if count != 0 {
            self.arena.exprs.truncate(saved_len);
            return Some(false);
        }
        self.validate_zero_rep_concat(tree_idx, kids[1])?;
        self.arena.exprs.truncate(saved_len);
        Some(true)
    }

    /// Validates the inner `ConcatExpr` of a `{0{...}}` replication so undeclared identifiers,
    /// unsized unbased literals, and non-integral operands inside `{0{...}}` emit diagnostics.
    fn validate_zero_rep_concat(&mut self, tree_idx: usize, concat_node: NodeId) -> Option<()> {
        let t = self.tree(tree_idx);
        let loc = self.loc_of(tree_idx, concat_node);
        let own: Vec<&str> = t.own_token_texts(concat_node).collect();
        let kids = Self::expr_kids(t, concat_node);
        if own.iter().any(|tok| matches!(*tok, "<<" | ">>")) {
            self.bind_self(tree_idx, concat_node)?;
            return Some(());
        }
        if kids.is_empty() {
            self.err(loc, "empty concatenation '{}' is illegal");
            return None;
        }
        if !own.contains(&",") && kids.len() == 2 && t.kind(kids[1]) == SyntaxKind::ConcatExpr {
            let is_zero = self.try_zero_replication(tree_idx, concat_node)?;
            if is_zero {
                return Some(());
            }
            let e = self.bind_self(tree_idx, concat_node)?;
            if self.arena.get(e).ty.integral_shape().is_none() {
                self.err(loc, "replicated operand must be integral/packed");
                return None;
            }
            return Some(());
        }
        for &k in &kids {
            if self.try_zero_replication(tree_idx, k)? {
                continue;
            }
            let e = self.bind_self(tree_idx, k)?;
            if self.arena.get(e).ty.integral_shape().is_none() {
                self.err(loc, "concatenation operand must be integral or packed");
                return None;
            }
        }
        Some(())
    }

    fn base_packed_bounds(&self, base_id: ExprId) -> (i128, i128) {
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

    fn bind_select(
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
                        match ic.v.to_i128().and_then(|idx| map_bit_offset(idx, bounds, elem_w, bw)) {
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
            let (Some(msb), Some(lsb)) = (mc.v.to_i128(), lc.v.to_i128()) else {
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
                if let Some(start) = ic.v.to_i128() {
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

    fn bind_member(
        &mut self,
        tree_idx: usize,
        node: NodeId,
        kids: &[NodeId],
        ctx: Option<(u32, bool, bool)>,
        loc: Loc,
    ) -> Option<ExprId> {
        let t = self.tree(tree_idx);
        let own: Vec<&str> = t.own_token_texts(node).collect();
        let raw_field = *own.last()?;
        let field = raw_field.strip_prefix('\\').unwrap_or(raw_field);
        let base_node = *kids.first()?;

        // Check whether `base_node` is a local/instance/port aggregate FIRST before trying hierarchical path resolution!
        let saved_len = self.arena.exprs.len();
        let saved_diags = self.diags.len();
        let base_try = self.bind_node(tree_idx, base_node, None);
        if let Some(base_id) = base_try {
            let base_ty = self.arena.get(base_id).ty.clone();
            match &base_ty {
                RtlType::PackedStruct { .. } | RtlType::PackedUnion { .. } => {
                    let Some(pf) = base_ty.packed_field(field).cloned() else {
                        self.err(loc, format!("packed struct/union has no member '{field}'"));
                        return None;
                    };
                    let cval =
                        self.arena.get(base_id).cval.as_ref().map(|bc| bc.slice(pf.lo, pf.width, pf.ty.is_signed()));
                    let id = self.arena.alloc(
                        ExprKind::Member {
                            base: base_id,
                            field: field.to_string(),
                            packed_slice: Some((pf.lo, pf.width)),
                        },
                        pf.ty,
                        cval,
                        loc,
                    );
                    return Some(self.apply_ctx(id, ctx, ctx.is_some(), loc));
                }
                RtlType::UnpackedStruct { fields, .. } | RtlType::TaggedUnion { fields, .. } => {
                    let Some((_, fty)) = fields.iter().find(|(n, _)| n == field).cloned() else {
                        self.err(loc, format!("unpacked struct/union has no member '{field}'"));
                        return None;
                    };
                    let id = self.arena.alloc(
                        ExprKind::Member { base: base_id, field: field.to_string(), packed_slice: None },
                        fty,
                        None,
                        loc,
                    );
                    return Some(self.apply_ctx(id, ctx, ctx.is_some(), loc));
                }
                RtlType::Interface { .. } => {
                    if let ExprKind::Symbol(port_sid) = self.arena.get(base_id).kind {
                        if let Some((iface_inst, _mp)) =
                            resolve_interface_port(self.trees, self.design, self.inst_id, port_sid)
                        {
                            if let Some(target_sid) = self.design.instance(iface_inst).symbol(field) {
                                return self.finish_symbol_ref(target_sid, ctx, loc);
                            }
                            self.err(
                                loc,
                                format!(
                                    "interface '{}' has no member '{field}'",
                                    self.design.instance(iface_inst).definition
                                ),
                            );
                            return None;
                        }
                    }
                }
                RtlType::Enum { variants, .. } => {
                    // Built-in enum methods like `.first` / `.last` without parens:
                    match field {
                        "first" => {
                            if let Some((_, cv)) = variants.first() {
                                let id = self.arena.alloc(
                                    ExprKind::Const(cv.clone()),
                                    base_ty.clone(),
                                    Some(cv.clone()),
                                    loc,
                                );
                                return Some(self.apply_ctx(id, ctx, ctx.is_some(), loc));
                            }
                        }
                        "last" => {
                            if let Some((_, cv)) = variants.last() {
                                let id = self.arena.alloc(
                                    ExprKind::Const(cv.clone()),
                                    base_ty.clone(),
                                    Some(cv.clone()),
                                    loc,
                                );
                                return Some(self.apply_ctx(id, ctx, ctx.is_some(), loc));
                            }
                        }
                        "num" => {
                            let cv = CVal::new(32, true, variants.len() as i128);
                            let id = self.arena.alloc_const(cv, false, loc);
                            return Some(self.apply_ctx(id, ctx, ctx.is_some(), loc));
                        }
                        // The member after or before this one, wrapping round. For a
                        // value that is no member the result is the type's default value
                        // (IEEE 1800 6.19.5.3): X for a four-state base, 0 otherwise.
                        "next" | "prev" if !variants.is_empty() => {
                            let n = variants.len();
                            let step = |i: usize| if field == "next" { (i + 1) % n } else { (i + n - 1) % n };
                            let (w, s, four) = base_ty.integral_shape()?;
                            let default = if four { CVal::all_x(w, s) } else { CVal::new(w, s, 0) };
                            let id = match self.arena.get(base_id).cval.clone() {
                                Some(cur) => {
                                    let cv = variants
                                        .iter()
                                        .position(|(_, v)| v.cast(w, s) == cur.cast(w, s))
                                        .map_or(default, |i| variants[step(i)].1.clone());
                                    self.arena.alloc(ExprKind::Const(cv.clone()), base_ty.clone(), Some(cv), loc)
                                }
                                None => {
                                    let mut acc = self.arena.alloc(
                                        ExprKind::Const(default.clone()),
                                        base_ty.clone(),
                                        Some(default),
                                        loc,
                                    );
                                    for i in (0..n).rev() {
                                        let here = variants[i].1.clone();
                                        let there = variants[step(i)].1.clone();
                                        let here = self.arena.alloc(
                                            ExprKind::Const(here.clone()),
                                            base_ty.clone(),
                                            Some(here),
                                            loc,
                                        );
                                        let there = self.arena.alloc(
                                            ExprKind::Const(there.clone()),
                                            base_ty.clone(),
                                            Some(there),
                                            loc,
                                        );
                                        let hit = self.arena.alloc(
                                            ExprKind::Binary { op: BinaryOp::Eq, lhs: base_id, rhs: here },
                                            RtlType::Integral { width: 1, signed: false, four_state: four },
                                            None,
                                            loc,
                                        );
                                        acc = self.arena.alloc(
                                            ExprKind::Cond { cond: hit, then_val: there, else_val: acc },
                                            base_ty.clone(),
                                            None,
                                            loc,
                                        );
                                    }
                                    acc
                                }
                            };
                            return Some(self.apply_ctx(id, ctx, ctx.is_some(), loc));
                        }
                        _ => {}
                    }
                }
                _ => {}
            }
        }
        // Roll back speculative `base_node` attempt and resolve as hierarchical / interface instance path (`u0.sig`, `g[0].x`, `bus_i.sig`).
        self.arena.exprs.truncate(saved_len);
        self.diags.truncate(saved_diags);

        if let Some(hier_path) = self.eval_hier_path(tree_idx, node) {
            if let Some(sid) = self.design.resolve_hierarchical(self.inst_id, self.scope_prefix, &hier_path) {
                return self.finish_symbol_ref(sid, ctx, loc);
            }
            // Also check enum constants in target child instance if `hier_path` is `<inst_path>.<enum_const>`.
            if let Some((inst_prefix, leaf)) = hier_path.rsplit_once('.') {
                if let Some(target_inst) = self.design.resolve_instance(self.inst_id, self.scope_prefix, inst_prefix) {
                    if let Some((cv, ty)) = self.design.instance(target_inst).resolve_enum("", leaf) {
                        let cv = cv.clone();
                        let ty = ty.clone();
                        let id = self.arena.alloc(ExprKind::Const(cv.clone()), ty, Some(cv), loc);
                        return Some(self.apply_ctx(id, ctx, ctx.is_some(), loc));
                    }
                }
            }
        }

        self.err(
            loc,
            format!("cannot resolve hierarchical or member reference '{}'", self.tree(tree_idx).bare_text(node)),
        );
        None
    }

    /// Formats a hierarchical `MemberExpr` (`u0.g[i].sig`) evaluating constant generate-array indices `[i]`.
    fn eval_hier_path(&mut self, tree_idx: usize, node: NodeId) -> Option<String> {
        let t = self.tree(tree_idx);
        match t.kind(node) {
            SyntaxKind::NameExpr => {
                let raw = t.bare_text(node);
                Some(raw.trim().strip_prefix('\\').unwrap_or(raw.trim()).to_string())
            }
            SyntaxKind::MemberExpr => {
                let kids = Self::expr_kids(t, node);
                let prefix = self.eval_hier_path(tree_idx, *kids.first()?)?;
                let own: Vec<&str> = t.own_token_texts(node).collect();
                let leaf = own.last()?.strip_prefix('\\').unwrap_or(own.last()?);
                Some(format!("{prefix}.{leaf}"))
            }
            SyntaxKind::SelectExpr => {
                let kids = Self::expr_kids(t, node);
                let prefix = self.eval_hier_path(tree_idx, *kids.first()?)?;
                let idx_expr = self.bind_self(tree_idx, *kids.get(1)?)?;
                let idx_val = self.arena.get(idx_expr).cval.as_ref()?.i();
                Some(format!("{prefix}[{idx_val}]"))
            }
            _ => None,
        }
    }

    fn bind_cast(
        &mut self,
        tree_idx: usize,
        _node: NodeId,
        kids: &[NodeId],
        ctx: Option<(u32, bool, bool)>,
        loc: Loc,
    ) -> Option<ExprId> {
        let (target_node, inner_node) = (*kids.first()?, *kids.get(1)?);
        let t = self.tree(tree_idx);
        let target_text = t.bare_text(target_node);
        let trimmed = target_text.trim();

        // `signed'(x)` / `unsigned'(x)` / `const'(x)`
        if matches!(trimmed, "signed" | "unsigned" | "const") {
            let inner = if Self::needs_target_type(self.tree(tree_idx), inner_node) {
                if let Some((cw, cs, c4)) = ctx {
                    let target_ty = RtlType::Integral { width: cw, signed: cs, four_state: c4 };
                    self.bind_assigned(tree_idx, inner_node, &target_ty)?
                } else {
                    self.bind_self(tree_idx, inner_node)?
                }
            } else {
                self.bind_self(tree_idx, inner_node)?
            };
            if trimmed == "const" {
                return Some(self.apply_ctx(inner, ctx, ctx.is_some(), loc));
            }
            let Some((w, _, four)) = self.arena.get(inner).ty.integral_shape() else {
                self.err(loc, format!("operand of {trimmed}'(...) must be integral"));
                return None;
            };
            let id = self.arena.coerce(inner, w, trimmed == "signed", four, loc);
            return Some(self.apply_ctx(id, ctx, ctx.is_some(), loc));
        }

        // Type cast `T'(x)` / `T'{...}` (including `TypeExpr`, `type(...)'()`, and parameterized class typedefs).
        let d0_ty = self.diags.len();
        if let Some(target_ty) = self.resolve_cast_data_type(tree_idx, target_node) {
            if let RtlType::NonSynthesizable(reason) = &target_ty {
                self.err(loc, format!("cast to non-synthesizable type '{reason}'"));
                return None;
            }
            let bound = if is_streaming_concat_node(self.tree(tree_idx), inner_node) {
                self.bind_streaming_assigned(tree_idx, inner_node, &target_ty, true, loc)?
            } else {
                self.bind_assigned(tree_idx, inner_node, &target_ty)?
            };
            // Preserve named `Enum` / `PackedStruct` type wrapper on the cast result!
            let cval = self.arena.get(bound).cval.clone();
            let out = if self.arena.get(bound).ty != target_ty && target_ty.is_packed() {
                let (tw, ts, t4) = target_ty.integral_shape().unwrap();
                let coerced = self.arena.coerce(bound, tw, ts, t4, loc);
                self.arena.exprs[coerced.0 as usize].ty = target_ty;
                coerced
            } else {
                let _ = cval;
                bound
            };
            return Some(self.apply_ctx(out, ctx, ctx.is_some(), loc));
        }
        if self.diags.len() > d0_ty {
            return None;
        }

        if is_streaming_concat_node(self.tree(tree_idx), inner_node) {
            self.err(loc, "streaming concatenation cast target must be a bit-stream type name");
            return None;
        }

        // Otherwise evaluate `target_node` as a constant width expression `N'(x)` or `N'{...}`.
        let w_expr = self.bind_self(tree_idx, target_node)?;
        let Some(wc) = self.arena.get(w_expr).cval.clone() else {
            self.err(loc, format!("cast width '{trimmed}' must be a constant expression or known type"));
            return None;
        };
        let Some(target_w) = cval_pos_u32(&wc, MAX_BIT_WIDTH) else {
            self.err(loc, "cast width must be a positive constant within maximum bit width");
            return None;
        };
        if Self::needs_target_type(self.tree(tree_idx), inner_node) {
            let target_ty = RtlType::Integral { width: target_w, signed: false, four_state: true };
            let bound = self.bind_assigned(tree_idx, inner_node, &target_ty)?;
            return Some(self.apply_ctx(bound, ctx, ctx.is_some(), loc));
        }
        let d0 = self.diags.len();
        let Some(inner_sh) = self.peek_self_shape(tree_idx, inner_node) else {
            if self.diags.len() == d0 {
                self.err(loc, "cast operand must be integral or packed");
            }
            return None;
        };
        let target_sh = (target_w, inner_sh.1, inner_sh.2);
        let bound = self.bind_assigned(
            tree_idx,
            inner_node,
            &RtlType::Integral { width: target_sh.0, signed: target_sh.1, four_state: target_sh.2 },
        )?;
        Some(self.apply_ctx(bound, ctx, ctx.is_some(), loc))
    }

    pub(super) fn resolve_cast_data_type(&mut self, tree_idx: usize, node: NodeId) -> Option<RtlType> {
        let t = self.tree(tree_idx);
        if t.kind(node) == SyntaxKind::TypeExpr {
            let dt = t.child(node, SyntaxKind::DataType)?;
            return self.resolve_subroutine_dtype(tree_idx, Some(dt), None, Some(self.inst_id), self.scope_prefix);
        }
        let toks: Vec<String> =
            t.token_range(node).into_iter().map(|ti| t.tokens[ti as usize].text.to_string()).collect();
        let tok_refs: Vec<&str> = toks.iter().map(|s| s.as_str()).collect();
        if tok_refs.first() == Some(&"type") && tok_refs.get(1) == Some(&"(") {
            let arg = self.tree(tree_idx).children(node).next()?;
            if self.tree(tree_idx).kind(arg) == SyntaxKind::DataType {
                return self.resolve_subroutine_dtype(tree_idx, Some(arg), None, Some(self.inst_id), self.scope_prefix);
            }
            let saved_diags = self.diags.len();
            if let Some(ty) = self.resolve_cast_data_type(tree_idx, arg) {
                return Some(ty);
            }
            self.diags.truncate(saved_diags);
            let eid = self.bind_self(tree_idx, arg)?;
            return Some(self.arena.get(eid).ty.clone());
        }
        match tok_refs.as_slice() {
            ["logic"] | ["reg"] | ["logic", "unsigned"] | ["reg", "unsigned"] => {
                Some(RtlType::Integral { width: 1, signed: false, four_state: true })
            }
            ["logic", "signed"] | ["reg", "signed"] => {
                Some(RtlType::Integral { width: 1, signed: true, four_state: true })
            }
            ["bit"] | ["bit", "unsigned"] => Some(RtlType::Integral { width: 1, signed: false, four_state: false }),
            ["bit", "signed"] => Some(RtlType::Integral { width: 1, signed: true, four_state: false }),
            ["byte"] | ["byte", "signed"] => Some(RtlType::Integral { width: 8, signed: true, four_state: false }),
            ["byte", "unsigned"] => Some(RtlType::Integral { width: 8, signed: false, four_state: false }),
            ["shortint"] | ["shortint", "signed"] => {
                Some(RtlType::Integral { width: 16, signed: true, four_state: false })
            }
            ["shortint", "unsigned"] => Some(RtlType::Integral { width: 16, signed: false, four_state: false }),
            ["int"] | ["int", "signed"] => Some(RtlType::Integral { width: 32, signed: true, four_state: false }),
            ["int", "unsigned"] => Some(RtlType::Integral { width: 32, signed: false, four_state: false }),
            ["integer"] | ["integer", "signed"] => {
                Some(RtlType::Integral { width: 32, signed: true, four_state: true })
            }
            ["integer", "unsigned"] => Some(RtlType::Integral { width: 32, signed: false, four_state: true }),
            ["longint"] | ["longint", "signed"] => {
                Some(RtlType::Integral { width: 64, signed: true, four_state: false })
            }
            ["longint", "unsigned"] => Some(RtlType::Integral { width: 64, signed: false, four_state: false }),
            ["time"] | ["time", "unsigned"] => Some(RtlType::Integral { width: 64, signed: false, four_state: true }),
            ["time", "signed"] => Some(RtlType::Integral { width: 64, signed: true, four_state: true }),
            ["real"] | ["shortreal"] | ["realtime"] | ["string"] => {
                Some(RtlType::NonSynthesizable(tok_refs[0].to_string()))
            }
            [pkg, "::", tname] => {
                self.design.resolve_named_type(self.inst_id, self.scope_prefix, Some(pkg), tname).cloned()
            }
            [tname] => {
                if let Some(ty) = self.local_typedefs.get(*tname) {
                    return Some(ty.clone());
                }
                if let Some(pkg) = enclosing_package(self.tree(tree_idx), node) {
                    return self.design.resolve_type_in_package(&pkg, tname).cloned();
                }
                self.design.resolve_named_type(self.inst_id, self.scope_prefix, None, tname).cloned()
            }
            _ if self.tree(tree_idx).kind(node) == SyntaxKind::ScopedExpr => {
                self.resolve_scoped_class_typedef(tree_idx, node)
            }
            _ => None,
        }
    }

    pub(super) fn collect_scoped_segments(t: &Tree, node: NodeId) -> Vec<(String, Option<NodeId>)> {
        match t.kind(node) {
            SyntaxKind::NameExpr => {
                let own: Vec<&str> = t.own_token_texts(node).collect();
                let Some(&name) = own.first() else { return Vec::new() };
                let clean = name.strip_prefix('\\').unwrap_or(name).to_string();
                vec![(clean, t.child(node, SyntaxKind::ParamList))]
            }
            SyntaxKind::ScopedExpr => {
                let Some(lhs) =
                    t.children(node).find(|&c| matches!(t.kind(c), SyntaxKind::NameExpr | SyntaxKind::ScopedExpr))
                else {
                    return Vec::new();
                };
                let mut segs = Self::collect_scoped_segments(t, lhs);
                if segs.is_empty() {
                    return Vec::new();
                }
                let own: Vec<&str> = t.own_token_texts(node).collect();
                let Some(&name) = own.iter().rev().find(|&&tok| tok != "::") else { return Vec::new() };
                let clean = name.strip_prefix('\\').unwrap_or(name).to_string();
                segs.push((clean, t.child(node, SyntaxKind::ParamList)));
                segs
            }
            _ => Vec::new(),
        }
    }

    pub(super) fn resolve_scoped_class_typedef(&mut self, tree_idx: usize, node: NodeId) -> Option<RtlType> {
        let segs = Self::collect_scoped_segments(self.tree(tree_idx), node);
        let (pkg_opt, cls_name, pl_opt, td_name) = match segs.as_slice() {
            [(pkg, None), (cls, pl), (td, None)] => (Some(pkg.as_str()), cls.as_str(), *pl, td.as_str()),
            [(cls, pl), (td, None)] => (None, cls.as_str(), *pl, td.as_str()),
            _ => return None,
        };
        let (cls_tree, cls_node) = self.find_class_decl(pkg_opt, cls_name)?;
        // Collect class parameter declarations from `Header` -> `ParamList`.
        let mut class_consts: Vec<(String, CVal)> = Vec::new();
        let mut class_typedefs: FxMap<String, RtlType> = FxMap::default();
        let mut param_names: Vec<(String, bool, Option<NodeId>)> = Vec::new();
        if let Some(h) = self.trees[cls_tree].child(cls_node, SyntaxKind::Header) {
            if let Some(pl) = self.trees[cls_tree].child(h, SyntaxKind::ParamList) {
                let mut sticky_type = false;
                for pd in
                    self.trees[cls_tree].children(pl).filter(|&c| self.trees[cls_tree].kind(c) == SyntaxKind::ParamDecl)
                {
                    let own_toks: Vec<&str> = self.trees[cls_tree].own_token_texts(pd).collect();
                    if own_toks.contains(&"type") {
                        sticky_type = true;
                    } else if own_toks.iter().any(|t| matches!(*t, "parameter" | "localparam"))
                        || self.trees[cls_tree].child(pd, SyntaxKind::DataType).is_some()
                    {
                        sticky_type = false;
                    }
                    if let Some(nm_n) = self.trees[cls_tree].child(pd, SyntaxKind::Name) {
                        let raw = self.trees[cls_tree].bare_text(nm_n);
                        let pname = raw.trim().strip_prefix('\\').unwrap_or(raw.trim()).to_string();
                        let def_node = self.trees[cls_tree].child(pd, SyntaxKind::DataType);
                        param_names.push((pname, sticky_type, def_node));
                    } else {
                        for d in self.trees[cls_tree]
                            .children(pd)
                            .filter(|&c| self.trees[cls_tree].kind(c) == SyntaxKind::Declarator)
                        {
                            let Some(nm_n) = self.trees[cls_tree].child(d, SyntaxKind::Name) else { continue };
                            let raw = self.trees[cls_tree].bare_text(nm_n);
                            let pname = raw.trim().strip_prefix('\\').unwrap_or(raw.trim()).to_string();
                            let def_node = self.trees[cls_tree]
                                .children(d)
                                .find(|&c| !matches!(self.trees[cls_tree].kind(c), SyntaxKind::Name | SyntaxKind::Dim));
                            param_names.push((pname, sticky_type, def_node));
                        }
                    }
                }
            }
        }
        // Match explicit `#(...)` actual arguments.
        let mut actual_map: FxMap<String, NodeId> = FxMap::default();
        if let Some(pl) = pl_opt {
            if let Some(al) = self.tree(tree_idx).child(pl, SyntaxKind::ArgList) {
                let slots = parse_arg_list_slots(self.tree(tree_idx), Some(al));
                for (pos, slot) in slots.into_iter().enumerate() {
                    match slot {
                        CallArgSlot::Positional(an) => {
                            if let Some((pname, _, _)) = param_names.get(pos) {
                                actual_map.insert(pname.clone(), an);
                            }
                        }
                        CallArgSlot::Named { name, expr: Some(an) } => {
                            actual_map.insert(name, an);
                        }
                        _ => {}
                    }
                }
            }
        }
        let loc = self.loc_of(tree_idx, node);
        for (pname, is_type, def_opt) in param_names {
            if is_type {
                if let Some(&an) = actual_map.get(&pname) {
                    let rty = if self.tree(tree_idx).kind(an) == SyntaxKind::DataType {
                        self.resolve_subroutine_dtype(tree_idx, Some(an), None, Some(self.inst_id), self.scope_prefix)
                    } else {
                        self.resolve_cast_data_type(tree_idx, an)
                    };
                    if let Some(ty) = rty {
                        class_typedefs.insert(pname, ty);
                    }
                } else if let Some(dn) = def_opt {
                    let rty = if self.trees[cls_tree].kind(dn) == SyntaxKind::DataType {
                        self.resolve_subroutine_dtype(cls_tree, Some(dn), None, Some(self.inst_id), self.scope_prefix)
                    } else {
                        self.resolve_cast_data_type(cls_tree, dn)
                    };
                    if let Some(ty) = rty {
                        class_typedefs.insert(pname, ty);
                    }
                }
            } else if let Some(&an) = actual_map.get(&pname) {
                if let Some(eid) = self.bind_self(tree_idx, an) {
                    if let Some(cv) = self.arena.get(eid).cval.clone() {
                        class_consts.push((pname, cv));
                    }
                }
            } else if let Some(dn) = def_opt {
                let mut sub_arena = ExprArena::new();
                let mut substs = FxMap::default();
                for (cn, cv) in &class_consts {
                    let ty = RtlType::Integral { width: cv.w.max(1), signed: cv.s, four_state: !cv.known() };
                    let cid = sub_arena.alloc(ExprKind::Const(cv.clone()), ty, Some(cv.clone()), loc);
                    substs.insert(cn.clone(), cid);
                }
                let mut sub = ExprBinder::new(
                    self.trees,
                    self.design,
                    self.inst_id,
                    self.scope_prefix,
                    &class_consts,
                    &mut sub_arena,
                );
                sub.expr_substs = substs;
                if let Some(eid) = sub.bind_self(cls_tree, dn) {
                    if let Some(cv) = sub_arena.get(eid).cval.clone() {
                        class_consts.push((pname, cv));
                    }
                }
            }
        }
        // Locate `TypedefDecl` matching `td_name` inside `cls_node`.
        let td_node = self.trees[cls_tree]
            .children(cls_node)
            .filter(|&c| self.trees[cls_tree].kind(c) == SyntaxKind::TypedefDecl)
            .find(|&td| {
                self.trees[cls_tree].child(td, SyntaxKind::Name).is_some_and(|nm| {
                    let raw = self.trees[cls_tree].bare_text(nm);
                    raw.trim().strip_prefix('\\').unwrap_or(raw.trim()) == td_name
                })
            })?;
        let td_dt = self.trees[cls_tree].child(td_node, SyntaxKind::DataType)?;
        let mut sub_arena = ExprArena::new();
        let mut substs = FxMap::default();
        for (cn, cv) in &class_consts {
            let ty = RtlType::Integral { width: cv.w.max(1), signed: cv.s, four_state: !cv.known() };
            let cid = sub_arena.alloc(ExprKind::Const(cv.clone()), ty, Some(cv.clone()), loc);
            substs.insert(cn.clone(), cid);
        }
        let mut sub =
            ExprBinder::new(self.trees, self.design, self.inst_id, self.scope_prefix, &class_consts, &mut sub_arena);
        sub.expr_substs = substs;
        sub.local_typedefs = class_typedefs;
        sub.resolve_subroutine_dtype(cls_tree, Some(td_dt), Some(td_node), Some(self.inst_id), self.scope_prefix)
    }

    pub(super) fn find_class_decl(&self, pkg_opt: Option<&str>, cls_name: &str) -> Option<(usize, NodeId)> {
        let matches_name = |t: &Tree, n: NodeId, want: &str| -> bool {
            let nm_node = t
                .child(n, SyntaxKind::Header)
                .and_then(|h| t.child(h, SyntaxKind::Name))
                .or_else(|| t.child(n, SyntaxKind::Name));
            nm_node.is_some_and(|nm| {
                let raw = t.bare_text(nm);
                raw.trim().strip_prefix('\\').unwrap_or(raw.trim()) == want
            })
        };
        if let Some(pkg) = pkg_opt {
            for (ti, t) in self.trees.iter().enumerate() {
                for n in t.preorder() {
                    if t.kind(n) == SyntaxKind::PackageDecl && matches_name(t, n, pkg) {
                        for ch in t.children(n) {
                            if t.kind(ch) == SyntaxKind::ClassDecl && matches_name(t, ch, cls_name) {
                                return Some((ti, ch));
                            }
                        }
                    }
                }
            }
            return None;
        }
        // Unqualified class: search compilation unit / imported packages / current design unit.
        for (ti, t) in self.trees.iter().enumerate() {
            for n in t.preorder() {
                if t.kind(n) == SyntaxKind::ClassDecl && matches_name(t, n, cls_name) {
                    return Some((ti, n));
                }
            }
        }
        None
    }
}
