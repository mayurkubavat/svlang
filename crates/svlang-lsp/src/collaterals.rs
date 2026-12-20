//! Multi-collateral EDA language intelligence for `svlang-lsp`:
//! - **SystemRDL 2.0** (`.rdl`): live parse & structural validation (`RDL-*`), hierarchical
//!   Outline (`addrmap -> reg -> field`), Markdown bit-field table Hover, `` `include `` links,
//!   and cross-domain Go-to-Definition (`RDL <-> UVM RAL / RTL`).
//! - **IEEE 1685 IP-XACT XML** (`.ipxact`, `ipxact:`/`spirit:` `.xml`): live XML & register-map
//!   validation (`IPX-*`), Outline, Markdown bit-field table Hover, and `IP-XACT <-> UVM RAL / RTL` jumps.
//! - **Synopsys Design Constraints — SDC 2.1** (`.sdc`): live Tcl/SDC diagnostics (`SDC-*`),
//!   mode-aware Outline (`create_clock` with MHz, I/O delays, timing exceptions), frequency Hover,
//!   and `[get_ports ...]` / `[get_pins ...]` / `[get_cells ...]` -> RTL jumps.
//! - **IEEE 1801 UPF / CPF Power Intent** (`.upf`, `.cpf`): Tcl/domain validation (`UPF-*`),
//!   power-domain/supply/isolation Outline, and `set_design_top` / `-elements` -> RTL jumps.

use std::collections::{HashMap, HashSet};
use std::path::{Path, PathBuf};

use svlang_model::rdl::{
    parse_ipxact_xml_all_diags, parse_system_rdl_all_diags, RdlAddrMap, RdlDiag, RdlDiagKind, RdlLineMap, RdlReg,
};
use svlang_model::sdc::{infer_sdc_mode_from_path, parse_sdc_for_path};

use crate::index::SymKind;
use crate::json::{obj, Json};
use crate::proto::range_json as lsp_range;
use crate::text::{is_ident_byte, path_to_uri, LineIndex};
use crate::workspace::{SymRef, Workspace};

/// Non-SystemVerilog hardware collateral format supported by `svlang-lsp`.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum CollateralKind {
    /// SystemRDL 2.0 (`.rdl`).
    SystemRdl,
    /// IEEE 1685 IP-XACT XML (`.ipxact`, `ipxact:`/`spirit:` `.xml`).
    IpXact,
    /// Synopsys Design Constraints 2.1 (`.sdc`).
    Sdc,
    /// IEEE 1801 UPF or CPF power intent (`.upf`, `.cpf`).
    Upf,
}

/// Returns `true` when the leading text of an XML file looks like IEEE 1685 IP-XACT.
pub fn looks_like_ipxact_text(head: &str) -> bool {
    svlang_lint::init::looks_like_ipxact_text(head)
}

/// Classifies `path` (and optional in-memory `text`) as one of the supported
/// hardware collateral formats.
pub fn classify_collateral(path: &Path, text: Option<&str>) -> Option<CollateralKind> {
    let ext = path.extension().and_then(|e| e.to_str())?;
    match ext {
        "rdl" | "RDL" => Some(CollateralKind::SystemRdl),
        "ipxact" | "IPXACT" => Some(CollateralKind::IpXact),
        "sdc" | "SDC" => Some(CollateralKind::Sdc),
        "upf" | "UPF" | "cpf" | "CPF" => Some(CollateralKind::Upf),
        "xml" | "XML" => {
            if let Some(t) = text {
                let slice_end = t.char_indices().nth(4096).map(|(i, _)| i).unwrap_or(t.len());
                looks_like_ipxact_text(&t[..slice_end]).then_some(CollateralKind::IpXact)
            } else {
                svlang_lint::init::looks_like_ipxact_xml(path).then_some(CollateralKind::IpXact)
            }
        }
        _ => None,
    }
}

fn line_span_range(text: &str, one_based_line: u32) -> Json {
    let l0 = one_based_line.saturating_sub(1);
    let line_txt = text.lines().nth(l0 as usize).unwrap_or("");
    let lead_bytes = line_txt.bytes().take_while(|b| matches!(b, b' ' | b'\t')).count();
    let c0 = line_txt[..lead_bytes].encode_utf16().count() as u32;
    let c1 = (line_txt.trim_end().encode_utf16().count() as u32).max(c0 + 1);
    lsp_range(l0, c0, l0, c1)
}

fn rdl_diag_code(is_xml: bool, kind: RdlDiagKind) -> &'static str {
    let pfx = if is_xml { "IPX" } else { "RDL" };
    match (pfx, kind) {
        ("RDL", RdlDiagKind::Syntax | RdlDiagKind::XmlSyntax | RdlDiagKind::XmlSemantic) => "RDL-SYN-001",
        ("RDL", RdlDiagKind::RegisterZeroWidth) => "RDL-VAL-001",
        ("RDL", RdlDiagKind::FieldInvertedSlice) => "RDL-VAL-002",
        ("RDL", RdlDiagKind::FieldWidthOverflow) => "RDL-VAL-003",
        ("RDL", RdlDiagKind::FieldOverlap) => "RDL-VAL-004",
        ("RDL", RdlDiagKind::RegisterOffsetCollision) => "RDL-VAL-005",
        (_, RdlDiagKind::Syntax | RdlDiagKind::XmlSyntax | RdlDiagKind::XmlSemantic) => "IPX-SYN-001",
        (_, RdlDiagKind::RegisterZeroWidth) => "IPX-VAL-001",
        (_, RdlDiagKind::FieldInvertedSlice) => "IPX-VAL-002",
        (_, RdlDiagKind::FieldWidthOverflow) => "IPX-VAL-003",
        (_, RdlDiagKind::FieldOverlap) => "IPX-VAL-004",
        (_, RdlDiagKind::RegisterOffsetCollision) => "IPX-VAL-005",
    }
}

fn rdl_diag_to_lsp(is_xml: bool, text: &str, d: &RdlDiag) -> Json {
    let range = if d.line > 0 && d.column > 0 {
        let l0 = d.line - 1;
        let line_txt = text.lines().nth(l0 as usize).unwrap_or("");
        let char_idx = d.column.saturating_sub(1) as usize;
        let c0: u32 = line_txt.chars().take(char_idx).map(|ch| ch.len_utf16() as u32).sum();
        let ch_w: u32 = line_txt.chars().nth(char_idx).map_or(1, |ch| ch.len_utf16() as u32);
        lsp_range(l0, c0, l0, c0 + ch_w)
    } else {
        line_span_range(text, d.line.max(1))
    };
    obj(vec![
        ("range", range),
        ("severity", 1u32.into()),
        ("code", rdl_diag_code(is_xml, d.kind).into()),
        ("source", "svlang".into()),
        ("message", d.message.clone().into()),
    ])
}

