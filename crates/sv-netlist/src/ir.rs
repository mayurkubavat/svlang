//! Format-neutral, word-level RTL netlist IR.
//!
//! This module defines the data structures at the boundary between SystemVerilog
//! front-end elaboration and downstream formal verification, synthesis,
//! equivalence-checking, and lint consumers.
//!
//! Structural invariants of [`Netlist`]:
//! - [`Netlist::values`] is topologically ordered. Every [`ValueKind::Op`] node
//!   appears strictly after all operand [`ValueId`]s in `args`. Every
//!   [`ValueKind::MemRead`] node appears strictly after its `addr` and after any
//!   combinational [`MemWritePort`] (`clock.is_none()`) on the same [`Memory`].
//!   Every [`ValueKind::Sampled`] node appears strictly after `expr` except when
//!   `kind == SampledKind::Past` and `depth > 0`, which acts as a sequential state
//!   boundary.
//! - Four-state `x` and `z` bits are preserved in [`sv_semantic::CVal`] constants and
//!   [`ValueNode::four_state`] metadata rather than coerced to `0`.
//! - Asynchronous resets ([`AsyncReset`]) and constant initial values
//!   ([`State::init`] and [`Memory::init`]) remain structural metadata separate
//!   from [`State::next`].
//! - Sampled-value functions (`$past`, `$rose`, `$fell`, `$stable`, `$changed`,
//!   `$sampled`) remain explicit [`SampledNode`] entries with their resolved clock
//!   and enable gate.

use sv_semantic::{BoundProperty, CVal, ExprArena, ExprId, Loc, SampledKind, SymbolId};

/// Dense zero-based identifier indexing [`Netlist::values`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct ValueId(
    /// Index into [`Netlist::values`] (`0 .. values.len() as u32`).
    pub u32,
);

/// Dense zero-based identifier indexing [`Netlist::states`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct StateId(
    /// Index into [`Netlist::states`] (`0 .. states.len() as u32`).
    pub u32,
);

/// Dense zero-based identifier indexing [`Netlist::memories`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct MemId(
    /// Index into [`Netlist::memories`] (`0 .. memories.len() as u32`).
    pub u32,
);

/// Active clock edge polarity on a [`State`], [`MemWritePort`], [`SampledNode`], or [`Check`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum Edge {
    /// Rising edge (`0` to `1` transition on the 1-bit clock signal).
    Posedge,
    /// Falling edge (`1` to `0` transition on the 1-bit clock signal).
    Negedge,
    /// Either rising or falling edge (`@(edge clk)`).
    AnyEdge,
}

/// IEEE 1800-2023 §12.4.2 / §12.5.3 decision modifier on an `if` or `case` statement.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Hash)]
pub enum DecisionModifier {
    /// No explicit decision modifier.
    #[default]
    None,
    /// `unique if` or `unique case` (exactly one branch must match).
    Unique,
    /// `unique0 if` or `unique0 case` (at most one branch may match).
    Unique0,
    /// `priority if` or `priority case` (at least one branch must match).
    Priority,
}

impl DecisionModifier {
    /// Returns the SystemVerilog keyword (`"unique"`, `"unique0"`, `"priority"`), or `""` for [`Self::None`].
    pub const fn as_str(self) -> &'static str {
        match self {
            DecisionModifier::None => "",
            DecisionModifier::Unique => "unique",
            DecisionModifier::Unique0 => "unique0",
            DecisionModifier::Priority => "priority",
        }
    }
}

/// Source construct that produced a procedural [`BranchMux`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum BranchOrigin {
    /// Procedural `if (...) ... [else ...]` statement.
    If,
    /// Procedural `case` / `casez` / `casex` / `case inside` statement.
    Case,
}

impl BranchOrigin {
    /// Returns `"if"` or `"case"`.
    pub const fn as_str(self) -> &'static str {
        match self {
            BranchOrigin::If => "if",
            BranchOrigin::Case => "case",
        }
    }
}

/// How procedural branch merges (`if` / `case`) and conditional muxes treat unknown (`X`/`Z`) selectors.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Hash)]
pub enum BranchXMode {
    /// IEEE 1800-2023 optimistic procedural execution: `X`/`Z` condition takes the `else` branch.
    #[default]
    IeeeOptimistic,
    /// Exact bitwise 4-state T-merge: `0/0 -> 0`, `1/1 -> 1`, else `X` when the selector is `X`/`Z`.
    TMerge,
    /// Conservative X-merge: any unknown selector produces all-`X` on the target bits.
    XMerge,
}

/// Initialization policy for uninitialized 2-state variables (`bit`, `byte`, `int`, etc.).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Hash)]
pub enum TwoStateInitPolicy {
    /// IEEE 1800-2023 §6.8 Table 6-7 default: uninitialized 2-state variables start at `0`.
    #[default]
    IeeeZero,
    /// Hardware power-on model: uninitialized 2-state registers start with an unconstrained
    /// 2-state value (`init == None`), while never holding `X`.
    HardwareFree,
}

/// Metadata distinguishing a procedural branch [`NetOp::Mux`] (`if` / `case`) from a
/// ternary expression [`NetOp::Mux`] (`c ? a : b`), preserving its IEEE 1800 [`DecisionModifier`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct BranchMux {
    /// The [`ValueId`] of the `NetOp::Mux` node in [`Netlist::values`].
    pub value: ValueId,
    /// Whether this mux originated from an `if` or `case` statement.
    pub origin: BranchOrigin,
    /// IEEE 1800 decision modifier (`unique`, `unique0`, `priority`, or `None`).
    pub modifier: DecisionModifier,
    /// Source location of the branch condition or case selector.
    pub loc: Loc,
}

/// An uninitialized sequential state element in [`XSourceManifest::uninit_states`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct UninitStateSource {
    /// Index into [`Netlist::states`].
    pub state: StateId,
    /// Hierarchical register or latch name.
    pub name: String,
    /// Bit width (`>= 1`).
    pub width: u32,
    /// `true` when declared with a 4-state type.
    pub four_state: bool,
    /// `true` for a level-sensitive latch (`State::latch_enable.is_some()`).
    pub is_latch: bool,
    /// Source location of the sequential driver.
    pub loc: Loc,
}

/// A constant value carrying `x` or `z` bits in [`XSourceManifest::x_const_inputs`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct XConstSource {
    /// Index into [`Netlist::values`] (`ValueKind::Const`).
    pub value: ValueId,
    /// Bit width (`>= 1`).
    pub width: u32,
    /// Number of `x` bits in the constant.
    pub x_bits: u32,
    /// Number of `z` bits in the constant.
    pub z_bits: u32,
    /// Source location of the constant expression.
    pub loc: Loc,
}

/// A plain undriven signal bit-slice in [`XSourceManifest::undriven_inputs`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct UndrivenXSource {
    /// Index into [`Netlist::undriven`].
    pub undriven_idx: usize,
    /// Index into [`Netlist::values`] (`ValueKind::Undriven`).
    pub value: ValueId,
    /// Hierarchical signal path (`"top.w"`).
    pub signal: String,
    /// Inclusive physical MSB bit offset (`0`-based).
    pub hi: u32,
    /// Inclusive physical LSB bit offset (`0`-based).
    pub lo: u32,
    /// Source location of the undriven signal declaration.
    pub loc: Loc,
}

