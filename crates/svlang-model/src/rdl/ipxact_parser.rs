//! Zero-dependency IEEE 1685 IP-XACT XML parser (`ipxact:`, `spirit:`, or
//! unprefixed) lowering into canonical [`RdlAddrMap`] + [`RdlLineMap`].

use super::ir::{
    parse_digits_with_base, parse_ipxact_int, RdlAddrMap, RdlDiag, RdlDiagKind, RdlField, RdlLineMap, RdlReg,
};
use super::validate::{attach_rdl_diag_lines, validate_rdl_addrmap};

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

    fn starts_with(&self, prefix: &str) -> bool {
        self.src.as_bytes()[self.pos..].starts_with(prefix.as_bytes())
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

#[allow(clippy::too_many_arguments)]
fn parse_ipxact_register_node(
    reg_node: &XmlNode,
    name_prefix: &str,
    offset_bias: u64,
    addr_unit_bytes: u64,
    default_width: u32,
    next_offset: &mut u64,
    out_map: &mut RdlAddrMap,
    lines: &mut RdlLineMap,
) -> Result<(), RdlDiag> {
    let raw_name = xml_child_text(reg_node, "name");
    if raw_name.is_empty() {
        return Err(RdlDiag::new(
            RdlDiagKind::XmlSemantic,
            reg_node.line,
            0,
            "IP-XACT XML: <register> is missing <name>",
        ));
    }
    let full_name = if name_prefix.is_empty() { raw_name } else { format!("{name_prefix}_{raw_name}") };
    let mut reg = RdlReg {
        name: full_name,
        desc: xml_child_text(reg_node, "description"),
        width_bits: default_width,
        ..RdlReg::default()
    };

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

    let mut dim = 1u64;
    let dim_text = xml_child_text(reg_node, "dim");
    if !dim_text.is_empty() {
        let Some(parsed) = parse_ipxact_int(&dim_text).filter(|&v| v > 0) else {
            return Err(RdlDiag::new(
                RdlDiagKind::XmlSemantic,
                reg_node.line,
                0,
                format!("IP-XACT XML: invalid register dim '{dim_text}' on '{}'", reg.name),
            ));
        };
        dim = parsed;
    }

    let off_text = xml_child_text(reg_node, "addressOffset");
    let has_explicit_offset = !off_text.is_empty();
    if has_explicit_offset {
        let Some(off) = parse_ipxact_int(&off_text) else {
            return Err(RdlDiag::new(
                RdlDiagKind::XmlSemantic,
                reg_node.line,
                0,
                format!("IP-XACT XML: invalid addressOffset '{off_text}' on '{}'", reg.name),
            ));
        };
        reg.offset = offset_bias.saturating_add(off.saturating_mul(addr_unit_bytes));
    } else {
        reg.offset = *next_offset;
    }
    let byte_size = u64::from(reg.width_bits).div_ceil(8).max(1);
    let end_offset = reg.offset.saturating_add(byte_size.saturating_mul(dim));
    if has_explicit_offset {
        *next_offset = (*next_offset).max(end_offset);
    } else {
        *next_offset = end_offset;
    }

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

#[allow(clippy::too_many_arguments)]
fn parse_ipxact_register_container(
    container: &XmlNode,
    name_prefix: &str,
    offset_bias: u64,
    addr_unit_bytes: u64,
    default_width: u32,
    next_offset: &mut u64,
    out_map: &mut RdlAddrMap,
    lines: &mut RdlLineMap,
) -> Result<(), RdlDiag> {
    for child in &container.children {
        if child.local_name == "register" {
            parse_ipxact_register_node(
                child,
                name_prefix,
                offset_bias,
                addr_unit_bytes,
                default_width,
                next_offset,
                out_map,
                lines,
            )?;
        } else if child.local_name == "registerFile" {
            let rf_name = xml_child_text(child, "name");
            let child_prefix = if rf_name.is_empty() {
                name_prefix.to_string()
            } else if name_prefix.is_empty() {
                rf_name
            } else {
                format!("{name_prefix}_{rf_name}")
            };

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
                rf_offset = parsed.saturating_mul(addr_unit_bytes);
            }

            let mut rf_dim = 1u64;
            let rf_dim_text = xml_child_text(child, "dim");
            if !rf_dim_text.is_empty() {
                let Some(parsed) = parse_ipxact_int(&rf_dim_text).filter(|&v| v > 0) else {
                    return Err(RdlDiag::new(
                        RdlDiagKind::XmlSemantic,
                        child.line,
                        0,
                        format!("IP-XACT XML: invalid registerFile dim '{rf_dim_text}'"),
                    ));
                };
                rf_dim = parsed;
            }

            let rf_range_text = xml_child_text(child, "range");
            let rf_range = if !rf_range_text.is_empty() {
                let Some(parsed) = parse_ipxact_int(&rf_range_text) else {
                    return Err(RdlDiag::new(
                        RdlDiagKind::XmlSemantic,
                        child.line,
                        0,
                        format!("IP-XACT XML: invalid registerFile range '{rf_range_text}'"),
                    ));
                };
                Some(parsed.saturating_mul(addr_unit_bytes))
            } else {
                None
            };

            let bias = offset_bias.saturating_add(rf_offset);
            let mut rf_next = bias;
            parse_ipxact_register_container(
                child,
                &child_prefix,
                bias,
                addr_unit_bytes,
                default_width,
                &mut rf_next,
                out_map,
                lines,
            )?;
            let one_span = rf_range.unwrap_or_else(|| rf_next.saturating_sub(bias));
            let rf_end = bias.saturating_add(one_span.saturating_mul(rf_dim)).max(rf_next);
            *next_offset = (*next_offset).max(rf_end);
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

    // Collect every `<addressBlock>` across ALL `<memoryMap>` elements along with
    // each memoryMap's `<addressUnitBits>` scaling factor (default 8 bits = 1 byte).
    let mut scoped_blocks: Vec<(&XmlNode, u64)> = Vec::new();
    if mem_maps.is_empty() {
        let mut root_blocks = Vec::new();
        collect_xml_by_local_name(&root, "addressBlock", &mut root_blocks);
        for b in root_blocks {
            scoped_blocks.push((b, 1));
        }
    } else {
        for mm in &mem_maps {
            let mut addr_unit_bytes = 1u64;
            let aub_text = xml_child_text(mm, "addressUnitBits");
            if !aub_text.is_empty() {
                let Some(bits) = parse_ipxact_int(&aub_text).filter(|&v| v > 0) else {
                    return Err(RdlDiag::new(
                        RdlDiagKind::XmlSemantic,
                        mm.line,
                        0,
                        format!("IP-XACT XML: invalid addressUnitBits '{aub_text}'"),
                    ));
                };
                addr_unit_bytes = bits.div_ceil(8).max(1);
            }
            let mut mm_blocks = Vec::new();
            collect_xml_by_local_name(mm, "addressBlock", &mut mm_blocks);
            for b in mm_blocks {
                scoped_blocks.push((b, addr_unit_bytes));
            }
        }
    }

    if mem_maps.is_empty() && scoped_blocks.is_empty() {
        return Err(RdlDiag::new(
            RdlDiagKind::XmlSemantic,
            root.line,
            0,
            "IP-XACT XML does not contain a <memoryMap> or <addressBlock>",
        ));
    }

    let first_scope = mem_maps.first().copied().unwrap_or(&root);
    let mut map = RdlAddrMap::default();
    let mut lines = RdlLineMap { map_line: first_scope.line, ..RdlLineMap::default() };

    if let Some(mm) = mem_maps.first() {
        map.name = xml_child_text(mm, "name");
    }
    if map.name.is_empty() {
        if let Some((ab, _)) = scoped_blocks.first() {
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

    let single_block = scoped_blocks.len() == 1;
    let mut next_offset = 0u64;
    for (block, addr_unit_bytes) in scoped_blocks {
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
            block_base = parsed.saturating_mul(addr_unit_bytes);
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
        parse_ipxact_register_container(
            block,
            "",
            offset_bias,
            addr_unit_bytes,
            block_width,
            &mut next_offset,
            &mut map,
            &mut lines,
        )?;
    }

    Ok((map, lines))
}

/// Parses an IEEE 1685 IP-XACT XML register map (`ipxact:`, `spirit:`, or unprefixed)
/// into the exact same canonical validated [`RdlAddrMap`] schema as [`super::parse_system_rdl`].
pub fn parse_ipxact_xml(xml_source: &str) -> Result<RdlAddrMap, RdlDiag> {
    parse_ipxact_xml_with_lines(xml_source).map(|(map, _)| map)
}
