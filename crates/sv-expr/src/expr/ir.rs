//! Bound expression IR data types, [`ExprArena`], and pure constant/type helpers.
//!
//! # Architecture
//!
//! Every bound expression is stored densely in [`ExprArena`] and referenced by
//! [`ExprId`]. Explicit [`ExprKind::Resize`], [`ExprKind::CastSign`], and
//! [`ExprKind::CastFourState`] nodes encode IEEE 1800-2023 §11.6/§11.8 implicit
//! coercions so downstream passes (netlist lowering, SVA binding) never have to
//! re-derive width or signedness propagation.

use sv_fxhash::{FxMap, FxSet};
use sv_syntax::{NodeId, SyntaxKind, Tree};

use crate::elab_ir::{InstanceId, RtlType, SymbolId};
use sv_ir::cval::{range_len_u32, BitState, CVal, MAX_BIT_WIDTH};
use sv_ir::Loc;

/// Dense arena index for a [`BoundExpr`] inside an [`ExprArena`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct ExprId(pub u32);

/// Identifier for a procedural local variable (loop induction variable or inlined subroutine local/arg).
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct LocalId(pub u32);

/// Unary and reduction operators in [`ExprKind::Unary`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum UnaryOp {
    /// Unary `+`
    Plus,
    /// Two's-complement negation `-`
    Neg,
    /// Bitwise negation `~`
    BitNot,
    /// Logical negation `!`
    LogNot,
    /// Reduction `&`
    RedAnd,
    /// Reduction `~&`
    RedNand,
    /// Reduction `|`
    RedOr,
    /// Reduction `~|`
    RedNor,
    /// Reduction `^`
    RedXor,
    /// Reduction `~^` / `^~`
    RedXnor,
}

/// Binary operators in [`ExprKind::Binary`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum BinaryOp {
    /// `+`
    Add,
    /// `-`
    Sub,
    /// `*`
    Mul,
    /// `/`
    Div,
    /// `%`
    Mod,
    /// `**`
    Pow,
    /// `&`
    BitAnd,
    /// `|`
    BitOr,
    /// `^`
    BitXor,
    /// `~^` / `^~`
    BitXnor,
    /// `&&`
    LogAnd,
    /// `||`
    LogOr,
    /// `->`
    LogImp,
    /// `<->`
    LogEqv,
    /// `<<` / `<<<`
    Shl,
    /// Logical right shift `>>`
    LShr,
    /// Arithmetic right shift `>>>` (sign-shifts when LHS is signed, logical when unsigned)
    AShr,
    /// `==`
    Eq,
    /// `!=`
    Neq,
    /// `===`
    CaseEq,
    /// `!==`
    CaseNeq,
    /// `==?`
    WildEq,
    /// `!=?`
    WildNeq,
    /// `<`
    Lt,
    /// `<=`
    Le,
    /// `>`
    Gt,
    /// `>=`
    Ge,
}

/// Set-membership element in `expr inside { ... }`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum InsideItem {
    /// Single value or wildcard pattern (`a ==? item`).
    Single(ExprId),
    /// Closed value range `[lo : hi]` (`lo <= expr && expr <= hi`).
    Range(ExprId, ExprId),
}

/// Built-in synthesizable / query system functions in [`ExprKind::SysCall`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum SysFunc {
    /// `$clog2(x)`
    Clog2,
    /// `$bits(x)`
    Bits,
    /// `$countones(x)`
    CountOnes,
    /// `$countbits(x, c1 [, c2, ...])`
    CountBits,
    /// `$onehot(x)`
    OneHot,
    /// `$onehot0(x)`
    OneHot0,
    /// `$isunknown(x)`
    IsUnknown,
    /// `$signed(x)`
    Signed,
    /// `$unsigned(x)`
    Unsigned,
    /// `$size(x [, dim])`
    Size,
    /// `$high(x [, dim])`
    High,
    /// `$low(x [, dim])`
    Low,
    /// `$left(x [, dim])`
    Left,
    /// `$right(x [, dim])`
    Right,
    /// `$increment(x [, dim])`
    Increment,
    /// `$anyseq` / `$anyseq()` unconstrained per-cycle formal value.
    AnySeq,
    /// `$anyconst` / `$anyconst()` unconstrained constant formal value.
    AnyConst,
}

/// Bound LHS streaming concatenation (`{>> [slice] {...}}` or `{<< [slice] {...}}`) for unpacking.
#[derive(Clone, Debug)]
pub struct StreamingLhs {
    /// Flattened packed LHS target expressions in declaration (MSB-to-LSB) order.
    pub parts: Vec<ExprId>,
    /// Total bit width across all `parts`.
    pub total_width: u32,
    /// `Some(block)` when `{<< block {...}}` requires MSB-chunked reversal before unpacking.
    pub reverse_block: Option<u32>,
    /// Whether any target is 4-state.
    pub four_state: bool,
    /// Source location of the LHS streaming concatenation.
    pub loc: Loc,
}