/// Structured manifest of all X/Z sources in a [`Netlist`], eliminating fragile name-pattern matching
/// in downstream formal and X-propagation tools.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct XSourceManifest {
    /// Sequential flip-flops and latches with no known initial value (`init.is_none()` or unknown bits).
    pub uninit_states: Vec<UninitStateSource>,
    /// Reachable [`ValueKind::Const`] nodes containing one or more `x` or `z` bits.
    pub x_const_inputs: Vec<XConstSource>,
    /// Plain undriven slices (`FreeKind::Undriven`) in [`Netlist::undriven`].
    pub undriven_inputs: Vec<UndrivenXSource>,
}

impl XSourceManifest {
    /// Returns `true` when there are no uninitialized states, X/Z constants, or plain undriven slices.
    pub fn is_empty(&self) -> bool {
        self.uninit_states.is_empty() && self.x_const_inputs.is_empty() && self.undriven_inputs.is_empty()
    }
}

impl Edge {
    /// Returns the SystemVerilog keyword (`"posedge"`, `"negedge"`, or `"edge"`).
    pub const fn as_str(self) -> &'static str {
        match self {
            Edge::Posedge => "posedge",
            Edge::Negedge => "negedge",
            Edge::AnyEdge => "edge",
        }
    }
}

/// Clock signal, active edge, and optional `iff` gating governing a sequential element or sampled check.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub struct ClockSpec {
    /// 1-bit clock value in [`Netlist::values`]. Multi-bit edge expressions extract LSB bit `0`.
    pub signal: ValueId,
    /// Active clock edge polarity.
    pub edge: Edge,
    /// Optional 1-bit gating condition (`@(posedge clk iff en)`).
    pub iff: Option<ValueId>,
}

impl ClockSpec {
    /// Constructs an ungated [`ClockSpec`] (`iff: None`).
    pub const fn simple(signal: ValueId, edge: Edge) -> Self {
        Self { signal, edge, iff: None }
    }
}

/// Asynchronous reset specification on a flip-flop [`State`] element.
///
/// `State::next` holds only the synchronous datapath expression. `AsyncReset` is
/// kept separate so consumers can model asynchronous preemption directly or convert
/// it to synchronous logic according to their target semantics.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub struct AsyncReset {
    /// 1-bit reset signal in [`Netlist::values`].
    pub signal: ValueId,
    /// `true` for active-high (`posedge rst` with `if (rst)`), `false` for active-low (`negedge rst_n` with `if (!rst_n)`).
    pub active_high: bool,
    /// Value of width `State::width` loaded asynchronously while reset is asserted.
    pub value: ValueId,
}

