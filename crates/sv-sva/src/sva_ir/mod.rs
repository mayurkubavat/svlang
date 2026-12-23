//! Bound SystemVerilog Assertion (SVA) IR and temporal property binder.
//!
//! # Architecture
//!
//! [`SvaBinder`] resolves concurrent assertions (`assert`/`assume`/`cover`/
//! `restrict property`), named `sequence`/`property` declarations, clocking
//! events, `disable iff` resets, and `default clocking` / `default disable iff`
//! declarations against an [`ElaboratedDesign`], storing all boolean leaf
//! expressions in a shared [`ExprArena`].
//!
//! # Submodules
//!
//! - `chain`: Flattening and Pratt precedence-climbing over SVA sequence and
//!   property operators (`##`, `[*...]`, `|->`, `|=>`, `and`, `or`, `until`,
//!   `if`/`case`, etc.).
//! - `expand`: Named `sequence`/`property`/`let` lookup and recursive
//!   formal-argument expansion, SVA local-variable flow checking, and
//!   multi-clock validation.

mod chain;
mod expand;

use sv_syntax::{NodeId, SyntaxKind, Tree};

use crate::elab_ir::{ElabItemKind, ElaboratedDesign, InstanceId};
use crate::expr::{ExprArena, ExprBinder, ExprDiag, ExprId, LocalId};
use crate::fx::FxMap;
use crate::{Locator, RtlType};
use sv_ir::cval::{CVal, MAX_SVA_CYCLES};
use sv_ir::Loc;

/// Borrowed scope and recursion context threaded through SVA binding passes.
#[derive(Clone, Copy)]
pub(super) struct SvaBindCtx<'b> {
    /// CST tree index containing the node currently being bound.
    pub tree_idx: usize,
    /// Active elaborated instance.
    pub inst_id: InstanceId,
    /// Active lexical generate scope prefix (`""` or `"g[0]"`).
    pub scope_prefix: &'b str,
    /// Active generate-loop / generate-block constants.
    pub gen_consts: &'b [(String, CVal)],
    /// Active formal-parameter substitutions for the current SVA expansion.
    pub substs: &'b FxMap<String, ActualSubst>,
    /// Current recursive sequence/property instantiation depth.
    pub depth: usize,
}

impl<'b> SvaBindCtx<'b> {
    /// Returns a copy of this context with its recursion depth incremented by 1.
    #[inline]
    pub(super) fn deeper(self) -> Self {
        Self { depth: self.depth + 1, ..self }
    }
}

/// Clocking edge sensitivity for an SVA clock event.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum SvaEdge {
    /// `posedge clk`
    Posedge,
    /// `negedge clk`
    Negedge,
    /// `edge clk` or bare `@(clk)`
    AnyEdge,
}

/// Bound SVA clock event (`@(posedge clk [iff guard])`).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SvaClock {
    /// Edge polarity.
    pub edge: SvaEdge,
    /// Bound clock signal expression in [`ExprArena`].
    pub signal: ExprId,
    /// Optional `iff` guard expression in [`ExprArena`].
    pub iff: Option<ExprId>,
}

/// Upper cycle bound on a delay or repetition range (`Const(n)` or `$` [`CycleBound::Unbounded`]).
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum CycleBound {
    /// Constant cycle count `n`.
    Const(u32),
    /// Unbounded `$`.
    Unbounded,
}

/// Closed cycle interval `[min : max]` (`##N`, `##[a:b]`, `##[a:$]`, `[*n:m]`).
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub struct CycleRange {
    /// Minimum cycle count.
    pub min: u32,
    /// Maximum cycle count or `$`.
    pub max: CycleBound,
}

impl CycleRange {
    /// Exact cycle count `[n : n]`.
    pub const fn exact(n: u32) -> Self {
        Self { min: n, max: CycleBound::Const(n) }
    }

    /// Unbounded interval `[min : $]`.
    pub const fn unbounded(min: u32) -> Self {
        Self { min, max: CycleBound::Unbounded }
    }
}

/// Sequence repetition flavor (`[*]`, `[->]`, `[=]`).
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum RepeatKind {
    /// Consecutive repetition `[*n]`, `[*n:m]`, `[*]`, `[+]`.
    Consecutive,
    /// Goto non-consecutive repetition `[->n]`, `[->n:m]`.
    Goto,
    /// Non-consecutive repetition `[=n]`, `[=n:m]`.
    NonConsecutive,
}

/// Bound SVA sequence match-item subroutine call (`(req, log_req(v))`, IEEE 1800-2023 §16.11).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SvaMatchCall {
    /// Subroutine or system task name (`"log_req"`, `"$display"`, ...).
    pub callee: String,
    /// Bound non-string expression arguments (referencing design signals or SVA local variables).
    pub args: Vec<ExprId>,
}

/// Bound sequence match items: `(local_assigns, subroutine_calls)`.
pub(super) type MatchItemBindings = (Vec<(LocalId, ExprId)>, Vec<SvaMatchCall>);

/// Bound SVA sequence expression (IEEE 1800-2023 §16.7 to §16.9).
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum SeqExpr {
    /// Single-cycle boolean condition (`ExprId` coerced to 1-bit in [`ExprArena`]).
    Bool(ExprId),
    /// Cycle delay `##range rhs` (`lhs == None`) or `lhs ##range rhs` (`range != 0..0`).
    Delay {
        /// Cycle delay range.
        range: CycleRange,
        /// Optional preceding sequence (`None` for leading `##N rhs`).
        lhs: Option<Box<SeqExpr>>,
        /// Delayed sequence.
        rhs: Box<SeqExpr>,
    },
    /// Zero-cycle sequence fusion `lhs ##0 rhs`.
    Fusion(Box<SeqExpr>, Box<SeqExpr>),
    /// Postfix sequence repetition `seq[*...]`, `seq[->...]`, `seq[=...]`.
    Repeat {
        /// Repetition operator kind.
        kind: RepeatKind,
        /// Cycle/match count range.
        range: CycleRange,
        /// Repeated sequence operand.
        seq: Box<SeqExpr>,
    },
    /// Non-length-matching sequence conjunction `s1 and s2`.
    And(Box<SeqExpr>, Box<SeqExpr>),
    /// Sequence disjunction `s1 or s2`.
    Or(Box<SeqExpr>, Box<SeqExpr>),
    /// Length-matching sequence conjunction `s1 intersect s2`.
    Intersect(Box<SeqExpr>, Box<SeqExpr>),
    /// Sequence containment `s1 within s2`.
    Within(Box<SeqExpr>, Box<SeqExpr>),
    /// Boolean invariant across sequence match `cond throughout seq`.
    Throughout {
        /// Boolean condition held on every tick of `seq`.
        cond: ExprId,
        /// Monitored sequence.
        seq: Box<SeqExpr>,
    },
    /// `first_match(seq)`.
    FirstMatch(Box<SeqExpr>),
    /// Sequence with IEEE 1800-2023 §16.10/§16.11 local-variable match-item assignments and
    /// subroutine calls `(seq, v = expr, log_fn(v), ...)`.
    MatchItems {
        /// Inner sequence; `assigns` and `calls` execute in order at each completion tick of `seq`.
        seq: Box<SeqExpr>,
        /// Ordered `(local_id, rhs_expr)` updates.
        assigns: Vec<(LocalId, ExprId)>,
        /// Ordered subroutine/system-task match-item calls.
        calls: Vec<SvaMatchCall>,
    },
    /// Explicitly clocked sub-sequence `@(posedge clk) seq`.
    Clocked {
        /// Clock event.
        clock: SvaClock,
        /// Inner sequence.
        seq: Box<SeqExpr>,
    },
}