/// Parsed `stream_expression [with [range]]` entry inside `{<< [slice] { ... }}`.
/// A single streaming concatenation item with an optional `with [range]` slice specifier.
pub(super) type StreamEntry = (NodeId, Option<(&'static str, Vec<NodeId>)>);

/// Returns `true` when `node` (stripping outer parentheses) is a `{<< ...}` or `{>> ...}` streaming concatenation.
pub fn is_streaming_concat_node(t: &Tree, mut node: NodeId) -> bool {
    while t.kind(node) == SyntaxKind::ParenExpr {
        let Some(inner) = t.children(node).find(|&c| t.kind(c) != SyntaxKind::Attribute) else {
            return false;
        };
        node = inner;
    }
    if t.kind(node) != SyntaxKind::ConcatExpr {
        return false;
    }
    t.node(node).children.iter().any(|c| match *c {
        sv_syntax::Child::Token(i) => matches!(&*t.tokens[i as usize].text, "<<" | ">>"),
        _ => false,
    })
}

/// Sampled-value functions preserved for formal consumers (`$past`, `$rose`, `$fell`, `$stable`, `$changed`, `$sampled`).
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum SampledKind {
    /// `$sampled(e)`
    Sampled,
    /// `$past(e [, n [, en [, clk]]])`
    Past,
    /// `$rose(e [, clk])`
    Rose,
    /// `$fell(e [, clk])`
    Fell,
    /// `$stable(e [, clk])`
    Stable,
    /// `$changed(e [, clk])`
    Changed,
}

/// Variant payload of a [`BoundExpr`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum ExprKind {
    /// Reference to an elaborated per-instance [`SymbolId`].
    Symbol(SymbolId),
    /// Reference to a procedural local variable (`for` loop variable or subroutine local/formal).
    Local(LocalId),
    /// 4-state constant literal or folded constant value (`x`/`z` bits preserved).
    Const(CVal),
    /// Unbased unsized fill literal (`'0`, `'1`, `'x`, `'z`) prior to context sizing.
    UnbasedUnsized(BitState),
    /// Unary or reduction operation.
    Unary {
        /// Operator.
        op: UnaryOp,
        /// Operand.
        arg: ExprId,
    },
    /// Binary operation (with operands already explicitly converted to operator context).
    Binary {
        /// Operator.
        op: BinaryOp,
        /// Left operand.
        lhs: ExprId,
        /// Right operand.
        rhs: ExprId,
    },
    /// Conditional mux `cond ? then_val : else_val`.
    Cond {
        /// Condition expression (1-bit or non-zero test).
        cond: ExprId,
        /// True branch (already converted to result type).
        then_val: ExprId,
        /// False branch (already converted to result type).
        else_val: ExprId,
    },
    /// Set membership `expr inside { items }`.
    Inside {
        /// Tested expression.
        expr: ExprId,
        /// Membership items/ranges.
        items: Vec<InsideItem>,
    },
    /// Bit concatenation `{a, b, ...}` (MSB first).
    Concat(Vec<ExprId>),
    /// Replication `{count{expr}}`.
    Replicate {
        /// Non-negative constant repeat count.
        count: u32,
        /// Inner concatenated value.
        expr: ExprId,
    },
    /// Packed or unpacked `struct`/`union` member access `base.field`.
    Member {
        /// Aggregate base expression.
        base: ExprId,
        /// Field name.
        field: String,
        /// Bit LSB offset and width when `base` is a packed `struct` or `union`.
        packed_slice: Option<(u32, u32)>,
    },
    /// Single bit-select or packed-array element select `base[index]`.
    BitSelect {
        /// Packed vector or `PackedArray` base.
        base: ExprId,
        /// Bit or element index expression.
        index: ExprId,
        /// Declared `(left, right)` bounds of `base` (`(w-1, 0)` by default, `(0, w-1)` for ascending).
        bounds: (i128, i128),
        /// Bit width of one selected element (`1` for bit-select, `elem.bit_width()` for `PackedArray`).
        elem_width: u32,
    },
    /// Constant part-select `base[msb:lsb]`.
    PartSelect {
        /// Packed base expression.
        base: ExprId,
        /// Left constant bound in source.
        msb: i128,
        /// Right constant bound in source.
        lsb: i128,
        /// Declared `(left, right)` bounds of `base`.
        bounds: (i128, i128),
        /// Element bit width (`1` for plain vectors).
        elem_width: u32,
    },
    /// Variable indexed part-select `base[base_idx +: width]` (`ascending = true`) or `base[base_idx -: width]`.
    IndexedPartSelect {
        /// Packed base expression.
        base: ExprId,
        /// Dynamic start index expression.
        base_idx: ExprId,
        /// Constant positive slice count.
        width: u32,
        /// `true` for `+:`, `false` for `-:`.
        ascending: bool,
        /// Declared `(left, right)` bounds of `base`.
        bounds: (i128, i128),
        /// Element bit width (`1` for plain vectors).
        elem_width: u32,
    },
    /// Unpacked array element index `mem[index]`.
    ArrayIndex {
        /// Unpacked array base expression.
        base: ExprId,
        /// Element index expression.
        index: ExprId,
        /// Declared `(left, right)` bounds of the indexed unpacked dimension.
        dim: (i128, i128),
    },
    /// Explicit width conversion (zero-extend when `!signed`, sign-extend when `signed`, or truncate when `width < arg.width`).
    Resize {
        /// Source expression.
        arg: ExprId,
        /// Target bit width.
        width: u32,
        /// `true` for sign-extension when widening; `false` for zero-extension.
        signed: bool,
    },
    /// Explicit signedness conversion (`$signed`, `$unsigned`, `signed'(x)`, or IEEE 11.8 context conversion).
    CastSign {
        /// Source expression.
        arg: ExprId,
        /// Target signedness.
        signed: bool,
    },
    /// Explicit 2-state / 4-state conversion (`bit'(x)` collapses `x`/`z` to `0`; `logic'(b)` widens to 4-state).
    CastFourState {
        /// Source expression.
        arg: ExprId,
        /// Target 4-state flag.
        four_state: bool,
    },
    /// Built-in system function call (`$countones`, `$onehot`, `$onehot0`, `$isunknown`, ...).
    SysCall {
        /// System function kind.
        func: SysFunc,
        /// Bound argument expressions.
        args: Vec<ExprId>,
    },
    /// Sampled-value function (`$past`, `$rose`, `$fell`, `$stable`, `$changed`, `$sampled`).
    Sampled {
        /// Sampled function kind.
        kind: SampledKind,
        /// Monitored value expression.
        expr: ExprId,
        /// Cycle lookback depth (`>= 1` for `$past`, `1` for edge functions, `0` for `$sampled`).
        depth: u32,
        /// Optional clock-gating enable expression on `$past(e, n, gate)`.
        gate: Option<ExprId>,
        /// Optional explicit clock signal expression.
        clock: Option<ExprId>,
        /// Explicit clock edge polarity (`Some(true)` for `posedge`, `Some(false)` for `negedge`).
        clock_posedge: Option<bool>,
    },
    /// Call to a user-defined `function` (in module, generate block, package, or `$unit`).
    FuncCall {
        /// Callee CST `(tree, node)`.
        callee: (usize, NodeId),
        /// Owning elaborated instance (`None` for package or `$unit` functions).
        callee_inst: Option<InstanceId>,
        /// Generate scope prefix of the function declaration.
        callee_scope_prefix: String,
        /// Function name.
        name: String,
        /// Bound argument expressions in formal order.
        args: Vec<ExprId>,
    },
    /// Struct or array assignment pattern `'{...}`, resolved to `(optional_key, expr)` pairs.
    AssignPattern(Vec<(Option<String>, ExprId)>),
    /// IEEE 1800-2023 §11.9 tagged union expression (`tagged Member [expr]`).
    Tagged {
        /// Selected tagged union member name.
        member: String,
        /// Tag index in the target `TaggedUnion` (`0` when self-determined without target type).
        tag_index: usize,
        /// Optional payload expression (`None` for `void` members).
        value: Option<ExprId>,
    },
    /// IEEE 1800-2023 §12.6 pattern-matching expression (`expr matches pattern` or `lhs &&& guard`).
    Matches {
        /// Scrutinee expression (or LHS of `&&&`).
        expr: ExprId,
        /// Matched tagged union member name for `tagged Member ...` patterns, if any.
        tagged_member: Option<String>,
        /// Optional guard or matched constant value expression.
        guard: Option<ExprId>,
    },
}

impl ExprKind {
    /// Invokes `f` on every direct child [`ExprId`] referenced by this expression node in
    /// deterministic source order.
    ///
    /// Leaf variants ([`ExprKind::Symbol`], [`ExprKind::Local`], [`ExprKind::Const`],
    /// [`ExprKind::UnbasedUnsized`]) invoke `f` zero times.
    pub fn for_each_child(&self, mut f: impl FnMut(ExprId)) {
        match self {
            ExprKind::Symbol(_) | ExprKind::Local(_) | ExprKind::Const(_) | ExprKind::UnbasedUnsized(_) => {}
            ExprKind::Unary { arg, .. }
            | ExprKind::Replicate { expr: arg, .. }
            | ExprKind::Member { base: arg, .. }
            | ExprKind::PartSelect { base: arg, .. }
            | ExprKind::Resize { arg, .. }
            | ExprKind::CastSign { arg, .. }
            | ExprKind::CastFourState { arg, .. } => f(*arg),
            ExprKind::Binary { lhs, rhs, .. }
            | ExprKind::BitSelect { base: lhs, index: rhs, .. }
            | ExprKind::IndexedPartSelect { base: lhs, base_idx: rhs, .. }
            | ExprKind::ArrayIndex { base: lhs, index: rhs, .. } => {
                f(*lhs);
                f(*rhs);
            }
            ExprKind::Cond { cond, then_val, else_val } => {
                f(*cond);
                f(*then_val);
                f(*else_val);
            }
            ExprKind::Inside { expr, items } => {
                f(*expr);
                for item in items {
                    match item {
                        InsideItem::Single(e) => f(*e),
                        InsideItem::Range(lo, hi) => {
                            f(*lo);
                            f(*hi);
                        }
                    }
                }
            }
            ExprKind::Concat(parts)
            | ExprKind::SysCall { args: parts, .. }
            | ExprKind::FuncCall { args: parts, .. } => {
                for &p in parts {
                    f(p);
                }
            }
            ExprKind::Sampled { expr, gate, clock, .. } => {
                f(*expr);
                if let Some(g) = gate {
                    f(*g);
                }
                if let Some(c) = clock {
                    f(*c);
                }
            }
            ExprKind::AssignPattern(entries) => {
                for (_, e) in entries {
                    f(*e);
                }
            }
            ExprKind::Tagged { value, .. } => {
                if let Some(v) = value {
                    f(*v);
                }
            }
            ExprKind::Matches { expr, guard, .. } => {
                f(*expr);
                if let Some(g) = guard {
                    f(*g);
                }
            }
        }
    }
}

/// One arena-allocated bound, typed expression node.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct BoundExpr {
    /// Arena ID (`arena.exprs[id.0]`).
    pub id: ExprId,
    /// Expression kind.
    pub kind: ExprKind,
    /// Resolved expression type (`Integral`, `PackedStruct`, `UnpackedArray`, ...).
    pub ty: RtlType,
    /// Folded 4-state constant value when constant (`x`/`z` preserved).
    pub cval: Option<CVal>,
    /// Source location (`1`-based line/column).
    pub loc: Loc,
}