/// Word-level combinational operator in [`ValueKind::Op`].
///
/// Every `NetOp` specifies its exact `args` arity, operand width requirements, and
/// result width and signedness invariants. Physical bit positions are always
/// `0`-based from the least-significant bit (`0 <= lo <= hi < width`).
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum NetOp {
    /// Modular addition `args[0] + args[1]`.
    /// Arity: `2`. Both operands and the result have identical width `W`, wrapping modulo `2^W`.
    /// Any `x`/`z` bit in either operand makes the entire `W`-bit result `all_x`.
    Add,
    /// Modular subtraction `args[0] - args[1]`.
    /// Arity: `2`. Both operands and the result have identical width `W`, wrapping modulo `2^W`.
    /// Any `x`/`z` bit in either operand makes the entire `W`-bit result `all_x`.
    Sub,
    /// Modular multiplication `args[0] * args[1]`.
    /// Arity: `2`. Both operands and the result have identical width `W` (low `W` product bits).
    /// Any `x`/`z` bit in either operand makes the entire `W`-bit result `all_x`.
    Mul,
    /// Unsigned integer division `args[0] / args[1]` truncating toward zero.
    /// Arity: `2`. Both operands and the result have width `W`.
    /// Division by `0` or any `x`/`z` bit yields `all_x` in 4-state mode (`0` when coerced to 2-state).
    UDiv,
    /// Signed two's-complement division `args[0] / args[1]` truncating toward zero.
    /// Arity: `2`. Both operands and the result have width `W`.
    /// Division by `0` yields `all_x` in 4-state mode; `INT_MIN / -1` wraps to `INT_MIN` modulo `2^W`.
    SDiv,
    /// Unsigned remainder `args[0] % args[1]`.
    /// Arity: `2`. Both operands and the result have width `W`.
    /// Modulo by `0` or any `x`/`z` bit yields `all_x` in 4-state mode.
    UMod,
    /// Signed two's-complement remainder `args[0] % args[1]` (sign follows dividend `args[0]`).
    /// Arity: `2`. Both operands and the result have width `W`.
    /// Modulo by `0` or any `x`/`z` bit yields `all_x` in 4-state mode.
    SMod,
    /// Integer exponentiation `args[0] ** args[1]` (emitted only when `args[1]` is constant or folded).
    /// Arity: `2`. `args[0]` and the result have width `W`; `args[1]` has its self-determined width.
    Pow,
    /// Bitwise AND `args[0] & args[1]` (`0 & x == 0`).
    /// Arity: `2`. Both operands and the result have identical width `W`.
    And,
    /// Bitwise inclusive OR `args[0] | args[1]` (`1 | x == 1`).
    /// Arity: `2`. Both operands and the result have identical width `W`.
    Or,
    /// Bitwise exclusive OR `args[0] ^ args[1]`.
    /// Arity: `2`. Both operands and the result have identical width `W`.
    Xor,
    /// Bitwise exclusive NOR `args[0] ~^ args[1]`.
    /// Arity: `2`. Both operands and the result have identical width `W`.
    Xnor,
    /// Bitwise complement `~args[0]`.
    /// Arity: `1`. Operand and result have identical width `W`.
    Not,
    /// Two's-complement negation `-args[0]` modulo `2^W`.
    /// Arity: `1`. Operand and result have identical width `W`.
    Neg,
    /// Reduction AND `&args[0]`.
    /// Arity: `1`. Operand has width `>= 1`; result is `1`-bit unsigned (`0` if any bit is `0`).
    RedAnd,
    /// Reduction OR `|args[0]`.
    /// Arity: `1`. Operand has width `>= 1`; result is `1`-bit unsigned (`1` if any bit is `1`).
    RedOr,
    /// Reduction XOR `^args[0]`.
    /// Arity: `1`. Operand has width `>= 1`; result is `1`-bit unsigned.
    RedXor,
    /// Logical negation `!args[0]`.
    /// Arity: `1`. Operand has width `1` (booleanized prior to emission); result is `1`-bit unsigned.
    LogNot,
    /// Logical conjunction `args[0] && args[1]` (`0 && x == 0`).
    /// Arity: `2`. Both operands and the result are `1`-bit unsigned.
    LogAnd,
    /// Logical disjunction `args[0] || args[1]` (`1 || x == 1`).
    /// Arity: `2`. Both operands and the result are `1`-bit unsigned.
    LogOr,
    /// Logical left shift `args[0] << args[1]`, filling vacated low bits with `0`.
    /// Arity: `2`. `args[0]` and the result have width `W`; `args[1]` is treated as unsigned of any width `>= 1`.
    /// Shifts `>= W` produce `0`; unknown `x`/`z` bits in `args[1]` produce `all_x`.
    Shl,
    /// Logical right shift `args[0] >> args[1]`, filling vacated high bits with `0`.
    /// Arity: `2`. `args[0]` and the result have width `W`; `args[1]` is treated as unsigned of any width `>= 1`.
    /// Shifts `>= W` produce `0`; unknown `x`/`z` bits in `args[1]` produce `all_x`.
    LShr,
    /// Arithmetic right shift `args[0] >>> args[1]`, filling vacated high bits with sign bit `args[0][W - 1]`.
    /// Arity: `2`. `args[0]` and the result have width `W`; `args[1]` is treated as unsigned of any width `>= 1`.
    /// Shifts `>= W` replicate `args[0][W - 1]` across all `W` bits.
    AShr,
    /// Four-state logical equality `args[0] == args[1]`.
    /// Arity: `2`. Both operands have equal width `W`; result is `1`-bit unsigned (`1'bx` when ambiguous under `x`/`z`).
    Eq,
    /// Four-state logical inequality `args[0] != args[1]`.
    /// Arity: `2`. Both operands have equal width `W`; result is `1`-bit unsigned (`1'b1` if any known bit position differs).
    Neq,
    /// Exact 4-state case equality `args[0] === args[1]` comparing `0`, `1`, `x`, and `z` bit-for-bit.
    /// Arity: `2`. Both operands have equal width `W`; result is always 2-state `1`-bit unsigned (`four_state == false`).
    CaseEq,
    /// Exact 4-state case inequality `args[0] !== args[1]`.
    /// Arity: `2`. Both operands have equal width `W`; result is always 2-state `1`-bit unsigned (`four_state == false`).
    CaseNeq,
    /// Wildcard equality `args[0] ==? rhs` where `x` and `z` bits in `rhs` act as don't-cares.
    /// Arity: `1`. `args[0]` and `rhs` have equal width `W`; result is `1`-bit unsigned.
    WildEq {
        /// Constant right-hand pattern of width `args[0].width`.
        rhs: CVal,
    },
    /// Wildcard inequality `args[0] !=? rhs` where `x` and `z` bits in `rhs` act as don't-cares.
    /// Arity: `1`. `args[0]` and `rhs` have equal width `W`; result is `1`-bit unsigned.
    WildNeq {
        /// Constant right-hand pattern of width `args[0].width`.
        rhs: CVal,
    },
    /// Unsigned less-than `args[0] < args[1]`.
    /// Arity: `2`. Both operands have equal width `W`; result is `1`-bit unsigned.
    ULt,
    /// Signed two's-complement less-than `args[0] < args[1]`.
    /// Arity: `2`. Both operands have equal width `W`; result is `1`-bit unsigned.
    SLt,
    /// Unsigned less-than-or-equal `args[0] <= args[1]`.
    /// Arity: `2`. Both operands have equal width `W`; result is `1`-bit unsigned.
    ULe,
    /// Signed two's-complement less-than-or-equal `args[0] <= args[1]`.
    /// Arity: `2`. Both operands have equal width `W`; result is `1`-bit unsigned.
    SLe,
    /// Ternary multiplexer `args[0] ? args[1] : args[2]`.
    /// Arity: `3`. `args[0]` is `1`-bit; `args[1]`, `args[2]`, and the result have identical width `W`.
    /// When `args[0]` is `x`/`z`, resolves to `args[1]` if `args[1]` and `args[2]` are known and equal, else `all_x`.
    Mux,
    /// Bit concatenation `{args[0], args[1], ...}` ordered most-significant part first (`args[0]` at MSB, last arg at LSB `0`).
    /// Arity: `>= 1`. Result width equals the sum of operand widths.
    Concat,
    /// Constant physical bit-range extraction `args[0][hi : lo]`.
    /// Arity: `1`. Satisfies `0 <= lo <= hi < args[0].width`; result width is `hi - lo + 1`.
    /// Also used with `lo == 0 && hi == width - 1` when reinterpreting signedness without changing bit width.
    Slice {
        /// Inclusive physical MSB bit offset (`0`-based from LSB).
        hi: u32,
        /// Inclusive physical LSB bit offset (`0`-based from LSB).
        lo: u32,
    },
    /// Unsigned zero-extension of `args[0]` to `width` bits.
    /// Arity: `1`. Satisfies `width >= args[0].width`; result width equals `width`.
    ZeroExt {
        /// Target bit width (`>= args[0].width`).
        width: u32,
    },
    /// Two's-complement sign-extension of `args[0]` replicating `args[0][args[0].width - 1]` up to `width` bits.
    /// Arity: `1`. Satisfies `width >= args[0].width`; result width equals `width`.
    SignExt {
        /// Target bit width (`>= args[0].width`).
        width: u32,
    },
    /// Explicit 2-state / 4-state domain conversion (`bit'(x)` sets `four_state: false`, mapping `x`/`z` bits to `0`).
    /// Arity: `1`. Operand and result have identical width `W`.
    CastFourState {
        /// Target `four_state` flag (`false` maps unknown bits to `0`).
        four_state: bool,
    },
    /// Population count `$countones(args[0])` counting bits equal to `1` (`0`, `x`, and `z` bits are not counted).
    /// Arity: `1`. Result is `32`-bit signed 2-state (`s32.2`).
    CountOnes,
    /// One-hot check `$onehot(args[0])` (`true` iff exactly one bit is `1` and no unknown bits make count ambiguous).
    /// Arity: `1`. Result is `1`-bit unsigned 2-state (`u1.2`).
    OneHot,
    /// At-most-one-hot check `$onehot0(args[0])` (`true` iff at most one bit is `1`).
    /// Arity: `1`. Result is `1`-bit unsigned 2-state (`u1.2`).
    OneHot0,
    /// Unknown-bit detector `$isunknown(args[0])` (`1` iff any bit of `args[0]` is `x` or `z`).
    /// Arity: `1`. Result is `1`-bit unsigned 2-state (`u1.2`). Emitted only when [`LowerConfig::allow_four_state_ops`] is `true`.
    IsUnknown,
}