/// Bound SVA property expression (IEEE 1800-2023 §16.12).
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum PropExpr {
    /// Sequence promoted to property (`weak(seq)` / plain sequence).
    Seq(SeqExpr),
    /// Property negation `not p`.
    Not(Box<PropExpr>),
    /// Explicit `strong(seq)`.
    Strong(SeqExpr),
    /// Explicit `weak(seq)`.
    Weak(SeqExpr),
    /// Property conjunction `p1 and p2`.
    And(Box<PropExpr>, Box<PropExpr>),
    /// Property disjunction `p1 or p2`.
    Or(Box<PropExpr>, Box<PropExpr>),
    /// Property `p1 implies p2`.
    Implies(Box<PropExpr>, Box<PropExpr>),
    /// Property equivalence `p1 iff p2`.
    Iff(Box<PropExpr>, Box<PropExpr>),
    /// Overlapped implication `lhs |-> rhs`.
    OverlappedImplication {
        /// Antecedent sequence.
        lhs: SeqExpr,
        /// Consequent property.
        rhs: Box<PropExpr>,
    },
    /// Non-overlapped implication `lhs |=> rhs`.
    NonOverlappedImplication {
        /// Antecedent sequence.
        lhs: SeqExpr,
        /// Consequent property.
        rhs: Box<PropExpr>,
    },
    /// Followed-by property `lhs #-# rhs` (`overlapped = true`) or `lhs #=# rhs` (`false`).
    FollowedBy {
        /// `true` for `#-#`, `false` for `#=#`.
        overlapped: bool,
        /// Prefix sequence.
        lhs: SeqExpr,
        /// Continuation property.
        rhs: Box<PropExpr>,
    },
    /// `nexttime [n] p` (`strong = false`) or `s_nexttime [n] p` (`strong = true`).
    Nexttime {
        /// Strong vs weak liveness flavor.
        strong: bool,
        /// Number of clock ticks (`1` by default).
        cycles: u32,
        /// Target property.
        prop: Box<PropExpr>,
    },
    /// `always [range] p` (`strong = false`) or `s_always [range] p` (`strong = true`).
    Always {
        /// Strong vs weak flavor.
        strong: bool,
        /// Active cycle window (`0..$` for unbounded `always`).
        range: CycleRange,
        /// Inner property.
        prop: Box<PropExpr>,
    },
    /// `eventually [range] p` (`strong = false`) or `s_eventually [range] p` (`strong = true`).
    Eventually {
        /// Strong vs weak flavor.
        strong: bool,
        /// Active cycle window (`0..$` for unbounded `s_eventually`).
        range: CycleRange,
        /// Inner property.
        prop: Box<PropExpr>,
    },
    /// `p1 until p2`, `p1 s_until p2`, `p1 until_with p2`, `p1 s_until_with p2`.
    Until {
        /// `true` for `s_until` / `s_until_with`.
        strong: bool,
        /// `true` for `until_with` / `s_until_with`.
        overlapping: bool,
        /// Left property held until `rhs`.
        lhs: Box<PropExpr>,
        /// Terminating property.
        rhs: Box<PropExpr>,
    },
    /// Conditional property `if (cond) then_prop [else else_prop]`.
    IfElse {
        /// 1-bit condition expression.
        cond: ExprId,
        /// Property when `cond` holds.
        then_prop: Box<PropExpr>,
        /// Optional property when `cond` is false.
        else_prop: Option<Box<PropExpr>>,
    },
    /// Abort property `accept_on (cond) p`, `reject_on (cond) p`, `sync_accept_on`, `sync_reject_on`.
    AcceptOn {
        /// `true` for `sync_accept_on` / `sync_reject_on`.
        sync: bool,
        /// `true` for `reject_on` / `sync_reject_on`.
        reject: bool,
        /// Abort condition expression.
        cond: ExprId,
        /// Guarded property.
        prop: Box<PropExpr>,
    },
    /// Explicitly clocked sub-property `@(posedge clk) prop`.
    Clocked {
        /// Clock event.
        clock: SvaClock,
        /// Inner property.
        prop: Box<PropExpr>,
    },
}

/// Verification directive kind on a [`BoundProperty`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum PropKind {
    /// `assert property`
    Assert,
    /// `assume property`
    Assume,
    /// `cover property` / `cover sequence`
    Cover,
    /// `restrict property`
    Restrict,
}

/// Complete bound concurrent SVA assertion, assumption, cover, or restriction.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct BoundProperty {
    /// Verification directive kind.
    pub kind: PropKind,
    /// Optional statement label (`lbl: assert property (...)`).
    pub label: Option<String>,
    /// Elaborated instance owning this property.
    pub instance: InstanceId,
    /// Lexical generate-block prefix inside `instance` (`""` at module root).
    pub scope_prefix: String,
    /// Effective top-level clock (explicit `@(...)`, procedural block clock, or `default clocking`).
    pub clock: Option<SvaClock>,
    /// Effective asynchronous reset / abort condition (explicit `disable iff` or `default disable iff`).
    pub disable_iff: Option<ExprId>,
    /// Bound property body.
    pub expr: PropExpr,
    /// SVA sequence/property local variables `(id, ty, optional_init_expr)` allocated during expansion.
    pub sva_locals: Vec<(LocalId, RtlType, Option<ExprId>)>,
    /// Source location (`1`-based line/column).
    pub loc: Loc,
}