/// Diagnostic emitted by [`super::ExprBinder`] on fail-closed binding or typing errors.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ExprDiag {
    /// Source location.
    pub loc: Loc,
    /// Human-readable error message.
    pub message: String,
    /// `true` when the construct is valid IEEE 1800 SV but outside synthesizable/formal RTL.
    pub unsupported: bool,
}

/// Procedural local variable binding supplied to [`super::ExprBinder`] (loop variable or subroutine local).
#[derive(Clone, Debug)]
pub struct LocalBinding {
    /// Procedural local ID.
    pub id: LocalId,
    /// Declared type.
    pub ty: RtlType,
    /// Optional explicit 1-D packed bounds `(left, right)`.
    pub packed_bounds: Option<(i128, i128)>,
    /// Optional known constant value (such as during static loop unrolling).
    pub cval: Option<CVal>,
}

/// Arena storing [`BoundExpr`] nodes for an elaborated design or lowering pass.
#[derive(Clone, Debug, Default)]
pub struct ExprArena {
    /// Dense table of bound expressions (`ExprId(i)` -> `exprs[i]`).
    pub exprs: Vec<BoundExpr>,
    /// Optional explicit 1-D packed vector bounds `(left, right)` attached to bound expressions
    /// (such as constant packed `parameter`/`localparam` vectors whose `ExprKind::Const` would
    /// otherwise lose non-`[W-1:0]` declaration bounds).
    packed_bounds: FxMap<ExprId, (i128, i128)>,
}