/// Kind of a [`ValueNode`] in [`Netlist::values`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum ValueKind {
    /// Primary top-level input port (indexes [`Netlist::inputs`]).
    Input(usize),
    /// Constant bit-vector with 4-state `x`/`z` bits preserved.
    Const(CVal),
    /// Current-state output of sequential element [`StateId`].
    StateOut(StateId),
    /// Word-level combinational operation.
    Op {
        /// Combinational operator.
        op: NetOp,
        /// Operand values in [`Netlist::values`].
        args: Vec<ValueId>,
    },
    /// Combinational read port on [`MemId`] at zero-based word offset `addr` (`sv_index - lo_idx`).
    ///
    /// Out-of-bounds or unknown `addr` values read `all_x` when `four_state == true` and `0`
    /// when `four_state == false` (guarded by explicit bounds muxing emitted by the lowerer).
    MemRead {
        /// Target memory array in [`Netlist::memories`].
        mem: MemId,
        /// Zero-based word offset (`0 .. depth - 1`).
        addr: ValueId,
    },
    /// Sampled-value expression output (indexes [`Netlist::sampled`]).
    Sampled(usize),
    /// Undriven bit-slice free value (indexes [`Netlist::undriven`]).
    Undriven(usize),
    /// 1-bit 2-state indicator evaluating to `1` on model steps where the given [`ClockSpec`]
    /// fires (including [`Edge::AnyEdge`] and optional [`ClockSpec::iff`] gating).
    ClockEdge(ClockSpec),
}

/// One typed word-level value in [`Netlist::values`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ValueNode {
    /// Dense ID (`values[id.0 as usize]`).
    pub id: ValueId,
    /// Bit width (`>= 1`).
    pub width: u32,
    /// Signedness metadata (`true` when two's-complement signed).
    pub signed: bool,
    /// `true` when capable of carrying 4-state (`x` or `z`) values.
    pub four_state: bool,
    /// Defining computation or leaf source.
    pub kind: ValueKind,
    /// Optional hierarchical signal name (`"top.u0.sum"`).
    pub name: Option<String>,
    /// Originating source location.
    pub loc: Loc,
}

/// Top-level input port (scalarized if declared as an aggregate struct or unpacked array).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct PortInput {
    /// Port name (`"clk"`, `"req.valid"`, or `"in_arr[0]"`).
    pub name: String,
    /// Bit width (`>= 1`).
    pub width: u32,
    /// Signedness.
    pub signed: bool,
    /// Four-state flag.
    pub four_state: bool,
    /// Corresponding [`ValueKind::Input`] node in [`Netlist::values`].
    pub value: ValueId,
    /// Declaration location.
    pub loc: Loc,
}

/// Top-level output port (scalarized if declared as an aggregate struct or unpacked array).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct PortOutput {
    /// Port name (`"q"`, `"resp.data"`, or `"out_arr[1]"`).
    pub name: String,
    /// Bit width (`>= 1`).
    pub width: u32,
    /// Signedness.
    pub signed: bool,
    /// Four-state flag.
    pub four_state: bool,
    /// Driven value in [`Netlist::values`].
    pub value: ValueId,
    /// Declaration location.
    pub loc: Loc,
}

/// Sequential edge-triggered flip-flop, level-sensitive latch, or model-step register in [`Netlist::states`].
///
/// Exactly one of the three storage modes holds:
/// - **Edge-triggered flip-flop**: `clock` is `Some(_)`, `latch_enable` is `None`, `model_step` is `false`.
///   On each active `clock` edge (when `async_reset` is not asserted), the state updates to `next`
///   sampled immediately before the clock edge. If `async_reset` is `Some(ar)` and
///   `ar.signal == ar.active_high`, the state asynchronously takes `ar.value`; `next`
///   contains only the synchronous branch without duplicating the asynchronous reset mux.
/// - **Level-sensitive latch**: `clock` is `None`, `latch_enable` is `Some(en)`, `model_step` is `false`.
///   While `en` is `1`, the latch is transparent and tracks `next`; while `en` is `0`, it holds `out`
///   (`next` also muxes `out` on the disabled paths).
/// - **Fine-grained model-step register**: `model_step` is `true`, `clock` is `None`, `latch_enable` is `None`.
///   Updates directly to `next` on every fine-grained model step (with optional `async_reset`).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct State {
    /// Dense state ID (`states[id.0 as usize]`).
    pub id: StateId,
    /// Hierarchical register or slice name (`"top.q"` or `"top.q[3:0]"`).
    pub name: String,
    /// Bit width (`>= 1`).
    pub width: u32,
    /// Signedness.
    pub signed: bool,
    /// Four-state flag.
    pub four_state: bool,
    /// Governing clock and active edge (`Some` for flip-flops, `None` for latches and `model_step` states).
    pub clock: Option<ClockSpec>,
    /// Optional asynchronous reset specification (`None` for purely synchronous flip-flops and latches).
    pub async_reset: Option<AsyncReset>,
    /// Transparent enable (`Some(en)` for `always_latch`, `None` for flip-flops and `model_step` states).
    pub latch_enable: Option<ValueId>,
    /// When `true`, updates directly to `next` on every fine-grained model step (`clock == None`, `latch_enable == None`).
    pub model_step: bool,
    /// Optional declaration or `initial`-block constant value.
    pub init: Option<CVal>,
    /// Synchronous next-state (or latched data) value in [`Netlist::values`] of width `width`.
    pub next: ValueId,
    /// Current-state [`ValueKind::StateOut`] node in [`Netlist::values`] of width `width`.
    pub out: ValueId,
    /// Source location of the sequential driver.
    pub loc: Loc,
}

/// Write port on a [`Memory`] array.
///
/// `addr` uses zero-based physical word offsets (`0 .. depth - 1`, computed as
/// `sv_index - lo_idx`). Out-of-bounds or unknown `x`/`z` addresses force `enable`
/// to `2`-state `1'b0` so invalid indices never corrupt valid words.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct MemWritePort {
    /// Governing clock (`Some` for synchronous NBA writes; `None` if unclocked).
    pub clock: Option<ClockSpec>,
    /// Zero-based word offset (`0 .. depth - 1`).
    pub addr: ValueId,
    /// Word data to write (`width == mem.width`).
    pub data: ValueId,
    /// 1-bit write-enable condition incorporating path reachability and bounds checks.
    pub enable: ValueId,
    /// Source location of the write assignment.
    pub loc: Loc,
}

/// Word-level memory lowered from a module-internal 1-D unpacked array.
///
/// Word offsets are zero-based (`offset = sv_index - lo_idx`, so `lo_idx` maps to `0`
/// and `hi_idx` maps to `depth - 1` regardless of whether the SystemVerilog array was
/// declared `[0:D-1]` or `[D-1:0]`). Clocked write ports follow read-old-data NBA
/// semantics on active clock edges, and `writes` is ordered from earliest to latest
/// statement so later write ports win when two enabled ports target the same address
/// on the same clock edge.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Memory {
    /// Dense memory ID (`memories[id.0 as usize]`).
    pub id: MemId,
    /// Hierarchical array name (`"top.u_fifo.mem"`).
    pub name: String,
    /// Word bit width (`>= 1`).
    pub width: u32,
    /// Number of words (`hi_idx - lo_idx + 1 >= 1`).
    pub depth: u32,
    /// Minimum declared SystemVerilog index (`min(left, right)`).
    pub lo_idx: i128,
    /// Maximum declared SystemVerilog index (`max(left, right)`).
    pub hi_idx: i128,
    /// Word signedness.
    pub signed: bool,
    /// Word 4-state flag.
    pub four_state: bool,
    /// Constant initial word values `(zero_based_word_offset, value)` from declaration or `initial` blocks.
    pub init: Vec<(u32, CVal)>,
    /// Optional uniform default initial value applied to all words not overridden in [`Self::init`].
    pub default_init: Option<CVal>,
    /// Ordered write ports (last enabled port targeting the same address wins).
    pub writes: Vec<MemWritePort>,
    /// Declaration source location.
    pub loc: Loc,
}