pub(super) const MAX_SVA_EXPAND_DEPTH: usize = 32;

#[derive(Clone, Debug)]
pub(super) enum SvaValue {
    Seq(SeqExpr),
    Prop { prop: PropExpr, disable_iff: Option<ExprId> },
}

impl SvaValue {
    pub(super) fn into_seq(self) -> Result<SeqExpr, &'static str> {
        match self {
            SvaValue::Seq(s) => Ok(s),
            SvaValue::Prop { disable_iff: Some(_), .. } => {
                Err("`disable iff` is only legal at the top level of a property")
            }
            SvaValue::Prop { disable_iff: None, .. } => {
                Err("property operator cannot appear inside a sequence operand")
            }
        }
    }
}

#[derive(Clone, Debug)]
pub(super) struct ActualSubst {
    /// Pre-bound expression if the actual was a plain expression (usable inside boolean subexpressions).
    pub(super) expr_id: Option<ExprId>,
    /// Pre-bound SVA sequence/property value for direct sequence/property parameter references.
    pub(super) sva_val: SvaValue,
    /// `true` when the actual argument was the unbounded cycle-range token `$` (IEEE §16.8.1).
    unbounded_dollar: bool,
}

/// Binder turning concurrent SVA syntax nodes into [`BoundProperty`] trees backed by an [`ExprArena`].
pub struct SvaBinder<'a> {
    /// Parsed CST trees of the compilation.
    pub trees: &'a [Tree],
    /// Optional out-of-line CST tree at index `trees.len()` (used by `bind_property_in_scope`).
    pub extra_tree: Option<&'a Tree>,
    /// Elaborated design arena.
    pub design: &'a ElaboratedDesign,
    /// Shared expression arena for boolean leaves, clocks, and `disable iff` guards.
    pub arena: &'a mut ExprArena,
    /// Fail-closed diagnostics emitted while binding SVA properties.
    pub diags: Vec<ExprDiag>,
    /// Optional procedural local bindings in scope (for unrolled loops and inlined tasks).
    pub extra_local_decls: FxMap<String, crate::LocalBinding>,
    /// Optional procedural local typedefs in scope (for unrolled loops and inlined tasks).
    pub extra_local_typedefs: FxMap<String, crate::RtlType>,
    pub(super) cur_pkg: Option<String>,
    pub(super) next_sva_local_id: u32,
    pub(super) cur_sva_locals: Vec<(LocalId, RtlType, Option<ExprId>)>,
    pub(super) active_sva_local_ids: std::collections::HashSet<LocalId>,
    locator: Locator,
}

impl<'a> SvaBinder<'a> {
    /// Creates a new [`SvaBinder`] over `(trees, design, arena)`.
    pub fn new(trees: &'a [Tree], design: &'a ElaboratedDesign, arena: &'a mut ExprArena) -> Self {
        let locator = if design.files.is_empty() { Locator::default() } else { Locator::new(design.files.clone()) };
        Self {
            trees,
            extra_tree: None,
            design,
            arena,
            diags: Vec::new(),
            extra_local_decls: FxMap::default(),
            extra_local_typedefs: FxMap::default(),
            cur_pkg: None,
            next_sva_local_id: 0x4000_0000,
            cur_sva_locals: Vec::new(),
            active_sva_local_ids: std::collections::HashSet::new(),
            locator,
        }
    }

    /// Attaches an out-of-line [`Tree`] addressable at index `self.trees.len()`.
    pub fn with_extra_tree(mut self, extra: &'a Tree) -> Self {
        self.extra_tree = Some(extra);
        self
    }

    /// Borrows CST tree `idx` (falling back to `extra_tree` when `idx == trees.len()`).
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

    /// Binds every concurrent assertion inside `inst_id` (both module/generate-level and procedural).
    ///
    /// Assertions that fail binding are omitted from the returned vector after recording one or
    /// more [`ExprDiag`] entries in `self.diags`. Callers must inspect `self.diags` after calling
    /// this method rather than treating a shorter returned vector as clean completion.
    pub fn bind_instance_properties(&mut self, inst_id: InstanceId) -> Vec<BoundProperty> {
        let items = self.design.instance(inst_id).items.clone();
        let mut out = Vec::new();
        for item in &items {
            match item.kind {
                ElabItemKind::ConcurrentAssert => {
                    if let Some(bp) = self.bind_concurrent_assert(
                        item.tree,
                        item.node,
                        inst_id,
                        &item.scope_prefix,
                        &item.gen_consts,
                        None,
                    ) {
                        out.push(bp);
                    }
                }
                ElabItemKind::ProceduralBlock => {
                    let inherited_clk = self.extract_procedural_clock(
                        item.tree,
                        item.node,
                        inst_id,
                        &item.scope_prefix,
                        &item.gen_consts,
                    );
                    let mut ca_nodes = Vec::new();
                    Self::collect_procedural_concurrent_asserts(self.tree(item.tree), item.node, &mut ca_nodes);
                    for ca in ca_nodes {
                        if let Some(bp) = self.bind_concurrent_assert(
                            item.tree,
                            ca,
                            inst_id,
                            &item.scope_prefix,
                            &item.gen_consts,
                            inherited_clk.clone(),
                        ) {
                            out.push(bp);
                        }
                    }
                }
                _ => {}
            }
        }
        out
    }

