//! Canonical register-map IR types and integer literal parsers shared by
//! SystemRDL 2.0 and IEEE 1685 IP-XACT XML front ends.

use std::collections::BTreeMap;
use std::fmt;

/// Classification of a SystemRDL / IP-XACT diagnostic.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum RdlDiagKind {
    /// Lexical or syntactic error in SystemRDL 2.0 input.
    Syntax,
    /// Lexical or syntactic error in IEEE 1685 IP-XACT XML input.
    XmlSyntax,
    /// Missing or invalid semantic element in IP-XACT XML input.
    XmlSemantic,
    /// Register has zero bit width.
    RegisterZeroWidth,
    /// Field bit slice has `lsb > msb`.
    FieldInvertedSlice,
    /// Field `msb` is `>= reg.width_bits`.
    FieldWidthOverflow,
    /// Two fields in the same register share at least one bit position.
    FieldOverlap,
    /// Two registers in the same address map have colliding or overlapping byte ranges.
    RegisterOffsetCollision,
}

/// Structured diagnostic returned by SystemRDL/IP-XACT parsing and validation.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct RdlDiag {
    /// Diagnostic category.
    pub kind: RdlDiagKind,
    /// 1-based source line (`0` when produced by structural validation without source coordinates).
    pub line: u32,
    /// 1-based source column (`0` when unknown).
    pub column: u32,
    /// Human-readable error message.
    pub message: String,
}

impl RdlDiag {
    /// Creates a new [`RdlDiag`].
    pub fn new(kind: RdlDiagKind, line: u32, column: u32, message: impl Into<String>) -> Self {
        Self { kind, line, column, message: message.into() }
    }
}

impl fmt::Display for RdlDiag {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        if self.line > 0 && self.column > 0 {
            write!(f, "line {} col {}: {}", self.line, self.column, self.message)
        } else if self.line > 0 {
            write!(f, "line {}: {}", self.line, self.message)
        } else {
            f.write_str(&self.message)
        }
    }
}

impl std::error::Error for RdlDiag {}

/// Canonical parsed register bitfield definition shared by SystemRDL 2.0 and IP-XACT XML.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct RdlField {
    /// Field identifier.
    pub name: String,
    /// Most-significant bit index (inclusive, `>= lsb`).
    pub msb: u32,
    /// Least-significant bit index (inclusive).
    pub lsb: u32,
    /// Software access policy (`"rw"`, `"r"`, `"w"`, `"rw1"`, `"w1"`, `"na"`, ...).
    pub sw_access: String,
    /// Hardware access policy (`"r"`, `"w"`, `"rw"`, `"na"`, ...).
    pub hw_access: String,
    /// Optional reset value.
    pub reset_value: Option<u64>,
    /// Optional human-readable description.
    pub desc: String,
}

impl Default for RdlField {
    fn default() -> Self {
        Self {
            name: String::new(),
            msb: 0,
            lsb: 0,
            sw_access: "rw".to_string(),
            hw_access: "r".to_string(),
            reset_value: None,
            desc: String::new(),
        }
    }
}

/// Canonical parsed register instance within an [`RdlAddrMap`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct RdlReg {
    /// Register instance name.
    pub name: String,
    /// Byte offset relative to [`RdlAddrMap::base_addr`].
    pub offset: u64,
    /// Register bit width (default `32`).
    pub width_bits: u32,
    /// Optional human-readable description.
    pub desc: String,
    /// Bitfields declared inside this register, in declaration order.
    pub fields: Vec<RdlField>,
}

impl Default for RdlReg {
    fn default() -> Self {
        Self { name: String::new(), offset: 0, width_bits: 32, desc: String::new(), fields: Vec::new() }
    }
}

/// Type alias for [`RdlReg`].
pub type RdlRegister = RdlReg;

/// Canonical parsed top-level address map shared by SystemRDL 2.0 and IEEE 1685 IP-XACT XML.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct RdlAddrMap {
    /// Top-level address map / memoryMap name.
    pub name: String,
    /// Base byte address of the address map.
    pub base_addr: u64,
    /// Flattened registers in declaration order.
    pub registers: Vec<RdlReg>,
}

/// Side-table mapping addrmap/register/field keys to 1-based source line numbers
/// (kept separate from [`RdlAddrMap`] so canonical RDL and IP-XACT maps compare equal).
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct RdlLineMap {
    /// 1-based line of the `addrmap` / `<memoryMap>` declaration.
    pub map_line: u32,
    /// 1-based line of each register, keyed by register name.
    pub reg_lines: BTreeMap<String, u32>,
    /// 1-based line of each field, keyed by `(reg_name, field_name)`.
    pub field_lines: BTreeMap<(String, String), u32>,
}

impl RdlLineMap {
    /// Returns the 1-based line for register `reg_name`, or `0` if unknown.
    pub fn reg_line(&self, reg_name: &str) -> u32 {
        self.reg_lines.get(reg_name).copied().unwrap_or(0)
    }

    /// Returns the 1-based line for field `field_name` in `reg_name`, or `0` if unknown.
    pub fn field_line(&self, reg_name: &str, field_name: &str) -> u32 {
        self.field_lines.get(&(reg_name.to_string(), field_name.to_string())).copied().unwrap_or(0)
    }
}

/// Parses unsigned integer digits in `base` (ignoring `_` separators) with overflow checks.
pub(super) fn parse_digits_with_base(digits: &str, base: u64) -> Option<u64> {
    let mut val: u64 = 0;
    let mut any = false;
    for b in digits.bytes() {
        if b == b'_' {
            continue;
        }
        let d = match b {
            b'0'..=b'9' => u64::from(b - b'0'),
            b'a'..=b'f' => 10 + u64::from(b - b'a'),
            b'A'..=b'F' => 10 + u64::from(b - b'A'),
            _ => return None,
        };
        if d >= base {
            return None;
        }
        val = val.checked_mul(base)?.checked_add(d)?;
        any = true;
    }
    any.then_some(val)
}

/// Parses a SystemRDL 2.0 integer literal (`0x...`, `0b...`, `[size]'[hdbo]...`, or decimal).
pub(super) fn parse_rdl_int_literal(lit: &str) -> Option<u64> {
    if lit.is_empty() {
        return None;
    }
    if let Some(hex) = lit.strip_prefix("0x").or_else(|| lit.strip_prefix("0X")) {
        return parse_digits_with_base(hex, 16);
    }
    if let Some(bin) = lit.strip_prefix("0b").or_else(|| lit.strip_prefix("0B")) {
        return parse_digits_with_base(bin, 2);
    }
    if let Some((_, rhs)) = lit.split_once('\'') {
        let mut chars = rhs.bytes();
        let radix = match chars.next()?.to_ascii_lowercase() {
            b'h' => 16,
            b'd' => 10,
            b'b' => 2,
            b'o' => 8,
            _ => return None,
        };
        return parse_digits_with_base(&rhs[1..], radix);
    }
    parse_digits_with_base(lit, 10)
}

/// Parses an IP-XACT integer literal (including IEEE 1685-2009 `#<hex>` syntax).
pub(super) fn parse_ipxact_int(raw: &str) -> Option<u64> {
    let trimmed = raw.trim();
    if trimmed.is_empty() {
        return None;
    }
    if let Some(hex) = trimmed.strip_prefix('#') {
        return parse_digits_with_base(hex, 16);
    }
    parse_rdl_int_literal(trimmed)
}