/// Sampled-value function node (`$past`, `$rose`, `$fell`, `$stable`, `$changed`, `$sampled`).
///
/// Semantics across cycles:
/// - On each active edge of `clock`, when `gate` is `None` or evaluates to `1'b1`, `expr`
///   is sampled into a shift history of depth `depth`. When `gate` is `0`, the history holds
///   its previous values.
/// - Before `depth` active gated clock ticks have occurred (including cycle `0`), historical
///   samples default to `all_x` in 4-state interpretation (`0` in 2-state backends).
/// - Per IEEE 1800-2023 §16.9.3, `SampledKind::Rose` and `SampledKind::Fell` inspect **LSB bit `0`**
///   of `expr` (`expr[0]`), whereas `SampledKind::Stable` and `SampledKind::Changed` compare the
///   full width of `expr`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SampledNode {
    /// Sampled function kind.
    pub kind: SampledKind,
    /// Monitored value in [`Netlist::values`].
    pub expr: ValueId,
    /// Cycle lookback depth (`>= 1` for `$past`, `1` for `$rose`/`$fell`/`$stable`/`$changed`, `0` for `$sampled`).
    pub depth: u32,
    /// Resolved sampling clock (`Some` when inferred from enclosing clocked block, explicit clocking event, or `default clocking`).
    pub clock: Option<ClockSpec>,
    /// Optional 1-bit clock-enable gate (`$past(expr, depth, gate)`).
    pub gate: Option<ValueId>,
    /// Output [`ValueKind::Sampled`] node in [`Netlist::values`].
    pub out: ValueId,
    /// Source location.
    pub loc: Loc,
}

/// Verification directive kind on an immediate [`Check`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum CheckKind {
    /// Safety assertion (`enable` implies `expr` must hold).
    Assert,
    /// Environment assumption (`enable` implies `expr` is constrained to hold).
    Assume,
    /// Reachability cover target (`enable && expr` is reachable).
    Cover,
}

impl CheckKind {
    /// Returns the SystemVerilog keyword (`"assert"`, `"assume"`, or `"cover"`).
    pub const fn as_str(self) -> &'static str {
        match self {
            CheckKind::Assert => "assert",
            CheckKind::Assume => "assume",
            CheckKind::Cover => "cover",
        }
    }
}

/// Immediate procedural or module-level verification check (`assert`, `assume`, `cover`).
///
/// Evaluation rules:
/// - For [`CheckKind::Assert`] and [`CheckKind::Assume`], the obligation is `enable -> expr`
///   (vacuously satisfied when `enable` is `0`).
/// - For [`CheckKind::Cover`], the witness condition is `enable && expr`.
/// - When `clock` is `Some(clk)`, the check is evaluated on active edges of `clk` using
///   pre-update signal values; when `clock` is `None`, the check is combinational and must
///   hold in every step.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Check {
    /// Directive kind.
    pub kind: CheckKind,
    /// Unique hierarchical check name (`"top.u0.lbl"`, `"top._assert_1"`, `"top.a_loop_2"`),
    /// or `None` for manually constructed anonymous checks.
    pub label: Option<String>,
    /// `true` for immediate assertions (`assert (...)`), `false` if lowered from a concurrent assertion.
    pub immediate: bool,
    /// 1-bit path-condition enable reaching this check (`1'b1` when unconditional).
    pub enable: ValueId,
    /// 1-bit checked condition in [`Netlist::values`].
    pub expr: ValueId,
    /// Enclosing procedural clock when placed inside a clocked block (or task called from one).
    pub clock: Option<ClockSpec>,
    /// Source location.
    pub loc: Loc,
}

/// A liveness obligation over infinite traces, made from a property such as
/// `req |-> s_eventually gnt`.
///
/// `signal` is one bit. For an assertion (`assume == false`) a trace on which `signal` is true
/// at infinitely many clock ticks is a counterexample: the pass builds `signal` so that it
/// stays true from some tick on exactly when one attempt is never met. For an assumption
/// (`assume == true`) only traces on which `signal` is true at infinitely many ticks count
/// (a fairness constraint).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Liveness {
    /// The property's name ([`Netlist::property_names`], or the name given for a property
    /// bound from text).
    pub label: Option<String>,
    /// `true` for `assume` / `restrict`: a fairness constraint, not a target.
    pub assume: bool,
    /// The 1-bit value in [`Netlist::values`].
    pub signal: ValueId,
    /// The property's clock.
    pub clock: ClockSpec,
    /// When `true`, `signal` is already evaluated on every fine-grained model step (e.g.
    /// cross-clock SVA liveness monitors) and is emitted without extra clock-edge gating.
    pub raw_step: bool,
    /// Source location.
    pub loc: Loc,
}

/// How a [`UndrivenSlice`] is free.
///
/// The formal attributes `(* anyseq *)` and `(* anyconst *)` on a declaration
/// (as Yosys reads them) state the intent: any value on every step, or any value
/// chosen once and held for the whole trace.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Hash)]
pub enum FreeKind {
    /// Nothing drives it (no attribute): consumers usually make it a free input.
    #[default]
    Undriven,
    /// `(* anyseq *)`: an unconstrained value on every step.
    AnySeq,
    /// `(* anyconst *)`: an unconstrained value that never changes.
    AnyConst,
    /// A cut point ([`LowerConfig::cut_points`]): the signal's drivers are ignored and
    /// it is an unconstrained value on every step.
    Cut,
}

impl FreeKind {
    /// The attribute name (`"anyseq"`, `"anyconst"`), `"cut"` for a cut point, or `""` for a
    /// plain undriven slice.
    pub const fn as_str(self) -> &'static str {
        match self {
            FreeKind::Undriven => "",
            FreeKind::AnySeq => "anyseq",
            FreeKind::AnyConst => "anyconst",
            FreeKind::Cut => "cut",
        }
    }
}

/// Undriven physical bit-interval on an internal signal or output port.
///
/// Formal backends typically bind each `UndrivenSlice` to an unconstrained primary input,
/// while lint tools report undriven slices directly.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct UndrivenSlice {
    /// Hierarchical signal path (`"top.w"`).
    pub signal: String,
    /// Inclusive physical MSB bit offset (`0`-based).
    pub hi: u32,
    /// Inclusive physical LSB bit offset (`0`-based).
    pub lo: u32,
    /// Corresponding [`ValueKind::Undriven`] node in [`Netlist::values`].
    pub value: ValueId,
    /// Declaration location of `signal`.
    pub loc: Loc,
    /// Plain undriven, or free by a formal attribute.
    pub free: FreeKind,
}