    /// Binds one `ConcurrentAssert` CST node (`assert property (...)`, `assume property (...)`, etc.).
    ///
    /// Returns `None` and appends one or more [`ExprDiag`] entries to `self.diags` on any syntax,
    /// elaboration, or typing failure. Callers must inspect `self.diags` whenever `None` is returned.
    pub fn bind_concurrent_assert(
        &mut self,
        tree_idx: usize,
        node: NodeId,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        inherited_clock: Option<SvaClock>,
    ) -> Option<BoundProperty> {
        let loc = self.loc_of(tree_idx, node);
        let t = self.tree(tree_idx);
        let mut label =
            t.child(node, SyntaxKind::StmtLabel).map(|l| t.bare_text(l).trim_end_matches(':').trim().to_string());
        // If enclosed in a labeled parent statement (`lbl: assert property ...`), check own StmtLabel tokens too.
        if label.as_deref() == Some("") {
            label = None;
        }
        let own: Vec<&str> = t.own_token_texts(node).collect();
        let kw = own
            .iter()
            .copied()
            .find(|k| matches!(*k, "assert" | "assume" | "cover" | "restrict" | "expect"))
            .unwrap_or("assert");
        let kind = match kw {
            "assert" => PropKind::Assert,
            "assume" => PropKind::Assume,
            "cover" => PropKind::Cover,
            "restrict" => PropKind::Restrict,
            "expect" => {
                self.unsup(loc, "'expect' procedural blocking property statement is not synthesizable/formal");
                return None;
            }
            _ => PropKind::Assert,
        };
        let Some(prop_spec) = t.child(node, SyntaxKind::PropertyExpr) else {
            self.err(loc, "missing property specification in concurrent assertion");
            return None;
        };
        let mut substs = FxMap::default();
        if self.design.instance(inst_id).is_checker {
            let untyped = self.design.instance(inst_id).checker_untyped.clone();
            for (pname, ub) in untyped {
                let empty_sub = FxMap::default();
                let ub_ctx = SvaBindCtx {
                    tree_idx: ub.tree,
                    inst_id: ub.parent_inst,
                    scope_prefix: &ub.scope_prefix,
                    gen_consts: &ub.gen_consts,
                    substs: &empty_sub,
                    depth: 0,
                };
                let act = self.bind_actual_arg(ub.node, ub_ctx)?;
                substs.insert(pname, act);
            }
        }
        self.cur_sva_locals.clear();
        self.active_sva_local_ids.clear();
        let ctx = SvaBindCtx { tree_idx, inst_id, scope_prefix, gen_consts, substs: &substs, depth: 0 };
        let (explicit_clk, explicit_dis, mut expr) = self.bind_property_spec(prop_spec, ctx)?;
        let sva_locals = std::mem::take(&mut self.cur_sva_locals);
        self.active_sva_local_ids.clear();

        // Lift leading `PropExpr::Clocked` (or clocked antecedent sequence on
        // implication / followed-by) if written inside parentheses `@(posedge clk) ...`.
        let inner_clk = if explicit_clk.is_none() {
            match expr {
                PropExpr::Clocked { clock, prop } => {
                    expr = *prop;
                    Some(clock)
                }
                PropExpr::OverlappedImplication { lhs: SeqExpr::Clocked { clock, seq }, rhs } => {
                    expr = PropExpr::OverlappedImplication { lhs: *seq, rhs };
                    Some(clock)
                }
                PropExpr::NonOverlappedImplication { lhs: SeqExpr::Clocked { clock, seq }, rhs } => {
                    expr = PropExpr::NonOverlappedImplication { lhs: *seq, rhs };
                    Some(clock)
                }
                PropExpr::FollowedBy { overlapped, lhs: SeqExpr::Clocked { clock, seq }, rhs } => {
                    expr = PropExpr::FollowedBy { overlapped, lhs: *seq, rhs };
                    Some(clock)
                }
                PropExpr::OverlappedImplication { ref lhs, .. }
                | PropExpr::NonOverlappedImplication { ref lhs, .. }
                | PropExpr::FollowedBy { ref lhs, .. } => self.seq_leading_clock(lhs).cloned(),
                PropExpr::Seq(ref s) | PropExpr::Weak(ref s) | PropExpr::Strong(ref s) => {
                    self.seq_leading_clock(s).cloned()
                }
                _ => None,
            }
        } else {
            None
        };

        let clock = explicit_clk
            .or(inner_clk)
            .or(inherited_clock)
            .or_else(|| self.resolve_default_clocking(inst_id, scope_prefix, gen_consts, 0));
        let disable_iff = explicit_dis.or_else(|| self.resolve_default_disable(inst_id, scope_prefix, gen_consts));

        if !self.validate_multiclock_prop(&expr, clock.as_ref(), loc) {
            return None;
        }
        if !sva_locals.is_empty() && !self.validate_sva_local_flow(&expr, &sva_locals, loc) {
            return None;
        }

        Some(BoundProperty {
            kind,
            label,
            instance: inst_id,
            scope_prefix: scope_prefix.to_string(),
            clock,
            disable_iff,
            expr,
            sva_locals,
            loc,
        })
    }

    pub(super) fn unwrap_sub_prop(&mut self, val: SvaValue, loc: Loc) -> Option<PropExpr> {
        match val {
            SvaValue::Seq(s) => Some(PropExpr::Seq(s)),
            SvaValue::Prop { prop, disable_iff: None } => Some(prop),
            SvaValue::Prop { disable_iff: Some(_), .. } => {
                self.err(loc, "`disable iff` is only legal at the top level of a property");
                None
            }
        }
    }

    /// Resolves a `TimingControl` (`@(posedge clk)`, `@cb`, or checker `@clk` event port) into an [`SvaClock`].
    pub fn resolve_timing_control_clock(
        &mut self,
        tree_idx: usize,
        tc: NodeId,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
    ) -> Option<SvaClock> {
        let substs = FxMap::default();
        let ctx = SvaBindCtx { tree_idx, inst_id, scope_prefix, gen_consts, substs: &substs, depth: 0 };
        self.bind_clock_timing(tc, ctx, 0)
    }

