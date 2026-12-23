//! Arena-backed elaborated RTL design object model (IEEE 1800-2023 Clause 23).
//!
//! Produced alongside the flat hierarchy text lines during `sv_semantic::elaborate_full` /
//! `sv_semantic::elaborate_with_params`. Every elaborated module or interface instance gets
//! its own [`Instance`] and its own [`Symbol`]s (no instance sharing across separate
//! instantiations), and taken generate blocks (`if`/`case`/`for`) appear as lexical
//! scope prefixes (`g[0].x`) on [`Symbol::rel_path`] and [`Instance::rel_path`].

use std::collections::BTreeMap;

use sv_syntax::NodeId;

use crate::cval::CVal;
use crate::fx::FxMap;
use crate::loc::Loc;

/// Dense arena identifier for an elaborated [`Instance`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct InstanceId(pub u32);

/// Dense arena identifier for an elaborated [`Symbol`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct SymbolId(pub u32);

/// Port direction on a module, interface, modport, or subroutine port.
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub enum PortDir {
    /// `input`
    Input,
    /// `output`
    Output,
    /// `inout`
    Inout,
    /// `ref`
    Ref,
}

impl PortDir {
    /// Keyword spelling (`"input"`, `"output"`, `"inout"`, `"ref"`).
    pub fn as_str(self) -> &'static str {
        match self {
            PortDir::Input => "input",
            PortDir::Output => "output",
            PortDir::Inout => "inout",
            PortDir::Ref => "ref",
        }
    }
}

/// Kind of per-instance [`Symbol`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum SymbolKind {
    /// Module or interface port (`is_net` distinguishes `input wire` vs `output logic`).
    Port {
        /// Port direction.
        dir: PortDir,
        /// `true` when the internal port object is a net rather than a variable.
        is_net: bool,
    },
    /// Variable (`logic`, `reg`, `bit`, `int`, struct, unpacked array, ...).
    Var,
    /// Net (`wire`, `tri`, `uwire`, `supply0`, `supply1`, ...).
    Net {
        /// Net keyword (`"wire"`, `"tri"`, ...).
        net_type: String,
    },
    /// Value parameter or `localparam`.
    Param {
        /// `true` for `localparam` or body parameter when header `#(...)` exists.
        local: bool,
    },
    /// Elaborated `genvar` constant inside a generate loop iteration.
    Genvar,
}

/// One member of a packed `struct` or `union`, with its bit offset from bit 0 (LSB).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct PackedField {
    /// Member identifier.
    pub name: String,
    /// Lowest bit index in the enclosing packed aggregate (`0` = LSB).
    pub lo: u32,
    /// Bit width of this member.
    pub width: u32,
    /// Elaborated type of this member.
    pub ty: RtlType,
    /// Declared `[left:right]` range of a member that is a one-dimensional packed vector
    /// (`logic [23:16] m`), which bit and part selects on the member index against
    /// (IEEE 1800-2023 11.5.1). `None` for scalars and for members whose type has no single
    /// packed dimension of its own.
    pub bounds: Option<(i128, i128)>,
}

/// Optional member default initializer on an unpacked `struct` field (IEEE 1800-2023 §7.2.2).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct FieldDefault {
    /// CST `(tree, node)` of the member's default initializer expression.
    pub expr: (usize, NodeId),
    /// Pre-folded constant value when the member is packed and evaluated at elaboration time.
    pub cval: Option<CVal>,
}

/// Elaborated SystemVerilog data type for RTL binding, typing, and netlist lowering.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum RtlType {
    /// Scalar or packed-vector integer (`logic [7:0]`, `int`, `byte`, `bit`).
    Integral {
        /// Total bit width (`>= 1`).
        width: u32,
        /// Two's-complement signedness.
        signed: bool,
        /// `true` when 4-state (`logic`, `reg`, `integer`), `false` when 2-state (`bit`, `int`).
        four_state: bool,
    },
    /// `struct packed [signed] { ... }`.
    PackedStruct {
        /// Optional typedef name.
        name: Option<String>,
        /// Total packed bit width.
        width: u32,
        /// Whether the packed struct is `signed`.
        signed: bool,
        /// `true` if any member is 4-state (or default packed 4-state).
        four_state: bool,
        /// Fields in declaration order (MSB first, with exact `lo` bit offsets).
        fields: Vec<PackedField>,
    },
    /// `union packed [signed] { ... }`.
    PackedUnion {
        /// Optional typedef name.
        name: Option<String>,
        /// Total packed bit width (maximum of member widths).
        width: u32,
        /// Whether the packed union is `signed`.
        signed: bool,
        /// `true` if any member is 4-state.
        four_state: bool,
        /// Union members (each starting at `lo = 0`).
        fields: Vec<PackedField>,
    },
    /// Multi-dimensional packed array (`T [hi:lo]`) where element is packed.
    PackedArray {
        /// Element type after indexing one packed dimension.
        elem: Box<RtlType>,
        /// Declared left bound (`[left:right]`).
        left: i128,
        /// Declared right bound (`[left:right]`).
        right: i128,
        /// Total bit width (`elem_width * count`).
        width: u32,
        /// Signedness of the packed array as a whole (`false` per IEEE 1800 §7.4.1).
        signed: bool,
        /// Whether elements carry 4-state bits.
        four_state: bool,
    },
    /// `enum [base_type] { ... }`.
    Enum {
        /// Optional typedef name.
        name: Option<String>,
        /// Underlying integral width.
        width: u32,
        /// Underlying signedness.
        signed: bool,
        /// Underlying 4-state flag.
        four_state: bool,
        /// Enumerator names and constant values.
        variants: Vec<(String, CVal)>,
    },
    /// Fixed-size unpacked array (`T mem [left:right]...`).
    UnpackedArray {
        /// Element type after indexing all `dims` (or slice of `dims`).
        elem: Box<RtlType>,
        /// Unpacked dimensions `(left, right)` in outer-to-inner order.
        dims: Vec<(i128, i128)>,
    },
    /// Unpacked `struct` or `union`.
    UnpackedStruct {
        /// Optional typedef name.
        name: Option<String>,
        /// `true` for unpacked `union`, `false` for unpacked `struct`.
        is_union: bool,
        /// Members in declaration order.
        fields: Vec<(String, RtlType)>,
        /// Optional per-member default initializers (empty when no member declares a default;
        /// otherwise aligned by index with `fields`).
        defaults: Vec<Option<FieldDefault>>,
    },
    /// IEEE 1800-2023 §7.3.2 `union tagged [packed] [signed] { ... }`.
    TaggedUnion {
        /// Optional typedef name.
        name: Option<String>,
        /// `true` for `union tagged packed`, `false` for unpacked `union tagged`.
        packed: bool,
        /// Signedness (only meaningful when `packed == true`).
        signed: bool,
        /// `true` if any member is 4-state.
        four_state: bool,
        /// Number of tag bits (`ceil(log2(fields.len()))`, `0` when `<= 1` member).
        tag_width: u32,
        /// Total packed bit width (`tag_width + max_member_width`) when `packed == true`.
        width: Option<u32>,
        /// Members in declaration order (tag index = position in `fields`).
        fields: Vec<(String, RtlType)>,
    },
    /// Interface port or handle (`bus` or `bus.master`).
    Interface {
        /// Interface definition name.
        def: String,
        /// Optional modport name.
        modport: Option<String>,
    },
    /// `event`.
    Event,
    /// `void` (e.g. `void` function return type).
    Void,
    /// Non-synthesizable / non-RTL type (`real`, `string`, `class`, `queue`, `dynamic array`, ...).
    NonSynthesizable(String),
}

impl RtlType {
    /// Total bit width when `self` is a packed/integral/enum value (`None` for unpacked or non-RTL).
    pub fn bit_width(&self) -> Option<u32> {
        match self {
            RtlType::Integral { width, .. }
            | RtlType::PackedStruct { width, .. }
            | RtlType::PackedUnion { width, .. }
            | RtlType::PackedArray { width, .. }
            | RtlType::Enum { width, .. } => Some(*width),
            RtlType::TaggedUnion { width, .. } => *width,
            _ => None,
        }
    }

    /// Whether `self` is signed as an integral value.
    pub fn is_signed(&self) -> bool {
        match self {
            RtlType::Integral { signed, .. }
            | RtlType::PackedStruct { signed, .. }
            | RtlType::PackedUnion { signed, .. }
            | RtlType::PackedArray { signed, .. }
            | RtlType::Enum { signed, .. }
            | RtlType::TaggedUnion { signed, .. } => *signed,
            _ => false,
        }
    }

    /// Whether `self` carries 4-state (`0`/`1`/`x`/`z`) values.
    pub fn is_four_state(&self) -> bool {
        match self {
            RtlType::Integral { four_state, .. }
            | RtlType::PackedStruct { four_state, .. }
            | RtlType::PackedUnion { four_state, .. }
            | RtlType::PackedArray { four_state, .. }
            | RtlType::Enum { four_state, .. }
            | RtlType::TaggedUnion { four_state, .. } => *four_state,
            RtlType::UnpackedArray { elem, .. } => elem.is_four_state(),
            RtlType::UnpackedStruct { fields, .. } => fields.iter().any(|(_, t)| t.is_four_state()),
            _ => false,
        }
    }

    /// Returns `(width, signed, four_state)` when `self` can participate in bit-vector expressions.
    pub fn integral_shape(&self) -> Option<(u32, bool, bool)> {
        Some((self.bit_width()?, self.is_signed(), self.is_four_state()))
    }

    /// `true` when `self` is a packed value (`Integral`, `PackedStruct`, `PackedUnion`, `PackedArray`, `Enum`).
    pub fn is_packed(&self) -> bool {
        self.bit_width().is_some()
    }

