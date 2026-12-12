//! Pure-Rust SystemRDL 2.0 and IEEE 1685 IP-XACT XML register-map front end
//! and structural legality validator.
//!
//! - [`parse_system_rdl`]: Native SystemRDL 2.0 parser (`addrmap`, `regfile`,
//!   reusable and inline `reg`/`field` types, `[msb:lsb]` / `[bit]` slices,
//!   `sw`/`hw`/`reset`/`desc`/`regwidth` properties, explicit `@ offset` and
//!   auto-incremented byte offsets).
//! - [`parse_ipxact_xml`]: Zero-dependency IEEE 1685 IP-XACT XML parser
//!   (`ipxact:`, `spirit:`, or unprefixed `<memoryMap>`, `<addressBlock>`,
//!   `<registerFile>`, `<register>`, `<field>`) lowering into the exact same
//!   canonical [`RdlAddrMap`] schema.
//! - [`validate_rdl_addrmap`]: Enforces structural legality (rejecting
//!   overlapping field bit-slices, inverted slices, field bit-width overflow,
//!   zero-width registers, and exact or partial register/regfile byte-range
//!   address collisions).
//! - [`dump_rdl_json`]: Deterministic RFC 8259 JSON serialization.

use std::collections::{BTreeMap, HashMap};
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

/// Alias matching the C++23 `sv::ir_rdl::RdlRegister` name.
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

// ---- Structural validation (RDL-02) -----------------------------------------

/// Validates `map` for SystemRDL 2.0 / IEEE 1685 IP-XACT structural legality.
///
/// Rejects:
/// - zero-width registers ([`RdlDiagKind::RegisterZeroWidth`])
/// - inverted field bit slices `lsb > msb` ([`RdlDiagKind::FieldInvertedSlice`])
/// - fields exceeding register bit width `msb >= width_bits` ([`RdlDiagKind::FieldWidthOverflow`])
/// - overlapping field bit-slices within any register ([`RdlDiagKind::FieldOverlap`])
/// - exact or partial register/regfile byte-range address collisions ([`RdlDiagKind::RegisterOffsetCollision`])
pub fn validate_rdl_addrmap(map: &RdlAddrMap) -> Result<(), Vec<RdlDiag>> {
    let mut diags = Vec::new();

    for reg in &map.registers {
        if reg.width_bits == 0 {
            diags.push(RdlDiag::new(
                RdlDiagKind::RegisterZeroWidth,
                0,
                0,
                format!("register '{}' in '{}' has zero bit width", reg.name, map.name),
            ));
            continue;
        }
        for (i, fi) in reg.fields.iter().enumerate() {
            if fi.lsb > fi.msb {
                diags.push(RdlDiag::new(
                    RdlDiagKind::FieldInvertedSlice,
                    0,
                    0,
                    format!(
                        "field '{}' in register '{}' has inverted bit slice [{}:{}]",
                        fi.name, reg.name, fi.msb, fi.lsb
                    ),
                ));
            }
            if fi.msb >= reg.width_bits {
                diags.push(RdlDiag::new(
                    RdlDiagKind::FieldWidthOverflow,
                    0,
                    0,
                    format!(
                        "field '{}' [{}:{}] exceeds register '{}' width ({} bits)",
                        fi.name, fi.msb, fi.lsb, reg.name, reg.width_bits
                    ),
                ));
            }
            for fj in reg.fields.iter().skip(i + 1) {
                if fi.lsb <= fj.msb && fj.lsb <= fi.msb {
                    diags.push(RdlDiag::new(
                        RdlDiagKind::FieldOverlap,
                        0,
                        0,
                        format!(
                            "register '{}' has overlapping fields '{}' [{}:{}] and '{}' [{}:{}]",
                            reg.name, fi.name, fi.msb, fi.lsb, fj.name, fj.msb, fj.lsb
                        ),
                    ));
                }
            }
        }
    }

    for (i, ri) in map.registers.iter().enumerate() {
        let bytes_i = u64::from(ri.width_bits).div_ceil(8).max(1);
        let end_i = ri.offset.saturating_add(bytes_i - 1);
        for rj in map.registers.iter().skip(i + 1) {
            let bytes_j = u64::from(rj.width_bits).div_ceil(8).max(1);
            let end_j = rj.offset.saturating_add(bytes_j - 1);
            if ri.offset <= end_j && rj.offset <= end_i {
                diags.push(RdlDiag::new(
                    RdlDiagKind::RegisterOffsetCollision,
                    0,
                    0,
                    format!(
                        "address map '{}' has overlapping register offsets: '{}' @ 0x{:x} ({}B) collides with '{}' @ 0x{:x} ({}B)",
                        map.name, ri.name, ri.offset, bytes_i, rj.name, rj.offset, bytes_j
                    ),
                ));
            }
        }
    }

    if diags.is_empty() {
        Ok(())
    } else {
        Err(diags)
    }
}

fn attach_rdl_diag_lines(diags: &mut [RdlDiag], map: &RdlAddrMap, lines: &RdlLineMap) {
    for d in diags {
        if d.line > 0 {
            continue;
        }
        // Match field or register name in message to assign precise 1-based line from `RdlLineMap`.
        for reg in &map.registers {
            let rtag = format!("'{}'", reg.name);
            if d.message.contains(&rtag) {
                for f in &reg.fields {
                    let ftag = format!("'{}'", f.name);
                    if d.message.contains(&ftag) {
                        let fl = lines.field_line(&reg.name, &f.name);
                        if fl > 0 {
                            d.line = fl;
                        }
                    }
                }
                if d.line == 0 {
                    let rl = lines.reg_line(&reg.name);
                    if rl > 0 {
                        d.line = rl;
                    }
                }
            }
        }
        if d.line == 0 && lines.map_line > 0 {
            d.line = lines.map_line;
        }
    }
}

// ---- Integer literal parsing ------------------------------------------------