    /// Binds an SVA `@(...)` clocking timing control into a [`SvaClock`].
    pub(super) fn bind_clock_timing(&mut self, tc: NodeId, ctx: SvaBindCtx<'_>, clk_depth: usize) -> Option<SvaClock> {
        let SvaBindCtx { tree_idx, inst_id, scope_prefix, gen_consts, substs, .. } = ctx;
        let loc = self.loc_of(tree_idx, tc);
        if clk_depth >= MAX_SVA_EXPAND_DEPTH {
            self.err(loc, "cyclic or overly deep clocking block reference exceeds maximum depth (32)");
            return None;
        }
        let t = self.tree(tree_idx);
        let events: Vec<NodeId> = t.children(tc).filter(|&c| t.kind(c) == SyntaxKind::EventExpr).collect();
        if events.len() > 1 {
            self.unsup(loc, "multi-event clocking `@(e1 or e2)` inside SVA property is not supported");
            return None;
        }
        if let Some(&ev) = events.first() {
            // Unwrap nested parenthesized `EventExpr` if present.
            let inner_ev = t.child(ev, SyntaxKind::EventExpr).unwrap_or(ev);
            let own: Vec<&str> = t.own_token_texts(inner_ev).collect();
            let edge = if own.contains(&"posedge") {
                SvaEdge::Posedge
            } else if own.contains(&"negedge") {
                SvaEdge::Negedge
            } else {
                SvaEdge::AnyEdge
            };
            let kids = Self::expr_kids(t, inner_ev);
            let sig_node = *kids.first()?;
            if edge == SvaEdge::AnyEdge && t.kind(sig_node) == SyntaxKind::NameExpr {
                let cb_name = t.bare_text(sig_node).trim().to_string();
                let saved_diags = self.diags.len();
                if let Some(ev_clk) = self.resolve_checker_event(inst_id, &cb_name, clk_depth + 1) {
                    return Some(ev_clk);
                }
                if self.diags.len() > saved_diags {
                    return None;
                }
                if let Some(cb_clk) =
                    self.resolve_named_clocking(inst_id, scope_prefix, gen_consts, &cb_name, clk_depth + 1)
                {
                    return Some(cb_clk);
                }
                if self.diags.len() > saved_diags {
                    return None;
                }
            }
            let signal = self.bind_self_expr(tree_idx, sig_node, inst_id, scope_prefix, gen_consts, substs)?;
            let iff = if let Some(&iff_node) = kids.get(1) {
                Some(self.bind_bool_expr(tree_idx, iff_node, inst_id, scope_prefix, gen_consts, substs)?)
            } else {
                None
            };
            return Some(SvaClock { edge, signal, iff });
        }
        // Bare `@cb`, `@clk`, or `@u.clk`: `TimingControl` has a name/member/scoped/select child.
        if let Some(ne) = t.children(tc).find(|&c| {
            matches!(
                t.kind(c),
                SyntaxKind::NameExpr | SyntaxKind::MemberExpr | SyntaxKind::ScopedExpr | SyntaxKind::SelectExpr
            )
        }) {
            if t.kind(ne) == SyntaxKind::NameExpr {
                let name = t.bare_text(ne).trim().to_string();
                let saved_diags = self.diags.len();
                if let Some(ev_clk) = self.resolve_checker_event(inst_id, &name, clk_depth + 1) {
                    return Some(ev_clk);
                }
                if self.diags.len() > saved_diags {
                    return None;
                }
                if let Some(cb_clk) =
                    self.resolve_named_clocking(inst_id, scope_prefix, gen_consts, &name, clk_depth + 1)
                {
                    return Some(cb_clk);
                }
                if self.diags.len() > saved_diags {
                    return None;
                }
            }
            let signal = self.bind_self_expr(tree_idx, ne, inst_id, scope_prefix, gen_consts, substs)?;
            return Some(SvaClock { edge: SvaEdge::AnyEdge, signal, iff: None });
        }
        self.err(loc, "invalid SVA clocking event");
        None
    }

    fn resolve_checker_event(&mut self, inst_id: InstanceId, name: &str, clk_depth: usize) -> Option<SvaClock> {
        let inst = self.design.instance(inst_id);
        if !inst.is_checker {
            return None;
        }
        let (_, eb) = inst.checker_events.iter().find(|(n, _)| n == name)?.clone();
        let empty_sub = FxMap::default();
        if eb.is_timing_control {
            let eb_ctx = SvaBindCtx {
                tree_idx: eb.tree,
                inst_id: eb.parent_inst,
                scope_prefix: &eb.scope_prefix,
                gen_consts: &eb.gen_consts,
                substs: &empty_sub,
                depth: 0,
            };
            return self.bind_clock_timing(eb.node, eb_ctx, clk_depth);
        }
        let t = self.tree(eb.tree);
        if t.kind(eb.node) == SyntaxKind::EventExpr {
            let inner_ev = t.child(eb.node, SyntaxKind::EventExpr).unwrap_or(eb.node);
            let own: Vec<&str> = t.own_token_texts(inner_ev).collect();
            let edge = if own.contains(&"posedge") {
                SvaEdge::Posedge
            } else if own.contains(&"negedge") {
                SvaEdge::Negedge
            } else {
                SvaEdge::AnyEdge
            };
            let kids = Self::expr_kids(t, inner_ev);
            let sig_node = *kids.first()?;
            if edge == SvaEdge::AnyEdge && t.kind(sig_node) == SyntaxKind::NameExpr {
                let sub_name = t.bare_text(sig_node).trim().to_string();
                if let Some(sub_clk) = self.resolve_checker_event(eb.parent_inst, &sub_name, clk_depth + 1) {
                    return Some(sub_clk);
                }
                if let Some(cb_clk) = self.resolve_named_clocking(
                    eb.parent_inst,
                    &eb.scope_prefix,
                    &eb.gen_consts,
                    &sub_name,
                    clk_depth + 1,
                ) {
                    return Some(cb_clk);
                }
            }
            let signal =
                self.bind_self_expr(eb.tree, sig_node, eb.parent_inst, &eb.scope_prefix, &eb.gen_consts, &empty_sub)?;
            let iff = if let Some(&iff_node) = kids.get(1) {
                Some(self.bind_bool_expr(
                    eb.tree,
                    iff_node,
                    eb.parent_inst,
                    &eb.scope_prefix,
                    &eb.gen_consts,
                    &empty_sub,
                )?)
            } else {
                None
            };
            return Some(SvaClock { edge, signal, iff });
        }
        if t.kind(eb.node) == SyntaxKind::NameExpr {
            let sub_name = t.bare_text(eb.node).trim().to_string();
            if let Some(sub_clk) = self.resolve_checker_event(eb.parent_inst, &sub_name, clk_depth + 1) {
                return Some(sub_clk);
            }
            if let Some(cb_clk) =
                self.resolve_named_clocking(eb.parent_inst, &eb.scope_prefix, &eb.gen_consts, &sub_name, clk_depth + 1)
            {
                return Some(cb_clk);
            }
        }
        let signal =
            self.bind_self_expr(eb.tree, eb.node, eb.parent_inst, &eb.scope_prefix, &eb.gen_consts, &empty_sub)?;
        Some(SvaClock { edge: SvaEdge::AnyEdge, signal, iff: None })
    }