/// Named hierarchical signal binding for waveform counterexample traces.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct TraceSignal {
    /// Full hierarchical path (`"top.u0.cnt"`).
    pub name: String,
    /// Bit width (`>= 1`).
    pub width: u32,
    /// Signedness.
    pub signed: bool,
    /// Four-state flag.
    pub four_state: bool,
    /// Value node in [`Netlist::values`].
    pub value: ValueId,
    /// Declaration location.
    pub loc: Loc,
}

/// Resolved tri-state bus slice metadata recorded for optional formal contention and
/// floating-bus assertion synthesis ([`Netlist::add_tristate_checks`]).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct TristateBus {
    /// Full hierarchical net or port path (`"top.bus"`).
    pub signal: String,
    /// Full bit width of `signal` (`>= 1`).
    pub full_width: u32,
    /// Inclusive physical MSB bit offset (`0`-based).
    pub hi: u32,
    /// Inclusive physical LSB bit offset (`0`-based).
    pub lo: u32,
    /// `1`-bit (`hi == lo`) or `(hi - lo + 1)`-bit mask indicating which bits have at least one active driver.
    pub any_enable: ValueId,
    /// Optional contention condition (`Some(v)` when `>= 2` drivers can overlap; nonzero iff `en_i && en_j && d_i != d_j`).
    pub conflict: Option<ValueId>,
    /// `true` when the net has a weak pull (`tri0`, `tri1`, `pullup`, or `pulldown`).
    pub has_pull: bool,
    /// `true` when this slice belongs to a top-level `inout` port.
    pub is_top_inout: bool,
    /// Source location of the resolved net/port.
    pub loc: Loc,
}

/// Lowered word-level RTL netlist and bound SVA properties for one elaborated top module.
#[derive(Clone, Debug)]
pub struct Netlist {
    /// Top module name.
    pub top: String,
    /// Source file table indexed by [`Loc::file`] (`files[0]` is `""`).
    pub files: Vec<String>,
    /// Topologically sorted word-level value DAG.
    pub values: Vec<ValueNode>,
    /// Primary top-level inputs.
    pub inputs: Vec<PortInput>,
    /// Primary top-level outputs.
    pub outputs: Vec<PortOutput>,
    /// Sequential flip-flops and latches.
    pub states: Vec<State>,
    /// Unpacked-array memories (expandable via [`Self::blast_memories`]).
    pub memories: Vec<Memory>,
    /// Sampled-value function nodes (`$past`, `$rose`, `$fell`, `$stable`, `$changed`, `$sampled`).
    pub sampled: Vec<SampledNode>,
    /// Immediate `assert`, `assume`, and `cover` checks with path-condition enables.
    pub checks: Vec<Check>,
    /// Undriven signal bit-slices.
    pub undriven: Vec<UndrivenSlice>,
    /// Named hierarchical signals for trace generation.
    pub traces: Vec<TraceSignal>,
    /// Resolved tri-state bus intervals for contention/floating formal checks.
    pub tristate_buses: Vec<TristateBus>,
    /// Expression arena backing [`Self::properties`].
    pub sva_arena: ExprArena,
    /// Bound concurrent SVA properties (`assert property`, `assume property`, `cover property`, `restrict property`).
    pub properties: Vec<BoundProperty>,
    /// Lowered [`ValueId`] for each boolean, clock, or reset [`ExprId`] in [`Self::sva_arena`] referenced by [`Self::properties`].
    pub prop_expr_values: Vec<Option<ValueId>>,
    /// Clock-qualified lowered [`ValueId`] overrides for [`Self::sva_arena`] expressions
    /// containing sampled-value calls (`$past`, `$rose`, `$fell`, `$stable`, `$changed`)
    /// evaluated under a specific [`ClockSpec`].
    pub prop_expr_values_clocked: Vec<(ExprId, Option<ClockSpec>, ValueId)>,
    /// For each property of [`Self::properties`] that stands in procedural code under a
    /// condition (`always @(posedge clk) if (en) assert property (...)`), the 1-bit path
    /// condition that reaches it: an attempt starts only at a clock tick where it is true
    /// (IEEE 1800-2023 §16.14.6). `None` for a property that is always reached.
    pub property_enables: Vec<Option<ValueId>>,
    /// The words of each read-only memory that [`Self::blast_memories`] turned into
    /// constants, named like the array's elements (`"top.tab[3]"`).
    pub table_words: Vec<TraceSignal>,
    /// Full hierarchical name of each property of [`Self::properties`] (`"top.u0.a_no_overflow"`,
    /// `"top.g[1].a_x"`). A property with no label is named `_assert_<n>`, `_assume_<n>`,
    /// `_cover_<n>` or `_restrict_<n>` in its instance, counted from 1 over the design.
    pub property_names: Vec<String>,
    /// For each property of [`Self::properties`], the [`Self::checks`] index that
    /// [`Self::compile_properties`] made for it (`None` until then, or when it is not in the
    /// compiled subset).
    pub property_checks: Vec<Option<usize>>,
    /// Liveness obligations that [`Self::compile_properties`] made from properties such as
    /// `req |-> s_eventually gnt`.
    pub liveness: Vec<Liveness>,
    /// For each property of [`Self::properties`], the [`Self::liveness`] index made for it.
    pub property_liveness: Vec<Option<usize>>,
    /// Sorted `(SymbolId, ValueId)` map for every elaborated packed/scalar symbol in the design.
    pub symbol_values: Vec<(SymbolId, ValueId)>,
    /// Sorted-by-`value` metadata for procedural `if` / `case` [`NetOp::Mux`] nodes (with
    /// [`BranchOrigin`] and [`DecisionModifier`]), distinguishing them from ternary `Mux` nodes.
    pub branch_muxes: Vec<BranchMux>,
    /// Structured manifest of uninitialized states, X/Z constants, and plain undriven slices.
    pub x_sources: XSourceManifest,
    /// Structured manifest of formal abstractions (cutpoints, black boxes, memory abstractions).
    pub abstractions: crate::abstraction::AbstractionManifest,
}

/// Policy for lowering 4-state `$isunknown(...)` ([`NetOp::IsUnknown`]) in two-state
/// formal models.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Hash)]
pub enum IsUnknownMode {
    /// Fail closed on any live `$isunknown(...)` (default library contract; use dual-rail
    /// lowering via [`crate::lower_dual_rail`] when exact 4-state X-detection is required).
    #[default]
    Reject,
    /// Preserve `$isunknown(...)` during netlist lowering so the formal back end can lower
    /// calls reachable only from SVA assertions, assumptions, covers, or liveness properties
    /// to constant `1'b0` in two-state mode (emitting a diagnostic note), while rejecting any
    /// `$isunknown(...)` feeding RTL datapath, state, memory, or outputs.
    SvaTwoStateKnown,
    /// Lower every `$isunknown(...)` to constant `1'b0` in two-state mode (including RTL
    /// datapath).
    AlwaysFalse,
}