fn parse_digits_with_base(digits: &str, base: u64) -> Option<u64> {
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

fn parse_rdl_int_literal(lit: &str) -> Option<u64> {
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

fn parse_ipxact_int(raw: &str) -> Option<u64> {
    let trimmed = raw.trim();
    if trimmed.is_empty() {
        return None;
    }
    // IEEE 1685-2009 `#<hex>` literal.
    if let Some(hex) = trimmed.strip_prefix('#') {
        return parse_digits_with_base(hex, 16);
    }
    parse_rdl_int_literal(trimmed)
}

// ---- SystemRDL 2.0 Lexer & Parser (RDL-01) ----------------------------------

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum TokKind {
    Eof,
    Ident,
    Int,
    Str,
    LBrace,
    RBrace,
    LBracket,
    RBracket,
    LParen,
    RParen,
    Semi,
    Colon,
    Equals,
    At,
    Comma,
    PlusEquals,
    Other,
}

#[derive(Clone, Debug)]
struct Token {
    kind: TokKind,
    text: String,
    int_val: u64,
    line: u32,
    col: u32,
}

fn lex_rdl(raw_src: &str) -> Result<Vec<Token>, RdlDiag> {
    let src = raw_src.strip_prefix('\u{FEFF}').unwrap_or(raw_src);
    let bytes = src.as_bytes();
    let mut tokens = Vec::new();
    let mut i = 0usize;
    let mut line = 1u32;
    let mut col = 1u32;

    let advance_byte = |i: &mut usize, line: &mut u32, col: &mut u32| -> u8 {
        let b = bytes[*i];
        *i += 1;
        if b == b'\n' {
            *line += 1;
            *col = 1;
        } else {
            *col += 1;
        }
        b
    };

    while i < bytes.len() {
        let b = bytes[i];
        if b.is_ascii_whitespace() {
            advance_byte(&mut i, &mut line, &mut col);
            continue;
        }
        // Line comment `// ...`
        if b == b'/' && i + 1 < bytes.len() && bytes[i + 1] == b'/' {
            while i < bytes.len() && bytes[i] != b'\n' {
                advance_byte(&mut i, &mut line, &mut col);
            }
            continue;
        }
        // Block comment `/* ... */`
        if b == b'/' && i + 1 < bytes.len() && bytes[i + 1] == b'*' {
            let start_line = line;
            let start_col = col;
            advance_byte(&mut i, &mut line, &mut col);
            advance_byte(&mut i, &mut line, &mut col);
            let mut closed = false;
            while i + 1 < bytes.len() {
                if bytes[i] == b'*' && bytes[i + 1] == b'/' {
                    advance_byte(&mut i, &mut line, &mut col);
                    advance_byte(&mut i, &mut line, &mut col);
                    closed = true;
                    break;
                }
                advance_byte(&mut i, &mut line, &mut col);
            }
            if !closed {
                return Err(RdlDiag::new(
                    RdlDiagKind::Syntax,
                    start_line,
                    start_col,
                    format!("SystemRDL line {start_line}: unterminated block comment"),
                ));
            }
            continue;
        }

        let tok_line = line;
        let tok_col = col;

        // String literal `"..."`
        if b == b'"' {
            advance_byte(&mut i, &mut line, &mut col);
            let mut buf = String::new();
            let mut closed = false;
            while i < bytes.len() {
                let rest = &src[i..];
                let ch = rest.chars().next().expect("non-empty slice");
                let clen = ch.len_utf8();
                i += clen;
                if ch == '\n' {
                    line += 1;
                    col = 1;
                } else {
                    col += 1;
                }
                if ch == '"' {
                    closed = true;
                    break;
                }
                if ch == '\\' && i < bytes.len() {
                    let esc = src[i..].chars().next().expect("non-empty slice");
                    i += esc.len_utf8();
                    if esc == '\n' {
                        line += 1;
                        col = 1;
                    } else {
                        col += 1;
                    }
                    match esc {
                        'n' => buf.push('\n'),
                        't' => buf.push('\t'),
                        'r' => buf.push('\r'),
                        '"' => buf.push('"'),
                        '\\' => buf.push('\\'),
                        other => buf.push(other),
                    }
                } else {
                    buf.push(ch);
                }
            }
            if !closed {
                return Err(RdlDiag::new(
                    RdlDiagKind::Syntax,
                    tok_line,
                    tok_col,
                    format!("SystemRDL line {tok_line}: unterminated string literal"),
                ));
            }
            tokens.push(Token { kind: TokKind::Str, text: buf, int_val: 0, line: tok_line, col: tok_col });
            continue;
        }

        // Numeric literal: decimal, `0x...`, `0b...`, or Verilog `[size]'[hdbo]...`
        if b.is_ascii_digit() || (b == b'\'' && i + 1 < bytes.len() && bytes[i + 1].is_ascii_alphabetic()) {
            let start = i;
            while i < bytes.len() && (bytes[i].is_ascii_alphanumeric() || bytes[i] == b'_' || bytes[i] == b'\'') {
                advance_byte(&mut i, &mut line, &mut col);
            }
            let raw = &src[start..i];
            let Some(val) = parse_rdl_int_literal(raw) else {
                return Err(RdlDiag::new(
                    RdlDiagKind::Syntax,
                    tok_line,
                    tok_col,
                    format!("SystemRDL line {tok_line}: invalid integer literal '{raw}'"),
                ));
            };
            tokens.push(Token {
                kind: TokKind::Int,
                text: raw.to_string(),
                int_val: val,
                line: tok_line,
                col: tok_col,
            });
            continue;
        }

        // Identifier / keyword
        if b.is_ascii_alphabetic() || b == b'_' {
            let start = i;
            while i < bytes.len() && (bytes[i].is_ascii_alphanumeric() || bytes[i] == b'_') {
                advance_byte(&mut i, &mut line, &mut col);
            }
            tokens.push(Token {
                kind: TokKind::Ident,
                text: src[start..i].to_string(),
                int_val: 0,
                line: tok_line,
                col: tok_col,
            });
            continue;
        }

        // `+=`
        if b == b'+' && i + 1 < bytes.len() && bytes[i + 1] == b'=' {
            advance_byte(&mut i, &mut line, &mut col);
            advance_byte(&mut i, &mut line, &mut col);
            tokens.push(Token {
                kind: TokKind::PlusEquals,
                text: "+=".to_string(),
                int_val: 0,
                line: tok_line,
                col: tok_col,
            });
            continue;
        }

        let ch = src[i..].chars().next().expect("non-empty slice");
        i += ch.len_utf8();
        col += 1;
        let kind = match ch {
            '{' => TokKind::LBrace,
            '}' => TokKind::RBrace,
            '[' => TokKind::LBracket,
            ']' => TokKind::RBracket,
            '(' => TokKind::LParen,
            ')' => TokKind::RParen,
            ';' => TokKind::Semi,
            ':' => TokKind::Colon,
            '=' => TokKind::Equals,
            '@' => TokKind::At,
            ',' => TokKind::Comma,
            _ => TokKind::Other,
        };
        tokens.push(Token { kind, text: ch.to_string(), int_val: 0, line: tok_line, col: tok_col });
    }

    tokens.push(Token { kind: TokKind::Eof, text: String::new(), int_val: 0, line, col });
    Ok(tokens)
}

#[derive(Clone)]
struct FieldDefaults {
    sw_access: String,
    hw_access: String,
    reset_value: Option<u64>,
}

impl Default for FieldDefaults {
    fn default() -> Self {
        Self { sw_access: "rw".to_string(), hw_access: "r".to_string(), reset_value: None }
    }
}

#[derive(Clone)]
struct RegTemplate {
    reg: RdlReg,
    field_lines: Vec<(String, u32)>,
}

#[derive(Clone)]
struct RegFileEntry {
    reg: RdlReg,
    line: u32,
    field_lines: Vec<(String, u32)>,
}

#[derive(Clone)]
struct RegFileTemplate {
    regs: Vec<RegFileEntry>,
}

struct RdlParser {
    tokens: Vec<Token>,
    pos: usize,
    reg_types: HashMap<String, RegTemplate>,
    field_types: HashMap<String, RdlField>,
    regfile_types: HashMap<String, RegFileTemplate>,
}

impl RdlParser {
    fn new(tokens: Vec<Token>) -> Self {
        Self { tokens, pos: 0, reg_types: HashMap::new(), field_types: HashMap::new(), regfile_types: HashMap::new() }
    }

    fn peek(&self, offset: usize) -> &Token {
        let idx = self.pos.saturating_add(offset);
        self.tokens.get(idx).unwrap_or_else(|| self.tokens.last().expect("EOF token"))
    }

    fn at_end(&self) -> bool {
        self.peek(0).kind == TokKind::Eof
    }

    fn consume(&mut self) -> Token {
        let tok = self.peek(0).clone();
        if self.pos + 1 < self.tokens.len() {
            self.pos += 1;
        }
        tok
    }

    fn eat(&mut self, kind: TokKind) -> bool {
        if self.peek(0).kind == kind {
            self.consume();
            true
        } else {
            false
        }
    }

    fn fail(&self, msg: impl Into<String>) -> RdlDiag {
        let tok = self.peek(0);
        let msg = msg.into();
        RdlDiag::new(
            RdlDiagKind::Syntax,
            tok.line,
            tok.col,
            format!("SystemRDL line {} col {}: {msg}", tok.line, tok.col),
        )
    }

    fn expect(&mut self, kind: TokKind, desc: &str) -> Result<Token, RdlDiag> {
        if self.peek(0).kind != kind {
            return Err(self.fail(format!("expected {desc}, got '{}'", self.peek(0).text)));
        }
        Ok(self.consume())
    }

    fn skip_until_semi(&mut self) {
        let mut brace_depth = 0i32;
        while !self.at_end() {
            match self.peek(0).kind {
                TokKind::LBrace => {
                    brace_depth += 1;
                    self.consume();
                }
                TokKind::RBrace => {
                    if brace_depth == 0 {
                        break;
                    }
                    brace_depth -= 1;
                    self.consume();
                }
                TokKind::Semi if brace_depth == 0 => {
                    self.consume();
                    break;
                }
                _ => {
                    self.consume();
                }
            }
        }
    }

    fn parse_top(&mut self) -> Result<(RdlAddrMap, RdlLineMap), RdlDiag> {
        let mut parsed: Option<(RdlAddrMap, RdlLineMap)> = None;
        while !self.at_end() {
            if self.eat(TokKind::Semi) {
                continue;
            }
            if self.peek(0).kind == TokKind::Ident {
                match self.peek(0).text.as_str() {
                    "reg" => {
                        self.parse_top_level_reg_type()?;
                        continue;
                    }
                    "field" => {
                        self.parse_top_level_field_type()?;
                        continue;
                    }
                    "regfile" => {
                        self.parse_top_level_regfile_type()?;
                        continue;
                    }
                    "addrmap" => {
                        parsed = Some(self.parse_addrmap()?);
                        continue;
                    }
                    _ => {}
                }
            }
            return Err(self.fail(format!("unexpected top-level token '{}'", self.peek(0).text)));
        }
        parsed.ok_or_else(|| RdlDiag::new(RdlDiagKind::Syntax, 1, 1, "SystemRDL input does not contain an 'addrmap'"))
    }

    fn parse_top_level_field_type(&mut self) -> Result<(), RdlDiag> {
        self.consume(); // `field`
        if self.peek(0).kind != TokKind::Ident {
            return Err(self.fail("expected type name after top-level 'field'"));
        }
        let name = self.consume().text;
        let tmpl = self.parse_field_body(&FieldDefaults::default())?;
        self.field_types.insert(name, tmpl);
        self.expect(TokKind::Semi, "';' after field type definition")?;
        Ok(())
    }

    fn parse_top_level_reg_type(&mut self) -> Result<(), RdlDiag> {
        self.consume(); // `reg`
        if self.peek(0).kind != TokKind::Ident {
            return Err(self.fail("expected type name after top-level 'reg'"));
        }
        let name = self.consume().text;
        let tmpl = self.parse_reg_body(32)?;
        self.reg_types.insert(name, tmpl);
        self.expect(TokKind::Semi, "';' after reg type definition")?;
        Ok(())
    }

    fn parse_top_level_regfile_type(&mut self) -> Result<(), RdlDiag> {
        self.consume(); // `regfile`
        if self.peek(0).kind != TokKind::Ident {
            return Err(self.fail("expected type name after top-level 'regfile'"));
        }
        let name = self.consume().text;
        let tmpl = self.parse_regfile_body(32)?;
        self.regfile_types.insert(name, tmpl);
        self.expect(TokKind::Semi, "';' after regfile type definition")?;
        Ok(())
    }

    fn parse_addrmap(&mut self) -> Result<(RdlAddrMap, RdlLineMap), RdlDiag> {
        let kw = self.consume(); // `addrmap`
        let mut map = RdlAddrMap::default();
        let mut lines = RdlLineMap { map_line: kw.line, ..RdlLineMap::default() };
        if self.peek(0).kind == TokKind::Ident {
            map.name = self.consume().text;
        }
        self.expect(TokKind::LBrace, "'{' to start addrmap body")?;

        let mut default_regwidth = 32u32;
        let mut next_offset = 0u64;

        while !self.at_end() && self.peek(0).kind != TokKind::RBrace {
            if self.eat(TokKind::Semi) {
                continue;
            }
            if self.peek(0).kind == TokKind::Ident && self.peek(0).text == "default" {
                self.consume();
                if self.peek(0).kind == TokKind::Ident && self.peek(0).text == "regwidth" {
                    self.consume();
                    self.expect(TokKind::Equals, "'=' after regwidth")?;
                    if self.peek(0).kind != TokKind::Int
                        || self.peek(0).int_val == 0
                        || self.peek(0).int_val > u64::from(u32::MAX)
                    {
                        return Err(self.fail("expected positive integer for default regwidth"));
                    }
                    default_regwidth = self.consume().int_val as u32;
                    self.expect(TokKind::Semi, "';' after default regwidth")?;
                } else {
                    self.skip_until_semi();
                }
                continue;
            }
            if self.peek(0).kind == TokKind::Ident && self.peek(0).text == "reg" {
                self.parse_reg_decl_in_map(default_regwidth, &mut next_offset, &mut map, &mut lines)?;
                continue;
            }
            if self.peek(0).kind == TokKind::Ident && self.peek(0).text == "regfile" {
                self.parse_regfile_decl_in_map(default_regwidth, &mut next_offset, &mut map, &mut lines)?;
                continue;
            }
            if self.peek(0).kind == TokKind::Ident && self.peek(0).text == "field" {
                self.parse_top_level_field_type()?;
                continue;
            }
            if self.peek(0).kind == TokKind::Ident && self.reg_types.contains_key(&self.peek(0).text) {
                let type_name = self.consume().text;
                let tmpl = self.reg_types[&type_name].clone();
                self.parse_reg_instances(&tmpl, &mut next_offset, &mut map, &mut lines)?;
                continue;
            }
            if self.peek(0).kind == TokKind::Ident && self.regfile_types.contains_key(&self.peek(0).text) {
                let type_name = self.consume().text;
                let tmpl = self.regfile_types[&type_name].clone();
                self.parse_regfile_instances(&tmpl, &mut next_offset, &mut map, &mut lines)?;
                continue;
            }
            if self.peek(0).kind == TokKind::Ident && self.peek(1).kind == TokKind::Equals {
                let prop = self.consume().text;
                self.consume(); // `=`
                if prop == "base_addr" && self.peek(0).kind == TokKind::Int {
                    map.base_addr = self.consume().int_val;
                } else if prop == "regwidth"
                    && self.peek(0).kind == TokKind::Int
                    && self.peek(0).int_val > 0
                    && self.peek(0).int_val <= u64::from(u32::MAX)
                {
                    default_regwidth = self.consume().int_val as u32;
                } else {
                    self.skip_until_semi();
                    continue;
                }
                self.expect(TokKind::Semi, "';' after addrmap property")?;
                continue;
            }
            if self.peek(0).kind == TokKind::Ident && self.peek(1).kind == TokKind::Ident {
                return Err(self.fail(format!("unknown register type '{}'", self.peek(0).text)));
            }
            self.skip_until_semi();
        }

        self.expect(TokKind::RBrace, "'}' to close addrmap body")?;

        if self.peek(0).kind == TokKind::Ident {
            let trailing = self.consume().text;
            if map.name.is_empty() {
                map.name = trailing;
            }
        }
        if self.eat(TokKind::At) {
            if self.peek(0).kind != TokKind::Int {
                return Err(self.fail("expected integer address after '@' on addrmap"));
            }
            map.base_addr = self.consume().int_val;
        }
        self.expect(TokKind::Semi, "';' after addrmap declaration")?;

        if map.name.is_empty() {
            return Err(RdlDiag::new(RdlDiagKind::Syntax, kw.line, kw.col, "SystemRDL addrmap is missing a name"));
        }
        Ok((map, lines))
    }

    fn parse_reg_decl_in_map(
        &mut self,
        default_regwidth: u32,
        next_offset: &mut u64,
        map: &mut RdlAddrMap,
        lines: &mut RdlLineMap,
    ) -> Result<(), RdlDiag> {
        self.consume(); // `reg`
        let type_name = if self.peek(0).kind == TokKind::Ident { Some(self.consume().text) } else { None };
        let tmpl = self.parse_reg_body(default_regwidth)?;
        if let Some(tn) = type_name {
            self.reg_types.insert(tn, tmpl.clone());
        }
        if self.eat(TokKind::Semi) {
            return Ok(());
        }
        self.parse_reg_instances(&tmpl, next_offset, map, lines)
    }

    fn parse_regfile_body(&mut self, default_regwidth: u32) -> Result<RegFileTemplate, RdlDiag> {
        self.expect(TokKind::LBrace, "'{' to start regfile body")?;
        let mut sub_map = RdlAddrMap::default();
        let mut sub_lines = RdlLineMap::default();
        let mut sub_next = 0u64;
        let mut rf_regwidth = default_regwidth;

        while !self.at_end() && self.peek(0).kind != TokKind::RBrace {
            if self.eat(TokKind::Semi) {
                continue;
            }
            if self.peek(0).kind == TokKind::Ident && self.peek(0).text == "default" {
                self.consume();
                if self.peek(0).kind == TokKind::Ident && self.peek(0).text == "regwidth" {
                    self.consume();
                    self.expect(TokKind::Equals, "'=' after regwidth")?;
                    if self.peek(0).kind != TokKind::Int
                        || self.peek(0).int_val == 0
                        || self.peek(0).int_val > u64::from(u32::MAX)
                    {
                        return Err(self.fail("expected positive integer for default regwidth"));
                    }
                    rf_regwidth = self.consume().int_val as u32;
                    self.expect(TokKind::Semi, "';' after default regwidth")?;
                } else {
                    self.skip_until_semi();
                }
                continue;
            }
            if self.peek(0).kind == TokKind::Ident && self.peek(0).text == "reg" {
                self.parse_reg_decl_in_map(rf_regwidth, &mut sub_next, &mut sub_map, &mut sub_lines)?;
                continue;
            }
            if self.peek(0).kind == TokKind::Ident && self.peek(0).text == "regfile" {
                self.parse_regfile_decl_in_map(rf_regwidth, &mut sub_next, &mut sub_map, &mut sub_lines)?;
                continue;
            }
            if self.peek(0).kind == TokKind::Ident && self.reg_types.contains_key(&self.peek(0).text) {
                let type_name = self.consume().text;
                let tmpl = self.reg_types[&type_name].clone();
                self.parse_reg_instances(&tmpl, &mut sub_next, &mut sub_map, &mut sub_lines)?;
                continue;
            }
            if self.peek(0).kind == TokKind::Ident && self.regfile_types.contains_key(&self.peek(0).text) {
                let type_name = self.consume().text;
                let tmpl = self.regfile_types[&type_name].clone();
                self.parse_regfile_instances(&tmpl, &mut sub_next, &mut sub_map, &mut sub_lines)?;
                continue;
            }
            self.skip_until_semi();
        }
        self.expect(TokKind::RBrace, "'}' to close regfile body")?;

        let regs = sub_map
            .registers
            .into_iter()
            .map(|reg| {
                let line = sub_lines.reg_line(&reg.name);
                let field_lines =
                    reg.fields.iter().map(|f| (f.name.clone(), sub_lines.field_line(&reg.name, &f.name))).collect();
                RegFileEntry { reg, line, field_lines }
            })
            .collect();
        Ok(RegFileTemplate { regs })
    }

    fn parse_regfile_decl_in_map(
        &mut self,
        default_regwidth: u32,
        next_offset: &mut u64,
        map: &mut RdlAddrMap,
        lines: &mut RdlLineMap,
    ) -> Result<(), RdlDiag> {
        self.consume(); // `regfile`
        let type_name = if self.peek(0).kind == TokKind::Ident { Some(self.consume().text) } else { None };
        let tmpl = self.parse_regfile_body(default_regwidth)?;
        if let Some(tn) = type_name {
            self.regfile_types.insert(tn, tmpl.clone());
        }
        if self.eat(TokKind::Semi) {
            return Ok(());
        }
        self.parse_regfile_instances(&tmpl, next_offset, map, lines)
    }

    fn parse_regfile_instances(
        &mut self,
        tmpl: &RegFileTemplate,
        next_offset: &mut u64,
        map: &mut RdlAddrMap,
        lines: &mut RdlLineMap,
    ) -> Result<(), RdlDiag> {
        loop {
            if self.peek(0).kind != TokKind::Ident {
                return Err(self.fail("expected regfile instance name"));
            }
            let rf_tok = self.consume();
            let rf_inst = rf_tok.text;
            let mut rf_base = *next_offset;
            let mut has_explicit_offset = false;
            while !self.at_end() && self.peek(0).kind != TokKind::Semi && self.peek(0).kind != TokKind::Comma {
                if self.eat(TokKind::At) {
                    if self.peek(0).kind != TokKind::Int {
                        return Err(self.fail("expected integer offset after '@' on regfile"));
                    }
                    rf_base = self.consume().int_val;
                    has_explicit_offset = true;
                } else {
                    self.consume();
                }
            }
            let mut max_end = rf_base;
            for entry in &tmpl.regs {
                let mut copy = entry.reg.clone();
                copy.name = format!("{rf_inst}_{}", entry.reg.name);
                copy.offset = rf_base.saturating_add(entry.reg.offset);
                let rbytes = u64::from(copy.width_bits).div_ceil(8).max(1);
                max_end = max_end.max(copy.offset.saturating_add(rbytes));
                lines.reg_lines.insert(copy.name.clone(), if entry.line > 0 { entry.line } else { rf_tok.line });
                for (fname, fline) in &entry.field_lines {
                    lines.field_lines.insert((copy.name.clone(), fname.clone()), *fline);
                }
                map.registers.push(copy);
            }
            if !has_explicit_offset || max_end > *next_offset {
                *next_offset = max_end;
            }
            if self.eat(TokKind::Comma) {
                continue;
            }
            break;
        }
        self.expect(TokKind::Semi, "';' after regfile instantiation")?;
        Ok(())
    }

    fn parse_reg_instances(
        &mut self,
        tmpl: &RegTemplate,
        next_offset: &mut u64,
        map: &mut RdlAddrMap,
        lines: &mut RdlLineMap,
    ) -> Result<(), RdlDiag> {
        loop {
            if self.peek(0).kind != TokKind::Ident {
                return Err(self.fail("expected register instance name"));
            }
            let inst_tok = self.consume();
            let mut inst = tmpl.reg.clone();
            inst.name = inst_tok.text;

            if self.eat(TokKind::LBracket) {
                while !self.at_end() && self.peek(0).kind != TokKind::RBracket {
                    self.consume();
                }
                self.expect(TokKind::RBracket, "']' after register array dimension")?;
            }

            let byte_size = u64::from(inst.width_bits).div_ceil(8).max(1);
            let mut has_explicit_offset = false;

            while !self.at_end() && self.peek(0).kind != TokKind::Semi && self.peek(0).kind != TokKind::Comma {
                if self.eat(TokKind::At) {
                    if self.peek(0).kind != TokKind::Int {
                        return Err(self.fail("expected integer register offset after '@'"));
                    }
                    inst.offset = self.consume().int_val;
                    has_explicit_offset = true;
                } else if self.eat(TokKind::PlusEquals) {
                    if self.peek(0).kind != TokKind::Int {
                        return Err(self.fail("expected integer stride after '+='"));
                    }
                    self.consume();
                } else if self.eat(TokKind::Equals) {
                    if self.peek(0).kind != TokKind::Int {
                        return Err(self.fail("expected integer reset after '='"));
                    }
                    self.consume();
                } else {
                    return Err(
                        self.fail(format!("unexpected token '{}' in register instantiation", self.peek(0).text))
                    );
                }
            }

            if !has_explicit_offset {
                inst.offset = *next_offset;
            }
            *next_offset = inst.offset.saturating_add(byte_size);
            lines.reg_lines.insert(inst.name.clone(), inst_tok.line);
            for (fname, fline) in &tmpl.field_lines {
                lines.field_lines.insert((inst.name.clone(), fname.clone()), *fline);
            }
            map.registers.push(inst);

            if self.eat(TokKind::Comma) {
                continue;
            }
            break;
        }
        self.expect(TokKind::Semi, "';' after register instantiation")?;
        Ok(())
    }

    fn parse_reg_body(&mut self, default_regwidth: u32) -> Result<RegTemplate, RdlDiag> {
        self.expect(TokKind::LBrace, "'{' to start reg body")?;
        let mut reg = RdlReg { width_bits: default_regwidth, ..RdlReg::default() };
        let mut field_lines = Vec::new();
        let mut defaults = FieldDefaults::default();
        let mut next_bit = 0u32;

        while !self.at_end() && self.peek(0).kind != TokKind::RBrace {
            if self.eat(TokKind::Semi) {
                continue;
            }
            if self.peek(0).kind == TokKind::Ident && self.peek(0).text == "default" {
                self.consume();
                if self.peek(0).kind == TokKind::Ident && self.peek(1).kind == TokKind::Equals {
                    let prop = self.consume().text;
                    self.consume(); // `=`
                    if prop == "sw" && self.peek(0).kind == TokKind::Ident {
                        defaults.sw_access = self.consume().text;
                    } else if prop == "hw" && self.peek(0).kind == TokKind::Ident {
                        defaults.hw_access = self.consume().text;
                    } else if prop == "reset" && self.peek(0).kind == TokKind::Int {
                        defaults.reset_value = Some(self.consume().int_val);
                    } else {
                        self.skip_until_semi();
                        continue;
                    }
                    self.expect(TokKind::Semi, "';' after default field property")?;
                } else {
                    self.skip_until_semi();
                }
                continue;
            }
            if self.peek(0).kind == TokKind::Ident && self.peek(0).text == "field" {
                self.consume(); // `field`
                let ftype_name = if self.peek(0).kind == TokKind::Ident { Some(self.consume().text) } else { None };
                let ftmpl = self.parse_field_body(&defaults)?;
                if let Some(ftn) = ftype_name {
                    self.field_types.insert(ftn, ftmpl.clone());
                }
                if self.eat(TokKind::Semi) {
                    continue;
                }
                self.parse_field_instances(&ftmpl, &mut next_bit, &mut reg, &mut field_lines)?;
                continue;
            }
            if self.peek(0).kind == TokKind::Ident && self.field_types.contains_key(&self.peek(0).text) {
                let ftype_name = self.consume().text;
                let ftmpl = self.field_types[&ftype_name].clone();
                self.parse_field_instances(&ftmpl, &mut next_bit, &mut reg, &mut field_lines)?;
                continue;
            }
            if self.peek(0).kind == TokKind::Ident && self.peek(1).kind == TokKind::Equals {
                let prop = self.consume().text;
                self.consume(); // `=`
                if prop == "regwidth" {
                    if self.peek(0).kind != TokKind::Int
                        || self.peek(0).int_val == 0
                        || self.peek(0).int_val > u64::from(u32::MAX)
                    {
                        return Err(self.fail("expected positive integer for regwidth"));
                    }
                    reg.width_bits = self.consume().int_val as u32;
                } else if prop == "desc" && self.peek(0).kind == TokKind::Str {
                    reg.desc = self.consume().text;
                } else {
                    self.skip_until_semi();
                    continue;
                }
                self.expect(TokKind::Semi, "';' after reg property")?;
                continue;
            }
            self.skip_until_semi();
        }

        self.expect(TokKind::RBrace, "'}' to close reg body")?;
        Ok(RegTemplate { reg, field_lines })
    }

    fn parse_field_body(&mut self, defaults: &FieldDefaults) -> Result<RdlField, RdlDiag> {
        self.expect(TokKind::LBrace, "'{' to start field body")?;
        let mut fld = RdlField {
            sw_access: defaults.sw_access.clone(),
            hw_access: defaults.hw_access.clone(),
            reset_value: defaults.reset_value,
            ..RdlField::default()
        };

        while !self.at_end() && self.peek(0).kind != TokKind::RBrace {
            if self.eat(TokKind::Semi) {
                continue;
            }
            if self.peek(0).kind == TokKind::Ident && self.peek(1).kind == TokKind::Equals {
                let prop = self.consume().text;
                self.consume(); // `=`
                if prop == "sw" && self.peek(0).kind == TokKind::Ident {
                    fld.sw_access = self.consume().text;
                } else if prop == "hw" && self.peek(0).kind == TokKind::Ident {
                    fld.hw_access = self.consume().text;
                } else if prop == "reset" && self.peek(0).kind == TokKind::Int {
                    fld.reset_value = Some(self.consume().int_val);
                } else if prop == "desc" && self.peek(0).kind == TokKind::Str {
                    fld.desc = self.consume().text;
                } else {
                    self.skip_until_semi();
                    continue;
                }
                self.expect(TokKind::Semi, "';' after field property")?;
                continue;
            }
            self.skip_until_semi();
        }

        self.expect(TokKind::RBrace, "'}' to close field body")?;
        Ok(fld)
    }

    fn parse_field_instances(
        &mut self,
        tmpl: &RdlField,
        next_bit: &mut u32,
        reg: &mut RdlReg,
        field_lines: &mut Vec<(String, u32)>,
    ) -> Result<(), RdlDiag> {
        loop {
            if self.peek(0).kind != TokKind::Ident {
                return Err(self.fail("expected field instance name"));
            }
            let ftok = self.consume();
            let mut inst = tmpl.clone();
            inst.name = ftok.text;

            if self.eat(TokKind::LBracket) {
                if self.peek(0).kind != TokKind::Int || self.peek(0).int_val > u64::from(u32::MAX) {
                    return Err(self.fail("expected bit index inside '[...]'"));
                }
                let first_bit = self.consume().int_val as u32;
                if self.eat(TokKind::Colon) {
                    if self.peek(0).kind != TokKind::Int || self.peek(0).int_val > u64::from(u32::MAX) {
                        return Err(self.fail("expected second bit index after ':'"));
                    }
                    let second_bit = self.consume().int_val as u32;
                    inst.msb = first_bit.max(second_bit);
                    inst.lsb = first_bit.min(second_bit);
                } else {
                    inst.msb = first_bit;
                    inst.lsb = first_bit;
                }
                self.expect(TokKind::RBracket, "']' after field bit slice")?;
                *next_bit = inst.msb.saturating_add(1);
            } else {
                inst.msb = *next_bit;
                inst.lsb = *next_bit;
                *next_bit = next_bit.saturating_add(1);
            }

            if self.eat(TokKind::Equals) {
                if self.peek(0).kind != TokKind::Int {
                    return Err(self.fail("expected integer reset value after '=' on field"));
                }
                inst.reset_value = Some(self.consume().int_val);
            }

            field_lines.push((inst.name.clone(), ftok.line));
            reg.fields.push(inst);

            if self.eat(TokKind::Comma) {
                continue;
            }
            break;
        }
        self.expect(TokKind::Semi, "';' after field instantiation")?;
        Ok(())
    }
}

/// Parses a SystemRDL 2.0 text buffer into a validated canonical [`RdlAddrMap`]
/// along with a [`RdlLineMap`] recording 1-based declaration line numbers.
pub fn parse_system_rdl_with_lines(source: &str) -> Result<(RdlAddrMap, RdlLineMap), RdlDiag> {
    let tokens = lex_rdl(source)?;
    let mut parser = RdlParser::new(tokens);
    let (map, lines) = parser.parse_top()?;
    if let Err(mut diags) = validate_rdl_addrmap(&map) {
        attach_rdl_diag_lines(&mut diags, &map, &lines);
        return Err(diags.remove(0));
    }
    Ok((map, lines))
}

/// IDE-oriented SystemRDL 2.0 parse + structural validation returning the partial/complete
/// `(RdlAddrMap, RdlLineMap)` alongside **all** line-attributed [`RdlDiag`]s so LSP clients
/// keep Outline, Hover, and cross-domain navigation live even when validation errors exist.
pub fn parse_system_rdl_all_diags(source: &str) -> (Option<(RdlAddrMap, RdlLineMap)>, Vec<RdlDiag>) {
    let tokens = match lex_rdl(source) {
        Ok(t) => t,
        Err(d) => return (None, vec![d]),
    };
    let mut parser = RdlParser::new(tokens);
    match parser.parse_top() {
        Ok((map, lines)) => {
            let mut diags = validate_rdl_addrmap(&map).err().unwrap_or_default();
            attach_rdl_diag_lines(&mut diags, &map, &lines);
            (Some((map, lines)), diags)
        }
        Err(d) => (None, vec![d]),
    }
}

/// Parses a SystemRDL 2.0 text buffer into a validated canonical [`RdlAddrMap`].
pub fn parse_system_rdl(source: &str) -> Result<RdlAddrMap, RdlDiag> {
    parse_system_rdl_with_lines(source).map(|(map, _)| map)
}

// ---- IEEE 1685 IP-XACT XML Parser (RDL-03) ----------------------------------

fn strip_xml_prefix(tag: &str) -> &str {
    match tag.rfind(':') {
        Some(idx) => &tag[idx + 1..],
        None => tag,
    }
}

fn is_xml_name_byte(b: u8) -> bool {
    b.is_ascii_alphanumeric() || matches!(b, b'_' | b'-' | b'.' | b':')
}

fn decode_xml_entities(raw: &str) -> String {
    let mut out = String::with_capacity(raw.len());
    let bytes = raw.as_bytes();
    let mut i = 0usize;
    while i < bytes.len() {
        if bytes[i] == b'&' {
            if let Some(rel) = raw[i + 1..].find(';') {
                let semi = i + 1 + rel;
                if semi - i <= 12 {
                    let ent = &raw[i + 1..semi];
                    let decoded = match ent {
                        "lt" => Some('<'),
                        "gt" => Some('>'),
                        "amp" => Some('&'),
                        "quot" => Some('"'),
                        "apos" => Some('\''),
                        _ if ent.starts_with('#') => {
                            let cp = if let Some(hex) = ent.strip_prefix("#x").or_else(|| ent.strip_prefix("#X")) {
                                parse_digits_with_base(hex, 16)
                            } else {
                                parse_digits_with_base(&ent[1..], 10)
                            };
                            cp.and_then(|v| u32::try_from(v).ok()).and_then(char::from_u32)
                        }
                        _ => None,
                    };
                    if let Some(ch) = decoded {
                        out.push(ch);
                        i = semi + 1;
                        continue;
                    }
                }
            }
        }
        let ch = raw[i..].chars().next().expect("non-empty slice");
        out.push(ch);
        i += ch.len_utf8();
    }
    out
}

fn normalize_ipxact_access(raw: &str, fallback: &str) -> String {
    let trimmed = raw.trim();
    if trimmed.is_empty() {
        return fallback.to_string();
    }
    let lower = trimmed.to_ascii_lowercase();
    match lower.as_str() {
        "read-write" | "rw" => "rw".to_string(),
        "read-only" | "r" => "r".to_string(),
        "write-only" | "w" => "w".to_string(),
        "read-writeonce" | "rw1" => "rw1".to_string(),
        "writeonce" | "w1" => "w1".to_string(),
        _ => lower,
    }
}

struct XmlNode {
    local_name: String,
    line: u32,
    text: String,
    children: Vec<XmlNode>,
}

struct XmlParser<'a> {
    src: &'a str,
    pos: usize,
    line: u32,
}

impl<'a> XmlParser<'a> {
    const MAX_DEPTH: u32 = 64;

    fn new(raw: &'a str) -> Self {
        let src = raw.strip_prefix('\u{FEFF}').unwrap_or(raw);
        Self { src, pos: 0, line: 1 }
    }

    fn rest(&self) -> &'a str {
        &self.src[self.pos..]
    }

    fn starts_with(&self, prefix: &str) -> bool {
        self.rest().starts_with(prefix)
    }

    fn fail(&self, msg: impl Into<String>) -> RdlDiag {
        let msg = msg.into();
        RdlDiag::new(RdlDiagKind::XmlSyntax, self.line, 0, format!("IP-XACT XML line {}: {msg}", self.line))
    }

    fn advance_byte(&mut self) -> u8 {
        let b = self.src.as_bytes()[self.pos];
        self.pos += 1;
        if b == b'\n' {
            self.line += 1;
        }
        b
    }

    fn skip_ws(&mut self) {
        while self.pos < self.src.len() && self.src.as_bytes()[self.pos].is_ascii_whitespace() {
            self.advance_byte();
        }
    }

    fn skip_comment(&mut self) -> Result<(), RdlDiag> {
        let start_line = self.line;
        self.pos += 4; // `<!--`
        while self.pos < self.src.len() {
            if self.starts_with("-->") {
                self.pos += 3;
                return Ok(());
            }
            self.advance_byte();
        }
        Err(RdlDiag::new(
            RdlDiagKind::XmlSyntax,
            start_line,
            0,
            format!("IP-XACT XML line {start_line}: unterminated comment"),
        ))
    }

    fn skip_pi(&mut self) -> Result<(), RdlDiag> {
        let start_line = self.line;
        self.pos += 2; // `<?`
        while self.pos < self.src.len() {
            if self.starts_with("?>") {
                self.pos += 2;
                return Ok(());
            }
            self.advance_byte();
        }
        Err(RdlDiag::new(
            RdlDiagKind::XmlSyntax,
            start_line,
            0,
            format!("IP-XACT XML line {start_line}: unterminated processing instruction"),
        ))
    }

    fn skip_doctype(&mut self) -> Result<(), RdlDiag> {
        let start_line = self.line;
        self.pos += 9; // `<!DOCTYPE`
        let mut depth = 0i32;
        while self.pos < self.src.len() {
            let b = self.advance_byte();
            if b == b'[' {
                depth += 1;
            } else if b == b']' && depth > 0 {
                depth -= 1;
            } else if b == b'>' && depth == 0 {
                return Ok(());
            }
        }
        Err(RdlDiag::new(
            RdlDiagKind::XmlSyntax,
            start_line,
            0,
            format!("IP-XACT XML line {start_line}: unterminated DOCTYPE"),
        ))
    }

    fn skip_prolog(&mut self) -> Result<(), RdlDiag> {
        while self.pos < self.src.len() {
            self.skip_ws();
            if self.starts_with("<!--") {
                self.skip_comment()?;
            } else if self.starts_with("<?") {
                self.skip_pi()?;
            } else if self.starts_with("<!DOCTYPE") {
                self.skip_doctype()?;
            } else {
                break;
            }
        }
        Ok(())
    }

    fn skip_trailing(&mut self) -> Result<(), RdlDiag> {
        while self.pos < self.src.len() {
            self.skip_ws();
            if self.starts_with("<!--") {
                self.skip_comment()?;
            } else if self.starts_with("<?") {
                self.skip_pi()?;
            } else {
                break;
            }
        }
        Ok(())
    }

    fn parse_tag_name(&mut self) -> &'a str {
        let start = self.pos;
        while self.pos < self.src.len() && is_xml_name_byte(self.src.as_bytes()[self.pos]) {
            self.advance_byte();
        }
        &self.src[start..self.pos]
    }

    fn parse_document(&mut self) -> Result<XmlNode, RdlDiag> {
        self.skip_prolog()?;
        if !self.starts_with("<") {
            return Err(self.fail("expected root XML element"));
        }
        let root = self.parse_element(0)?;
        self.skip_trailing()?;
        if self.pos < self.src.len() {
            return Err(self.fail("unexpected trailing content after root XML element"));
        }
        Ok(root)
    }

    fn parse_element(&mut self, depth: u32) -> Result<XmlNode, RdlDiag> {
        if depth > Self::MAX_DEPTH {
            return Err(self.fail("XML nesting exceeds maximum supported depth"));
        }
        if !self.starts_with("<") {
            return Err(self.fail("expected '<' to start XML element"));
        }
        let open_line = self.line;
        self.advance_byte(); // `<`

        let full_name = self.parse_tag_name();
        if full_name.is_empty() {
            return Err(self.fail("expected element tag name after '<'"));
        }

        let mut node = XmlNode {
            local_name: strip_xml_prefix(full_name).to_string(),
            line: open_line,
            text: String::new(),
            children: Vec::new(),
        };

        let mut self_closing = false;
        loop {
            self.skip_ws();
            if self.pos >= self.src.len() {
                return Err(RdlDiag::new(
                    RdlDiagKind::XmlSyntax,
                    open_line,
                    0,
                    format!("IP-XACT XML line {open_line}: unterminated start tag '<{full_name}'"),
                ));
            }
            if self.starts_with("/>") {
                self.pos += 2;
                self_closing = true;
                break;
            }
            if self.starts_with(">") {
                self.advance_byte();
                break;
            }
            let attr = self.parse_tag_name();
            if attr.is_empty() {
                return Err(self.fail("expected attribute name in start tag"));
            }
            self.skip_ws();
            if !self.starts_with("=") {
                return Err(self.fail(format!("expected '=' after attribute '{attr}'")));
            }
            self.advance_byte(); // `=`
            self.skip_ws();
            if self.pos >= self.src.len() || !matches!(self.src.as_bytes()[self.pos], b'"' | b'\'') {
                return Err(self.fail(format!("expected quoted value for attribute '{attr}'")));
            }
            let quote = self.advance_byte();
            let mut closed = false;
            while self.pos < self.src.len() {
                if self.advance_byte() == quote {
                    closed = true;
                    break;
                }
            }
            if !closed {
                return Err(self.fail(format!("unterminated attribute value for '{attr}'")));
            }
        }

        if self_closing {
            return Ok(node);
        }

        while self.pos < self.src.len() {
            if self.starts_with("<!--") {
                self.skip_comment()?;
            } else if self.starts_with("<![CDATA[") {
                let cdata_line = self.line;
                self.pos += 9;
                let start = self.pos;
                let mut closed = false;
                while self.pos < self.src.len() {
                    if self.starts_with("]]>") {
                        node.text.push_str(&self.src[start..self.pos]);
                        self.pos += 3;
                        closed = true;
                        break;
                    }
                    self.advance_byte();
                }
                if !closed {
                    return Err(RdlDiag::new(
                        RdlDiagKind::XmlSyntax,
                        cdata_line,
                        0,
                        format!("IP-XACT XML line {cdata_line}: unterminated CDATA section"),
                    ));
                }
            } else if self.starts_with("<?") {
                self.skip_pi()?;
            } else if self.starts_with("</") {
                self.pos += 2;
                let close_name = self.parse_tag_name();
                self.skip_ws();
                if !self.starts_with(">") {
                    return Err(self.fail(format!("expected '>' in closing tag '</{close_name}'")));
                }
                self.advance_byte();
                if close_name != full_name {
                    return Err(self.fail(format!("mismatched closing tag '</{close_name}>' for '<{full_name}>'")));
                }
                return Ok(node);
            } else if self.starts_with("<") {
                let child = self.parse_element(depth + 1)?;
                node.children.push(child);
            } else {
                let start = self.pos;
                while self.pos < self.src.len() && self.src.as_bytes()[self.pos] != b'<' {
                    self.advance_byte();
                }
                node.text.push_str(&decode_xml_entities(&self.src[start..self.pos]));
            }
        }

        Err(RdlDiag::new(
            RdlDiagKind::XmlSyntax,
            open_line,
            0,
            format!("IP-XACT XML line {open_line}: unclosed element '<{full_name}>'"),
        ))
    }
}