impl ExprArena {
    /// Creates an empty [`ExprArena`].
    pub fn new() -> Self {
        Self { exprs: Vec::new(), packed_bounds: FxMap::default() }
    }

    /// Records explicit 1-D packed vector bounds `(left, right)` for `id`.
    pub fn set_packed_bounds(&mut self, id: ExprId, bounds: (i128, i128)) {
        self.packed_bounds.insert(id, bounds);
    }

    /// Returns explicit 1-D packed vector bounds `(left, right)` attached to `id`, if any.
    pub fn packed_bounds(&self, id: ExprId) -> Option<(i128, i128)> {
        self.packed_bounds.get(&id).copied()
    }

    /// Truncates the arena back to `len` entries, clearing any attached packed bounds at or past `len`.
    pub fn truncate(&mut self, len: usize) {
        self.exprs.truncate(len);
        self.packed_bounds.retain(|id, _| (id.0 as usize) < len);
    }

    /// Borrows a [`BoundExpr`] by [`ExprId`].
    ///
    /// # Panics
    ///
    /// Panics if `id` is out of bounds for `self.exprs`.
    pub fn get(&self, id: ExprId) -> &BoundExpr {
        &self.exprs[id.0 as usize]
    }

    /// Visits `root` and every unique reachable sub-expression once in heap-iterative
    /// pre-order (`O(|V| + |E|)` even on shared DAGs).
    ///
    /// # Panics
    ///
    /// Panics if `root` or any reachable child [`ExprId`] is out of bounds for `self.exprs`.
    pub fn visit_subexprs(&self, root: ExprId, mut f: impl FnMut(&BoundExpr)) {
        let mut stack = vec![root];
        let mut visited = FxSet::default();
        let mut children = Vec::new();
        while let Some(id) = stack.pop() {
            if !visited.insert(id) {
                continue;
            }
            let expr = self.get(id);
            f(expr);
            children.clear();
            expr.kind.for_each_child(|c| children.push(c));
            stack.extend(children.iter().rev().copied());
        }
    }

    /// Searches `root` and its unique reachable sub-expressions in heap-iterative pre-order
    /// (`O(|V| + |E|)` even on shared DAGs), returning the first `Some(value)` produced by `f`.
    ///
    /// # Panics
    ///
    /// Panics if `root` or any visited child [`ExprId`] is out of bounds for `self.exprs`.
    pub fn find_subexpr<T>(&self, root: ExprId, mut f: impl FnMut(&BoundExpr) -> Option<T>) -> Option<T> {
        let mut stack = vec![root];
        let mut visited = FxSet::default();
        let mut children = Vec::new();
        while let Some(id) = stack.pop() {
            if !visited.insert(id) {
                continue;
            }
            let expr = self.get(id);
            if let Some(found) = f(expr) {
                return Some(found);
            }
            children.clear();
            expr.kind.for_each_child(|c| children.push(c));
            stack.extend(children.iter().rev().copied());
        }
        None
    }

    /// Returns `true` if `pred` holds for `root` or any reachable sub-expression.
    ///
    /// # Panics
    ///
    /// Panics if `root` or any visited child [`ExprId`] is out of bounds for `self.exprs`.
    pub fn any_subexpr(&self, root: ExprId, mut pred: impl FnMut(&BoundExpr) -> bool) -> bool {
        self.find_subexpr(root, |e| pred(e).then_some(())).is_some()
    }

    /// Allocates a [`BoundExpr`] in the arena and returns its [`ExprId`].
    pub fn alloc(&mut self, kind: ExprKind, ty: RtlType, cval: Option<CVal>, loc: Loc) -> ExprId {
        let id = ExprId(self.exprs.len() as u32);
        self.packed_bounds.remove(&id);
        self.exprs.push(BoundExpr { id, kind, ty, cval, loc });
        id
    }

    /// Allocates a 4-state constant [`BoundExpr`].
    pub fn alloc_const(&mut self, cval: CVal, four_state: bool, loc: Loc) -> ExprId {
        let cv = if four_state { cval } else { cval.two_state() };
        let ty = RtlType::Integral { width: cv.w.max(1), signed: cv.s, four_state };
        self.alloc(ExprKind::Const(cv.clone()), ty, Some(cv), loc)
    }