    /// Total bit count of any fixed-size packed or unpacked data type (IEEE 1800-2023 §20.6.2 `$bits`).
    pub fn total_bits(&self) -> Option<u32> {
        if let Some(w) = self.bit_width() {
            return Some(w);
        }
        match self {
            RtlType::UnpackedArray { elem, dims } => {
                let mut bits = elem.total_bits()?;
                for &(l, r) in dims {
                    let cnt = crate::cval::range_len_u32(l, r, crate::cval::MAX_BIT_WIDTH)?;
                    bits = bits.checked_mul(cnt).filter(|&b| b <= crate::cval::MAX_BIT_WIDTH)?;
                }
                Some(bits)
            }
            RtlType::UnpackedStruct { fields, .. } => {
                let mut sum = 0u32;
                for (_, fty) in fields {
                    sum = sum.checked_add(fty.total_bits()?).filter(|&b| b <= crate::cval::MAX_BIT_WIDTH)?;
                }
                Some(sum)
            }
            _ => None,
        }
    }

    /// Looks up a field in a `PackedStruct` or `PackedUnion`.
    pub fn packed_field(&self, name: &str) -> Option<&PackedField> {
        match self {
            RtlType::PackedStruct { fields, .. } | RtlType::PackedUnion { fields, .. } => {
                fields.iter().find(|f| f.name == name)
            }
            _ => None,
        }
    }

    /// Looks up a member `(tag_index, &RtlType)` in a [`RtlType::TaggedUnion`].
    pub fn tagged_member(&self, name: &str) -> Option<(usize, &RtlType)> {
        if let RtlType::TaggedUnion { fields, .. } = self {
            fields.iter().enumerate().find(|(_, (n, _))| n == name).map(|(i, (_, t))| (i, t))
        } else {
            None
        }
    }

    /// Converts `self` to a flat `RtlType::Integral` with the same `(width, signed, four_state)`.
    pub fn to_integral(&self) -> Option<RtlType> {
        let (width, signed, four_state) = self.integral_shape()?;
        Some(RtlType::Integral { width, signed, four_state })
    }
}

/// How an instance-array port connection maps onto an element of an instance array
/// (IEEE 1800-2023 §23.3.3.5).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ArrayPortMode {
    /// Actual vector is partitioned across array elements (width = `array_len * port_width`).
    Slice {
        /// Least-significant bit offset of this element's slice within the parent vector.
        lsb: u32,
        /// Bit width of this element's slice (equals formal port width).
        width: u32,
    },
    /// Actual scalar/vector matches the formal port width and fans out identically to all elements.
    ScalarFanout,
    /// Actual unpacked array of length `array_len` supplies one element per instance.
    UnpackedElement {
        /// Element index within the parent unpacked array.
        index: usize,
    },
}

/// Array-port mapping metadata recorded on a [`PortBinding`] for instance-array elements.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ArrayPortSlice {
    /// Zero-based position of this instance in the instance array (MSB-to-LSB order).
    pub elem_index: usize,
    /// Total number of elements in the instance array.
    pub array_len: usize,
    /// Slicing or scalar fanout mode for this port connection.
    pub mode: ArrayPortMode,
}

/// Resolved port binding metadata for a child instance port (IEEE 1800-2023 §23.3).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct PortBinding {
    /// Formal port symbol on the child instance.
    pub child_port: SymbolId,
    /// Resolved simple parent symbol, when the actual is an identifier or implicit `.name`/`.*`.
    pub parent_sym: Option<SymbolId>,
    /// Formal port direction (`input`, `output`, `inout`, `ref`).
    pub dir: PortDir,
    /// `true` when an `inout` port connects to a compatible parent net (IEEE §23.3.3.3 port collapsing).
    pub is_collapsed_inout: bool,
    /// `true` when a `ref` port binds by reference to a compatible parent variable (IEEE §23.3.3.1).
    pub is_ref_alias: bool,
    /// `true` when bound via `.name` implicit named connection or `.*` wildcard connection.
    pub is_implicit: bool,
    /// Instance-array port slicing / fanout metadata when the child is part of an instance array.
    pub array_slice: Option<ArrayPortSlice>,
}

/// Port connection on an elaborated child [`Instance`], evaluated in its parent's scope.
#[derive(Clone, Debug)]
pub struct PortConn {
    /// Formal port name (`Some("clk")` for `.clk(c)`, `None` for positional).
    pub port_name: Option<String>,
    /// Positional index in the instantiation's argument list.
    pub arg_index: usize,
    /// Connected expression CST `(tree, node)` (`None` for explicit empty `.p()` or implicit `.p`).
    pub expr: Option<(usize, NodeId)>,
    /// `true` for IEEE 1800 §23.3.2.3 implicit named port connection (`.clk` without parentheses).
    pub implicit_named: bool,
    /// `true` for SystemVerilog `.*` wildcard port connection.
    pub wildcard: bool,
    /// Generate-block prefix in the parent instance where this instantiation sits.
    pub scope_prefix: String,
    /// Active genvars and generate-block constants in the parent at the instantiation site.
    pub gen_consts: Vec<(String, CVal)>,
    /// Source location of the port argument.
    pub loc: Loc,
}

/// Kind of active elaborated module/generate item recorded on an [`Instance`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum ElabItemKind {
    /// `always_ff`, `always_comb`, `always_latch`, `always`, `initial`, or `final`.
    ProceduralBlock,
    /// `assign lhs = rhs;`
    ContinuousAssign,
    /// Module-level immediate `assert` / `assume` / `cover`.
    AssertStmt,
    /// Concurrent `assert property` / `assume property` / `cover property` / `cover sequence`.
    ConcurrentAssert,
    /// `clocking` / `default clocking` declaration.
    ClockingDecl,
    /// `default disable iff expr;`
    DefaultDisable,
    /// `function ... endfunction`
    FunctionDecl,
    /// `task ... endtask`
    TaskDecl,
    /// `sequence ... endsequence`
    SequenceDecl,
    /// `property ... endproperty`
    PropertyDecl,
    /// `let name(...) = expr;`
    LetDecl,
    /// `modport name (...);`
    ModportDecl,
    /// Built-in gate instantiation (`and`, `or`, `not`, `xor`, `buf`, ...).
    GateInst,
    /// User-defined primitive (`primitive ... endprimitive`) instantiation.
    UdpInst,
    /// `alias a = b;`
    NetAlias,
    /// `specify ... endspecify` timing block (IEEE 1800-2023 Clauses 30-31).
    SpecifyBlock,
}

/// IEEE 1800-2023 §28.11 drive strength level (8-level strength lattice for 0 and 1).
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum DriveStrength {
    /// `supply0`
    Supply0,
    /// `strong0`
    Strong0,
    /// `pull0`
    Pull0,
    /// `weak0`
    Weak0,
    /// `highz0`
    Highz0,
    /// `supply1`
    Supply1,
    /// `strong1`
    Strong1,
    /// `pull1`
    Pull1,
    /// `weak1`
    Weak1,
    /// `highz1`
    Highz1,
}

impl DriveStrength {
    /// Parses a SystemVerilog drive strength keyword (`"strong0"`, `"weak1"`, etc.).
    pub fn from_kw(s: &str) -> Option<Self> {
        match s {
            "supply0" => Some(Self::Supply0),
            "strong0" => Some(Self::Strong0),
            "pull0" => Some(Self::Pull0),
            "weak0" => Some(Self::Weak0),
            "highz0" => Some(Self::Highz0),
            "supply1" => Some(Self::Supply1),
            "strong1" => Some(Self::Strong1),
            "pull1" => Some(Self::Pull1),
            "weak1" => Some(Self::Weak1),
            "highz1" => Some(Self::Highz1),
            _ => None,
        }
    }

    /// `true` for 0-driving strengths (`supply0`, `strong0`, `pull0`, `weak0`, `highz0`).
    pub const fn is_strength0(self) -> bool {
        matches!(self, Self::Supply0 | Self::Strong0 | Self::Pull0 | Self::Weak0 | Self::Highz0)
    }

    /// `true` for 1-driving strengths (`supply1`, `strong1`, `pull1`, `weak1`, `highz1`).
    pub const fn is_strength1(self) -> bool {
        !self.is_strength0()
    }
}

/// Paired or single drive strength specification (`(strong0, weak1)` or `(pull1)`).
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash, Default)]
pub struct DriveStrengthPair {
    /// Logic-0 drive strength, if specified.
    pub strength0: Option<DriveStrength>,
    /// Logic-1 drive strength, if specified.
    pub strength1: Option<DriveStrength>,
}

/// IEEE 1800-2023 §6.6.4 capacitive charge strength on `trireg` nets (`small`, `medium`, `large`).
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum ChargeStrength {
    /// `(small)`
    Small,
    /// `(medium)`
    Medium,
    /// `(large)`
    Large,
}

impl ChargeStrength {
    /// Parses a SystemVerilog charge strength keyword (`"small"`, `"medium"`, `"large"`).
    pub fn from_kw(s: &str) -> Option<Self> {
        match s {
            "small" => Some(Self::Small),
            "medium" => Some(Self::Medium),
            "large" => Some(Self::Large),
            _ => None,
        }
    }
}

/// IEEE 1800-2023 Clause 28 built-in gate and switch primitive kind.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum GateKind {
    /// `and`
    And,
    /// `nand`
    Nand,
    /// `or`
    Or,
    /// `nor`
    Nor,
    /// `xor`
    Xor,
    /// `xnor`
    Xnor,
    /// `buf`
    Buf,
    /// `not`
    Not,
    /// `bufif0`
    Bufif0,
    /// `bufif1`
    Bufif1,
    /// `notif0`
    Notif0,
    /// `notif1`
    Notif1,
    /// `nmos`
    Nmos,
    /// `pmos`
    Pmos,
    /// `rnmos`
    Rnmos,
    /// `rpmos`
    Rpmos,
    /// `cmos`
    Cmos,
    /// `rcmos`
    Rcmos,
    /// `tran`
    Tran,
    /// `rtran`
    Rtran,
    /// `tranif0`
    Tranif0,
    /// `tranif1`
    Tranif1,
    /// `rtranif0`
    Rtranif0,
    /// `rtranif1`
    Rtranif1,
    /// `pullup`
    Pullup,
    /// `pulldown`
    Pulldown,
}