fn find_xml_child<'a>(parent: &'a XmlNode, local_name: &str) -> Option<&'a XmlNode> {
    parent.children.iter().find(|c| c.local_name == local_name)
}

fn xml_child_text(parent: &XmlNode, local_name: &str) -> String {
    find_xml_child(parent, local_name).map(|c| c.text.trim().to_string()).unwrap_or_default()
}

fn collect_xml_by_local_name<'a>(node: &'a XmlNode, target: &str, out: &mut Vec<&'a XmlNode>) {
    if node.local_name == target {
        out.push(node);
    }
    for child in &node.children {
        collect_xml_by_local_name(child, target, out);
    }
}

fn extract_xml_reset_value(node: &XmlNode) -> Result<Option<u64>, RdlDiag> {
    let reset_node = find_xml_child(node, "resets")
        .and_then(|rs| find_xml_child(rs, "reset"))
        .or_else(|| find_xml_child(node, "reset"));
    let Some(rnode) = reset_node else {
        return Ok(None);
    };
    let val_text = xml_child_text(rnode, "value");
    if val_text.is_empty() {
        return Ok(None);
    }
    parse_ipxact_int(&val_text).map(Some).ok_or_else(|| {
        RdlDiag::new(RdlDiagKind::XmlSemantic, rnode.line, 0, format!("IP-XACT XML: invalid reset value '{val_text}'"))
    })
}