    /// Wraps `expr` in explicit [`ExprKind::CastSign`], [`ExprKind::Resize`], and
    /// [`ExprKind::CastFourState`] nodes so its type matches `(target_w, target_s, target_four)`
    /// following IEEE 1800-2023 §11.8.2 (signedness propagates before width extension).
    pub fn coerce(&mut self, mut expr: ExprId, target_w: u32, target_s: bool, target_four: bool, loc: Loc) -> ExprId {
        let target_w = target_w.max(1);
        // Unbased unsized fill literal (`'0`, `'1`, `'x`, `'z`) expands directly to `target_w` bits.
        if let ExprKind::UnbasedUnsized(bs) = self.get(expr).kind {
            let cv = fill_cval(bs, target_w, target_s, target_four);
            return self.alloc(
                ExprKind::Const(cv.clone()),
                RtlType::Integral { width: target_w, signed: target_s, four_state: target_four },
                Some(cv),
                loc,
            );
        }
        let Some((mut cur_w, mut cur_s, cur_four)) = self.get(expr).ty.integral_shape() else {
            return expr;
        };
        let mut cur_cval = self.get(expr).cval.clone();

        // Step 1 (IEEE 11.8.2): when widening (`target_w > cur_w`), convert signedness FIRST so
        // an unsigned context zero-extends a signed operand instead of sign-extending it!
        if target_w >= cur_w && cur_s != target_s {
            cur_cval = cur_cval.map(|c| c.cast(cur_w, target_s));
            expr = self.alloc(
                ExprKind::CastSign { arg: expr, signed: target_s },
                RtlType::Integral { width: cur_w, signed: target_s, four_state: cur_four },
                cur_cval.clone(),
                loc,
            );
            cur_s = target_s;
        }

        // Step 2: resize width (widening uses `cur_s`, narrowing truncates low `target_w` bits).
        if cur_w != target_w {
            let ext_signed = cur_s;
            cur_cval = cur_cval.map(|c| c.cast(target_w, if target_w > cur_w { ext_signed } else { target_s }));
            let next_s = if target_w > cur_w { ext_signed } else { cur_s };
            expr = self.alloc(
                ExprKind::Resize { arg: expr, width: target_w, signed: ext_signed },
                RtlType::Integral { width: target_w, signed: next_s, four_state: cur_four },
                cur_cval.clone(),
                loc,
            );
            cur_w = target_w;
            cur_s = next_s;
        }

        // Step 3: when narrowing (`target_w < old_w`), apply signedness change after truncation if needed.
        if cur_s != target_s {
            cur_cval = cur_cval.map(|c| c.cast(cur_w, target_s));
            expr = self.alloc(
                ExprKind::CastSign { arg: expr, signed: target_s },
                RtlType::Integral { width: cur_w, signed: target_s, four_state: cur_four },
                cur_cval.clone(),
                loc,
            );
            cur_s = target_s;
        }

        // Step 4: explicit 2-state <-> 4-state conversion.
        if cur_four != target_four {
            cur_cval = cur_cval.map(|c| if target_four { c } else { c.two_state() });
            expr = self.alloc(
                ExprKind::CastFourState { arg: expr, four_state: target_four },
                RtlType::Integral { width: cur_w, signed: cur_s, four_state: target_four },
                cur_cval,
                loc,
            );
        }
        expr
    }
}

pub(super) fn fill_cval(bs: BitState, width: u32, signed: bool, four_state: bool) -> CVal {
    let w = width.max(1);
    match bs {
        BitState::Zero => CVal::new(w, signed, 0),
        BitState::One => CVal::new(w, signed, -1),
        BitState::X => {
            if four_state {
                CVal::all_x(w, signed)
            } else {
                CVal::new(w, signed, 0)
            }
        }
        BitState::Z => {
            if four_state {
                CVal::all_z(w, signed)
            } else {
                CVal::new(w, signed, 0)
            }
        }
    }
}

/// Maps logical index `idx` on a vector/packed-array with `bounds = (left, right)` and element
/// width `elem_w` to physical LSB bit offset `0..total_w`, or `None` when out of bounds.
pub fn map_bit_offset(idx: i128, bounds: (i128, i128), elem_w: u32, total_w: u32) -> Option<u32> {
    let (left, right) = bounds;
    let rel = if left >= right {
        if idx < right || idx > left {
            return None;
        }
        u32::try_from(idx.abs_diff(right)).ok()?
    } else {
        // Ascending `[0:7]` puts MSB at `left = 0` and LSB (`0` bit offset) at `right = 7`.
        if idx < left || idx > right {
            return None;
        }
        u32::try_from(right.abs_diff(idx)).ok()?
    };
    let bit_lo = rel.checked_mul(elem_w)?;
    (bit_lo.checked_add(elem_w)? <= total_w).then_some(bit_lo)
}

pub(super) fn slice_cval_bounds(
    bc: &CVal,
    msb: i128,
    lsb: i128,
    bounds: (i128, i128),
    elem_w: u32,
    total_w: u32,
    four_state: bool,
) -> CVal {
    let count = range_len_u32(msb, lsb, MAX_BIT_WIDTH).unwrap_or(1) as usize;
    let ascending_step = bounds.0 >= bounds.1;
    // Build from LSB index to MSB index.
    let low_idx = if ascending_step { msb.min(lsb) } else { msb.max(lsb) };
    let mut acc: Option<CVal> = None;
    for k in 0..count {
        let cur_idx_opt = if ascending_step { low_idx.checked_add(k as i128) } else { low_idx.checked_sub(k as i128) };
        let part = match cur_idx_opt.and_then(|cur_idx| map_bit_offset(cur_idx, bounds, elem_w, total_w)) {
            Some(off) => bc.slice(off, elem_w, false),
            None => {
                if four_state {
                    CVal::all_x(elem_w, false)
                } else {
                    CVal::new(elem_w, false, 0)
                }
            }
        };
        acc = Some(match acc {
            None => part,
            Some(prev) => CVal::concat(&part, &prev),
        });
    }
    acc.unwrap_or_else(|| CVal::new(1, false, 0))
}