impl GateKind {
    /// Parses a built-in gate/switch primitive keyword.
    pub fn from_kw(s: &str) -> Option<Self> {
        match s {
            "and" => Some(Self::And),
            "nand" => Some(Self::Nand),
            "or" => Some(Self::Or),
            "nor" => Some(Self::Nor),
            "xor" => Some(Self::Xor),
            "xnor" => Some(Self::Xnor),
            "buf" => Some(Self::Buf),
            "not" => Some(Self::Not),
            "bufif0" => Some(Self::Bufif0),
            "bufif1" => Some(Self::Bufif1),
            "notif0" => Some(Self::Notif0),
            "notif1" => Some(Self::Notif1),
            "nmos" => Some(Self::Nmos),
            "pmos" => Some(Self::Pmos),
            "rnmos" => Some(Self::Rnmos),
            "rpmos" => Some(Self::Rpmos),
            "cmos" => Some(Self::Cmos),
            "rcmos" => Some(Self::Rcmos),
            "tran" => Some(Self::Tran),
            "rtran" => Some(Self::Rtran),
            "tranif0" => Some(Self::Tranif0),
            "tranif1" => Some(Self::Tranif1),
            "rtranif0" => Some(Self::Rtranif0),
            "rtranif1" => Some(Self::Rtranif1),
            "pullup" => Some(Self::Pullup),
            "pulldown" => Some(Self::Pulldown),
            _ => None,
        }
    }
}

/// Elaborated built-in gate or switch primitive instantiation (IEEE 1800-2023 Clause 28).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct GateInstInfo {
    /// Gate or switch primitive kind.
    pub kind: GateKind,
    /// Optional drive strength `(strength0, strength1)`.
    pub strength: Option<DriveStrengthPair>,
    /// Optional instance identifier.
    pub instance_name: Option<String>,
    /// Number of connected terminal expressions.
    pub terminal_count: usize,
    /// Source location.
    pub loc: Loc,
}

/// Elaborated net `alias` declaration (`alias a = b = c;`, IEEE 1800-2023 §10.11).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct NetAliasInfo {
    /// Aliased net lvalue expressions (in declaration order).
    pub nets: Vec<String>,
    /// Source location.
    pub loc: Loc,
}

/// Elaborated `specparam` or `PATHPULSE$` declaration inside a `specify` block (IEEE 1800-2023 §30.5/§30.7).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SpecparamInfo {
    /// Parameter name (e.g. `"t_pd"`, `"PATHPULSE$a$y"`, `"PATHPULSE$"`).
    pub name: String,
    /// `true` when `name` begins with `"PATHPULSE$"`.
    pub is_pathpulse: bool,
    /// Raw RHS value text (including min:typ:max or `(reject, error)`).
    pub value_text: String,
    /// Evaluated constant value when representable as a scalar constant.
    pub cval: Option<CVal>,
    /// Source location.
    pub loc: Loc,
}

/// Module path connection topology (`=>` parallel vs `*>` full, IEEE 1800-2023 §30.4.2).
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum SpecifyPathKind {
    /// Parallel connection `=>`.
    Parallel,
    /// Full connection `*>`.
    Full,
}

/// Edge qualifier on an edge-sensitive specify module path (IEEE 1800-2023 §30.4.3).
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum SpecifyEdge {
    /// Level-sensitive (no edge keyword).
    None,
    /// `posedge`
    Posedge,
    /// `negedge`
    Negedge,
    /// `edge`
    Edge,
}

/// Elaborated module path declaration inside a `specify` block (IEEE 1800-2023 §30.4).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SpecifyPathInfo {
    /// Parallel (`=>`) vs full (`*>`) connection.
    pub kind: SpecifyPathKind,
    /// Edge qualifier (`None`, `Posedge`, `Negedge`, `Edge`).
    pub edge: SpecifyEdge,
    /// Optional state-dependent `if (...)` condition text.
    pub condition: Option<String>,
    /// `true` for `ifnone` default path declarations.
    pub is_ifnone: bool,
    /// Input terminal names.
    pub sources: Vec<String>,
    /// Output terminal names.
    pub dests: Vec<String>,
    /// Optional edge-sensitive polarity/data-source text (e.g. `"+: d"`).
    pub polarity: Option<String>,
    /// Delay expression list text (`(1, 2)` or `1:2:3`).
    pub delays_text: String,
    /// Source location.
    pub loc: Loc,
}

/// Pulse control directive kind inside a `specify` block (IEEE 1800-2023 §30.7.4).
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum PulseStyleKind {
    /// `pulsestyle_onevent`
    Onevent,
    /// `pulsestyle_ondetect`
    Ondetect,
    /// `showcancelled`
    Showcancelled,
    /// `noshowcancelled`
    Noshowcancelled,
}

/// Elaborated `pulsestyle_*` / `showcancelled` directive inside a `specify` block.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct PulseStyleInfo {
    /// Directive kind.
    pub kind: PulseStyleKind,
    /// Output terminals covered by this directive.
    pub outputs: Vec<String>,
    /// Source location.
    pub loc: Loc,
}

/// All 12 IEEE 1800-2023 Clause 31 system timing check kinds.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum TimingCheckKind {
    /// `$setup`
    Setup,
    /// `$hold`
    Hold,
    /// `$setuphold`
    Setuphold,
    /// `$recovery`
    Recovery,
    /// `$removal`
    Removal,
    /// `$recrem`
    Recrem,
    /// `$width`
    Width,
    /// `$period`
    Period,
    /// `$skew`
    Skew,
    /// `$timeskew`
    Timeskew,
    /// `$fullskew`
    Fullskew,
    /// `$nochange`
    Nochange,
}

impl TimingCheckKind {
    /// Parses a Clause 31 system timing check name (`"$setup"`, `"$timeskew"`, etc.).
    pub fn from_kw(s: &str) -> Option<Self> {
        match s {
            "$setup" => Some(Self::Setup),
            "$hold" => Some(Self::Hold),
            "$setuphold" => Some(Self::Setuphold),
            "$recovery" => Some(Self::Recovery),
            "$removal" => Some(Self::Removal),
            "$recrem" => Some(Self::Recrem),
            "$width" => Some(Self::Width),
            "$period" => Some(Self::Period),
            "$skew" => Some(Self::Skew),
            "$timeskew" => Some(Self::Timeskew),
            "$fullskew" => Some(Self::Fullskew),
            "$nochange" => Some(Self::Nochange),
            _ => None,
        }
    }
}

/// Elaborated Clause 31 system timing check inside a `specify` block.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct TimingCheckInfo {
    /// Timing check kind (all 12 IEEE §31 checks).
    pub kind: TimingCheckKind,
    /// Positional argument texts in source order (empty string for omitted optional slots).
    pub args_text: Vec<String>,
    /// Notifier variable name if present and non-empty.
    pub notifier: Option<String>,
    /// `true` when any timing check limit argument begins with unary `'-'` (negative timing limit, §31.9).
    pub has_negative_limit: bool,
    /// Source location.
    pub loc: Loc,
}

/// Elaborated `specify ... endspecify` block preserving all Clause 30-31 items.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SpecifyBlockInfo {
    /// `specparam` and `PATHPULSE$` declarations.
    pub specparams: Vec<SpecparamInfo>,
    /// Module path declarations (`=>`, `*>`, conditional, edge-sensitive).
    pub paths: Vec<SpecifyPathInfo>,
    /// Pulse control directives (`pulsestyle_onevent`, `pulsestyle_ondetect`, `showcancelled`, `noshowcancelled`).
    pub pulse_styles: Vec<PulseStyleInfo>,
    /// System timing checks (`$setup`..`$nochange`).
    pub timing_checks: Vec<TimingCheckInfo>,
    /// Source location.
    pub loc: Loc,
}

/// Bound event argument on an elaborated `checker` instance (`event clk = $inferred_clock`).
#[derive(Clone, Debug)]
pub struct CheckerEventBinding {
    /// Enclosing parent instance where the event expression resolves.
    pub parent_inst: InstanceId,
    /// Lexical generate-block prefix in `parent_inst`.
    pub scope_prefix: String,
    /// Active generate constants in `parent_inst` at the instantiation site.
    pub gen_consts: Vec<(String, CVal)>,
    /// CST tree index.
    pub tree: usize,
    /// CST node ID (`TimingControl` when `is_timing_control`, else `EventExpr` / expression).
    pub node: NodeId,
    /// `true` when `node` is a `TimingControl` (`@(posedge clk)`).
    pub is_timing_control: bool,
}

/// Bound `untyped`, `sequence`, or `property` formal port on an elaborated `checker` instance.
#[derive(Clone, Debug)]
pub struct CheckerUntypedBinding {
    /// Enclosing parent instance where the actual argument resolves.
    pub parent_inst: InstanceId,
    /// Lexical generate-block prefix in `parent_inst`.
    pub scope_prefix: String,
    /// Active generate constants in `parent_inst` at the instantiation site.
    pub gen_consts: Vec<(String, CVal)>,
    /// CST tree index of the actual/default expression.
    pub tree: usize,
    /// CST node ID of the actual/default expression.
    pub node: NodeId,
}

/// Input or current-state symbol in a UDP truth-table row (IEEE 1800-2023 Table 29-1).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum UdpInputSym {
    /// `'0'`
    Level0,
    /// `'1'`
    Level1,
    /// `'x'` or `'X'`
    LevelX,
    /// `'?'` (`0`, `1`, or `x`)
    LevelAny,
    /// `'b'` or `'B'` (`0` or `1`)
    LevelBit,
    /// `(ab)` edge transition from level set `a` (`b'0'`, `b'1'`, `b'x'`, `b'?'`, `b'b'`) to `b`.
    Edge(u8, u8),
    /// `'*'` any value change (`(??)`).
    EdgeAny,
    /// `'p'` potential positive edge (`(01)`, `(0x)`, `(x1)`).
    EdgePotPos,
    /// `'n'` potential negative edge (`(10)`, `(1x)`, `(x0)`).
    EdgePotNeg,
}