/// Configuration controlling RTL netlist lowering.
#[derive(Clone, Debug)]
pub struct LowerConfig {
    /// Optional explicit top module name when multiple top modules exist.
    pub top: Option<String>,
    /// Maximum static loop unroll iterations per loop (`65_536` by default).
    pub max_loop_iters: usize,
    /// When `Some(max_depth)`, expands eligible memories with `depth <= max_depth` via [`Netlist::blast_memories`].
    pub blast_memories_up_to: Option<usize>,
    /// Optional total bit-count budget for [`Self::blast_memories_up_to`]: when `Some(max_bits)`,
    /// any memory whose total storage `depth.saturating_mul(width) > max_bits` is kept as an
    /// unblasted [`Memory`] array even if `depth <= max_depth`. `None` by default (unlimited bits).
    pub blast_memories_max_bits: Option<usize>,
    /// Named exclusions for [`Self::blast_memories_up_to`]: any memory whose hierarchical name
    /// matches an entry (exact match, dot-suffix such as `".u_fifo.mem"` or `"u_fifo.mem"`, or
    /// `*` glob) stays an unblasted [`Memory`] array so downstream passes (e.g. `abstract_memory`)
    /// can target it even when it is smaller than the blast thresholds. Empty by default.
    pub blast_memories_exclude: Vec<String>,
    /// When `false` (default, matching 2-state model checkers), rejects `$isunknown` and 4-state non-constant `casez`/`casex` items with [`LowerOutcome::Unsupported`].
    pub allow_four_state_ops: bool,
    /// Cut points, by full hierarchical path (`"top.u0.cnt"`): each named signal is
    /// disconnected from its drivers and becomes a free value on every step
    /// ([`FreeKind::Cut`] in [`Netlist::undriven`]). Everything that reads the signal sees
    /// the free value; its drivers (a register, an assign, an instance output) are still
    /// lowered but no longer reach it. This is an over-approximation: a property proved
    /// with cut points holds on the design, a counterexample may use values the design
    /// cannot produce. A path that names an aggregate cuts every packed part of it; a path
    /// that names no packed signal is an error.
    /// A cut register keeps its [`State`] in the netlist, with nothing reading it: a back end
    /// can drop the states named by a `Cut` slice.
    pub cut_points: Vec<String>,
    /// Black boxes by module name: every instance of a named module keeps its ports, and
    /// nothing inside it is lowered (its body, its child instances, its assertions). Its
    /// output ports are free values on every step ([`FreeKind::Cut`]); its input ports are
    /// still connected and read by nothing. Like a cut point this is an over-approximation.
    /// The module must still elaborate. A name that matches no instance is an error, and so
    /// is the top module.
    pub black_box_modules: Vec<String>,
    /// Black boxes by instance path (`"top.u_core.u_mem"`): as [`Self::black_box_modules`],
    /// for the named instances only.
    pub black_box_instances: Vec<String>,
    /// What to do with an immediate assertion in an `initial` block that is not a
    /// constant (a time-zero check of a signal, such as OpenTitan's `ASSERT_INIT_NET`).
    /// `false` (default) reports it as [`LowerOutcome::Unsupported`]; `true` leaves it
    /// out of the netlist, as formal tools that ignore `initial` blocks do. The design's
    /// behavior is the same either way: only that one check is not made. Constant
    /// assertions are decided at lowering in both settings.
    pub skip_initial_checks: bool,
    /// What `$isunknown(x)` is while [`Self::allow_four_state_ops`] is `false`. `false`
    /// (default) reports it as [`LowerOutcome::Unsupported`]; `true` lowers it as the
    /// constant 0, since a two-state model has no unknown value, as formal tools do. A
    /// check such as `assert (!$isunknown(x))` then always holds: it says nothing about
    /// the design. Ignored when `allow_four_state_ops` is `true`.
    pub isunknown_is_false: bool,
    /// Tri-state policy for lowering `$isunknown(x)` while [`Self::allow_four_state_ops`]
    /// is `false` ([`IsUnknownMode::Reject`], [`IsUnknownMode::SvaTwoStateKnown`], or
    /// [`IsUnknownMode::AlwaysFalse`]). Defaults to [`IsUnknownMode::Reject`]; when left at
    /// `Reject` and legacy [`Self::isunknown_is_false`] is `true`, [`Self::effective_isunknown_mode`]
    /// returns [`IsUnknownMode::AlwaysFalse`]. Ignored when `allow_four_state_ops` is `true`.
    pub isunknown_mode: IsUnknownMode,
    /// When `Some(min_width)`, replaces variable-by-variable `Mul`/`UDiv`/`SDiv`/`UMod`/`SMod`
    /// operations of width `>= min_width` with unconstrained [`FreeKind::Cut`] values (`-bbox_mul`).
    pub bbox_mul_width: Option<u32>,
    /// When `Some(min_words)`, abstracts unpacked-array memories with `depth >= min_words` by
    /// replacing their [`ValueKind::MemRead`] ports with unconstrained [`FreeKind::Cut`] values (`-bbox_a`).
    pub bbox_array_words: Option<usize>,
    /// When `Some(min_bits)`, abstracts unpacked-array memories whose total bit count
    /// `depth.saturating_mul(width) >= min_bits` by replacing their [`ValueKind::MemRead`] ports
    /// with unconstrained [`FreeKind::Cut`] values (parallel to [`Self::bbox_array_words`]). `None` by default.
    pub bbox_array_bits: Option<usize>,
    /// When `true`, synthesizes immediate safety assertions (`<net>._tri_contention`) checking that
    /// no two simultaneously enabled tri-state drivers drive opposing bit values (`!(en_i && en_j && d_i != d_j)`).
    pub tristate_contention_checks: bool,
    /// When `true`, synthesizes immediate safety assertions (`<net>._tri_floating`) checking that
    /// every non-pulled internal tri-state bus slice has at least one active driver (`&any_enable`).
    pub tristate_floating_checks: bool,
    /// How procedural `if` / `case` branch merges handle unknown (`X`/`Z`) selectors
    /// (default: [`BranchXMode::IeeeOptimistic`]).
    pub branch_x_mode: BranchXMode,
    /// Initialization policy for uninitialized 2-state variables
    /// (default: [`TwoStateInitPolicy::IeeeZero`], matching IEEE 1800-2023 §6.8 Table 6-7).
    pub two_state_init: TwoStateInitPolicy,
}

impl Default for LowerConfig {
    fn default() -> Self {
        Self {
            top: None,
            max_loop_iters: 65_536,
            blast_memories_up_to: None,
            blast_memories_max_bits: None,
            blast_memories_exclude: Vec::new(),
            allow_four_state_ops: false,
            cut_points: Vec::new(),
            black_box_modules: Vec::new(),
            black_box_instances: Vec::new(),
            skip_initial_checks: false,
            isunknown_is_false: false,
            isunknown_mode: IsUnknownMode::Reject,
            bbox_mul_width: None,
            bbox_array_words: None,
            bbox_array_bits: None,
            tristate_contention_checks: false,
            tristate_floating_checks: false,
            branch_x_mode: BranchXMode::IeeeOptimistic,
            two_state_init: TwoStateInitPolicy::IeeeZero,
        }
    }
}