fn parse_ipxact_register_node(
    reg_node: &XmlNode,
    offset_bias: u64,
    default_width: u32,
    next_offset: &mut u64,
    out_map: &mut RdlAddrMap,
    lines: &mut RdlLineMap,
) -> Result<(), RdlDiag> {
    let mut reg = RdlReg {
        name: xml_child_text(reg_node, "name"),
        desc: xml_child_text(reg_node, "description"),
        width_bits: default_width,
        ..RdlReg::default()
    };
    if reg.name.is_empty() {
        return Err(RdlDiag::new(
            RdlDiagKind::XmlSemantic,
            reg_node.line,
            0,
            "IP-XACT XML: <register> is missing <name>",
        ));
    }

    let size_text = xml_child_text(reg_node, "size");
    if !size_text.is_empty() {
        let Some(sz) = parse_ipxact_int(&size_text).filter(|&v| v > 0 && v <= u64::from(u32::MAX)) else {
            return Err(RdlDiag::new(
                RdlDiagKind::XmlSemantic,
                reg_node.line,
                0,
                format!("IP-XACT XML: invalid register size '{size_text}' on '{}'", reg.name),
            ));
        };
        reg.width_bits = sz as u32;
    }

    let off_text = xml_child_text(reg_node, "addressOffset");
    if !off_text.is_empty() {
        let Some(off) = parse_ipxact_int(&off_text) else {
            return Err(RdlDiag::new(
                RdlDiagKind::XmlSemantic,
                reg_node.line,
                0,
                format!("IP-XACT XML: invalid addressOffset '{off_text}' on '{}'", reg.name),
            ));
        };
        reg.offset = offset_bias.saturating_add(off);
    } else {
        reg.offset = *next_offset;
    }
    let byte_size = u64::from(reg.width_bits).div_ceil(8).max(1);
    *next_offset = reg.offset.saturating_add(byte_size);

    let reg_sw_default = normalize_ipxact_access(&xml_child_text(reg_node, "access"), "rw");
    let reg_reset = extract_xml_reset_value(reg_node)?;

    let mut next_bit = 0u32;
    for child in &reg_node.children {
        if child.local_name != "field" {
            continue;
        }
        let mut fld = RdlField {
            name: xml_child_text(child, "name"),
            desc: xml_child_text(child, "description"),
            ..RdlField::default()
        };
        if fld.name.is_empty() {
            return Err(RdlDiag::new(
                RdlDiagKind::XmlSemantic,
                child.line,
                0,
                format!("IP-XACT XML: <field> in register '{}' is missing <name>", reg.name),
            ));
        }

        let mut bit_offset = next_bit;
        let bo_text = xml_child_text(child, "bitOffset");
        if !bo_text.is_empty() {
            let Some(bo) = parse_ipxact_int(&bo_text).filter(|&v| v <= u64::from(u32::MAX)) else {
                return Err(RdlDiag::new(
                    RdlDiagKind::XmlSemantic,
                    child.line,
                    0,
                    format!("IP-XACT XML: invalid bitOffset '{bo_text}' on field '{}'", fld.name),
                ));
            };
            bit_offset = bo as u32;
        }

        let mut bit_width = 1u32;
        let bw_text = xml_child_text(child, "bitWidth");
        if !bw_text.is_empty() {
            let Some(bw) = parse_ipxact_int(&bw_text).filter(|&v| v > 0 && v <= u64::from(u32::MAX)) else {
                return Err(RdlDiag::new(
                    RdlDiagKind::XmlSemantic,
                    child.line,
                    0,
                    format!("IP-XACT XML: invalid bitWidth '{bw_text}' on field '{}'", fld.name),
                ));
            };
            bit_width = bw as u32;
        }

        let Some(msb) = bit_offset.checked_add(bit_width - 1) else {
            return Err(RdlDiag::new(
                RdlDiagKind::FieldWidthOverflow,
                child.line,
                0,
                format!("IP-XACT XML: bit range overflow on field '{}'", fld.name),
            ));
        };
        fld.lsb = bit_offset;
        fld.msb = msb;
        next_bit = fld.msb.saturating_add(1);
        fld.sw_access = normalize_ipxact_access(&xml_child_text(child, "access"), &reg_sw_default);
        fld.hw_access = "r".to_string();

        let fld_reset = extract_xml_reset_value(child)?;
        if fld_reset.is_some() {
            fld.reset_value = fld_reset;
        } else if let Some(rr) = reg_reset {
            if fld.lsb < 64 {
                let shifted = rr >> fld.lsb;
                fld.reset_value =
                    if bit_width >= 64 { Some(shifted) } else { Some(shifted & ((1u64 << bit_width) - 1)) };
            }
        }

        lines.field_lines.insert((reg.name.clone(), fld.name.clone()), child.line);
        reg.fields.push(fld);
    }

    lines.reg_lines.insert(reg.name.clone(), reg_node.line);
    out_map.registers.push(reg);
    Ok(())
}