/// Output symbol in a UDP truth-table row.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum UdpOutSym {
    /// `'0'`
    Zero,
    /// `'1'`
    One,
    /// `'x'` or `'X'`
    X,
    /// `'-'` hold previous state (sequential UDP only).
    NoChange,
}

/// One row of a `primitive` `table ... endtable`.
#[derive(Clone, Debug)]
pub struct UdpRow {
    /// One symbol per UDP input port.
    pub inputs: Vec<UdpInputSym>,
    /// Current-state symbol for sequential UDPs (`None` for combinational UDPs).
    pub state: Option<UdpInputSym>,
    /// Next-state / combinational output symbol.
    pub output: UdpOutSym,
}

/// Parsed user-defined primitive (`primitive ... endprimitive`, IEEE 1800-2023 Clause 29).
#[derive(Clone, Debug)]
pub struct UdpDef {
    /// Primitive name.
    pub name: String,
    /// Port names in header order (`ports[0]` is the single `output` port; `ports[1..]` are `input`s).
    pub ports: Vec<String>,
    /// `true` when the output is declared `reg` (sequential UDP).
    pub is_sequential: bool,
    /// Optional `initial` value on sequential output (`Some(b'0')`, `Some(b'1')`, `Some(b'x')`).
    pub init: Option<u8>,
    /// Parsed `table ... endtable` rows in top-to-bottom order.
    pub rows: Vec<UdpRow>,
    /// Source location of the `primitive` declaration.
    pub loc: Loc,
}

/// An active module or taken-generate-block item inside an elaborated [`Instance`].
#[derive(Clone, Debug)]
pub struct ElabItem {
    /// Item classification.
    pub kind: ElabItemKind,
    /// Index into `Compilation::trees()`.
    pub tree: usize,
    /// CST node ID in `trees[tree]`.
    pub node: NodeId,
    /// Lexical generate-block prefix (`""` at module root, `"g[0]"` inside a generate loop).
    pub scope_prefix: String,
    /// Active genvar and generate-scope parameter constants visible at this item.
    pub gen_consts: Vec<(String, CVal)>,
    /// Source location.
    pub loc: Loc,
}

/// One elaborated signal, port, parameter, or genvar belonging to a specific [`Instance`].
#[derive(Clone, Debug)]
pub struct Symbol {
    /// Arena ID in [`ElaboratedDesign::symbols`].
    pub id: SymbolId,
    /// Owning elaborated instance.
    pub instance: InstanceId,
    /// Unprefixed identifier (`"x"` even when inside generate block `"g[0]"`).
    pub name: String,
    /// Path relative to `instance` (`"x"` or `"g[0].x"`).
    pub rel_path: String,
    /// Full hierarchical path from the top module (`"top.u0.g[0].x"`).
    pub full_path: String,
    /// Port, variable, net, parameter, or genvar classification.
    pub kind: SymbolKind,
    /// Elaborated type in this instance's parameterization.
    pub ty: RtlType,
    /// Explicit 1-D packed dimension bounds `(left, right)` when declared (`[7:0]` or `[0:7]`).
    pub packed_bounds: Option<(i128, i128)>,
    /// Declaring CST `(tree, node)`.
    pub decl_node: (usize, NodeId),
    /// Optional declaration initializer expression `(tree, node)` (`logic [3:0] q = 4'd1`).
    pub init_node: Option<(usize, NodeId)>,
    /// Generate scope prefix where `init_node` is evaluated.
    pub init_scope_prefix: String,
    /// Constant value (always set when evaluable for `Param`/`Genvar`, and when constant for `init_node`).
    pub cval: Option<CVal>,
    /// Source location (`1`-based line/column, indexing [`ElaboratedDesign::files`]).
    pub loc: Loc,
}

/// Package or `$unit` compilation-unit scope exported for RTL expression binding and subroutine inlining.
#[derive(Clone, Debug, Default)]
pub struct PackageScope {
    /// Package name (`"$unit"` for the compilation-unit scope).
    pub name: String,
    /// Package imports `(pkg_name, item_or_none_for_wildcard)`.
    pub imports: Vec<(String, Option<String>)>,
    /// Value parameters and `localparam`s `(name, value, ty, loc)`.
    pub params: Vec<(String, CVal, RtlType, Loc)>,
    /// Enumerator constants `(name, value, enum_ty)`.
    pub enum_consts: Vec<(String, CVal, RtlType)>,
    /// Typedef aliases `(name, resolved_ty)`.
    pub typedefs: Vec<(String, RtlType)>,
    /// 1-D packed vector bounds `(left, right)` for typedef aliases whose underlying type has
    /// explicit single-dimension packed bounds (e.g. `typedef logic [63:6] addr_t`).
    pub typedef_bounds: Vec<(String, (i128, i128))>,
    /// Package or unit `function`, `task`, `let`, `sequence`, and `property` declarations `(name, kind, tree, node, loc)`.
    pub subroutines: Vec<(String, ElabItemKind, usize, NodeId, Loc)>,
    /// Parameters of an unpacked type (lookup tables) `(name, ty, tree, initializer node)`.
    /// Their value is not one [`CVal`]: a reader binds the initializer against `ty`.
    pub array_params: Vec<(String, RtlType, usize, NodeId)>,
}

/// Resolved IEEE 1800-2023 §3.14.2 / §22.7 time unit and precision, encoded as
/// powers of ten femtoseconds (`1fs = 0`, `1ps = 3`, `1ns = 6`, `1us = 9`, `1ms = 12`, `1s = 15`).
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub struct Timescale {
    /// Time unit as a power of ten femtoseconds (`1ns = 6`).
    pub unit: i32,
    /// Time precision as a power of ten femtoseconds (`1ps = 3`).
    pub precision: i32,
}

impl Timescale {
    /// Time unit as a base-10 exponent of seconds (`1s = 0`, `1ns = -9`, `1ps = -12`, `1fs = -15`).
    pub const fn unit_exp_s(self) -> i32 {
        self.unit - 15
    }

    /// Time precision as a base-10 exponent of seconds (`1s = 0`, `1ns = -9`, `1ps = -12`, `1fs = -15`).
    pub const fn precision_exp_s(self) -> i32 {
        self.precision - 15
    }
}

/// One elaborated module, interface, or program instance in [`ElaboratedDesign`].
#[derive(Clone, Debug)]
pub struct Instance {
    /// Arena ID in [`ElaboratedDesign::instances`].
    pub id: InstanceId,
    /// Enclosing parent instance (`None` for top-level roots).
    pub parent: Option<InstanceId>,
    /// Leaf instance name (`"top"`, `"u0"`, `"u_arr[1]"`).
    pub name: String,
    /// Path relative to `parent` (`"u0"` or `"g[0].u0"`; equals `name` for tops).
    pub rel_path: String,
    /// Full hierarchical path (`"top"`, `"top.g[0].u0"`).
    pub path: String,
    /// Module, interface, or program definition name.
    pub definition: String,
    /// Logical library name from which `definition` was bound (`"work"` by default, IEEE §33).
    pub library: String,
    /// `true` when `definition` was declared inside a `` `celldefine `` region (IEEE §22.10 / §33.7).
    pub is_cell: bool,
    /// `true` when `definition` is an `interface`.
    pub is_interface: bool,
    /// `true` when `definition` is a `checker` (IEEE 1800-2023 Clause 17).
    pub is_checker: bool,
    /// `true` when instantiated via a SystemVerilog `bind` directive.
    pub is_bound: bool,
    /// `true` when `definition` had no source declaration and was elaborated as a black-box stub.
    pub is_blackbox_stub: bool,
    /// Bound `event` formal ports on a `checker` instance (`event clk = $inferred_clock`).
    pub checker_events: Vec<(String, CheckerEventBinding)>,
    /// Bound `untyped`, `sequence`, or `property` formal ports on a `checker` instance.
    pub checker_untyped: Vec<(String, CheckerUntypedBinding)>,
    /// Definition CST `(tree, node)`.
    pub def_node: (usize, NodeId),
    /// Resolved IEEE 1800-2023 §3.14.2 / §22.7 `(timeunit, timeprecision)` for this instance's
    /// design element, when specified via `timeunit`/`timeprecision` or `` `timescale ``.
    pub timescale: Option<Timescale>,
    /// Elaborated value parameters in declaration order.
    pub params: Vec<(String, Option<CVal>)>,
    /// Elaborated type-parameter names mapped to their resolved [`RtlType`].
    pub type_params: Vec<(String, RtlType)>,
    /// Elaborated `typedef`s visible in this instance: `(scope_prefix, alias_name, resolved_ty)`.
    pub typedefs: Vec<(String, String, RtlType)>,
    /// 1-D packed vector bounds `(scope_prefix, alias_name, (left, right))` for `typedef`s
    /// whose underlying type has explicit single-dimension packed bounds.
    pub typedef_bounds: Vec<(String, String, (i128, i128))>,
    /// Instance-array position `(pos_from_right, array_len)` when this instance is an element
    /// of a multi-element module/interface instance array (IEEE 1800-2023 §23.3.3.5).
    pub array_meta: Option<(u32, usize)>,
    /// Package imports visible in this instance: `(scope_prefix, pkg_name, item_or_wildcard)`.
    pub imports: Vec<(String, String, Option<String>)>,
    /// Formal port symbols in header order.
    pub ports: Vec<SymbolId>,
    /// Port connections specified at the instantiation site in `parent`.
    pub port_conns: Vec<PortConn>,
    /// All symbols owned by this instance (ports, vars, nets, params, genvars).
    pub symbols: Vec<SymbolId>,
    /// Enumerator constants visible in this instance: `(scope_prefix, name, value, enum_type)`.
    pub enum_consts: Vec<(String, String, CVal, RtlType)>,
    /// Interface modport declarations: `(modport_name, Vec<(signal_name, dir)>)`.
    pub modports: Vec<(String, Vec<(String, PortDir)>)>,
    /// Active procedural, continuous-assign, SVA, subroutine, and clocking items in source/unroll order.
    pub items: Vec<ElabItem>,
    /// Per-instance `function` and `task` declarations `(scope_prefix, name, kind, tree, node)`.
    #[doc(hidden)]
    pub subroutines: Vec<(String, String, ElabItemKind, usize, NodeId)>,
    /// Direct child instances in elaboration order.
    pub children: Vec<InstanceId>,
    /// Drive strengths preserved on nets declared in this instance (`(strong0, weak1)`).
    pub net_strengths: FxMap<SymbolId, DriveStrengthPair>,
    /// Charge strengths preserved on `trireg` nets declared in this instance (`(small)`/`(medium)`/`(large)`).
    pub charge_strengths: FxMap<SymbolId, ChargeStrength>,
    /// Built-in gate and MOS/passive switch instantiations (IEEE 1800-2023 Clause 28).
    pub gate_insts: Vec<GateInstInfo>,
    /// Net `alias` declarations (`alias a = b;`, IEEE 1800-2023 §10.11).
    pub net_aliases: Vec<NetAliasInfo>,
    /// `specify ... endspecify` blocks with specparams, module paths, pulse styles, and timing checks (Clauses 30-31).
    pub specify_blocks: Vec<SpecifyBlockInfo>,
    /// Source location of the instantiation (or module header for tops).
    pub loc: Loc,
    /// Fast lookup from `rel_path` (`"x"` or `"g[0].x"`) to [`SymbolId`].
    #[doc(hidden)]
    pub sym_by_rel: FxMap<String, SymbolId>,
}