pub(super) fn eval_clog2(cv: &CVal) -> CVal {
    if !cv.known() {
        return CVal::all_x(32, true);
    }
    let mut v = cv.bits_v();
    if cv.s && cv.v.is_neg() {
        // IEEE 1800 §20.8.1: negative signed values are treated as their 2's-complement bit width unsigned value.
        v = cv.v.trunc(cv.w.max(32), false);
    }
    if v.le(&crate::bigint::Int::from(1)) {
        return CVal::new(32, true, 0);
    }
    let minus_one = v.sub(&crate::bigint::Int::from(1));
    let mut bits = 0i128;
    for b in 0..=(cv.w.max(64) + 1) {
        if minus_one.shr(b).is_zero() {
            bits = b as i128;
            break;
        }
    }
    CVal::new(32, true, bits)
}

pub(super) fn total_type_bits(ty: &RtlType) -> Option<u64> {
    if let Some(w) = ty.bit_width() {
        return Some(w as u64);
    }
    match ty {
        RtlType::UnpackedArray { elem, dims } => {
            let mut acc = total_type_bits(elem)?;
            for &(l, r) in dims {
                let len = u64::try_from(l.abs_diff(r).checked_add(1)?).ok()?;
                acc = acc.checked_mul(len)?;
            }
            Some(acc)
        }
        RtlType::UnpackedStruct { is_union, fields, .. } => {
            if *is_union {
                let mut mx = 0u64;
                for (_, ft) in fields {
                    mx = mx.max(total_type_bits(ft)?);
                }
                Some(mx)
            } else {
                let mut sum = 0u64;
                for (_, ft) in fields {
                    sum = sum.checked_add(total_type_bits(ft)?)?;
                }
                Some(sum)
            }
        }
        _ => None,
    }
}

#[doc(hidden)]
pub fn cval_nonneg_u32(cv: &CVal, max_val: u32) -> Option<u32> {
    let v = cv.to_i128()?;
    let u = u32::try_from(v).ok()?;
    (u <= max_val).then_some(u)
}

pub(crate) fn cval_pos_u32(cv: &CVal, max_val: u32) -> Option<u32> {
    cval_nonneg_u32(cv, max_val).filter(|&u| u > 0)
}

pub(super) fn types_assignment_compatible(lhs: &RtlType, rhs: &RtlType) -> bool {
    if lhs.is_packed() && rhs.is_packed() {
        return true;
    }
    match (lhs, rhs) {
        (RtlType::UnpackedArray { elem: le, dims: ld }, RtlType::UnpackedArray { elem: re, dims: rd }) => {
            ld.len() == rd.len()
                && ld.iter().zip(rd.iter()).all(|(&(l1, r1), &(l2, r2))| l1.abs_diff(r1) == l2.abs_diff(r2))
                && (!le.is_packed() || le.bit_width() == re.bit_width())
                && types_assignment_compatible(le, re)
        }
        (
            RtlType::UnpackedStruct { name: ln, is_union: lu, fields: lf, .. },
            RtlType::UnpackedStruct { name: rn, is_union: ru, fields: rf, .. },
        ) => {
            lu == ru
                && lf.len() == rf.len()
                && (ln == rn || (ln.is_none() && rn.is_none()))
                && lf.iter().zip(rf.iter()).all(|((na, ta), (nb, tb))| na == nb && types_assignment_compatible(ta, tb))
        }
        (
            RtlType::TaggedUnion { name: ln, packed: lp, fields: lf, .. },
            RtlType::TaggedUnion { name: rn, packed: rp, fields: rf, .. },
        ) => {
            lp == rp
                && lf.len() == rf.len()
                && (ln == rn || (ln.is_none() && rn.is_none()))
                && lf.iter().zip(rf.iter()).all(|((na, ta), (nb, tb))| na == nb && types_assignment_compatible(ta, tb))
        }
        (RtlType::Void, RtlType::Void) => true,
        _ => false,
    }
}

pub(super) fn query_type_bounds(ty: &RtlType, packed_1d: Option<(i128, i128)>, dim_num: usize) -> Option<(i128, i128)> {
    let idx = dim_num.saturating_sub(1);
    match ty {
        RtlType::UnpackedArray { elem, dims } => {
            if idx < dims.len() {
                Some(dims[idx])
            } else {
                query_type_bounds(elem, None, dim_num - dims.len())
            }
        }
        RtlType::PackedArray { elem, left, right, .. } => {
            if idx == 0 {
                Some((*left, *right))
            } else {
                query_type_bounds(elem, None, dim_num - 1)
            }
        }
        _ if ty.is_packed() && idx == 0 => Some(packed_1d.unwrap_or(((ty.bit_width()? as i128) - 1, 0))),
        _ => None,
    }
}

pub(super) fn eval_countbits(cv: &CVal, ctrls: &[BitState]) -> CVal {
    let mut want_zero = false;
    let mut want_one = false;
    let mut want_x = false;
    let mut want_z = false;
    for &b in ctrls {
        match b {
            BitState::Zero => want_zero = true,
            BitState::One => want_one = true,
            BitState::X => want_x = true,
            BitState::Z => want_z = true,
        }
    }
    let w = cv.w.max(1);
    let mut count = 0i128;
    for i in 0..w {
        let hit = match cv.bit_state(i) {
            BitState::Zero => want_zero,
            BitState::One => want_one,
            BitState::X => want_x,
            BitState::Z => want_z,
        };
        if hit {
            count += 1;
        }
    }
    CVal::new(32, true, count)
}