fn parse_ipxact_register_container(
    container: &XmlNode,
    offset_bias: u64,
    default_width: u32,
    next_offset: &mut u64,
    out_map: &mut RdlAddrMap,
    lines: &mut RdlLineMap,
) -> Result<(), RdlDiag> {
    for child in &container.children {
        if child.local_name == "register" {
            parse_ipxact_register_node(child, offset_bias, default_width, next_offset, out_map, lines)?;
        } else if child.local_name == "registerFile" {
            let mut rf_offset = 0u64;
            let rf_off_text = xml_child_text(child, "addressOffset");
            if !rf_off_text.is_empty() {
                let Some(parsed) = parse_ipxact_int(&rf_off_text) else {
                    return Err(RdlDiag::new(
                        RdlDiagKind::XmlSemantic,
                        child.line,
                        0,
                        format!("IP-XACT XML: invalid registerFile addressOffset '{rf_off_text}'"),
                    ));
                };
                rf_offset = parsed;
            }
            let bias = offset_bias.saturating_add(rf_offset);
            let mut rf_next = bias;
            parse_ipxact_register_container(child, bias, default_width, &mut rf_next, out_map, lines)?;
            *next_offset = (*next_offset).max(rf_next);
        }
    }
    Ok(())
}

/// Parses an IEEE 1685 IP-XACT XML register map (`ipxact:`, `spirit:`, or unprefixed)
/// into the canonical validated [`RdlAddrMap`] plus [`RdlLineMap`] line provenance.
pub fn parse_ipxact_xml_with_lines(xml_source: &str) -> Result<(RdlAddrMap, RdlLineMap), RdlDiag> {
    let (map, lines) = parse_ipxact_xml_raw(xml_source)?;
    if let Err(mut diags) = validate_rdl_addrmap(&map) {
        attach_rdl_diag_lines(&mut diags, &map, &lines);
        return Err(diags.remove(0));
    }
    Ok((map, lines))
}