impl Instance {
    /// Looks up a symbol by exact `rel_path` (`"q"` or `"g[0].q"`).
    pub fn symbol(&self, rel_path: &str) -> Option<SymbolId> {
        self.sym_by_rel.get(rel_path).copied()
    }

    /// Resolves an unqualified identifier `ident` from lexical generate scope `scope_prefix`
    /// (`"g[0].inner"` -> `"g[0].inner.ident"`, `"g[0].ident"`, `"ident"`).
    pub fn resolve_lexical(&self, scope_prefix: &str, ident: &str) -> Option<SymbolId> {
        let mut prefix = scope_prefix;
        loop {
            let cand = if prefix.is_empty() { ident.to_string() } else { format!("{prefix}.{ident}") };
            if let Some(&id) = self.sym_by_rel.get(&cand) {
                return Some(id);
            }
            if prefix.is_empty() {
                return None;
            }
            prefix = match prefix.rfind('.') {
                Some(i) => &prefix[..i],
                None => "",
            };
        }
    }

    /// Resolves an unqualified enum constant `ident` from lexical generate scope `scope_prefix`.
    pub fn resolve_enum(&self, scope_prefix: &str, ident: &str) -> Option<(&CVal, &RtlType)> {
        let mut prefix = scope_prefix;
        loop {
            if let Some((_, _, v, ty)) = self.enum_consts.iter().find(|(sp, n, _, _)| sp == prefix && n == ident) {
                return Some((v, ty));
            }
            if prefix.is_empty() {
                return None;
            }
            prefix = match prefix.rfind('.') {
                Some(i) => &prefix[..i],
                None => "",
            };
        }
    }

    /// Resolves a `typedef` or `type` parameter name `ident` from lexical generate scope `scope_prefix`.
    pub fn resolve_typedef(&self, scope_prefix: &str, ident: &str) -> Option<&RtlType> {
        let mut prefix = scope_prefix;
        loop {
            if let Some((_, _, ty)) = self.typedefs.iter().find(|(sp, n, _)| sp == prefix && n == ident) {
                return Some(ty);
            }
            if prefix.is_empty() {
                break;
            }
            prefix = match prefix.rfind('.') {
                Some(i) => &prefix[..i],
                None => "",
            };
        }
        self.type_params.iter().find(|(n, _)| n == ident).map(|(_, ty)| ty)
    }

    /// Resolves 1-D packed vector bounds `(left, right)` of a `typedef` or `type` parameter
    /// name `ident` from lexical generate scope `scope_prefix`.
    ///
    /// Stops at the innermost scope declaring `ident` (mirroring [`Self::resolve_typedef`]) so
    /// an inner shadowing `typedef int T;` never inherits bounds from an outer `typedef logic [63:6] T;`.
    pub fn resolve_typedef_bounds(&self, scope_prefix: &str, ident: &str) -> Option<(i128, i128)> {
        self.resolve_typedef_bounds_scoped(scope_prefix, ident).flatten()
    }

    /// Like [`Self::resolve_typedef_bounds`], returning `Some(bounds)` when `ident` is declared
    /// in this instance (`bounds` may be `None` when the shadowing declaration has no custom 1-D
    /// packed bounds) and `None` when `ident` is not declared in this instance at all.
    pub(crate) fn resolve_typedef_bounds_scoped(
        &self,
        scope_prefix: &str,
        ident: &str,
    ) -> Option<Option<(i128, i128)>> {
        let mut prefix = scope_prefix;
        loop {
            if self.typedefs.iter().any(|(sp, n, _)| sp == prefix && n == ident) {
                let b = self.typedef_bounds.iter().find(|(sp, n, _)| sp == prefix && n == ident).map(|(_, _, b)| *b);
                return Some(b);
            }
            if prefix.is_empty() {
                break;
            }
            prefix = match prefix.rfind('.') {
                Some(i) => &prefix[..i],
                None => "",
            };
        }
        if self.type_params.iter().any(|(n, _)| n == ident) {
            let b = self.typedef_bounds.iter().find(|(sp, n, _)| sp.is_empty() && n == ident).map(|(_, _, b)| *b);
            return Some(b);
        }
        None
    }
}

/// Signal summary entry for hierarchical design browsers.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ScopeSignal {
    /// Local signal name (`"clk"`, `"q"`).
    pub name: String,
    /// Full hierarchical path (`"top.u0.q"`).
    pub path: String,
    /// Bit width (`0` for unpacked memories or non-bit-vector objects).
    pub width: u32,
    /// Signedness.
    pub signed: bool,
    /// Four-state (`logic`/`reg`) vs two-state (`bit`/`int`).
    pub four_state: bool,
    /// `"port"`, `"var"`, `"net"`, `"param"`, or `"genvar"`.
    pub kind: &'static str,
    /// Port direction when `kind == "port"`.
    pub dir: Option<PortDir>,
}

/// Hierarchical scope browser node representing a module instance, interface instance, or generate scope.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ScopeNode {
    /// Full hierarchical path (`"top"`, `"top.g[0]"`, `"top.g[0].u0"`).
    pub path: String,
    /// Local scope name (`"top"`, `"g[0]"`, `"u0"`).
    pub name: String,
    /// Module/interface definition name, or `"$generate"` for a generate scope.
    pub module: String,
    /// Signals declared directly in this scope.
    pub signals: Vec<ScopeSignal>,
    /// Nested generate scopes and child module/interface instances.
    pub children: Vec<ScopeNode>,
}

/// Complete arena-backed elaborated design across all top modules.
#[derive(Clone, Debug, Default)]
pub struct ElaboratedDesign {
    /// File path table indexed by [`Loc::file`] (`files[0]` is `""`).
    pub files: Vec<String>,
    /// Top-level elaborated instances in sorted order.
    pub tops: Vec<InstanceId>,
    /// Arena of all elaborated instances (`InstanceId(i)` indexes `instances[i]`).
    pub instances: Vec<Instance>,
    /// Arena of all elaborated per-instance symbols (`SymbolId(i)` indexes `symbols[i]`).
    pub symbols: Vec<Symbol>,
    /// Elaborated `package` scopes keyed by package name.
    pub packages: BTreeMap<String, PackageScope>,
    /// Compilation-unit `$unit` scope (constants, typedefs, subroutines, imports).
    pub unit_scope: PackageScope,
    /// Per-tree isolated `$unit` scopes when compiled in `-sfcu` / `--separate-units` mode
    /// (indexed by CST tree index; empty when sharing a single `$unit` scope).
    pub unit_scopes: Vec<PackageScope>,
    /// Global minimum time precision across all elaborated design elements and compilation-unit
    /// timescale specifications, as a power of ten femtoseconds (`1fs = 0`, `1ps = 3`, `1ns = 6`).
    pub global_time_precision: Option<i32>,
    /// User-defined primitive (`primitive ... endprimitive`) definitions keyed by name.
    pub udps: FxMap<String, UdpDef>,
    /// Fast lookup from full instance path (`"top.u0"`) to [`InstanceId`].
    #[doc(hidden)]
    pub inst_by_path: FxMap<String, InstanceId>,
    /// Fast lookup from full symbol path (`"top.u0.sig"`) to [`SymbolId`].
    #[doc(hidden)]
    pub sym_by_path: FxMap<String, SymbolId>,
    /// Explicit net type keyword (`"tri0"`, `"tri1"`, `"supply0"`, `"supply1"`, `"wand"`, ...)
    /// declared on a port symbol, when present.
    #[doc(hidden)]
    pub port_net_types: FxMap<SymbolId, String>,
    /// Resolved port bindings (including `inout` collapsing, `ref` aliasing, implicit bindings,
    /// and instance-array slicing/fanout) keyed by child [`InstanceId`].
    pub port_bindings: FxMap<InstanceId, Vec<PortBinding>>,
}

impl ElaboratedDesign {
    /// Borrows an [`Instance`] by [`InstanceId`].
    ///
    /// # Panics
    ///
    /// Panics if `id` is out of bounds for [`Self::instances`].
    pub fn instance(&self, id: InstanceId) -> &Instance {
        &self.instances[id.0 as usize]
    }

    /// Resolved port bindings recorded for child instance `id` (empty for top-level instances).
    pub fn port_bindings(&self, id: InstanceId) -> &[PortBinding] {
        self.port_bindings.get(&id).map_or(&[], Vec::as_slice)
    }

    /// Returns the `$unit` [`PackageScope`] visible to CST tree `tree_idx`
    /// (per-tree isolated scope under `-sfcu`, otherwise the shared [`Self::unit_scope`]).
    pub fn unit_scope_for(&self, tree_idx: usize) -> &PackageScope {
        self.unit_scopes.get(tree_idx).unwrap_or(&self.unit_scope)
    }

