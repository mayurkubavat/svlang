//! Native SystemRDL 2.0 lexer and recursive-descent parser lowering into
//! canonical [`RdlAddrMap`] + [`RdlLineMap`].

use std::collections::HashMap;

use super::ir::{parse_rdl_int_literal, RdlAddrMap, RdlDiag, RdlDiagKind, RdlField, RdlLineMap, RdlReg};
use super::validate::{attach_rdl_diag_lines, validate_rdl_addrmap};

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

            let mut array_count = 1u64;
            while self.eat(TokKind::LBracket) {
                if self.peek(0).kind == TokKind::Int {
                    let dim = self.consume().int_val;
                    if dim == 0 {
                        return Err(self.fail("register array dimension must be positive"));
                    }
                    array_count = array_count.saturating_mul(dim);
                }
                while !self.at_end() && self.peek(0).kind != TokKind::RBracket {
                    self.consume();
                }
                self.expect(TokKind::RBracket, "']' after register array dimension")?;
            }

            let byte_size = u64::from(inst.width_bits).div_ceil(8).max(1);
            let mut has_explicit_offset = false;
            let mut stride: Option<u64> = None;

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
                    stride = Some(self.consume().int_val);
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
            let elem_step = stride.map(|s| s.max(byte_size)).unwrap_or(byte_size);
            let end_offset = inst.offset.saturating_add(elem_step.saturating_mul(array_count));
            if has_explicit_offset {
                *next_offset = (*next_offset).max(end_offset);
            } else {
                *next_offset = end_offset;
            }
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