/// IDE-oriented IEEE 1685 IP-XACT XML parse + structural validation returning the
/// `(RdlAddrMap, RdlLineMap)` alongside **all** line-attributed [`RdlDiag`]s.
pub fn parse_ipxact_xml_all_diags(xml_source: &str) -> (Option<(RdlAddrMap, RdlLineMap)>, Vec<RdlDiag>) {
    match parse_ipxact_xml_raw(xml_source) {
        Ok((map, lines)) => {
            let mut diags = validate_rdl_addrmap(&map).err().unwrap_or_default();
            attach_rdl_diag_lines(&mut diags, &map, &lines);
            (Some((map, lines)), diags)
        }
        Err(d) => (None, vec![d]),
    }
}

fn parse_ipxact_xml_raw(xml_source: &str) -> Result<(RdlAddrMap, RdlLineMap), RdlDiag> {
    let mut parser = XmlParser::new(xml_source);
    let root = parser.parse_document()?;

    let mut mem_maps = Vec::new();
    collect_xml_by_local_name(&root, "memoryMap", &mut mem_maps);
    let scope = mem_maps.first().copied().unwrap_or(&root);

    let mut addr_blocks = Vec::new();
    collect_xml_by_local_name(scope, "addressBlock", &mut addr_blocks);

    if mem_maps.is_empty() && addr_blocks.is_empty() {
        return Err(RdlDiag::new(
            RdlDiagKind::XmlSemantic,
            root.line,
            0,
            "IP-XACT XML does not contain a <memoryMap> or <addressBlock>",
        ));
    }

    let mut map = RdlAddrMap::default();
    let mut lines = RdlLineMap { map_line: scope.line, ..RdlLineMap::default() };

    if let Some(mm) = mem_maps.first() {
        map.name = xml_child_text(mm, "name");
    }
    if map.name.is_empty() {
        if let Some(ab) = addr_blocks.first() {
            map.name = xml_child_text(ab, "name");
        }
    }
    if map.name.is_empty() {
        map.name = xml_child_text(&root, "name");
    }
    if map.name.is_empty() {
        return Err(RdlDiag::new(
            RdlDiagKind::XmlSemantic,
            root.line,
            0,
            "IP-XACT XML is missing a <name> on memoryMap/addressBlock/component",
        ));
    }

    let single_block = addr_blocks.len() == 1;
    let mut next_offset = 0u64;
    for block in addr_blocks {
        let mut block_base = 0u64;
        let base_text = xml_child_text(block, "baseAddress");
        if !base_text.is_empty() {
            let Some(parsed) = parse_ipxact_int(&base_text) else {
                return Err(RdlDiag::new(
                    RdlDiagKind::XmlSemantic,
                    block.line,
                    0,
                    format!("IP-XACT XML: invalid baseAddress '{base_text}'"),
                ));
            };
            block_base = parsed;
        }

        let mut block_width = 32u32;
        let width_text = xml_child_text(block, "width");
        if !width_text.is_empty() {
            let Some(parsed) = parse_ipxact_int(&width_text).filter(|&v| v > 0 && v <= u64::from(u32::MAX)) else {
                return Err(RdlDiag::new(
                    RdlDiagKind::XmlSemantic,
                    block.line,
                    0,
                    format!("IP-XACT XML: invalid addressBlock width '{width_text}'"),
                ));
            };
            block_width = parsed as u32;
        }

        let offset_bias = if single_block {
            map.base_addr = block_base;
            0
        } else {
            next_offset = block_base;
            block_base
        };
        parse_ipxact_register_container(block, offset_bias, block_width, &mut next_offset, &mut map, &mut lines)?;
    }

    Ok((map, lines))
}