    /// Borrows a [`Symbol`] by [`SymbolId`].
    ///
    /// # Panics
    ///
    /// Panics if `id` is out of bounds for [`Self::symbols`].
    pub fn symbol(&self, id: SymbolId) -> &Symbol {
        &self.symbols[id.0 as usize]
    }

    /// Looks up an elaborated instance by full hierarchical path (`"top.u0"`).
    pub fn instance_by_path(&self, path: &str) -> Option<InstanceId> {
        self.inst_by_path.get(path).copied()
    }

    /// Looks up an elaborated symbol by full hierarchical path (`"top.u0.q"` or `"top.g[0].x"`).
    pub fn symbol_by_path(&self, path: &str) -> Option<SymbolId> {
        self.sym_by_path.get(path).copied()
    }

    fn package_scope(&self, pkg_name: &str) -> Option<&PackageScope> {
        if pkg_name == "$unit" {
            Some(&self.unit_scope)
        } else {
            self.packages.get(pkg_name)
        }
    }

    /// A constant as code inside package `pkg_name` sees it: the package's own, one it
    /// imports, or one in `$unit`. A subroutine of a package binds its names this way,
    /// never in the scope of whoever calls it.
    pub fn resolve_const_in_package(&self, pkg_name: &str, ident: &str) -> Option<(&CVal, &RtlType)> {
        self.resolve_scoped_const(pkg_name, ident).or_else(|| self.resolve_scoped_const("$unit", ident))
    }