    pub(super) fn eval_delay_timing(
        &mut self,
        tree_idx: usize,
        tc: NodeId,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        substs: &FxMap<String, ActualSubst>,
    ) -> Option<CycleRange> {
        let loc = self.loc_of(tree_idx, tc);
        let t = self.tree(tree_idx);
        let own: Vec<&str> = t.own_token_texts(tc).collect();
        if own.contains(&"*") {
            return Some(CycleRange::unbounded(0));
        }
        if own.contains(&"+") {
            return Some(CycleRange::unbounded(1));
        }
        let has_colon = own.contains(&":");
        let has_dollar = own.contains(&"$");
        let kids = Self::expr_kids(t, tc);
        let Some(&k0) = kids.first() else {
            self.err(loc, "missing cycle delay value after '##'");
            return None;
        };
        let min = self.eval_delay_bound_node(tree_idx, k0, inst_id, scope_prefix, gen_consts, substs)?;
        if has_dollar {
            return Some(CycleRange::unbounded(min));
        }
        if has_colon {
            let Some(&k1) = kids.get(1) else {
                self.err(loc, "missing upper cycle bound in '##[min:max]'");
                return None;
            };
            if self.is_unbounded_bound_node(tree_idx, k1, substs) {
                return Some(CycleRange::unbounded(min));
            }
            let max = self.eval_delay_bound_node(tree_idx, k1, inst_id, scope_prefix, gen_consts, substs)?;
            if max < min {
                self.err(loc, format!("SVA cycle delay range [{min}:{max}] has max < min"));
                return None;
            }
            return Some(CycleRange { min, max: CycleBound::Const(max) });
        }
        Some(CycleRange::exact(min))
    }

    pub(super) fn is_unbounded_bound_node(
        &self,
        tree_idx: usize,
        mut node: NodeId,
        substs: &FxMap<String, ActualSubst>,
    ) -> bool {
        let t = self.tree(tree_idx);
        while t.kind(node) == SyntaxKind::ParenExpr {
            let Some(inner) = Self::expr_kids(t, node).into_iter().next() else {
                return false;
            };
            node = inner;
        }
        if t.kind(node) == SyntaxKind::NameExpr {
            let raw = t.bare_text(node);
            let ident = raw.trim().strip_prefix('\\').unwrap_or(raw.trim());
            return ident == "$" || substs.get(ident).is_some_and(|s| s.unbounded_dollar);
        }
        false
    }

    pub(super) fn eval_delay_bound_node(
        &mut self,
        tree_idx: usize,
        node: NodeId,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        substs: &FxMap<String, ActualSubst>,
    ) -> Option<u32> {
        let t = self.tree(tree_idx);
        // `delay_value` in `sv-syntax` wraps `##PARAM` / `##pkg::D` / `##u.D` as `Literal`
        // containing a `NameExpr`, `ScopedExpr`, `MemberExpr`, or `SelectExpr` child.
        let target = if t.kind(node) == SyntaxKind::Literal {
            t.children(node)
                .find(|&c| {
                    matches!(
                        t.kind(c),
                        SyntaxKind::NameExpr | SyntaxKind::ScopedExpr | SyntaxKind::MemberExpr | SyntaxKind::SelectExpr
                    )
                })
                .unwrap_or(node)
        } else {
            node
        };
        let loc = self.loc_of(tree_idx, target);
        if self.is_unbounded_bound_node(tree_idx, target, substs) {
            self.err(loc, "'$' (unbounded) is only legal as the upper bound of a cycle range");
            return None;
        }
        let e = self.bind_self_expr(tree_idx, target, inst_id, scope_prefix, gen_consts, substs)?;
        let Some(cv) = self.arena.get(e).cval.clone() else {
            self.err(loc, "SVA cycle count must be an elaboration-time constant");
            return None;
        };
        let Some(count) = crate::expr::cval_nonneg_u32(&cv, MAX_SVA_CYCLES) else {
            self.err(loc, format!("SVA cycle count must be a non-negative integer within 0..={}", MAX_SVA_CYCLES));
            return None;
        };
        Some(count)
    }

    pub(super) fn eval_repetition(
        &mut self,
        tree_idx: usize,
        rep: NodeId,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        substs: &FxMap<String, ActualSubst>,
    ) -> Option<(RepeatKind, CycleRange)> {
        let t = self.tree(tree_idx);
        let own: Vec<&str> = t.own_token_texts(rep).collect();
        if own.contains(&"+") {
            return Some((RepeatKind::Consecutive, CycleRange::unbounded(1)));
        }
        let kind = if own.contains(&"->") {
            RepeatKind::Goto
        } else if own.contains(&"=") {
            RepeatKind::NonConsecutive
        } else {
            RepeatKind::Consecutive
        };
        let kids = Self::expr_kids(t, rep);
        if kids.is_empty() {
            return Some((kind, CycleRange::unbounded(0)));
        }
        let range = self.eval_cycle_range(tree_idx, rep, inst_id, scope_prefix, gen_consts, substs)?;
        Some((kind, range))
    }

    pub(super) fn eval_cycle_range(
        &mut self,
        tree_idx: usize,
        rep: NodeId,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        substs: &FxMap<String, ActualSubst>,
    ) -> Option<CycleRange> {
        let loc = self.loc_of(tree_idx, rep);
        let t = self.tree(tree_idx);
        let own: Vec<&str> = t.own_token_texts(rep).collect();
        let kids = Self::expr_kids(t, rep);
        let min = self.eval_delay_bound_node(tree_idx, *kids.first()?, inst_id, scope_prefix, gen_consts, substs)?;
        if own.contains(&"$") {
            return Some(CycleRange::unbounded(min));
        }
        if own.contains(&":") {
            let k1 = *kids.get(1)?;
            if self.is_unbounded_bound_node(tree_idx, k1, substs) {
                return Some(CycleRange::unbounded(min));
            }
            let max = self.eval_delay_bound_node(tree_idx, k1, inst_id, scope_prefix, gen_consts, substs)?;
            if max < min {
                self.err(loc, format!("SVA repetition range [{min}:{max}] has max < min"));
                return None;
            }
            return Some(CycleRange { min, max: CycleBound::Const(max) });
        }
        Some(CycleRange::exact(min))
    }