pub(super) fn eval_bit_sysfunc(func: SysFunc, cv: &CVal) -> CVal {
    let w = cv.w.max(1);
    match func {
        SysFunc::IsUnknown => CVal::bool(!cv.known()),
        SysFunc::CountOnes => {
            let mut ones = 0i128;
            for i in 0..w {
                if cv.bit_state(i) == BitState::One {
                    ones += 1;
                }
            }
            CVal::new(32, true, ones)
        }
        SysFunc::OneHot => {
            let mut ones = 0u32;
            for i in 0..w {
                if cv.bit_state(i) == BitState::One {
                    ones += 1;
                }
            }
            CVal::bool(ones == 1)
        }
        SysFunc::OneHot0 => {
            let mut ones = 0u32;
            for i in 0..w {
                if cv.bit_state(i) == BitState::One {
                    ones += 1;
                }
            }
            CVal::bool(ones <= 1)
        }
        _ => CVal::new(32, true, 0),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn u8_ty() -> RtlType {
        RtlType::Integral { width: 8, signed: false, four_state: false }
    }

    #[test]
    fn arena_subexpr_walkers_cover_all_child_bearing_variants() {
        let mut arena = ExprArena::new();
        let loc = Loc::default();
        let ty = u8_ty();

        // Build distinct LocalId leaves so we can verify every child-bearing variant is reached in order.
        let mut next_local = 0u32;
        let mut mk_leaf = |a: &mut ExprArena| -> (LocalId, ExprId) {
            let lid = LocalId(next_local);
            next_local += 1;
            let eid = a.alloc(ExprKind::Local(lid), ty.clone(), None, loc);
            (lid, eid)
        };

        let (_, l0) = mk_leaf(&mut arena);
        let (_, l1) = mk_leaf(&mut arena);
        let (_, l2) = mk_leaf(&mut arena);
        let (_, l3) = mk_leaf(&mut arena);
        let (_, l4) = mk_leaf(&mut arena);
        let (_, l5) = mk_leaf(&mut arena);
        let (_, l6) = mk_leaf(&mut arena);
        let (_, l7) = mk_leaf(&mut arena);
        let (_, l8) = mk_leaf(&mut arena);
        let (_, l9) = mk_leaf(&mut arena);
        let (_, l10) = mk_leaf(&mut arena);
        let (_, l11) = mk_leaf(&mut arena);
        let (_, l12) = mk_leaf(&mut arena);
        let (_, l13) = mk_leaf(&mut arena);
        let (_, l14) = mk_leaf(&mut arena);
        let (_, l15) = mk_leaf(&mut arena);
        let (_, l16) = mk_leaf(&mut arena);
        let (_, l17) = mk_leaf(&mut arena);
        let (_, l18) = mk_leaf(&mut arena);
        let (_, l19) = mk_leaf(&mut arena);
        let (_, l20) = mk_leaf(&mut arena);
        let (_, l21) = mk_leaf(&mut arena);

        // Leaf kinds that have no children.
        let sym = arena.alloc(ExprKind::Symbol(SymbolId(0)), ty.clone(), None, loc);
        let cst = arena.alloc(ExprKind::Const(CVal::new(8, false, 1)), ty.clone(), None, loc);
        let unbased = arena.alloc(ExprKind::UnbasedUnsized(BitState::One), ty.clone(), None, loc);

        // Single-child variants chained around leaves.
        let unary = arena.alloc(ExprKind::Unary { op: UnaryOp::BitNot, arg: l0 }, ty.clone(), None, loc);
        let rep = arena.alloc(ExprKind::Replicate { count: 2, expr: unary }, ty.clone(), None, loc);
        let mem = arena.alloc(
            ExprKind::Member { base: rep, field: "f".into(), packed_slice: Some((0, 8)) },
            ty.clone(),
            None,
            loc,
        );
        let part = arena.alloc(
            ExprKind::PartSelect { base: mem, msb: 7, lsb: 0, bounds: (7, 0), elem_width: 1 },
            ty.clone(),
            None,
            loc,
        );
        let resize = arena.alloc(ExprKind::Resize { arg: part, width: 8, signed: false }, ty.clone(), None, loc);
        let cast_s = arena.alloc(ExprKind::CastSign { arg: resize, signed: true }, ty.clone(), None, loc);
        let cast_4 = arena.alloc(ExprKind::CastFourState { arg: cast_s, four_state: true }, ty.clone(), None, loc);

        // Two-child variants.
        let bin = arena.alloc(ExprKind::Binary { op: BinaryOp::Add, lhs: l1, rhs: l2 }, ty.clone(), None, loc);
        let bit_sel = arena.alloc(
            ExprKind::BitSelect { base: l3, index: l4, bounds: (7, 0), elem_width: 1 },
            ty.clone(),
            None,
            loc,
        );
        let idx_part = arena.alloc(
            ExprKind::IndexedPartSelect {
                base: l5,
                base_idx: l6,
                width: 4,
                ascending: true,
                bounds: (7, 0),
                elem_width: 1,
            },
            ty.clone(),
            None,
            loc,
        );
        let arr_idx = arena.alloc(ExprKind::ArrayIndex { base: l7, index: l8, dim: (0, 3) }, ty.clone(), None, loc);

        // Three-child / variadic / optional-child variants.
        let cond = arena.alloc(ExprKind::Cond { cond: l9, then_val: l10, else_val: l11 }, ty.clone(), None, loc);
        let inside = arena.alloc(
            ExprKind::Inside { expr: l12, items: vec![InsideItem::Single(l13), InsideItem::Range(l14, l15)] },
            ty.clone(),
            None,
            loc,
        );
        let syscall =
            arena.alloc(ExprKind::SysCall { func: SysFunc::IsUnknown, args: vec![l16] }, ty.clone(), None, loc);
        let sampled = arena.alloc(
            ExprKind::Sampled {
                kind: SampledKind::Past,
                expr: l17,
                depth: 1,
                gate: Some(l18),
                clock: Some(l19),
                clock_posedge: Some(true),
            },
            ty.clone(),
            None,
            loc,
        );
        let fcall = arena.alloc(
            ExprKind::FuncCall {
                callee: (0, NodeId(0)),
                callee_inst: None,
                callee_scope_prefix: String::new(),
                name: "fn_x".into(),
                args: vec![l20],
            },
            ty.clone(),
            None,
            loc,
        );
        let pat = arena.alloc(ExprKind::AssignPattern(vec![(None, l21)]), ty.clone(), None, loc);
        let tagged = arena.alloc(
            ExprKind::Tagged { member: "Some".into(), tag_index: 1, value: Some(pat) },
            ty.clone(),
            None,
            loc,
        );
        let matches_e = arena.alloc(
            ExprKind::Matches { expr: fcall, tagged_member: Some("Some".into()), guard: Some(tagged) },
            ty.clone(),
            None,
            loc,
        );

        let root = arena.alloc(
            ExprKind::Concat(vec![
                sym, cst, unbased, cast_4, bin, bit_sel, idx_part, arr_idx, cond, inside, syscall, sampled, matches_e,
            ]),
            ty,
            None,
            loc,
        );

        let mut seen_locals = Vec::new();
        arena.visit_subexprs(root, |e| {
            if let ExprKind::Local(lid) = e.kind {
                seen_locals.push(lid.0);
            }
        });
        assert_eq!(seen_locals, (0..=21).collect::<Vec<u32>>());

        let found_sys = arena.find_subexpr(root, |e| {
            matches!(e.kind, ExprKind::SysCall { func: SysFunc::IsUnknown, .. }).then_some(e.id)
        });
        assert_eq!(found_sys, Some(syscall));

        assert!(arena.any_subexpr(root, |e| matches!(e.kind, ExprKind::Local(LocalId(19)))));
        assert!(!arena.any_subexpr(root, |e| matches!(e.kind, ExprKind::Local(LocalId(99)))));
    }

    #[test]
    fn shared_dag_traversal_visits_each_node_once() {
        let mut arena = ExprArena::new();
        let loc = Loc::default();
        let ty = u8_ty();

        // 40-level diamond DAG has 2^40 paths but only 41 unique nodes.
        let leaf = arena.alloc(ExprKind::Local(LocalId(7)), ty.clone(), None, loc);
        let mut cur = leaf;
        for _ in 0..40 {
            cur = arena.alloc(ExprKind::Binary { op: BinaryOp::Add, lhs: cur, rhs: cur }, ty.clone(), None, loc);
        }

        let mut count = 0usize;
        arena.visit_subexprs(cur, |_| count += 1);
        assert_eq!(count, 41);
        assert!(arena.any_subexpr(cur, |e| matches!(e.kind, ExprKind::Local(LocalId(7)))));
        assert!(!arena.any_subexpr(cur, |e| matches!(e.kind, ExprKind::Local(LocalId(99)))));
    }

    #[test]
    fn arena_packed_bounds_and_cval_signed_unsigned_indices() {
        let mut arena = ExprArena::new();
        let loc = Loc::default();
        let ty = u8_ty();

        let id0 = arena.alloc(ExprKind::Const(CVal::new(8, false, 0xA5)), ty.clone(), None, loc);
        arena.set_packed_bounds(id0, (3, -4));
        assert_eq!(arena.packed_bounds(id0), Some((3, -4)));

        let id1 = arena.alloc(ExprKind::Const(CVal::new(8, false, 0x5A)), ty.clone(), None, loc);
        arena.set_packed_bounds(id1, (-4, 3));
        assert_eq!(arena.packed_bounds(id1), Some((-4, 3)));

        // Truncation must drop rolled-back bounds so re-allocated IDs never inherit stale ranges.
        arena.truncate(1);
        assert_eq!(arena.packed_bounds(id0), Some((3, -4)));
        assert_eq!(arena.packed_bounds(id1), None);
        let id1_new = arena.alloc(ExprKind::Const(CVal::new(8, false, 0)), ty, None, loc);
        assert_eq!(id1_new, id1);
        assert_eq!(arena.packed_bounds(id1_new), None);

        // Signed negative vs unsigned positive index conversion (IEEE 1800-2023 §11.5.1).
        assert_eq!(CVal::parse_literal("-1").unwrap().to_i128(), Some(-1));
        assert_eq!(CVal::parse_literal("32'shffff_ffff").unwrap().to_i128(), Some(-1));
        assert_eq!(CVal::parse_literal("4'shf").unwrap().to_i128(), Some(-1));
        assert_eq!(CVal::parse_literal("64'shffff_ffff_ffff_ffff").unwrap().to_i128(), Some(-1));
        assert_eq!(CVal::parse_literal("4'hf").unwrap().to_i128(), Some(15));
        assert_eq!(CVal::parse_literal("32'hffff_ffff").unwrap().to_i128(), Some(4_294_967_295));
        assert_eq!(CVal::parse_literal("128'hffff_ffff_ffff_ffff_ffff_ffff_ffff_ffff").unwrap().to_i128(), None);
        assert_eq!(CVal::all_x(4, true).to_i128(), None);
    }
}