/// Parses an IEEE 1685 IP-XACT XML register map (`ipxact:`, `spirit:`, or unprefixed)
/// into the exact same canonical validated [`RdlAddrMap`] schema as [`parse_system_rdl`].
pub fn parse_ipxact_xml(xml_source: &str) -> Result<RdlAddrMap, RdlDiag> {
    parse_ipxact_xml_with_lines(xml_source).map(|(map, _)| map)
}

// ---- Deterministic JSON export ----------------------------------------------

pub(crate) fn escape_json_str(s: &str, out: &mut String) {
    out.push('"');
    for ch in s.chars() {
        match ch {
            '"' => out.push_str("\\\""),
            '\\' => out.push_str("\\\\"),
            '\x08' => out.push_str("\\b"),
            '\x0c' => out.push_str("\\f"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            c if (c as u32) < 0x20 => {
                use std::fmt::Write as _;
                let _ = write!(out, "\\u{:04x}", c as u32);
            }
            c => out.push(c),
        }
    }
    out.push('"');
}

/// Serializes `map` to deterministic RFC 8259 JSON.
pub fn dump_rdl_json(map: &RdlAddrMap) -> String {
    use std::fmt::Write as _;
    let mut out = String::with_capacity(512);
    out.push_str("{\"name\":");
    escape_json_str(&map.name, &mut out);
    let _ = write!(out, ",\"base_addr\":{},\"registers\":[", map.base_addr);
    for (i, reg) in map.registers.iter().enumerate() {
        if i > 0 {
            out.push(',');
        }
        out.push_str("{\"name\":");
        escape_json_str(&reg.name, &mut out);
        let _ = write!(out, ",\"offset\":{},\"width_bits\":{},\"desc\":", reg.offset, reg.width_bits);
        escape_json_str(&reg.desc, &mut out);
        out.push_str(",\"fields\":[");
        for (j, fld) in reg.fields.iter().enumerate() {
            if j > 0 {
                out.push(',');
            }
            out.push_str("{\"name\":");
            escape_json_str(&fld.name, &mut out);
            let _ = write!(out, ",\"msb\":{},\"lsb\":{},\"sw_access\":", fld.msb, fld.lsb);
            escape_json_str(&fld.sw_access, &mut out);
            out.push_str(",\"hw_access\":");
            escape_json_str(&fld.hw_access, &mut out);
            out.push_str(",\"reset_value\":");
            match fld.reset_value {
                Some(v) => {
                    let _ = write!(out, "{v}");
                }
                None => out.push_str("null"),
            }
            out.push_str(",\"desc\":");
            escape_json_str(&fld.desc, &mut out);
            out.push('}');
        }
        out.push_str("]}");
    }
    out.push_str("]}");
    out
}