// ---- Lightweight UPF / CPF analyzer -----------------------------------------

#[derive(Clone, Debug)]
struct UpfItem {
    cmd: String,
    name: String,
    detail: String,
    line: u32, // 1-based
}

type UpfDiag = (u32, &'static str, u32, String);

fn analyze_upf(text: &str) -> (Vec<UpfItem>, Vec<UpfDiag>) {
    let mut items = Vec::new();
    let mut diags: Vec<UpfDiag> = Vec::new();
    let mut brace_depth = 0i32;
    let mut bracket_depth = 0i32;
    let mut last_open_line = 1u32;
    let mut domains: HashMap<String, u32> = HashMap::new();
    let mut domain_refs: Vec<(String, u32, String)> = Vec::new();

    // Join backslash-continued Tcl lines while tracking starting 1-based line numbers.
    let mut logical_lines: Vec<(u32, String)> = Vec::new();
    let mut cur = String::new();
    let mut cur_line = 1u32;
    let mut in_quotes = false;
    for (idx, raw) in text.lines().enumerate() {
        let ln = idx as u32 + 1;
        let mut active = String::with_capacity(raw.len());
        let mut chars = raw.chars().peekable();
        let mut at_cmd_start = !in_quotes;
        while let Some(ch) = chars.next() {
            if ch == '\\' {
                active.push(ch);
                if let Some(esc) = chars.next() {
                    active.push(esc);
                }
                at_cmd_start = false;
                continue;
            }
            if in_quotes {
                active.push(ch);
                if ch == '"' {
                    in_quotes = false;
                }
                continue;
            }
            if ch == '#' && at_cmd_start {
                break;
            }
            active.push(ch);
            if ch == '"' {
                in_quotes = true;
                at_cmd_start = false;
                continue;
            }
            if ch == ';' {
                at_cmd_start = true;
                continue;
            }
            if !ch.is_ascii_whitespace() {
                at_cmd_start = false;
            }
            match ch {
                '{' => {
                    if brace_depth == 0 {
                        last_open_line = ln;
                    }
                    brace_depth += 1;
                }
                '}' => {
                    brace_depth -= 1;
                    if brace_depth < 0 {
                        diags.push((ln, "UPF-SYN-001", 1, "unmatched closing '}' in UPF/CPF".into()));
                        brace_depth = 0;
                    }
                }
                '[' => {
                    if bracket_depth == 0 {
                        last_open_line = ln;
                    }
                    bracket_depth += 1;
                }
                ']' => {
                    bracket_depth -= 1;
                    if bracket_depth < 0 {
                        diags.push((ln, "UPF-SYN-001", 1, "unmatched closing ']' in UPF/CPF".into()));
                        bracket_depth = 0;
                    }
                }
                _ => {}
            }
        }
        let trimmed = active.trim_end();
        if cur.is_empty() {
            cur_line = ln;
        }
        if let Some(stripped) = trimmed.strip_suffix('\\') {
            cur.push_str(stripped);
            cur.push(' ');
        } else {
            cur.push_str(trimmed);
            let full = std::mem::take(&mut cur);
            if !full.trim().is_empty() {
                logical_lines.push((cur_line, full));
            }
        }
    }
    if !cur.trim().is_empty() {
        logical_lines.push((cur_line, cur));
    }
    if brace_depth > 0 {
        diags.push((last_open_line, "UPF-SYN-001", 1, "unclosed '{' in UPF/CPF command".into()));
    }
    if bracket_depth > 0 {
        diags.push((last_open_line, "UPF-SYN-001", 1, "unclosed '[' in UPF/CPF command".into()));
    }

    for (ln, stmt_group) in logical_lines {
        for stmt in stmt_group.split(';') {
            let toks: Vec<&str> = stmt.split_whitespace().collect();
            let Some(&cmd) = toks.first() else { continue };
            if cmd.starts_with('#') {
                continue;
            }
            let pos_arg = toks.iter().skip(1).find(|t| !t.starts_with('-')).copied().unwrap_or("");
            let flag_val = |flag: &str| -> Option<String> {
                toks.windows(2).find(|w| w[0] == flag).map(|w| w[1].trim_matches(['{', '}', '"']).to_string())
            };
            match cmd {
                "set_design_top" | "set_top_design" => {
                    if !pos_arg.is_empty() {
                        items.push(UpfItem {
                            cmd: cmd.into(),
                            name: pos_arg.trim_matches(['{', '}', '"']).into(),
                            detail: "design top".into(),
                            line: ln,
                        });
                    }
                }
                "create_power_domain" => {
                    let pd = flag_val("-name").unwrap_or_else(|| pos_arg.trim_matches(['{', '}', '"']).to_string());
                    if !pd.is_empty() {
                        if let Some(prev_ln) = domains.insert(pd.clone(), ln) {
                            diags.push((
                                ln,
                                "UPF-DOM-001",
                                1,
                                format!("duplicate power domain '{pd}' (first declared on line {prev_ln})"),
                            ));
                        }
                        let detail = if toks.contains(&"-include_scope") {
                            "power domain (-include_scope)".into()
                        } else if let Some(el) = flag_val("-elements") {
                            format!("power domain (-elements {el})")
                        } else {
                            "power domain".into()
                        };
                        items.push(UpfItem { cmd: cmd.into(), name: pd, detail, line: ln });
                    }
                }
                "create_supply_port" | "create_supply_net" | "create_supply_set" | "create_pst" => {
                    let nm = pos_arg.trim_matches(['{', '}', '"']);
                    if !nm.is_empty() {
                        if let Some(dom) = flag_val("-domain") {
                            domain_refs.push((dom, ln, format!("{cmd} {nm}")));
                        }
                        items.push(UpfItem {
                            cmd: cmd.into(),
                            name: nm.into(),
                            detail: cmd.trim_start_matches("create_").replace('_', " "),
                            line: ln,
                        });
                    }
                }
                "set_isolation" | "set_retention" | "set_level_shifter" | "create_power_switch" => {
                    let nm = pos_arg.trim_matches(['{', '}', '"']);
                    if let Some(dom) = flag_val("-domain") {
                        domain_refs.push((dom.clone(), ln, format!("{cmd} {nm}")));
                    }
                    if !nm.is_empty() {
                        let dom_lbl = flag_val("-domain").map(|d| format!(" (domain {d})")).unwrap_or_default();
                        items.push(UpfItem {
                            cmd: cmd.into(),
                            name: nm.into(),
                            detail: format!("{}{dom_lbl}", cmd.trim_start_matches("set_").replace('_', " ")),
                            line: ln,
                        });
                    }
                }
                _ => {}
            }
        }
    }

    if !domains.is_empty() {
        for (dom, ln, ctx) in domain_refs {
            if !dom.starts_with('$') && !domains.contains_key(&dom) {
                diags.push((
                    ln,
                    "UPF-DOM-002",
                    2, // Warning
                    format!("{ctx} references power domain '{dom}' not declared in this UPF file"),
                ));
            }
        }
    }

    (items, diags)
}

// ---- Public LSP handlers for collaterals ------------------------------------

/// Computes live LSP diagnostics for a collateral buffer (SystemRDL, IP-XACT, SDC, or UPF/CPF).
pub fn collateral_diagnostics(kind: CollateralKind, path: &Path, text: &str) -> Vec<Json> {
    match kind {
        CollateralKind::SystemRdl => {
            let (_, diags) = parse_system_rdl_all_diags(text);
            diags.iter().map(|d| rdl_diag_to_lsp(false, text, d)).collect()
        }
        CollateralKind::IpXact => {
            let (_, diags) = parse_ipxact_xml_all_diags(text);
            diags.iter().map(|d| rdl_diag_to_lsp(true, text, d)).collect()
        }
        CollateralKind::Sdc => match parse_sdc_for_path(text, &path.to_string_lossy()) {
            Ok(_) => Vec::new(),
            Err(d) => vec![obj(vec![
                ("range", line_span_range(text, d.line.max(1))),
                ("severity", 1u32.into()),
                ("code", "SDC-SYN-001".into()),
                ("source", "svlang".into()),
                ("message", d.message.into()),
            ])],
        },
        CollateralKind::Upf => {
            let (_, diags) = analyze_upf(text);
            diags
                .into_iter()
                .map(|(ln, code, sev, msg)| {
                    obj(vec![
                        ("range", line_span_range(text, ln)),
                        ("severity", sev.into()),
                        ("code", code.into()),
                        ("source", "svlang".into()),
                        ("message", msg.into()),
                    ])
                })
                .collect()
        }
    }
}

fn rdl_map_and_lines(kind: CollateralKind, text: &str) -> Option<(RdlAddrMap, RdlLineMap)> {
    match kind {
        CollateralKind::SystemRdl => parse_system_rdl_all_diags(text).0,
        CollateralKind::IpXact => parse_ipxact_xml_all_diags(text).0,
        _ => None,
    }
}

/// Builds an LSP `DocumentSymbol` hierarchy for a collateral buffer.
pub fn collateral_document_symbols(kind: CollateralKind, path: &Path, text: &str) -> Json {
    match kind {
        CollateralKind::SystemRdl | CollateralKind::IpXact => {
            let Some((map, lines)) = rdl_map_and_lines(kind, text) else {
                return Json::Arr(Vec::new());
            };
            let mut reg_syms = Vec::new();
            for reg in &map.registers {
                let r_ln = lines.reg_line(&reg.name).max(1);
                let mut field_syms = Vec::new();
                for f in &reg.fields {
                    let f_ln = lines.field_line(&reg.name, &f.name).max(r_ln);
                    let rst = f.reset_value.map(|v| format!(" rst=0x{v:x}")).unwrap_or_default();
                    let f_range = line_span_range(text, f_ln);
                    field_syms.push(obj(vec![
                        ("name", f.name.clone().into()),
                        ("detail", format!("[{}:{}] sw={} hw={}{rst}", f.msb, f.lsb, f.sw_access, f.hw_access).into()),
                        ("kind", 8u32.into()), // Field
                        ("range", f_range.clone()),
                        ("selectionRange", f_range),
                    ]));
                }
                let r_range = line_span_range(text, r_ln);
                reg_syms.push(obj(vec![
                    ("name", reg.name.clone().into()),
                    ("detail", format!("@ +0x{:x} ({}b)", reg.offset, reg.width_bits).into()),
                    ("kind", 23u32.into()), // Struct
                    ("range", r_range.clone()),
                    ("selectionRange", r_range),
                    ("children", Json::Arr(field_syms)),
                ]));
            }
            let m_ln = lines.map_line.max(1);
            let m_range = line_span_range(text, m_ln);
            let map_name = if map.name.is_empty() { "addrmap".to_string() } else { map.name };
            Json::Arr(vec![obj(vec![
                ("name", map_name.into()),
                ("detail", format!("base 0x{:x} · {} regs", map.base_addr, reg_syms.len()).into()),
                ("kind", 2u32.into()), // Module
                ("range", m_range.clone()),
                ("selectionRange", m_range),
                ("children", Json::Arr(reg_syms)),
            ])])
        }
        CollateralKind::Sdc => {
            let Ok(sdc) = parse_sdc_for_path(text, &path.to_string_lossy()) else {
                return Json::Arr(Vec::new());
            };
            let mut out = Vec::new();
            for clk in &sdc.clocks {
                let r = line_span_range(text, clk.source_line.max(1));
                let mhz =
                    if clk.period_ns > 0.0 { format!(" ({:.1} MHz)", 1000.0 / clk.period_ns) } else { String::new() };
                let kind_lbl = if clk.is_generated { "generated clock" } else { "clock" };
                out.push(obj(vec![
                    ("name", clk.name.clone().into()),
                    ("detail", format!("{kind_lbl} {:.3} ns{mhz} [{}]", clk.period_ns, sdc.mode_name).into()),
                    ("kind", 24u32.into()), // Event
                    ("range", r.clone()),
                    ("selectionRange", r),
                ]));
            }
            for io in &sdc.io_delays {
                let r = line_span_range(text, io.source_line.max(1));
                let dir = if io.is_input { "input_delay" } else { "output_delay" };
                out.push(obj(vec![
                    ("name", format!("{dir} ({})", io.targets.join(", ")).into()),
                    ("detail", format!("{:.3} ns @ {}", io.delay_ns, io.clock_name).into()),
                    ("kind", 7u32.into()), // Property
                    ("range", r.clone()),
                    ("selectionRange", r),
                ]));
            }
            for ex in &sdc.exceptions {
                let r = line_span_range(text, ex.source_line.max(1));
                out.push(obj(vec![
                    ("name", ex.kind.clone().into()),
                    ("detail", format!("{} -> {}", ex.from.join(","), ex.to.join(",")).into()),
                    ("kind", 14u32.into()), // Constant
                    ("range", r.clone()),
                    ("selectionRange", r),
                ]));
            }
            Json::Arr(out)
        }
        CollateralKind::Upf => {
            let (items, _) = analyze_upf(text);
            Json::Arr(
                items
                    .into_iter()
                    .map(|it| {
                        let r = line_span_range(text, it.line);
                        let sk = if it.cmd == "create_power_domain" { 2u32 } else { 7u32 };
                        obj(vec![
                            ("name", it.name.into()),
                            ("detail", it.detail.into()),
                            ("kind", sk.into()),
                            ("range", r.clone()),
                            ("selectionRange", r),
                        ])
                    })
                    .collect(),
            )
        }
    }
}

/// Percent-encodes a JSON value for VS Code Markdown `[label](command:id?<encoded>)` links.
pub fn encode_command_args(args: &Json) -> String {
    let raw = args.to_string();
    let mut out = String::with_capacity(raw.len() * 2);
    for b in raw.bytes() {
        if b.is_ascii_alphanumeric() || matches!(b, b'-' | b'_' | b'.' | b'~') {
            out.push(b as char);
        } else {
            out.push_str(&format!("%{b:02X}"));
        }
    }
    out
}

fn base64_encode(bytes: &[u8]) -> String {
    const LUT: &[u8; 64] = b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    let mut out = String::with_capacity(bytes.len().div_ceil(3) * 4);
    for chunk in bytes.chunks(3) {
        let b0 = u32::from(chunk[0]);
        let b1 = if chunk.len() > 1 { u32::from(chunk[1]) } else { 0 };
        let b2 = if chunk.len() > 2 { u32::from(chunk[2]) } else { 0 };
        let n = (b0 << 16) | (b1 << 8) | b2;
        out.push(LUT[((n >> 18) & 0x3f) as usize] as char);
        out.push(LUT[((n >> 12) & 0x3f) as usize] as char);
        if chunk.len() > 1 {
            out.push(LUT[((n >> 6) & 0x3f) as usize] as char);
        } else {
            out.push('=');
        }
        if chunk.len() > 2 {
            out.push(LUT[(n & 0x3f) as usize] as char);
        } else {
            out.push('=');
        }
    }
    out
}

fn xml_escape_svg(s: &str) -> String {
    let mut out = String::with_capacity(s.len());
    for ch in s.chars() {
        match ch {
            '&' => out.push_str("&amp;"),
            '<' => out.push_str("&lt;"),
            '>' => out.push_str("&gt;"),
            '"' => out.push_str("&quot;"),
            '\'' => out.push_str("&apos;"),
            _ => out.push(ch),
        }
    }
    out
}

/// Renders a WaveDrom / datasheet-style Base64 SVG `<img ... />` hardware register bit-field bar.
pub fn render_reg_bitfield_svg_img(reg: &RdlReg) -> String {
    let width_bits = reg.width_bits.clamp(8, 128);
    let lane_bits: u32 = if width_bits <= 16 { width_bits } else { 16 };
    let num_lanes = width_bits.div_ceil(lane_bits);
    let svg_w: u32 = 560;
    let pad_x: f64 = 16.0;
    let lane_w: f64 = f64::from(svg_w) - 2.0 * pad_x;
    let bit_w: f64 = lane_w / f64::from(lane_bits);
    let lane_h: u32 = 56;
    let top_pad: u32 = 10;
    let svg_h: u32 = top_pad + num_lanes * lane_h + 8;

    let mut svg = format!(
        "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"{svg_w}\" height=\"{svg_h}\" viewBox=\"0 0 {svg_w} {svg_h}\">\
         <rect width=\"{svg_w}\" height=\"{svg_h}\" rx=\"6\" fill=\"#181c24\" stroke=\"#334155\" stroke-width=\"1\"/>"
    );

    // Build bit-owner lookup across `0..width_bits`.
    #[derive(Clone)]
    struct Seg {
        msb: u32,
        lsb: u32,
        name: String,
        sw: String,
        rsvd: bool,
    }

    for lane_idx in 0..num_lanes {
        let lane_hi = width_bits.saturating_sub(1).saturating_sub(lane_idx * lane_bits);
        let lane_lo = (lane_hi + 1).saturating_sub(lane_bits);
        let y0 = f64::from(top_pad + lane_idx * lane_h);
        let box_y = y0 + 15.0;
        let box_h = 30.0;

        // Partition `[lane_hi : lane_lo]` into contiguous field or RSVD segments (MSB -> LSB).
        let mut segs: Vec<Seg> = Vec::new();
        let mut bit = lane_hi as i64;
        while bit >= lane_lo as i64 {
            let b_u = bit as u32;
            if let Some(f) = reg.fields.iter().find(|f| f.lsb <= b_u && b_u <= f.msb) {
                let s_hi = f.msb.min(lane_hi);
                let s_lo = f.lsb.max(lane_lo);
                segs.push(Seg {
                    msb: s_hi,
                    lsb: s_lo,
                    name: f.name.clone(),
                    sw: f.sw_access.to_ascii_uppercase(),
                    rsvd: false,
                });
                bit = s_lo as i64 - 1;
            } else {
                let mut s_lo = b_u;
                while s_lo > lane_lo && !reg.fields.iter().any(|f| f.lsb <= (s_lo - 1) && (s_lo - 1) <= f.msb) {
                    s_lo -= 1;
                }
                segs.push(Seg { msb: b_u, lsb: s_lo, name: "RSVD".into(), sw: "-".into(), rsvd: true });
                bit = s_lo as i64 - 1;
            }
        }

        // Subtle per-bit tick marks along the top of the lane.
        for b_off in 0..=lane_bits {
            let tx = pad_x + f64::from(b_off) * bit_w;
            svg.push_str(&format!(
                "<line x1=\"{tx:.1}\" y1=\"{:.1}\" x2=\"{tx:.1}\" y2=\"{:.1}\" stroke=\"#334155\" stroke-width=\"0.7\"/>",
                box_y - 3.0,
                box_y
            ));
        }

        for seg in &segs {
            let span_bits = seg.msb - seg.lsb + 1;
            let x = pad_x + f64::from(lane_hi - seg.msb) * bit_w;
            let w = f64::from(span_bits) * bit_w;
            let (fill, stroke, text_col, badge_col) = if seg.rsvd {
                ("#1e2430", "#334155", "#64748b", "#475569")
            } else {
                match seg.sw.as_str() {
                    "R" | "RO" => ("#064e3b88", "#10b981", "#ecfdf5", "#6ee7b7"),
                    "W1C" | "RW1C" | "W1" | "RW1" | "W1S" => ("#78350f88", "#f59e0b", "#fffbeb", "#fcd34d"),
                    "W" | "WO" => ("#4c1d9588", "#a855f7", "#faf5ff", "#d8b4fe"),
                    _ => ("#1e3a8a88", "#38bdf8", "#f0f9ff", "#7dd3fc"),
                }
            };
            svg.push_str(&format!(
                "<rect x=\"{x:.1}\" y=\"{box_y:.1}\" width=\"{w:.1}\" height=\"{box_h:.1}\" fill=\"{fill}\" stroke=\"{stroke}\" stroke-width=\"1.1\"/>"
            ));
            // Bit index captions above MSB & LSB of each segment.
            let ty = y0 + 11.0;
            if seg.msb == seg.lsb {
                let cx = x + w * 0.5;
                svg.push_str(&format!(
                    "<text x=\"{cx:.1}\" y=\"{ty:.1}\" fill=\"#94a3b8\" font-family=\"monospace\" font-size=\"9\" text-anchor=\"middle\">{}</text>",
                    seg.msb
                ));
            } else {
                svg.push_str(&format!(
                    "<text x=\"{:.1}\" y=\"{ty:.1}\" fill=\"#94a3b8\" font-family=\"monospace\" font-size=\"9\" text-anchor=\"start\">{}</text>",
                    x + 3.0,
                    seg.msb
                ));
                if w >= 26.0 {
                    svg.push_str(&format!(
                        "<text x=\"{:.1}\" y=\"{ty:.1}\" fill=\"#94a3b8\" font-family=\"monospace\" font-size=\"9\" text-anchor=\"end\">{}</text>",
                        x + w - 3.0,
                        seg.lsb
                    ));
                }
            }
            // Field label + access policy inside box (truncated cleanly to fit pixel width).
            let max_chars = ((w - 6.0) / 6.2).floor().max(1.0) as usize;
            let raw_lbl = if !seg.rsvd && w >= 56.0 { format!("{} ({})", seg.name, seg.sw) } else { seg.name.clone() };
            let disp = if raw_lbl.chars().count() > max_chars {
                if max_chars <= 2 {
                    seg.name.chars().take(max_chars).collect::<String>()
                } else {
                    let mut t: String = seg.name.chars().take(max_chars.saturating_sub(1)).collect();
                    if t.len() < seg.name.len() {
                        t.push('…');
                    }
                    t
                }
            } else {
                raw_lbl
            };
            let cx = x + w * 0.5;
            let cy = box_y + 19.0;
            let _ = badge_col;
            svg.push_str(&format!(
                "<text x=\"{cx:.1}\" y=\"{cy:.1}\" fill=\"{text_col}\" font-family=\"monospace\" font-size=\"10.5\" font-weight=\"{}\" text-anchor=\"middle\">{}</text>",
                if seg.rsvd { "normal" } else { "600" },
                xml_escape_svg(&disp)
            ));
        }
    }

    svg.push_str("</svg>");
    let b64 = base64_encode(svg.as_bytes());
    format!(
        "<img src=\"data:image/svg+xml;base64,{b64}\" width=\"{svg_w}\" height=\"{svg_h}\" alt=\"{} bitfields\" />",
        xml_escape_svg(&reg.name)
    )
}

/// Renders a Markdown + inline Base64 SVG bit-field specification card for a canonical [`RdlReg`].
pub fn format_reg_markdown_table(map_name: &str, base_addr: u64, reg: &RdlReg) -> String {
    let abs_addr = base_addr.saturating_add(reg.offset);
    let mut md = format!(
        "### $(circuit-board) Register `{}` (`0x{:x}` / `+0x{:x}`, {}-bit){}\n\n",
        reg.name,
        abs_addr,
        reg.offset,
        reg.width_bits,
        if map_name.is_empty() { String::new() } else { format!(" in `{map_name}`") }
    );
    if !reg.desc.is_empty() {
        md.push_str(&format!("{}\n\n", reg.desc));
    }
    if !reg.fields.is_empty() {
        md.push_str(&render_reg_bitfield_svg_img(reg));
        md.push_str("\n\n");
        let mut sorted = reg.fields.clone();
        sorted.sort_by_key(|f| std::cmp::Reverse(f.msb));
        md.push_str("| Bits | Field | SW | HW | Reset | Description |\n");
        md.push_str("| :--- | :--- | :---: | :---: | :---: | :--- |\n");
        for f in &sorted {
            let slice = if f.msb == f.lsb { format!("`[{}]`", f.msb) } else { format!("`[{}:{}]`", f.msb, f.lsb) };
            let rst = f.reset_value.map(|v| format!("`0x{v:x}`")).unwrap_or_else(|| "`-`".into());
            let desc = if f.desc.is_empty() { "-".to_string() } else { f.desc.replace('|', "\\|") };
            md.push_str(&format!(
                "| {slice} | `{}` | `{}` | `{}` | {rst} | {desc} |\n",
                f.name, f.sw_access, f.hw_access
            ));
        }
    }
    md
}

fn token_around(text: &str, line: u32, col: u32, allow_path_chars: bool) -> Option<(String, (u32, u32))> {
    let li = LineIndex::new(text);
    let off = (li.offset(text, line, col) as usize).min(text.len());
    let b = text.as_bytes();
    let ok = |c: u8| is_ident_byte(c) || (allow_path_chars && matches!(c, b'/' | b'.'));
    let mut i = off;
    if i >= b.len() || !ok(b[i]) {
        if i > 0 && ok(b[i - 1]) {
            i -= 1;
        } else {
            return None;
        }
    }
    let mut s = i;
    while s > 0 && ok(b[s - 1]) {
        s -= 1;
    }
    let mut e = i + 1;
    while e < b.len() && ok(b[e]) {
        e += 1;
    }
    let (_, c0) = li.position(text, s as u32);
    let (_, c1) = li.position(text, e as u32);
    Some((text[s..e].to_string(), (c0, c1)))
}

fn find_sv_matches(ws: &Workspace, ident: &str) -> Vec<SymRef> {
    let mut hits: Vec<SymRef> = ws.named(ident).to_vec();
    if hits.is_empty() {
        // Also check common UVM RAL class suffix/prefix conventions (`<reg>_reg`, `reg_<reg>`).
        for alt in [format!("{ident}_reg"), format!("{ident}_c"), format!("ral_reg_{ident}")] {
            hits.extend(ws.named(&alt).iter().copied().filter(|&r| ws.sym(r).kind == SymKind::Class));
        }
    }
    hits.sort_by_key(|&r| {
        let k = ws.sym(r).kind;
        match k {
            SymKind::Class | SymKind::Module | SymKind::Interface => 0u8,
            SymKind::Port | SymKind::Instance => 1u8,
            _ => 2u8,
        }
    });
    hits
}

/// Resolves a `/`- or `.`-separated RTL hierarchy path (e.g. `u_core/u_fifo/wr_en` or `clk_i`)
/// from SDC/UPF into [`Workspace`] [`SymRef`]s.
pub fn resolve_hier_path_in_ws(ws: &Workspace, raw_path: &str) -> Vec<SymRef> {
    let cleaned = raw_path.trim_matches(['{', '}', '"', '[', ']']);
    let segs: Vec<&str> = cleaned
        .split(['/', '.'])
        .map(|s| s.split('[').next().unwrap_or(s).trim())
        .filter(|s| !s.is_empty() && *s != "$root")
        .collect();
    if segs.is_empty() {
        return Vec::new();
    }
    if segs.len() == 1 {
        return find_sv_matches(ws, segs[0]);
    }

    // Walk multi-segment hierarchy `u_core/u_fifo/wr_en` or `top/u_core/wr_en`.
    let mut cur_scopes: Vec<SymRef> = Vec::new();
    for &r in ws.named(segs[0]) {
        if let Some(t) = ws.target_of(r) {
            if !cur_scopes.contains(&t) {
                cur_scopes.push(t);
            }
        }
    }
    for (idx, &seg) in segs.iter().enumerate().skip(1) {
        let is_last = idx + 1 == segs.len();
        let mut next = Vec::new();
        let mut leaf_hits = Vec::new();
        for sc in &cur_scopes {
            for m in ws.members(*sc) {
                if ws.sym(m).name == seg {
                    if is_last {
                        leaf_hits.push(m);
                    } else if let Some(t) = ws.target_of(m) {
                        if !next.contains(&t) {
                            next.push(t);
                        }
                    }
                }
            }
        }
        if is_last && !leaf_hits.is_empty() {
            return leaf_hits;
        }
        if !next.is_empty() {
            cur_scopes = next;
        }
    }
    find_sv_matches(ws, segs.last().copied().unwrap_or(""))
}

/// Computes Markdown `Hover` content for a cursor position inside a collateral buffer.
pub fn collateral_hover(ws: &Workspace, kind: CollateralKind, path: &Path, text: &str, line: u32, col: u32) -> Json {
    let word_info = token_around(text, line, col, matches!(kind, CollateralKind::Sdc | CollateralKind::Upf));
    match kind {
        CollateralKind::SystemRdl | CollateralKind::IpXact => {
            let Some((map, lines)) = rdl_map_and_lines(kind, text) else {
                return Json::Null;
            };
            let word = word_info.as_ref().map(|(w, _)| w.as_str()).unwrap_or("");
            let one_ln = line + 1;
            let matched_reg =
                map.registers.iter().find(|r| r.name == word || lines.reg_line(&r.name) == one_ln).or_else(|| {
                    map.registers.iter().find(|r| {
                        r.fields.iter().any(|f| f.name == word || lines.field_line(&r.name, &f.name) == one_ln)
                    })
                });
            if let Some(reg) = matched_reg {
                let mut md = format_reg_markdown_table(&map.name, map.base_addr, reg);
                let sv_hits = find_sv_matches(ws, &reg.name);
                if let Some(&r) = sv_hits.first() {
                    let fx = ws.file(r.0);
                    let sy = ws.sym(r);
                    let (sl, sc) = fx.position(sy.sel_start);
                    let fnm = fx.path.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default();
                    let sv_uri = path_to_uri(&fx.path);
                    let cmd_args = encode_command_args(&Json::Arr(vec![
                        sv_uri.into(),
                        obj(vec![("line", sl.into()), ("character", sc.into())]),
                    ]));
                    md.push_str(&format!(
                        "\n---\n$(symbol-class) Linked SV {}: `{}` ({}:{}) · [$(go-to-file) Jump to Linked RAL / RTL](command:svlang.openLocation?{cmd_args})",
                        sy.kind.label(),
                        sy.name,
                        fnm,
                        sl + 1
                    ));
                }
                let range = match word_info {
                    Some((_, (c0, c1))) => lsp_range(line, c0, line, c1),
                    None => line_span_range(text, one_ln),
                };
                return obj(vec![
                    ("contents", obj(vec![("kind", "markdown".into()), ("value", md.into())])),
                    ("range", range),
                ]);
            }
            if (!map.name.is_empty() && word == map.name) || lines.map_line == one_ln {
                let md = format!(
                    "### Address Map `{}`\n- Base Address: `0x{:x}`\n- Registers: `{}`",
                    map.name,
                    map.base_addr,
                    map.registers.len()
                );
                return obj(vec![
                    ("contents", obj(vec![("kind", "markdown".into()), ("value", md.into())])),
                    ("range", line_span_range(text, one_ln)),
                ]);
            }
            Json::Null
        }
        CollateralKind::Sdc => {
            let mode = infer_sdc_mode_from_path(&path.to_string_lossy());
            if let Ok(sdc) = parse_sdc_for_path(text, &path.to_string_lossy()) {
                let word = word_info.as_ref().map(|(w, _)| w.as_str()).unwrap_or("");
                if let Some(clk) = sdc.clocks.iter().find(|c| c.name == word || c.source_line == line + 1) {
                    let mhz = if clk.period_ns > 0.0 { 1000.0 / clk.period_ns } else { 0.0 };
                    let md = format!(
                        "### SDC {} `{}`\n- Period: `{:.3} ns` (`{:.2} MHz`)\n- Mode: `{}`\n- Targets: `{}`",
                        if clk.is_generated { "Generated Clock" } else { "Clock" },
                        clk.name,
                        clk.period_ns,
                        mhz,
                        sdc.mode_name,
                        clk.targets.join(", ")
                    );
                    return obj(vec![
                        ("contents", obj(vec![("kind", "markdown".into()), ("value", md.into())])),
                        ("range", line_span_range(text, clk.source_line.max(1))),
                    ]);
                }
            }
            if let Some((tok, (c0, c1))) = word_info {
                let sv_hits = resolve_hier_path_in_ws(ws, &tok);
                if let Some(&r) = sv_hits.first() {
                    let fx = ws.file(r.0);
                    let sy = ws.sym(r);
                    let (sl, _) = fx.position(sy.sel_start);
                    let fnm = fx.path.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default();
                    let md = format!(
                        "```systemverilog\n{}\n```\n*RTL {}* · {}:{} (SDC mode `{mode}`)",
                        sy.detail,
                        sy.kind.label(),
                        fnm,
                        sl + 1
                    );
                    return obj(vec![
                        ("contents", obj(vec![("kind", "markdown".into()), ("value", md.into())])),
                        ("range", lsp_range(line, c0, line, c1)),
                    ]);
                }
            }
            Json::Null
        }
        CollateralKind::Upf => {
            let (items, _) = analyze_upf(text);
            if let Some((tok, (c0, c1))) = word_info {
                if let Some(it) = items.iter().find(|i| i.name == tok) {
                    let md = format!("### UPF `{}` (`{}`)\n- {} (line {})", it.name, it.cmd, it.detail, it.line);
                    return obj(vec![
                        ("contents", obj(vec![("kind", "markdown".into()), ("value", md.into())])),
                        ("range", lsp_range(line, c0, line, c1)),
                    ]);
                }
                let sv_hits = resolve_hier_path_in_ws(ws, &tok);
                if let Some(&r) = sv_hits.first() {
                    let fx = ws.file(r.0);
                    let sy = ws.sym(r);
                    let (sl, _) = fx.position(sy.sel_start);
                    let fnm = fx.path.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default();
                    let md =
                        format!("```systemverilog\n{}\n```\n*RTL {}* · {}:{}", sy.detail, sy.kind.label(), fnm, sl + 1);
                    return obj(vec![
                        ("contents", obj(vec![("kind", "markdown".into()), ("value", md.into())])),
                        ("range", lsp_range(line, c0, line, c1)),
                    ]);
                }
            }
            Json::Null
        }
    }
}

/// Resolves cross-domain Go-to-Definition targets from a collateral buffer into RTL/UVM or sibling collaterals.
pub fn collateral_definition(
    ws: &Workspace,
    kind: CollateralKind,
    path: &Path,
    text: &str,
    line: u32,
    col: u32,
) -> Json {
    // 1. SystemRDL `` `include "other.rdl" `` jump.
    if kind == CollateralKind::SystemRdl {
        if let Some(line_txt) = text.lines().nth(line as usize) {
            let t = line_txt.trim_start();
            if let Some(rest) = t.strip_prefix("`include") {
                if let Some(inc) = rest.trim_start().strip_prefix('"').and_then(|q| q.split('"').next()) {
                    let cand = path.parent().unwrap_or_else(|| Path::new(".")).join(inc);
                    if cand.is_file() {
                        return obj(vec![("uri", path_to_uri(&cand).into()), ("range", lsp_range(0, 0, 0, 0))]);
                    }
                }
            }
        }
    }

    let Some((tok, _)) = token_around(text, line, col, matches!(kind, CollateralKind::Sdc | CollateralKind::Upf))
    else {
        return Json::Null;
    };

    let mut locs: Vec<Json> = Vec::new();
    let cur_uri = path_to_uri(path);

    // 2. Intra-collateral jump (SDC clock ref -> `create_clock`, UPF `-domain PD` -> `create_power_domain`).
    match kind {
        CollateralKind::Sdc => {
            if let Ok(sdc) = parse_sdc_for_path(text, &path.to_string_lossy()) {
                for clk in &sdc.clocks {
                    if clk.name == tok && clk.source_line != line + 1 {
                        locs.push(obj(vec![
                            ("uri", cur_uri.clone().into()),
                            ("range", line_span_range(text, clk.source_line.max(1))),
                        ]));
                    }
                }
            }
        }
        CollateralKind::Upf => {
            let (items, _) = analyze_upf(text);
            for it in &items {
                if it.name == tok && it.cmd == "create_power_domain" && it.line != line + 1 {
                    locs.push(obj(vec![("uri", cur_uri.clone().into()), ("range", line_span_range(text, it.line))]));
                }
            }
        }
        _ => {}
    }

    // 3. Cross-domain jump into SystemVerilog UVM RAL (`uvm_reg` / `uvm_reg_block`) & RTL (`Module` / `Port` / `Instance`).
    let sv_hits = resolve_hier_path_in_ws(ws, &tok);
    let mut seen: HashSet<SymRef> = HashSet::new();
    for r in sv_hits.into_iter().take(12) {
        if seen.insert(r) {
            let fx = ws.file(r.0);
            let sy = ws.sym(r);
            let (l0, c0) = fx.position(sy.sel_start);
            let (l1, c1) = fx.position(sy.sel_end);
            locs.push(obj(vec![("uri", path_to_uri(&fx.path).into()), ("range", lsp_range(l0, c0, l1, c1))]));
        }
    }

    match locs.len() {
        0 => Json::Null,
        1 => locs.remove(0),
        _ => Json::Arr(locs),
    }
}

/// Extracts clickable `` `include `` / `source` `DocumentLink`s inside a collateral buffer.
pub fn collateral_document_links(kind: CollateralKind, path: &Path, text: &str) -> Json {
    if kind != CollateralKind::SystemRdl {
        return Json::Arr(Vec::new());
    }
    let mut out = Vec::new();
    let base = path.parent().unwrap_or_else(|| Path::new("."));
    for (idx, line_txt) in text.lines().enumerate() {
        let t = line_txt.trim_start();
        if let Some(rest) = t.strip_prefix("`include") {
            if let Some(q_start) = line_txt.find('"') {
                if let Some(q_len) = line_txt[q_start + 1..].find('"') {
                    let inc = &line_txt[q_start + 1..q_start + 1 + q_len];
                    let cand = base.join(inc);
                    if cand.is_file() {
                        let _ = rest;
                        out.push(obj(vec![
                            (
                                "range",
                                lsp_range(idx as u32, (q_start + 1) as u32, idx as u32, (q_start + 1 + q_len) as u32),
                            ),
                            ("target", path_to_uri(&cand).into()),
                            ("tooltip", format!("Open {}", cand.display()).into()),
                        ]));
                    }
                }
            }
        }
    }
    Json::Arr(out)
}

/// Searches open collateral buffers and pre-indexed `.rdl` / `.ipxact` files
/// for a register matching SystemVerilog class/symbol `sv_name` (e.g. `ctrl_reg` or `ral_reg_ctrl` -> `ctrl`),
/// returning `(collateral_path, 0_based_line, markdown_bitfield_table)`.
pub fn find_rdl_spec_for_sv_symbol(
    sv_name: &str,
    open_collaterals: &HashMap<PathBuf, (String, CollateralKind, String)>,
    indexed_collaterals: &[(PathBuf, CollateralKind)],
) -> Option<(PathBuf, u32, String)> {
    let mut candidates = vec![sv_name.to_string()];
    for sfx in ["_reg", "_c", "_t"] {
        if let Some(base) = sv_name.strip_suffix(sfx).filter(|s| !s.is_empty()) {
            candidates.push(base.to_string());
        }
    }
    for pfx in ["ral_reg_", "reg_"] {
        if let Some(base) = sv_name.strip_prefix(pfx).filter(|s| !s.is_empty()) {
            candidates.push(base.to_string());
        }
    }

    let check_buf = |p: &Path, k: CollateralKind, txt: &str| -> Option<(PathBuf, u32, String)> {
        let (map, lines) = rdl_map_and_lines(k, txt)?;
        for cand in &candidates {
            if let Some(reg) = map.registers.iter().find(|r| r.name.eq_ignore_ascii_case(cand)) {
                let ln0 = lines.reg_line(&reg.name).saturating_sub(1);
                return Some((p.to_path_buf(), ln0, format_reg_markdown_table(&map.name, map.base_addr, reg)));
            }
            if !map.name.is_empty() && map.name.eq_ignore_ascii_case(cand) {
                let ln0 = lines.map_line.saturating_sub(1);
                let md = format!(
                    "### $(circuit-board) Register Map Spec `{}` (`{}`)\n- Base: `0x{:x}` · `{}` registers",
                    map.name,
                    p.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default(),
                    map.base_addr,
                    map.registers.len()
                );
                return Some((p.to_path_buf(), ln0, md));
            }
        }
        None
    };

    for (p, (_, k, txt)) in open_collaterals {
        if matches!(k, CollateralKind::SystemRdl | CollateralKind::IpXact) {
            if let Some(hit) = check_buf(p, *k, txt) {
                return Some(hit);
            }
        }
    }

    for (p, k) in indexed_collaterals {
        if matches!(k, CollateralKind::SystemRdl | CollateralKind::IpXact) && !open_collaterals.contains_key(p) {
            if let Ok(txt) = std::fs::read_to_string(p) {
                if let Some(hit) = check_buf(p, *k, &txt) {
                    return Some(hit);
                }
            }
        }
    }
    None
}

/// Collects `.rdl` and IP-XACT (`.ipxact` / `ipxact:`/`spirit:` `.xml`) files under `roots`
/// once at workspace-index time (bounded by `max_files` so hover never walks the disk).
pub fn collect_rdl_ipxact_files(
    roots: &[PathBuf],
    exclude: &[String],
    max_files: usize,
) -> Vec<(PathBuf, CollateralKind)> {
    fn walk(dir: &Path, exclude: &[String], out: &mut Vec<(PathBuf, CollateralKind)>, depth: usize, cap: usize) {
        if out.len() >= cap || depth > 24 {
            return;
        }
        let Ok(rd) = std::fs::read_dir(dir) else { return };
        let mut entries: Vec<_> = rd.flatten().collect();
        entries.sort_by_key(|e| e.file_name());
        for e in entries {
            if out.len() >= cap {
                return;
            }
            let p = e.path();
            let name = e.file_name().to_string_lossy().into_owned();
            if p.is_dir() {
                if crate::workspace::is_skipped_dir_name(&name)
                    || exclude
                        .iter()
                        .any(|x| !x.is_empty() && (name == *x || p.to_string_lossy().ends_with(x.as_str())))
                {
                    continue;
                }
                walk(&p, exclude, out, depth + 1, cap);
            } else if matches!(
                p.extension().and_then(|x| x.to_str()),
                Some("rdl" | "RDL" | "ipxact" | "IPXACT" | "xml" | "XML")
            ) {
                if let Some(k) = classify_collateral(&p, None) {
                    if matches!(k, CollateralKind::SystemRdl | CollateralKind::IpXact) {
                        out.push((p, k));
                    }
                }
            }
        }
    }
    let mut out = Vec::new();
    for r in roots {
        if r.is_dir() {
            walk(r, exclude, &mut out, 0, max_files);
        }
    }
    out
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn line_span_range_uses_utf16_columns() {
        // '😀' is 4 UTF-8 bytes but 2 UTF-16 code units; 'é' is 2 UTF-8 bytes and 1 UTF-16 code unit.
        let text = "  😀éx\n";
        let r = line_span_range(text, 1);
        assert_eq!(r.at(&["start", "character"]).as_u32(), Some(2));
        // 2 spaces + 2 (😀) + 1 (é) + 1 (x) = 6 UTF-16 units (NOT 9 UTF-8 bytes)
        assert_eq!(r.at(&["end", "character"]).as_u32(), Some(6));
    }

    #[test]
    fn upf_scanner_ignores_quotes_escapes_and_comments() {
        let upf = r#"
# Unbalanced { [ in comment
set_design_top top
create_power_domain PD_CORE -elements {u_core}
set_scope / ; # comment with } ]
add_port_state VDD -state "ON { [ }"
set_isolation iso_1 -domain PD_CORE -elements u_core/reg\[0\]
"#;
        let (_items, diags) = analyze_upf(upf);
        assert!(diags.is_empty(), "expected zero UPF syntax diagnostics, got: {diags:?}");
    }
}