    /// A typedef as code inside package `pkg_name` sees it (see [`Self::resolve_const_in_package`]).
    pub fn resolve_type_in_package(&self, pkg_name: &str, name: &str) -> Option<&RtlType> {
        let own = |p: &'_ str| {
            self.package_scope(p).and_then(|s| s.typedefs.iter().find(|(n, _)| n == name).map(|(_, ty)| ty))
        };
        if let Some(ty) = own(pkg_name) {
            return Some(ty);
        }
        for (imp_pkg, item) in &self.package_scope(pkg_name)?.imports {
            if item.as_deref().is_none_or(|x| x == name) && imp_pkg != pkg_name {
                if let Some(ty) = own(imp_pkg) {
                    return Some(ty);
                }
            }
        }
        own("$unit")
    }

    /// 1-D packed vector bounds `(left, right)` of a typedef as code inside package `pkg_name`
    /// sees it (mirroring [`Self::resolve_type_in_package`] without leaking across shadowing).
    pub fn resolve_type_bounds_in_package(&self, pkg_name: &str, name: &str) -> Option<(i128, i128)> {
        let own = |p: &'_ str| -> Option<Option<(i128, i128)>> {
            let sc = self.package_scope(p)?;
            if sc.typedefs.iter().any(|(n, _)| n == name) {
                return Some(sc.typedef_bounds.iter().find(|(n, _)| n == name).map(|(_, b)| *b));
            }
            None
        };
        if let Some(found) = own(pkg_name) {
            return found;
        }
        for (imp_pkg, item) in &self.package_scope(pkg_name)?.imports {
            if item.as_deref().is_none_or(|x| x == name) && imp_pkg != pkg_name {
                if let Some(found) = own(imp_pkg) {
                    return found;
                }
            }
        }
        own("$unit").flatten()
    }

    /// A function or task as code inside package `pkg_name` sees it
    /// (see [`Self::resolve_const_in_package`]); the result is as [`Self::resolve_subroutine`]'s.
    pub fn resolve_subroutine_in_package(
        &self,
        pkg_name: &str,
        name: &str,
    ) -> Option<(ElabItemKind, usize, NodeId, Option<InstanceId>, String)> {
        let own = |p: &str| {
            self.package_scope(p).and_then(|s| {
                s.subroutines
                    .iter()
                    .find(|(nm, k, _, _, _)| {
                        matches!(k, ElabItemKind::FunctionDecl | ElabItemKind::TaskDecl) && nm == name
                    })
                    .map(|(_, k, t, n, _)| (*k, *t, *n, None, String::new()))
            })
        };
        if let Some(found) = own(pkg_name) {
            return Some(found);
        }
        for (imp_pkg, item) in &self.package_scope(pkg_name)?.imports {
            if item.as_deref().is_none_or(|x| x == name) && imp_pkg != pkg_name {
                if let Some(found) = own(imp_pkg) {
                    return Some(found);
                }
            }
        }
        own("$unit")
    }

    /// A parameter of an unpacked type named `pkg::ident`, or one `pkg` imports: its type
    /// and the tree and node of its initializer.
    pub fn resolve_scoped_array_param(&self, pkg_name: &str, ident: &str) -> Option<(&RtlType, usize, NodeId)> {
        let p = self.package_scope(pkg_name)?;
        if let Some((_, ty, tree, node)) = p.array_params.iter().find(|(n, _, _, _)| n == ident) {
            return Some((ty, *tree, *node));
        }
        for (imp_pkg, imp_item) in &p.imports {
            if imp_item.as_deref().is_none_or(|x| x == ident) && imp_pkg != pkg_name {
                if let Some(found) = self.resolve_scoped_array_param(imp_pkg, ident) {
                    return Some(found);
                }
            }
        }
        None
    }

    /// As [`Self::resolve_imported_const`], for a parameter of an unpacked type.
    pub fn resolve_imported_array_param(
        &self,
        inst_id: InstanceId,
        scope_prefix: &str,
        ident: &str,
    ) -> Option<(&RtlType, usize, NodeId)> {
        let inst = self.instance(inst_id);
        let mut prefix = scope_prefix;
        loop {
            for (sp, pkg, item) in &inst.imports {
                if sp == prefix && item.as_deref().is_none_or(|x| x == ident) {
                    if let Some(found) = self.resolve_scoped_array_param(pkg, ident) {
                        return Some(found);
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
        self.resolve_scoped_array_param("$unit", ident)
    }

    /// Resolves `pkg::ident` (or `$unit::ident`) to a parameter or enum constant.
    pub fn resolve_scoped_const(&self, pkg_name: &str, ident: &str) -> Option<(&CVal, &RtlType)> {
        let p = if pkg_name == "$unit" { &self.unit_scope } else { self.packages.get(pkg_name)? };
        if let Some((_, cv, ty, _)) = p.params.iter().find(|(n, _, _, _)| n == ident) {
            return Some((cv, ty));
        }
        if let Some((_, cv, ty)) = p.enum_consts.iter().find(|(n, _, _)| n == ident) {
            return Some((cv, ty));
        }
        // Transitive explicit re-imports inside the package.
        for (imp_pkg, imp_item) in &p.imports {
            if imp_item.as_deref().is_none_or(|x| x == ident) && imp_pkg != pkg_name {
                if let Some(res) = self.resolve_scoped_const(imp_pkg, ident) {
                    return Some(res);
                }
            }
        }
        None
    }

    /// Resolves an unqualified constant `ident` via `import pkg::*` / `import pkg::ident` or `$unit`.
    pub fn resolve_imported_const(
        &self,
        inst_id: InstanceId,
        scope_prefix: &str,
        ident: &str,
    ) -> Option<(&CVal, &RtlType)> {
        let inst = self.instance(inst_id);
        let mut prefix = scope_prefix;
        loop {
            for (sp, pkg, item) in &inst.imports {
                if sp == prefix && item.as_deref().is_none_or(|x| x == ident) {
                    if let Some(res) = self.resolve_scoped_const(pkg, ident) {
                        return Some(res);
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
        let unit_sc = self.unit_scope_for(inst.def_node.0);
        if let Some((_, v, ty, _)) = unit_sc.params.iter().find(|(n, _, _, _)| n == ident) {
            return Some((v, ty));
        }
        if let Some((_, v, ty)) = unit_sc.enum_consts.iter().find(|(n, _, _)| n == ident) {
            return Some((v, ty));
        }
        for (pkg, item) in &unit_sc.imports {
            if item.as_deref().is_none_or(|x| x == ident) {
                if let Some(res) = self.resolve_scoped_const(pkg, ident) {
                    return Some(res);
                }
            }
        }
        None
    }

    /// Resolves a named type (`typedef` or `type` parameter), optionally qualified as `pkg::T`.
    pub fn resolve_named_type(
        &self,
        inst_id: InstanceId,
        scope_prefix: &str,
        pkg: Option<&str>,
        name: &str,
    ) -> Option<&RtlType> {
        let inst = self.instance(inst_id);
        let unit_sc = self.unit_scope_for(inst.def_node.0);
        if let Some(pkg_name) = pkg {
            let p = if pkg_name == "$unit" { unit_sc } else { self.packages.get(pkg_name)? };
            return p.typedefs.iter().find(|(n, _)| n == name).map(|(_, ty)| ty);
        }
        if let Some(ty) = inst.resolve_typedef(scope_prefix, name) {
            return Some(ty);
        }
        let mut prefix = scope_prefix;
        loop {
            for (sp, imp_pkg, item) in &inst.imports {
                if sp == prefix && item.as_deref().is_none_or(|x| x == name) {
                    if let Some(p) = self.packages.get(imp_pkg) {
                        if let Some((_, ty)) = p.typedefs.iter().find(|(n, _)| n == name) {
                            return Some(ty);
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
        if let Some((_, ty)) = unit_sc.typedefs.iter().find(|(n, _)| n == name) {
            return Some(ty);
        }
        for (imp_pkg, item) in &unit_sc.imports {
            if item.as_deref().is_none_or(|x| x == name) {
                if let Some(p) = self.packages.get(imp_pkg) {
                    if let Some((_, ty)) = p.typedefs.iter().find(|(n, _)| n == name) {
                        return Some(ty);
                    }
                }
            }
        }
        None
    }

    /// Resolves 1-D packed vector bounds `(left, right)` for a named `typedef` visible in
    /// `(inst_id, scope_prefix)` (mirroring [`Self::resolve_named_type`] without leaking across
    /// shadowing declarations).
    pub fn resolve_named_type_bounds(
        &self,
        inst_id: InstanceId,
        scope_prefix: &str,
        pkg: Option<&str>,
        name: &str,
    ) -> Option<(i128, i128)> {
        let inst = self.instance(inst_id);
        let unit_sc = self.unit_scope_for(inst.def_node.0);
        if let Some(pkg_name) = pkg {
            let p = if pkg_name == "$unit" { unit_sc } else { self.packages.get(pkg_name)? };
            return p.typedef_bounds.iter().find(|(n, _)| n == name).map(|(_, b)| *b);
        }
        if let Some(found) = inst.resolve_typedef_bounds_scoped(scope_prefix, name) {
            return found;
        }
        let mut prefix = scope_prefix;
        loop {
            for (sp, imp_pkg, item) in &inst.imports {
                if sp == prefix && item.as_deref().is_none_or(|x| x == name) {
                    if let Some(p) = self.packages.get(imp_pkg) {
                        if p.typedefs.iter().any(|(n, _)| n == name) {
                            return p.typedef_bounds.iter().find(|(n, _)| n == name).map(|(_, b)| *b);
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
        if unit_sc.typedefs.iter().any(|(n, _)| n == name) {
            return unit_sc.typedef_bounds.iter().find(|(n, _)| n == name).map(|(_, b)| *b);
        }
        for (imp_pkg, item) in &unit_sc.imports {
            if item.as_deref().is_none_or(|x| x == name) {
                if let Some(p) = self.packages.get(imp_pkg) {
                    if p.typedefs.iter().any(|(n, _)| n == name) {
                        return p.typedef_bounds.iter().find(|(n, _)| n == name).map(|(_, b)| *b);
                    }
                }
            }
        }
        None
    }

    /// Resolves a `function` or `task` call target to `(kind, tree, node, owning_instance, scope_prefix)`.
    ///
    /// When `pkg` is `None`, searches local declarations and package imports together at each
    /// lexical `scope_prefix` level from the innermost generate block outward to the module root,
    /// followed by `$unit` declarations and `$unit` imports. `owning_instance` is `Some(inst_id)`
    /// for instance-local subroutines and `None` for package or `$unit` subroutines.
    pub fn resolve_subroutine(
        &self,
        inst_id: InstanceId,
        scope_prefix: &str,
        pkg: Option<&str>,
        name: &str,
    ) -> Option<(ElabItemKind, usize, NodeId, Option<InstanceId>, String)> {
        let is_sub = |k: ElabItemKind| matches!(k, ElabItemKind::FunctionDecl | ElabItemKind::TaskDecl);
        let inst = self.instance(inst_id);
        let unit_sc = self.unit_scope_for(inst.def_node.0);
        if let Some(pkg_name) = pkg {
            let p = if pkg_name == "$unit" { unit_sc } else { self.packages.get(pkg_name)? };
            if let Some((_, k, t, n, _)) = p.subroutines.iter().find(|(nm, k, _, _, _)| is_sub(*k) && nm == name) {
                return Some((*k, *t, *n, None, String::new()));
            }
            return None;
        }
        let mut prefix = scope_prefix;
        loop {
            if let Some((sp, _, k, t, n)) = inst.subroutines.iter().find(|(sp, nm, _, _, _)| sp == prefix && nm == name)
            {
                return Some((*k, *t, *n, Some(inst_id), sp.clone()));
            }
            for (sp, imp_pkg, imp_item) in &inst.imports {
                if sp == prefix && imp_item.as_deref().is_none_or(|x| x == name) {
                    if let Some(p) = self.packages.get(imp_pkg) {
                        if let Some((_, k, t, n, _)) =
                            p.subroutines.iter().find(|(nm, k, _, _, _)| is_sub(*k) && nm == name)
                        {
                            return Some((*k, *t, *n, None, String::new()));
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
        if let Some((_, k, t, n, _)) = unit_sc.subroutines.iter().find(|(nm, k, _, _, _)| is_sub(*k) && nm == name) {
            return Some((*k, *t, *n, None, String::new()));
        }
        for (imp_pkg, imp_item) in &unit_sc.imports {
            if imp_item.as_deref().is_none_or(|x| x == name) {
                if let Some(p) = self.packages.get(imp_pkg) {
                    if let Some((_, k, t, n, _)) =
                        p.subroutines.iter().find(|(nm, k, _, _, _)| is_sub(*k) && nm == name)
                    {
                        return Some((*k, *t, *n, None, String::new()));
                    }
                }
            }
        }
        None
    }

    /// Resolves a dotted hierarchical symbol path `raw_path` (`a.b.sig`) written inside `from_inst`
    /// at generate scope `scope_prefix`: tries relative to `from_inst` (innermost generate prefix
    /// outward), then upward through ancestor instances, then from `$root` (`tops`).
    pub fn resolve_hierarchical(&self, from_inst: InstanceId, scope_prefix: &str, raw_path: &str) -> Option<SymbolId> {
        let clean = raw_path.strip_prefix("$root.").unwrap_or(raw_path);
        if raw_path.starts_with("$root.") {
            return self.symbol_by_path(clean);
        }
        // 1. Relative to current instance (walking generate prefixes outward).
        let inst = self.instance(from_inst);
        let mut prefix = scope_prefix;
        loop {
            if !prefix.is_empty() {
                let leaf = prefix.rsplit('.').next().unwrap_or(prefix);
                if let Some(rest) = clean.strip_prefix(&format!("{leaf}.")) {
                    if let Some(sym) = self.symbol_by_path(&format!("{}.{prefix}.{rest}", inst.path)) {
                        return Some(sym);
                    }
                }
            }
            let full = if prefix.is_empty() {
                format!("{}.{clean}", inst.path)
            } else {
                format!("{}.{prefix}.{clean}", inst.path)
            };
            if let Some(sym) = self.symbol_by_path(&full) {
                return Some(sym);
            }
            if prefix.is_empty() {
                break;
            }
            prefix = match prefix.rfind('.') {
                Some(i) => &prefix[..i],
                None => "",
            };
        }
        // 2. Relative to enclosing ancestor generate scopes & instances (including upward module-name match).
        let mut cur = Some(from_inst);
        while let Some(cid) = cur {
            let c = self.instance(cid);
            if let Some(rest) = clean
                .strip_prefix(&format!("{}.", c.name))
                .or_else(|| clean.strip_prefix(&format!("{}.", c.definition)))
            {
                if let Some(sym) = self.symbol_by_path(&format!("{}.{rest}", c.path)) {
                    return Some(sym);
                }
            }
            if let Some(sym) = self.symbol_by_path(&format!("{}.{clean}", c.path)) {
                return Some(sym);
            }
            // Check enclosing generate scopes between `c` and `c.parent` (when `c.rel_path` is e.g. `g[0].inner.leaf`).
            if let (Some(pid), Some((mut gp, _))) = (c.parent, c.rel_path.rsplit_once('.')) {
                let ppath = &self.instance(pid).path;
                loop {
                    let leaf = gp.rsplit('.').next().unwrap_or(gp);
                    if let Some(rest) = clean.strip_prefix(&format!("{leaf}.")) {
                        if let Some(sym) = self.symbol_by_path(&format!("{ppath}.{gp}.{rest}")) {
                            return Some(sym);
                        }
                    }
                    if let Some(sym) = self.symbol_by_path(&format!("{ppath}.{gp}.{clean}")) {
                        return Some(sym);
                    }
                    match gp.rsplit_once('.') {
                        Some((parent_gp, _)) => gp = parent_gp,
                        None => break,
                    }
                }
            }
            cur = c.parent;
        }
        // 3. Rooted at a top module (`top.u0.sig`).
        self.symbol_by_path(clean)
    }

    /// Resolves a hierarchical or package-scoped subroutine call path `raw_path`
    /// (`$unit::f`, `pkg::f`, `$root.top.f`, `u_sub.f`, `top.f`, `mid_mod.f`, `g[0].f`)
    /// written inside `from_inst` at generate scope `scope_prefix` (IEEE 1800-2023 §23.8).
    pub fn resolve_hierarchical_subroutine(
        &self,
        from_inst: InstanceId,
        scope_prefix: &str,
        raw_path: &str,
    ) -> Option<(ElabItemKind, usize, NodeId, Option<InstanceId>, String)> {
        if let Some((pkg, name)) = raw_path.split_once("::") {
            return self.resolve_subroutine(from_inst, scope_prefix, Some(pkg), name);
        }
        let Some((scope_part, fn_name)) = raw_path.rsplit_once('.') else {
            return self.resolve_subroutine(from_inst, scope_prefix, None, raw_path);
        };
        let lookup_in_path = |target_scope: &str| -> Option<(ElabItemKind, usize, NodeId, Option<InstanceId>, String)> {
            // Exact instance path (`top.u0` -> subroutine in `""` of `top.u0`).
            if let Some(iid) = self.instance_by_path(target_scope) {
                let inst = self.instance(iid);
                if let Some((sp, _, k, t, n)) =
                    inst.subroutines.iter().find(|(sp, nm, _, _, _)| sp.is_empty() && nm == fn_name)
                {
                    return Some((*k, *t, *n, Some(iid), sp.clone()));
                }
            }
            // Generate scope inside an instance (`top.g[0]` -> subroutine in `"g[0]"` of `top`).
            let mut split_at = target_scope.len();
            while let Some(dot) = target_scope[..split_at].rfind('.') {
                let inst_part = &target_scope[..dot];
                let gen_part = &target_scope[dot + 1..];
                if let Some(iid) = self.instance_by_path(inst_part) {
                    let inst = self.instance(iid);
                    if let Some((sp, _, k, t, n)) =
                        inst.subroutines.iter().find(|(sp, nm, _, _, _)| sp == gen_part && nm == fn_name)
                    {
                        return Some((*k, *t, *n, Some(iid), sp.clone()));
                    }
                }
                split_at = dot;
            }
            None
        };
        if let Some(rooted) = scope_part.strip_prefix("$root.") {
            return lookup_in_path(rooted);
        }
        if scope_part == "$root" {
            return None;
        }
        // 1. Relative to current instance (walking generate prefixes outward).
        let inst = self.instance(from_inst);
        let mut prefix = scope_prefix;
        loop {
            if !prefix.is_empty() {
                let leaf = prefix.rsplit('.').next().unwrap_or(prefix);
                if scope_part == leaf {
                    if let Some(found) = lookup_in_path(&format!("{}.{prefix}", inst.path)) {
                        return Some(found);
                    }
                } else if let Some(rest) = scope_part.strip_prefix(&format!("{leaf}.")) {
                    if let Some(found) = lookup_in_path(&format!("{}.{prefix}.{rest}", inst.path)) {
                        return Some(found);
                    }
                }
            }
            let cand = if prefix.is_empty() {
                format!("{}.{scope_part}", inst.path)
            } else {
                format!("{}.{prefix}.{scope_part}", inst.path)
            };
            if let Some(found) = lookup_in_path(&cand) {
                return Some(found);
            }
            if prefix.is_empty() {
                break;
            }
            prefix = match prefix.rfind('.') {
                Some(i) => &prefix[..i],
                None => "",
            };
        }
        // 2. Upward through enclosing generate scopes and ancestor instances (by instance or definition name).
        let mut cur = Some(from_inst);
        while let Some(cid) = cur {
            let c = self.instance(cid);
            if scope_part == c.name || scope_part == c.definition {
                if let Some(found) = lookup_in_path(&c.path) {
                    return Some(found);
                }
            }
            if let Some(rest) = scope_part
                .strip_prefix(&format!("{}.", c.name))
                .or_else(|| scope_part.strip_prefix(&format!("{}.", c.definition)))
            {
                if let Some(found) = lookup_in_path(&format!("{}.{rest}", c.path)) {
                    return Some(found);
                }
            }
            if let Some(found) = lookup_in_path(&format!("{}.{scope_part}", c.path)) {
                return Some(found);
            }
            if let (Some(pid), Some((mut gp, _))) = (c.parent, c.rel_path.rsplit_once('.')) {
                let ppath = &self.instance(pid).path;
                loop {
                    let leaf = gp.rsplit('.').next().unwrap_or(gp);
                    if scope_part == leaf {
                        if let Some(found) = lookup_in_path(&format!("{ppath}.{gp}")) {
                            return Some(found);
                        }
                    } else if let Some(rest) = scope_part.strip_prefix(&format!("{leaf}.")) {
                        if let Some(found) = lookup_in_path(&format!("{ppath}.{gp}.{rest}")) {
                            return Some(found);
                        }
                    }
                    if let Some(found) = lookup_in_path(&format!("{ppath}.{gp}.{scope_part}")) {
                        return Some(found);
                    }
                    match gp.rsplit_once('.') {
                        Some((parent_gp, _)) => gp = parent_gp,
                        None => break,
                    }
                }
            }
            cur = c.parent;
        }
        // 3. Rooted at a top module (`top.u0.fn_name`).
        lookup_in_path(scope_part)
    }

    /// Resolves a dotted hierarchical path to a child [`InstanceId`] (e.g. an interface instance
    /// `bus_i` or `g[0].bus_i` referenced inside `from_inst`).
    pub fn resolve_instance(&self, from_inst: InstanceId, scope_prefix: &str, raw_path: &str) -> Option<InstanceId> {
        let clean = raw_path.strip_prefix("$root.").unwrap_or(raw_path);
        if raw_path.starts_with("$root.") {
            return self.instance_by_path(clean);
        }
        let inst = self.instance(from_inst);
        let mut prefix = scope_prefix;
        loop {
            let full = if prefix.is_empty() {
                format!("{}.{clean}", inst.path)
            } else {
                format!("{}.{prefix}.{clean}", inst.path)
            };
            if let Some(id) = self.instance_by_path(&full) {
                return Some(id);
            }
            if prefix.is_empty() {
                break;
            }
            prefix = match prefix.rfind('.') {
                Some(i) => &prefix[..i],
                None => "",
            };
        }
        self.instance_by_path(clean)
    }

    /// Builds a nested [`ScopeNode`] browser tree for every top module, expanding generate
    /// block prefixes (`g[0]`) and child instances into hierarchical scopes.
    pub fn scope_tree(&self) -> Vec<ScopeNode> {
        self.tops.iter().map(|&t| self.build_scope_node(t)).collect()
    }

    fn build_scope_node(&self, inst_id: InstanceId) -> ScopeNode {
        let inst = self.instance(inst_id);
        let mut root = ScopeNode {
            path: inst.path.clone(),
            name: inst.name.clone(),
            module: inst.definition.clone(),
            signals: Vec::new(),
            children: Vec::new(),
        };
        let mut gen_map: BTreeMap<String, ScopeNode> = BTreeMap::new();
        for &sid in &inst.symbols {
            let sym = self.symbol(sid);
            let (kind, dir) = match &sym.kind {
                SymbolKind::Port { dir, .. } => ("port", Some(*dir)),
                SymbolKind::Var => ("var", None),
                SymbolKind::Net { .. } => ("net", None),
                SymbolKind::Param { .. } => ("param", None),
                SymbolKind::Genvar => ("genvar", None),
            };
            let sig = ScopeSignal {
                name: sym.name.clone(),
                path: sym.full_path.clone(),
                width: sym.ty.bit_width().unwrap_or(0),
                signed: sym.ty.is_signed(),
                four_state: sym.ty.is_four_state(),
                kind,
                dir,
            };
            match sym.rel_path.rsplit_once('.') {
                None => root.signals.push(sig),
                Some((gen_prefix, _)) => {
                    ensure_gen_scope(&inst.path, gen_prefix, &mut gen_map).signals.push(sig);
                }
            }
        }
        for &cid in &inst.children {
            let child_inst = self.instance(cid);
            let child_node = self.build_scope_node(cid);
            match child_inst.rel_path.rsplit_once('.') {
                None => root.children.push(child_node),
                Some((gen_prefix, _)) => {
                    ensure_gen_scope(&inst.path, gen_prefix, &mut gen_map).children.push(child_node);
                }
            }
        }
        for item in &inst.items {
            if !item.scope_prefix.is_empty() {
                ensure_gen_scope(&inst.path, &item.scope_prefix, &mut gen_map);
            }
        }
        let leaf_keys: Vec<String> = gen_map.keys().cloned().collect();
        for lk in &leaf_keys {
            let mut cur = lk.as_str();
            while let Some((parent_k, _)) = cur.rsplit_once('.') {
                ensure_gen_scope(&inst.path, parent_k, &mut gen_map);
                cur = parent_k;
            }
        }
        // Fold flat `gen_map` entries (`"g[0]"`, `"g[0].inner"`) into nested `ScopeNode`s,
        // attaching deepest scopes first while preserving ascending sibling order.
        let mut keys: Vec<String> = gen_map.keys().cloned().collect();
        keys.sort_by(|a, b| {
            let da = a.matches('.').count();
            let db = b.matches('.').count();
            db.cmp(&da).then_with(|| cmp_scope_key_natural(a, b))
        });
        for k in keys {
            let Some(node) = gen_map.remove(&k) else { continue };
            match k.rsplit_once('.') {
                Some((parent_k, _)) => {
                    ensure_gen_scope(&inst.path, parent_k, &mut gen_map).children.push(node);
                }
                None => root.children.push(node),
            }
        }
        root
    }
}

fn cmp_scope_seg_natural(a: &str, b: &str) -> std::cmp::Ordering {
    if let (Some((ab, ai)), Some((bb, bi))) = (split_indexed_seg(a), split_indexed_seg(b)) {
        return ab.cmp(bb).then_with(|| ai.cmp(&bi));
    }
    a.cmp(b)
}

fn split_indexed_seg(seg: &str) -> Option<(&str, i128)> {
    if let Some(base) = seg.strip_suffix(']') {
        let (name, idx_str) = base.rsplit_once('[')?;
        let idx = idx_str.parse::<i128>().ok()?;
        return Some((name, idx));
    }
    let digits_start = seg.rfind(|c: char| !c.is_ascii_digit()).map_or(0, |i| i + 1);
    if digits_start > 0 && digits_start < seg.len() {
        let idx = seg[digits_start..].parse::<i128>().ok()?;
        return Some((&seg[..digits_start], idx));
    }
    None
}

fn cmp_scope_key_natural(a: &str, b: &str) -> std::cmp::Ordering {
    let mut ia = a.split('.');
    let mut ib = b.split('.');
    loop {
        match (ia.next(), ib.next()) {
            (Some(sa), Some(sb)) => {
                let ord = cmp_scope_seg_natural(sa, sb);
                if ord != std::cmp::Ordering::Equal {
                    return ord;
                }
            }
            (None, Some(_)) => return std::cmp::Ordering::Less,
            (Some(_), None) => return std::cmp::Ordering::Greater,
            (None, None) => return std::cmp::Ordering::Equal,
        }
    }
}

fn ensure_gen_scope<'a>(
    inst_path: &str,
    gen_prefix: &str,
    map: &'a mut BTreeMap<String, ScopeNode>,
) -> &'a mut ScopeNode {
    let mut acc = String::new();
    for seg in gen_prefix.split('.') {
        if !acc.is_empty() {
            acc.push('.');
        }
        acc.push_str(seg);
        let key = acc.clone();
        map.entry(key.clone()).or_insert_with(|| ScopeNode {
            path: format!("{inst_path}.{key}"),
            name: seg.to_string(),
            module: "$generate".into(),
            signals: Vec::new(),
            children: Vec::new(),
        });
    }
    map.get_mut(gen_prefix).expect("inserted above")
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn total_bits_handles_extreme_i128_range_without_overflow() {
        let ty = RtlType::UnpackedArray {
            elem: Box::new(RtlType::Integral { width: 8, signed: false, four_state: true }),
            dims: vec![(i128::MAX, i128::MIN)],
        };
        assert_eq!(ty.total_bits(), None);
    }
}