    fn resolve_default_clocking(
        &mut self,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        clk_depth: usize,
    ) -> Option<SvaClock> {
        if clk_depth >= MAX_SVA_EXPAND_DEPTH {
            let loc = self.design.instance(inst_id).loc;
            self.err(loc, "cyclic or overly deep clocking block reference exceeds maximum depth (32)");
            return None;
        }
        let items = self.design.instance(inst_id).items.clone();
        let mut prefix = scope_prefix;
        loop {
            for item in &items {
                if item.kind == ElabItemKind::ClockingDecl && item.scope_prefix == prefix {
                    let t = self.tree(item.tree);
                    let own: Vec<&str> = t.own_token_texts(item.node).collect();
                    if own.contains(&"default") {
                        if let Some(tc) = t.child(item.node, SyntaxKind::TimingControl) {
                            let empty = FxMap::default();
                            let cb_ctx = SvaBindCtx {
                                tree_idx: item.tree,
                                inst_id,
                                scope_prefix: &item.scope_prefix,
                                gen_consts: &item.gen_consts,
                                substs: &empty,
                                depth: 0,
                            };
                            return self.bind_clock_timing(tc, cb_ctx, clk_depth + 1);
                        }
                        if let Some(nm) = Self::decl_name(t, item.node) {
                            return self.resolve_named_clocking(inst_id, prefix, gen_consts, &nm, clk_depth + 1);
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
        None
    }

    fn resolve_named_clocking(
        &mut self,
        inst_id: InstanceId,
        scope_prefix: &str,
        _gen_consts: &[(String, CVal)],
        cb_name: &str,
        clk_depth: usize,
    ) -> Option<SvaClock> {
        let items = self.design.instance(inst_id).items.clone();
        let mut prefix = scope_prefix;
        loop {
            for item in &items {
                if item.kind == ElabItemKind::ClockingDecl && item.scope_prefix == prefix {
                    let t = self.tree(item.tree);
                    if Self::decl_name(t, item.node).as_deref() == Some(cb_name) {
                        if clk_depth >= MAX_SVA_EXPAND_DEPTH {
                            self.err(
                                item.loc,
                                "cyclic or overly deep clocking block reference exceeds maximum depth (32)",
                            );
                            return None;
                        }
                        if let Some(tc) = t.child(item.node, SyntaxKind::TimingControl) {
                            let empty = FxMap::default();
                            let cb_ctx = SvaBindCtx {
                                tree_idx: item.tree,
                                inst_id,
                                scope_prefix: &item.scope_prefix,
                                gen_consts: &item.gen_consts,
                                substs: &empty,
                                depth: 0,
                            };
                            return self.bind_clock_timing(tc, cb_ctx, clk_depth + 1);
                        }
                        self.err(item.loc, format!("clocking block '{cb_name}' has no clocking event"));
                        return None;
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
        None
    }

    fn resolve_default_disable(
        &mut self,
        inst_id: InstanceId,
        scope_prefix: &str,
        _gen_consts: &[(String, CVal)],
    ) -> Option<ExprId> {
        let items = self.design.instance(inst_id).items.clone();
        let mut prefix = scope_prefix;
        loop {
            for item in &items {
                if item.kind == ElabItemKind::DefaultDisable && item.scope_prefix == prefix {
                    let t = self.tree(item.tree);
                    if let Some(expr_node) = Self::expr_kids(t, item.node).into_iter().next() {
                        return self.bind_bool_expr(
                            item.tree,
                            expr_node,
                            inst_id,
                            &item.scope_prefix,
                            &item.gen_consts,
                            &FxMap::default(),
                        );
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
        None
    }

    /// Extracts the procedural clock (`@(posedge clk)` / `@(negedge clk)`) of a clocked procedural block.
    pub fn extract_procedural_clock(
        &mut self,
        tree_idx: usize,
        proc_node: NodeId,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
    ) -> Option<SvaClock> {
        let t = self.tree(tree_idx);
        let own: Vec<&str> = t.own_token_texts(proc_node).collect();
        if !own.iter().any(|k| matches!(*k, "always_ff" | "always")) {
            return None;
        }
        let timed = t.child(proc_node, SyntaxKind::TimedStmt)?;
        let tc = t.child(timed, SyntaxKind::TimingControl)?;
        let events: Vec<NodeId> = t.children(tc).filter(|&c| t.kind(c) == SyntaxKind::EventExpr).collect();
        if events.is_empty() {
            return None;
        }
        // In `always_ff @(posedge clk or negedge rst_n)`, the first event is the primary clock unless
        // an `if (!rst_n)` async reset branch names one of the events — for SVA clock inference (§16.14.6),
        // pick the first event when single-event, or the event not tested as an async reset condition!
        let chosen_ev = if events.len() == 1 {
            events[0]
        } else {
            let body_stmt = Self::expr_kids(t, timed).into_iter().nth(1);
            let rst_name = body_stmt.and_then(|s| extract_if_reset_ident(t, s));
            events
                .iter()
                .copied()
                .find(|&ev| {
                    let inner = t.child(ev, SyntaxKind::EventExpr).unwrap_or(ev);
                    let sig_txt = Self::expr_kids(t, inner)
                        .first()
                        .map(|&n| t.bare_text(n).trim().to_string())
                        .unwrap_or_default();
                    rst_name.as_deref() != Some(sig_txt.as_str())
                })
                .unwrap_or(events[0])
        };
        let inner = t.child(chosen_ev, SyntaxKind::EventExpr).unwrap_or(chosen_ev);
        let ev_own: Vec<&str> = t.own_token_texts(inner).collect();
        let edge = if ev_own.contains(&"posedge") {
            SvaEdge::Posedge
        } else if ev_own.contains(&"negedge") {
            SvaEdge::Negedge
        } else {
            SvaEdge::AnyEdge
        };
        let sig_node = *Self::expr_kids(t, inner).first()?;
        let saved_diags = self.diags.len();
        let signal = self.bind_self_expr(tree_idx, sig_node, inst_id, scope_prefix, gen_consts, &FxMap::default());
        if signal.is_none() {
            // Leave procedural clock diagnostics to the procedural binder so we don't duplicate them.
            self.diags.truncate(saved_diags);
            return None;
        }
        Some(SvaClock { edge, signal: signal?, iff: None })
    }

    fn collect_procedural_concurrent_asserts(t: &Tree, node: NodeId, out: &mut Vec<NodeId>) {
        for c in t.children(node) {
            match t.kind(c) {
                SyntaxKind::ConcurrentAssert => out.push(c),
                // Loops are unrolled with per-iteration bindings during netlist procedural lowering.
                SyntaxKind::LoopStmt | SyntaxKind::DoWhileStmt => {}
                _ => Self::collect_procedural_concurrent_asserts(t, c, out),
            }
        }
    }

    pub(super) fn make_expr_binder<'b>(
        &'b mut self,
        inst_id: InstanceId,
        scope_prefix: &'b str,
        gen_consts: &'b [(String, CVal)],
        substs: &FxMap<String, ActualSubst>,
    ) -> ExprBinder<'b> {
        let mut binder = ExprBinder::new(self.trees, self.design, inst_id, scope_prefix, gen_consts, self.arena);
        binder.extra_tree = self.extra_tree;
        for (lname, lbind) in &self.extra_local_decls {
            binder.locals.insert(lname.clone(), lbind.clone());
        }
        for (tname, tty) in &self.extra_local_typedefs {
            binder.local_typedefs.insert(tname.clone(), tty.clone());
        }
        if let Some(pkg_name) = &self.cur_pkg {
            let p_opt = if pkg_name == "$unit" {
                Some(&self.design.unit_scope)
            } else {
                self.design.packages.get(pkg_name.as_str())
            };
            if let Some(p) = p_opt {
                for (tnm, tty) in &p.typedefs {
                    binder.local_typedefs.insert(tnm.clone(), tty.clone());
                }
            }
        }
        for (k, v) in substs {
            if let Some(eid) = v.expr_id {
                binder.expr_substs.insert(k.clone(), eid);
            }
        }
        binder
    }

    pub(super) fn bind_bool_expr(
        &mut self,
        tree_idx: usize,
        node: NodeId,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        substs: &FxMap<String, ActualSubst>,
    ) -> Option<ExprId> {
        let (res, b_diags) = {
            let mut binder = self.make_expr_binder(inst_id, scope_prefix, gen_consts, substs);
            let res = binder.bind_condition(tree_idx, node);
            (res, binder.diags)
        };
        self.diags.extend(b_diags);
        res
    }

    pub(super) fn bind_self_expr(
        &mut self,
        tree_idx: usize,
        node: NodeId,
        inst_id: InstanceId,
        scope_prefix: &str,
        gen_consts: &[(String, CVal)],
        substs: &FxMap<String, ActualSubst>,
    ) -> Option<ExprId> {
        let (res, b_diags) = {
            let mut binder = self.make_expr_binder(inst_id, scope_prefix, gen_consts, substs);
            let res = binder.bind_self(tree_idx, node);
            (res, binder.diags)
        };
        self.diags.extend(b_diags);
        res
    }

    /// Computes the 1-based source [`Loc`] of CST `node` using the cached [`Locator`].
    pub(super) fn loc_of(&mut self, tree_idx: usize, node: NodeId) -> Loc {
        let t = self.tree(tree_idx);
        let Some((tok, _)) = t.token_bounds(node) else {
            return Loc::default();
        };
        self.locator.loc(tree_idx, t, tok)
    }

    /// Computes the 1-based source [`Loc`] of token `tok_idx` using the cached [`Locator`].
    pub(super) fn loc_of_tok(&mut self, tree_idx: usize, tok_idx: u32) -> Loc {
        let t = self.tree(tree_idx);
        self.locator.loc(tree_idx, t, tok_idx)
    }

    pub(super) fn err(&mut self, loc: Loc, msg: impl Into<String>) {
        self.diags.push(ExprDiag { loc, message: msg.into(), unsupported: false });
    }

    pub(super) fn unsup(&mut self, loc: Loc, msg: impl Into<String>) {
        self.diags.push(ExprDiag { loc, message: msg.into(), unsupported: true });
    }

    pub(super) fn expr_kids(t: &Tree, node: NodeId) -> Vec<NodeId> {
        t.children(node).filter(|&c| t.kind(c) != SyntaxKind::Attribute).collect()
    }

    pub(super) fn decl_name(t: &Tree, decl: NodeId) -> Option<String> {
        let n = t.child(decl, SyntaxKind::Name)?;
        let last = *t.token_range(n).last()?;
        let raw = &*t.tokens[last as usize].text;
        Some(raw.strip_prefix('\\').unwrap_or(raw).to_string())
    }
}

fn extract_if_reset_ident(t: &Tree, stmt: NodeId) -> Option<String> {
    let target = if t.kind(stmt) == SyntaxKind::SeqBlock {
        t.children(stmt).find(|&c| t.kind(c) == SyntaxKind::IfStmt)?
    } else if t.kind(stmt) == SyntaxKind::IfStmt {
        stmt
    } else {
        return None;
    };
    let cond = t.children(target).find(|&c| t.kind(c) != SyntaxKind::Attribute)?;
    let raw = t.bare_text(cond);
    let trimmed = raw
        .trim()
        .trim_start_matches('(')
        .trim_end_matches(')')
        .trim()
        .trim_start_matches('!')
        .trim_start_matches('~')
        .trim();
    let ident: String = trimmed.chars().take_while(|ch| ch.is_ascii_alphanumeric() || *ch == '_').collect();
    (!ident.is_empty()).then_some(ident)
}

/// Resolves an `instance_path` (`"top.u0"` or `"top.u0.g[0]"`) into `(InstanceId, scope_prefix)`.
pub fn resolve_scope_path(design: &ElaboratedDesign, instance_path: &str) -> Option<(InstanceId, String)> {
    let trimmed = instance_path.trim();
    if let Some(id) = design.instance_by_path(trimmed) {
        return Some((id, String::new()));
    }
    // Check if `trimmed` points to a generate scope inside an elaborated instance (`"top.u0.g[0]"`).
    let mut cur = trimmed;
    while let Some((parent_path, tail)) = cur.rsplit_once('.') {
        if let Some(id) = design.instance_by_path(parent_path) {
            let suffix = &trimmed[(parent_path.len() + 1)..];
            let inst = design.instance(id);
            let exists = inst.symbols.iter().any(|&s| {
                let rp = &design.symbol(s).rel_path;
                rp == suffix || rp.starts_with(&format!("{suffix}."))
            }) || inst
                .items
                .iter()
                .any(|it| it.scope_prefix == suffix || it.scope_prefix.starts_with(&format!("{suffix}.")));
            if exists {
                return Some((id, suffix.to_string()));
            }
        }
        cur = parent_path;
        let _ = tail;
    }
    None
}