impl LowerConfig {
    /// Effective `$isunknown` lowering policy, combining [`Self::isunknown_mode`] with
    /// legacy [`Self::isunknown_is_false`].
    #[must_use]
    pub const fn effective_isunknown_mode(&self) -> IsUnknownMode {
        match self.isunknown_mode {
            IsUnknownMode::Reject if self.isunknown_is_false => IsUnknownMode::AlwaysFalse,
            other => other,
        }
    }
}

/// Fail-closed diagnostic produced during RTL netlist lowering.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct NetlistDiag {
    /// Source location (`1`-based line and byte column).
    pub loc: Loc,
    /// Resolved source file path.
    pub file: String,
    /// Diagnostic message.
    pub message: String,
    /// `true` when the construct is legal SystemVerilog outside the supported synthesizable/formal RTL subset.
    pub unsupported: bool,
}

impl std::fmt::Display for NetlistDiag {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        let kind = if self.unsupported { "unsupported" } else { "error" };
        write!(f, "{}:{}:{}: {kind}: {}", self.file, self.loc.line, self.loc.column, self.message)
    }
}

/// Tri-state fail-closed result of [`crate::lower_design`] and [`crate::lower_trees`].
#[allow(clippy::large_enum_variant)]
#[derive(Clone, Debug)]
pub enum LowerOutcome {
    /// Lowering succeeded with zero errors or unsupported constructs.
    Lowered(Netlist),
    /// Design is legal SystemVerilog, but uses an unsupported construct (`$isunknown` in 2-state mode, switch-level gates, unbounded loop).
    Unsupported(Vec<NetlistDiag>),
    /// Design contains syntax, semantic, or RTL legality errors (undeclared identifier, overlapping bit drivers, combinational loop, mixed blocking/NBA clocked drivers).
    Error(Vec<NetlistDiag>),
}

impl LowerOutcome {
    /// Unwraps [`LowerOutcome::Lowered`], or panics with formatted diagnostics.
    ///
    /// # Panics
    ///
    /// Panics if `self` is [`LowerOutcome::Unsupported`] or [`LowerOutcome::Error`].
    pub fn unwrap_netlist(self) -> Netlist {
        match self {
            LowerOutcome::Lowered(n) => n,
            LowerOutcome::Unsupported(ds) | LowerOutcome::Error(ds) => {
                let text: Vec<String> = ds.iter().map(ToString::to_string).collect();
                panic!("expected Lowered netlist, got:\n{}", text.join("\n"));
            }
        }
    }

    /// Borrows diagnostics when `self` is [`LowerOutcome::Unsupported`] or [`LowerOutcome::Error`].
    pub fn diagnostics(&self) -> &[NetlistDiag] {
        match self {
            LowerOutcome::Lowered(_) => &[],
            LowerOutcome::Unsupported(d) | LowerOutcome::Error(d) => d,
        }
    }
}

impl Netlist {
    /// Borrows a [`ValueNode`] by [`ValueId`].
    ///
    /// # Panics
    ///
    /// Panics if `id.0 as usize >= self.values.len()`.
    #[inline]
    pub fn value(&self, id: ValueId) -> &ValueNode {
        &self.values[id.0 as usize]
    }

    /// Returns the lowered [`ValueId`] corresponding to `id` in [`Self::sva_arena`] when `id` is a
    /// boolean, clock, or reset expression referenced by [`Self::properties`].
    #[inline]
    pub fn prop_expr_value(&self, id: ExprId) -> Option<ValueId> {
        self.prop_expr_values.get(id.0 as usize).copied().flatten()
    }

    /// Returns the lowered [`ValueId`] corresponding to `id` under `clock`, checking
    /// [`Self::prop_expr_values_clocked`] before falling back to [`Self::prop_expr_values`].
    #[inline]
    pub fn prop_expr_value_for_clock(&self, id: ExprId, clock: Option<ClockSpec>) -> Option<ValueId> {
        self.prop_expr_values_clocked
            .iter()
            .find(|(e, c, _)| *e == id && *c == clock)
            .map(|(_, _, v)| *v)
            .or_else(|| self.prop_expr_value(id))
    }

    /// Looks up the lowered [`ValueId`] of an elaborated packed or scalar [`SymbolId`] via binary search.
    #[inline]
    pub fn symbol_value(&self, sym: SymbolId) -> Option<ValueId> {
        self.symbol_values.binary_search_by_key(&sym.0, |(s, _)| s.0).ok().map(|idx| self.symbol_values[idx].1)
    }

    /// Looks up procedural [`BranchMux`] metadata for `id` (`None` for ternary `Mux` or non-mux nodes).
    #[inline]
    pub fn branch_mux(&self, id: ValueId) -> Option<&BranchMux> {
        self.branch_muxes.binary_search_by_key(&id.0, |b| b.value.0).ok().map(|idx| &self.branch_muxes[idx])
    }

    /// Returns the structured [`XSourceManifest`] for this netlist.
    #[inline]
    pub fn x_source_manifest(&self) -> &XSourceManifest {
        &self.x_sources
    }

    /// Invokes `f` on every direct [`ValueId`] operand referenced by [`Self::value`]`(id)`.
    ///
    /// Leaf and state-boundary variants ([`ValueKind::Input`], [`ValueKind::Const`],
    /// [`ValueKind::StateOut`], [`ValueKind::Undriven`]) yield no operands.
    /// [`ValueKind::Op`] yields every argument in order, [`ValueKind::MemRead`] yields its
    /// `addr`, [`ValueKind::ClockEdge`] yields `signal` and optional `iff`, and
    /// [`ValueKind::Sampled`] yields `expr`, optional `gate`, and—when `include_sampled_clock`
    /// is `true`—its sampling clock `signal` and optional `iff`.
    pub fn for_each_value_operand(&self, id: ValueId, include_sampled_clock: bool, mut f: impl FnMut(ValueId)) {
        match &self.value(id).kind {
            ValueKind::Input(_) | ValueKind::Const(_) | ValueKind::StateOut(_) | ValueKind::Undriven(_) => {}
            ValueKind::Op { args, .. } => {
                for &a in args {
                    f(a);
                }
            }
            ValueKind::MemRead { addr, .. } => f(*addr),
            ValueKind::Sampled(si) => {
                if let Some(sn) = self.sampled.get(*si) {
                    f(sn.expr);
                    if let Some(gate) = sn.gate {
                        f(gate);
                    }
                    if include_sampled_clock {
                        if let Some(clk) = sn.clock {
                            f(clk.signal);
                            if let Some(iff) = clk.iff {
                                f(iff);
                            }
                        }
                    }
                }
            }
            ValueKind::ClockEdge(clk) => {
                f(clk.signal);
                if let Some(iff) = clk.iff {
                    f(iff);
                }
            }
        }
    }
}
