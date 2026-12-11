//! Pure-Rust Synopsys Design Constraints (SDC 2.1) parser and multi-mode
//! timing constraint model (`func`, `scan`, `mbist`, ...).
//!
//! Supports:
//! - `create_clock`, `create_generated_clock`, `set_clock_groups`
//! - `set_input_delay`, `set_output_delay`
//! - `set_false_path`, `set_multicycle_path`, `set_max_delay`, `set_min_delay`
//! - Tcl brace `{...}`, double-quote `"..."`, bracket `[...]` command
//!   substitution (`get_ports`, `get_pins`, `get_nets`, `get_clocks`,
//!   `get_cells`, `get_registers`, `all_inputs`, `all_outputs`, `list`),
//!   `#` comments, `;` separators, and backslash-newline line continuations
//! - Tcl wildcard matching (`*`, `?`) via [`tcl_glob_match`]
//! - Multi-mode timing tags (`func`, `scan`, `mbist`) and path inference via
//!   [`infer_sdc_mode_from_path`]
//! - Deterministic RFC 8259 JSON export via [`dump_sdc_json`]

use std::fmt;

use crate::rdl::escape_json_str;

/// Structured diagnostic returned by SDC 2.1 parsing.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SdcDiag {
    /// 1-based source line of the offending command.
    pub line: u32,
    /// Human-readable error message.
    pub message: String,
}

impl SdcDiag {
    /// Creates a new [`SdcDiag`].
    pub fn new(line: u32, message: impl Into<String>) -> Self {
        Self { line, message: message.into() }
    }
}

impl fmt::Display for SdcDiag {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "SDC line {}: {}", self.line, self.message)
    }
}

impl std::error::Error for SdcDiag {}

/// Parsed SDC primary or generated clock definition.
#[derive(Clone, Debug, PartialEq)]
pub struct SdcClock {
    /// Clock name (from `-name` or the first target when `-name` is omitted).
    pub name: String,
    /// Clock period in nanoseconds (derived from master clock for generated clocks if omitted).
    pub period_ns: f64,
    /// Optional `-waveform {rise fall}` edge list in nanoseconds.
    pub waveform: Vec<f64>,
    /// Target port/pin/net names or wildcard patterns.
    pub targets: Vec<String>,
    /// `true` for `create_generated_clock`, `false` for `create_clock`.
    pub is_generated: bool,
    /// `-source` target for generated clocks (empty for primary clocks).
    pub source_target: String,
    /// 1-based line in the SDC source where this clock was declared.
    pub source_line: u32,
}

/// Parsed SDC boundary input or output delay constraint.
#[derive(Clone, Debug, PartialEq)]
pub struct SdcIoDelay {
    /// `true` for `set_input_delay`, `false` for `set_output_delay`.
    pub is_input: bool,
    /// Reference clock name (`-clock`).
    pub clock_name: String,
    /// Boundary delay value in nanoseconds.
    pub delay_ns: f64,
    /// Target port names or wildcard patterns.
    pub targets: Vec<String>,
    /// 1-based line in the SDC source.
    pub source_line: u32,
}

/// Parsed SDC timing exception (`false_path`, `multicycle_path`, `clock_groups`, `max_delay`, `min_delay`).
#[derive(Clone, Debug, PartialEq)]
pub struct SdcException {
    /// Exception kind: `"false_path"`, `"multicycle_path"`, `"clock_groups"`, `"max_delay"`, or `"min_delay"`.
    pub kind: String,
    /// Source endpoints / clocks (`-from` or first `-group`).
    pub from: Vec<String>,
    /// Destination endpoints / clocks (`-to` or subsequent `-group`s).
    pub to: Vec<String>,
    /// Intermediate endpoints (`-through`).
    pub through: Vec<String>,
    /// Cycle multiplier for `"multicycle_path"` (`0` otherwise).
    pub multiplier: u32,
    /// Delay bound in nanoseconds for `"max_delay"` / `"min_delay"`.
    pub delay_ns: Option<f64>,
    /// `true` when `set_clock_groups -asynchronous` was specified.
    pub async_groups: bool,
    /// 1-based line in the SDC source.
    pub source_line: u32,
}

/// Mode-tagged collection of parsed SDC 2.1 timing constraints.
#[derive(Clone, Debug, PartialEq)]
pub struct SdcConstraints {
    /// Timing mode tag (e.g. `"func"`, `"scan"`, `"mbist"`, `"default"`).
    pub mode_name: String,
    /// Primary and generated clocks in declaration order.
    pub clocks: Vec<SdcClock>,
    /// Input and output boundary delays in declaration order.
    pub io_delays: Vec<SdcIoDelay>,
    /// Timing exceptions (`false_path`, `multicycle_path`, `clock_groups`, `max_delay`, `min_delay`).
    pub exceptions: Vec<SdcException>,
}

impl Default for SdcConstraints {
    fn default() -> Self {
        Self { mode_name: "default".to_string(), clocks: Vec::new(), io_delays: Vec::new(), exceptions: Vec::new() }
    }
}

/// Matches `text` against a Tcl-style wildcard pattern supporting `*` (zero or
/// more characters), `?` (any single character), and `\` character escapes.
pub fn tcl_glob_match(pattern: &str, text: &str) -> bool {
    let p: Vec<char> = pattern.chars().collect();
    let t: Vec<char> = text.chars().collect();
    // Parse pattern into elements: WildAny (*), WildOne (?), or Literal(char).
    #[derive(Clone, Copy)]
    enum Pat {
        Any,
        One,
        Lit(char),
    }
    let mut elems = Vec::with_capacity(p.len());
    let mut idx = 0usize;
    while idx < p.len() {
        match p[idx] {
            '\\' if idx + 1 < p.len() => {
                elems.push(Pat::Lit(p[idx + 1]));
                idx += 2;
            }
            '*' => {
                elems.push(Pat::Any);
                idx += 1;
            }
            '?' => {
                elems.push(Pat::One);
                idx += 1;
            }
            c => {
                elems.push(Pat::Lit(c));
                idx += 1;
            }
        }
    }

    let plen = elems.len();
    let tlen = t.len();
    let mut prev = vec![false; tlen + 1];
    let mut curr = vec![false; tlen + 1];
    prev[0] = true;

    for &elem in &elems {
        curr.fill(false);
        match elem {
            Pat::Any => {
                let mut seen = false;
                for j in 0..=tlen {
                    if prev[j] {
                        seen = true;
                    }
                    curr[j] = seen;
                }
            }
            Pat::One => {
                for j in 0..tlen {
                    if prev[j] {
                        curr[j + 1] = true;
                    }
                }
            }
            Pat::Lit(c) => {
                for j in 0..tlen {
                    if prev[j] && t[j] == c {
                        curr[j + 1] = true;
                    }
                }
            }
        }
        std::mem::swap(&mut prev, &mut curr);
    }
    let _ = plen;
    prev[tlen]
}

/// Infers a standard timing mode name (`"func"`, `"scan"`, `"mbist"`) from a
/// file path stem (e.g. `"constraints/mbist.sdc"` -> `"mbist"`,
/// `"top_scan.sdc"` -> `"scan"`, `"chip.func.sdc"` -> `"func"`), falling back
/// to `"default"` for unrecognised stems.
pub fn infer_sdc_mode_from_path(source_path: &str) -> String {
    let base = source_path.rsplit(['/', '\\']).next().unwrap_or(source_path);
    let stem = match base.rfind('.') {
        Some(dot) => &base[..dot],
        None => base,
    };
    let lower = stem.to_ascii_lowercase();
    for mode in ["func", "scan", "mbist"] {
        if lower == mode
            || lower.ends_with(&format!("_{mode}"))
            || lower.ends_with(&format!(".{mode}"))
            || lower.ends_with(&format!("-{mode}"))
        {
            return mode.to_string();
        }
    }
    "default".to_string()
}

// ---- Tcl / SDC Lexer & Command Splitter -------------------------------------

struct LogicalCommand {
    line: u32,
    text: String,
}

fn parse_f64_exact(s: &str) -> Option<f64> {
    let trimmed = s.trim();
    if trimmed.is_empty() {
        return None;
    }
    let v: f64 = trimmed.parse().ok()?;
    v.is_finite().then_some(v)
}

fn parse_u32_exact(s: &str) -> Option<u32> {
    let trimmed = s.trim();
    if trimmed.is_empty() {
        return None;
    }
    trimmed.parse::<u32>().ok()
}

fn split_commands(source: &str) -> Result<Vec<LogicalCommand>, SdcDiag> {
    let src = source.strip_prefix('\u{FEFF}').unwrap_or(source);
    let bytes = src.as_bytes();
    let mut commands = Vec::new();
    let mut current = String::new();
    let mut line = 1u32;
    let mut cmd_start_line = 1u32;
    let mut brace_depth = 0i32;
    let mut bracket_depth = 0i32;
    let mut in_quotes = false;
    let mut at_cmd_start = true;

    let flush =
        |current: &mut String, cmd_start_line: u32, at_cmd_start: &mut bool, commands: &mut Vec<LogicalCommand>| {
            let trimmed = current.trim();
            if !trimmed.is_empty() {
                commands.push(LogicalCommand { line: cmd_start_line, text: trimmed.to_string() });
            }
            current.clear();
            *at_cmd_start = true;
        };

    let mut i = 0usize;
    while i < bytes.len() {
        let b = bytes[i];

        // Backslash-newline line continuation.
        if b == b'\\' {
            if i + 1 < bytes.len() && bytes[i + 1] == b'\n' {
                current.push(' ');
                i += 2;
                line += 1;
                continue;
            }
            if i + 2 < bytes.len() && bytes[i + 1] == b'\r' && bytes[i + 2] == b'\n' {
                current.push(' ');
                i += 3;
                line += 1;
                continue;
            }
            if in_quotes && i + 1 < bytes.len() {
                current.push('\\');
                let next_ch = src[i + 1..].chars().next().expect("non-empty slice");
                current.push(next_ch);
                i += 1 + next_ch.len_utf8();
                continue;
            }
        }

        if in_quotes {
            let ch = src[i..].chars().next().expect("non-empty slice");
            if ch == '\n' {
                line += 1;
            } else if ch == '"' {
                in_quotes = false;
            }
            current.push(ch);
            i += ch.len_utf8();
            continue;
        }

        if brace_depth == 0 && bracket_depth == 0 {
            if b == b'#'
                && (at_cmd_start
                    || current.is_empty()
                    || current.bytes().last().is_some_and(|c| c.is_ascii_whitespace()))
            {
                while i < bytes.len() && bytes[i] != b'\n' {
                    i += 1;
                }
                continue;
            }
            if b == b'\n' {
                flush(&mut current, cmd_start_line, &mut at_cmd_start, &mut commands);
                line += 1;
                i += 1;
                continue;
            }
            if b == b';' {
                flush(&mut current, cmd_start_line, &mut at_cmd_start, &mut commands);
                i += 1;
                continue;
            }
        }

        if at_cmd_start && !b.is_ascii_whitespace() {
            cmd_start_line = line;
            at_cmd_start = false;
        }

        if b == b'\n' {
            line += 1;
            current.push(' ');
            i += 1;
            continue;
        }
        if b == b'\r' {
            i += 1;
            continue;
        }

        if b == b'"' && brace_depth == 0 {
            in_quotes = true;
        } else if b == b'{' {
            brace_depth += 1;
        } else if b == b'}' {
            if brace_depth == 0 {
                return Err(SdcDiag::new(line, "unmatched closing '}'"));
            }
            brace_depth -= 1;
        } else if b == b'[' && brace_depth == 0 {
            bracket_depth += 1;
        } else if b == b']' && brace_depth == 0 {
            if bracket_depth == 0 {
                return Err(SdcDiag::new(line, "unmatched closing ']'"));
            }
            bracket_depth -= 1;
        }

        let ch = src[i..].chars().next().expect("non-empty slice");
        current.push(ch);
        i += ch.len_utf8();
    }

    if in_quotes {
        return Err(SdcDiag::new(cmd_start_line, "unterminated string literal"));
    }
    if brace_depth != 0 {
        return Err(SdcDiag::new(cmd_start_line, "unterminated '{' group"));
    }
    if bracket_depth != 0 {
        return Err(SdcDiag::new(cmd_start_line, "unterminated '[' command substitution"));
    }

    flush(&mut current, cmd_start_line, &mut at_cmd_start, &mut commands);
    Ok(commands)
}

fn tokenize_command(cmd: &str, line: u32) -> Result<Vec<String>, SdcDiag> {
    let bytes = cmd.as_bytes();
    let mut tokens = Vec::new();
    let mut i = 0usize;

    while i < bytes.len() {
        while i < bytes.len() && bytes[i].is_ascii_whitespace() {
            i += 1;
        }
        if i >= bytes.len() {
            break;
        }

        match bytes[i] {
            b'{' => {
                i += 1;
                let mut depth = 1i32;
                let mut buf = String::new();
                while i < bytes.len() && depth > 0 {
                    let ch = cmd[i..].chars().next().expect("non-empty slice");
                    i += ch.len_utf8();
                    if ch == '{' {
                        depth += 1;
                        buf.push(ch);
                    } else if ch == '}' {
                        depth -= 1;
                        if depth > 0 {
                            buf.push(ch);
                        }
                    } else {
                        buf.push(ch);
                    }
                }
                if depth != 0 {
                    return Err(SdcDiag::new(line, "unterminated '{'"));
                }
                tokens.push(buf);
            }
            b'[' => {
                let mut depth = 0i32;
                let mut in_q = false;
                let mut buf = String::new();
                while i < bytes.len() {
                    let ch = cmd[i..].chars().next().expect("non-empty slice");
                    i += ch.len_utf8();
                    buf.push(ch);
                    if in_q {
                        if ch == '\\' && i < bytes.len() {
                            let esc = cmd[i..].chars().next().expect("non-empty slice");
                            i += esc.len_utf8();
                            buf.push(esc);
                        } else if ch == '"' {
                            in_q = false;
                        }
                        continue;
                    }
                    if ch == '"' {
                        in_q = true;
                    } else if ch == '[' {
                        depth += 1;
                    } else if ch == ']' {
                        depth -= 1;
                        if depth == 0 {
                            break;
                        }
                    }
                }
                if depth != 0 {
                    return Err(SdcDiag::new(line, "unterminated '['"));
                }
                tokens.push(buf);
            }
            b'"' => {
                i += 1;
                let mut buf = String::new();
                let mut closed = false;
                while i < bytes.len() {
                    let ch = cmd[i..].chars().next().expect("non-empty slice");
                    i += ch.len_utf8();
                    if ch == '"' {
                        closed = true;
                        break;
                    }
                    if ch == '\\' && i < bytes.len() {
                        let esc = cmd[i..].chars().next().expect("non-empty slice");
                        i += esc.len_utf8();
                        buf.push(esc);
                    } else {
                        buf.push(ch);
                    }
                }
                if !closed {
                    return Err(SdcDiag::new(line, "unterminated '\"'"));
                }
                tokens.push(buf);
            }
            _ => {
                let mut buf = String::new();
                while i < bytes.len() && !bytes[i].is_ascii_whitespace() {
                    if bytes[i] == b'[' {
                        let mut depth = 0i32;
                        while i < bytes.len() {
                            let ch = cmd[i..].chars().next().expect("non-empty slice");
                            i += ch.len_utf8();
                            buf.push(ch);
                            if ch == '[' {
                                depth += 1;
                            } else if ch == ']' {
                                depth -= 1;
                                if depth == 0 {
                                    break;
                                }
                            }
                        }
                    } else {
                        let ch = cmd[i..].chars().next().expect("non-empty slice");
                        i += ch.len_utf8();
                        buf.push(ch);
                    }
                }
                if !buf.is_empty() {
                    tokens.push(buf);
                }
            }
        }
    }
    Ok(tokens)
}

fn append_unique(out: &mut Vec<String>, val: &str) {
    if val.is_empty() {
        return;
    }
    if !out.iter().any(|existing| existing == val) {
        out.push(val.to_string());
    }
}

fn extract_targets(expr: &str, line: u32, out: &mut Vec<String>) {
    let trimmed = expr.trim();
    if trimmed.is_empty() {
        return;
    }

    if trimmed.len() >= 2 && trimmed.starts_with('[') && trimmed.ends_with(']') {
        let inner = trimmed[1..trimmed.len() - 1].trim();
        let Ok(toks) = tokenize_command(inner, line) else {
            return;
        };
        if toks.is_empty() {
            return;
        }
        let head = toks[0].as_str();
        if matches!(head, "all_inputs" | "all_outputs") {
            append_unique(out, "*");
            return;
        }
        if matches!(head, "get_ports" | "get_pins" | "get_nets" | "get_clocks" | "get_cells" | "get_registers" | "list")
        {
            let mut i = 1usize;
            while i < toks.len() {
                let arg = toks[i].as_str();
                if matches!(arg, "-quiet" | "-hierarchical" | "-hier" | "-nocase" | "-regexp" | "-leaf") {
                    i += 1;
                    continue;
                }
                if arg == "-filter" && i + 1 < toks.len() {
                    i += 2;
                    continue;
                }
                if arg == "-of_objects" && i + 1 < toks.len() {
                    extract_targets(&toks[i + 1], line, out);
                    i += 2;
                    continue;
                }
                if arg.starts_with('-') {
                    i += 1;
                    continue;
                }
                extract_targets(arg, line, out);
                i += 1;
            }
            return;
        }
        for arg in &toks[1..] {
            extract_targets(arg, line, out);
        }
        return;
    }

    let Ok(items) = tokenize_command(trimmed, line) else {
        append_unique(out, trimmed);
        return;
    };
    if items.len() == 1 && items[0] == trimmed {
        append_unique(out, trimmed);
        return;
    }
    for item in items {
        if (item.starts_with('[') && item.ends_with(']')) || item.contains([' ', '\t']) {
            extract_targets(&item, line, out);
        } else {
            append_unique(out, &item);
        }
    }
}

fn target_pattern_matches_name(pattern: &str, name: &str) -> bool {
    if pattern.is_empty() || name.is_empty() {
        return false;
    }
    if pattern == name || tcl_glob_match(pattern, name) {
        return true;
    }
    let norm_pat = pattern.trim_start_matches('/');
    let norm_name = name.trim_start_matches('/');
    if tcl_glob_match(norm_pat, norm_name) {
        return true;
    }
    if let Some((_, leaf)) = norm_pat.rsplit_once('/') {
        if !norm_name.contains('/') && tcl_glob_match(leaf, norm_name) {
            return true;
        }
    } else if let Some((_, leaf)) = norm_name.rsplit_once('/') {
        if tcl_glob_match(norm_pat, leaf) {
            return true;
        }
    }
    false
}

fn parse_create_clock(toks: &[String], line: u32, is_generated: bool, out: &mut SdcConstraints) -> Result<(), SdcDiag> {
    let mut clk = SdcClock {
        name: String::new(),
        period_ns: 0.0,
        waveform: Vec::new(),
        targets: Vec::new(),
        is_generated,
        source_target: String::new(),
        source_line: line,
    };
    let mut has_period = false;
    let mut divide_by: Option<f64> = None;
    let mut multiply_by: Option<f64> = None;
    let mut master_clock = String::new();

    let mut i = 1usize;
    while i < toks.len() {
        let arg = toks[i].as_str();
        match arg {
            "-name" => {
                i += 1;
                if i >= toks.len() {
                    return Err(SdcDiag::new(line, "-name requires an argument"));
                }
                clk.name = toks[i].clone();
            }
            "-period" => {
                i += 1;
                if i >= toks.len() {
                    return Err(SdcDiag::new(line, "-period requires a value"));
                }
                let Some(p) = parse_f64_exact(&toks[i]).filter(|&v| v > 0.0) else {
                    return Err(SdcDiag::new(line, format!("invalid clock period '{}'", toks[i])));
                };
                clk.period_ns = p;
                has_period = true;
            }
            "-waveform" => {
                i += 1;
                if i >= toks.len() {
                    return Err(SdcDiag::new(line, "-waveform requires a list"));
                }
                let edges = tokenize_command(&toks[i], line)?;
                for edge_str in edges {
                    let Some(val) = parse_f64_exact(&edge_str) else {
                        return Err(SdcDiag::new(line, format!("invalid waveform edge '{edge_str}'")));
                    };
                    clk.waveform.push(val);
                }
            }
            "-source" => {
                i += 1;
                if i >= toks.len() {
                    return Err(SdcDiag::new(line, "-source requires a target"));
                }
                let mut src_targets = Vec::new();
                extract_targets(&toks[i], line, &mut src_targets);
                if let Some(first) = src_targets.into_iter().next() {
                    clk.source_target = first;
                }
            }
            "-master_clock" => {
                i += 1;
                if i >= toks.len() {
                    return Err(SdcDiag::new(line, "-master_clock requires a name"));
                }
                master_clock = toks[i].clone();
            }
            "-divide_by" => {
                i += 1;
                if i >= toks.len() {
                    return Err(SdcDiag::new(line, "-divide_by requires a number"));
                }
                let Some(d) = parse_f64_exact(&toks[i]).filter(|&v| v > 0.0) else {
                    return Err(SdcDiag::new(line, format!("invalid -divide_by value '{}'", toks[i])));
                };
                divide_by = Some(d);
            }
            "-multiply_by" => {
                i += 1;
                if i >= toks.len() {
                    return Err(SdcDiag::new(line, "-multiply_by requires a number"));
                }
                let Some(m) = parse_f64_exact(&toks[i]).filter(|&v| v > 0.0) else {
                    return Err(SdcDiag::new(line, format!("invalid -multiply_by value '{}'", toks[i])));
                };
                multiply_by = Some(m);
            }
            "-edges" | "-edge_shift" | "-duty_cycle" | "-phase" | "-comment" => {
                if i + 1 < toks.len() {
                    i += 1;
                }
            }
            "-add" | "-invert" | "-combinational" => {}
            other if other.starts_with('-') => {}
            other => {
                extract_targets(other, line, &mut clk.targets);
            }
        }
        i += 1;
    }

    if !is_generated && !has_period {
        return Err(SdcDiag::new(line, "create_clock missing -period"));
    }

    if is_generated && !has_period && (divide_by.is_some() || multiply_by.is_some()) {
        let master = out.clocks.iter().find(|existing| {
            (!master_clock.is_empty() && existing.name == master_clock)
                || (!clk.source_target.is_empty()
                    && existing.targets.iter().any(|t| target_pattern_matches_name(t, &clk.source_target)))
        });
        if let Some(m) = master.filter(|m| m.period_ns > 0.0) {
            let mut derived = m.period_ns;
            if let Some(d) = divide_by {
                derived *= d;
            }
            if let Some(mult) = multiply_by {
                derived /= mult;
            }
            clk.period_ns = derived;
        }
    }

    if clk.name.is_empty() {
        if let Some(first) = clk.targets.first() {
            clk.name = first.clone();
        }
    }
    if clk.name.is_empty() {
        return Err(SdcDiag::new(line, "clock definition missing both -name and targets"));
    }

    out.clocks.push(clk);
    Ok(())
}

fn parse_io_delay(toks: &[String], line: u32, is_input: bool, out: &mut SdcConstraints) -> Result<(), SdcDiag> {
    let mut io =
        SdcIoDelay { is_input, clock_name: String::new(), delay_ns: 0.0, targets: Vec::new(), source_line: line };
    let mut has_delay = false;

    let mut i = 1usize;
    while i < toks.len() {
        let arg = toks[i].as_str();
        match arg {
            "-clock" => {
                i += 1;
                if i >= toks.len() {
                    return Err(SdcDiag::new(line, "-clock requires a name"));
                }
                let mut names = Vec::new();
                extract_targets(&toks[i], line, &mut names);
                if let Some(first) = names.into_iter().next() {
                    io.clock_name = first;
                }
            }
            "-reference_pin" | "-comment" => {
                if i + 1 < toks.len() {
                    i += 1;
                }
            }
            "-max"
            | "-min"
            | "-rise"
            | "-fall"
            | "-clock_fall"
            | "-add_delay"
            | "-network_latency_included"
            | "-source_latency_included" => {}
            other if other.starts_with('-') && parse_f64_exact(other).is_none() => {}
            other => {
                if !has_delay {
                    if let Some(v) = parse_f64_exact(other) {
                        io.delay_ns = v;
                        has_delay = true;
                        i += 1;
                        continue;
                    }
                }
                extract_targets(other, line, &mut io.targets);
            }
        }
        i += 1;
    }

    if !has_delay {
        return Err(SdcDiag::new(line, format!("{} missing numeric delay value", toks[0])));
    }
    out.io_delays.push(io);
    Ok(())
}

fn parse_false_path(toks: &[String], line: u32, out: &mut SdcConstraints) -> Result<(), SdcDiag> {
    let mut ex = SdcException {
        kind: "false_path".to_string(),
        from: Vec::new(),
        to: Vec::new(),
        through: Vec::new(),
        multiplier: 0,
        delay_ns: None,
        async_groups: false,
        source_line: line,
    };

    let mut i = 1usize;
    while i < toks.len() {
        let arg = toks[i].as_str();
        match arg {
            "-from" | "-rise_from" | "-fall_from" => {
                i += 1;
                if i >= toks.len() {
                    return Err(SdcDiag::new(line, format!("{arg} requires an argument")));
                }
                extract_targets(&toks[i], line, &mut ex.from);
            }
            "-to" | "-rise_to" | "-fall_to" => {
                i += 1;
                if i >= toks.len() {
                    return Err(SdcDiag::new(line, format!("{arg} requires an argument")));
                }
                extract_targets(&toks[i], line, &mut ex.to);
            }
            "-through" | "-rise_through" | "-fall_through" => {
                i += 1;
                if i >= toks.len() {
                    return Err(SdcDiag::new(line, format!("{arg} requires an argument")));
                }
                extract_targets(&toks[i], line, &mut ex.through);
            }
            "-comment" if i + 1 < toks.len() => {
                i += 1;
            }
            _ => {}
        }
        i += 1;
    }

    out.exceptions.push(ex);
    Ok(())
}

fn parse_multicycle_path(toks: &[String], line: u32, out: &mut SdcConstraints) -> Result<(), SdcDiag> {
    let mut ex = SdcException {
        kind: "multicycle_path".to_string(),
        from: Vec::new(),
        to: Vec::new(),
        through: Vec::new(),
        multiplier: 0,
        delay_ns: None,
        async_groups: false,
        source_line: line,
    };
    let mut has_mult = false;

    let mut i = 1usize;
    while i < toks.len() {
        let arg = toks[i].as_str();
        match arg {
            "-from" | "-rise_from" | "-fall_from" => {
                i += 1;
                if i >= toks.len() {
                    return Err(SdcDiag::new(line, format!("{arg} requires an argument")));
                }
                extract_targets(&toks[i], line, &mut ex.from);
            }
            "-to" | "-rise_to" | "-fall_to" => {
                i += 1;
                if i >= toks.len() {
                    return Err(SdcDiag::new(line, format!("{arg} requires an argument")));
                }
                extract_targets(&toks[i], line, &mut ex.to);
            }
            "-through" | "-rise_through" | "-fall_through" => {
                i += 1;
                if i >= toks.len() {
                    return Err(SdcDiag::new(line, format!("{arg} requires an argument")));
                }
                extract_targets(&toks[i], line, &mut ex.through);
            }
            "-comment" if i + 1 < toks.len() => {
                i += 1;
            }
            "-setup" | "-hold" | "-start" | "-end" | "-rise" | "-fall" => {}
            other if other.starts_with('-') => {}
            other if !has_mult => {
                let Some(m) = parse_u32_exact(other) else {
                    return Err(SdcDiag::new(line, format!("invalid set_multicycle_path multiplier '{other}'")));
                };
                ex.multiplier = m;
                has_mult = true;
            }
            _ => {}
        }
        i += 1;
    }

    if !has_mult {
        return Err(SdcDiag::new(line, "set_multicycle_path missing cycle multiplier"));
    }
    out.exceptions.push(ex);
    Ok(())
}

fn parse_max_min_delay(toks: &[String], line: u32, is_max: bool, out: &mut SdcConstraints) -> Result<(), SdcDiag> {
    let kind = if is_max { "max_delay" } else { "min_delay" };
    let mut ex = SdcException {
        kind: kind.to_string(),
        from: Vec::new(),
        to: Vec::new(),
        through: Vec::new(),
        multiplier: 0,
        delay_ns: None,
        async_groups: false,
        source_line: line,
    };

    let mut i = 1usize;
    while i < toks.len() {
        let arg = toks[i].as_str();
        match arg {
            "-from" | "-rise_from" | "-fall_from" => {
                i += 1;
                if i >= toks.len() {
                    return Err(SdcDiag::new(line, format!("{arg} requires an argument")));
                }
                extract_targets(&toks[i], line, &mut ex.from);
            }
            "-to" | "-rise_to" | "-fall_to" => {
                i += 1;
                if i >= toks.len() {
                    return Err(SdcDiag::new(line, format!("{arg} requires an argument")));
                }
                extract_targets(&toks[i], line, &mut ex.to);
            }
            "-through" | "-rise_through" | "-fall_through" => {
                i += 1;
                if i >= toks.len() {
                    return Err(SdcDiag::new(line, format!("{arg} requires an argument")));
                }
                extract_targets(&toks[i], line, &mut ex.through);
            }
            "-comment" if i + 1 < toks.len() => {
                i += 1;
            }
            "-rise" | "-fall" | "-ignore_clock_latency" | "-datapath_only" => {}
            other if other.starts_with('-') && parse_f64_exact(other).is_none() => {}
            other if ex.delay_ns.is_none() => {
                let Some(d) = parse_f64_exact(other) else {
                    return Err(SdcDiag::new(line, format!("invalid {} delay value '{other}'", toks[0])));
                };
                ex.delay_ns = Some(d);
            }
            _ => {}
        }
        i += 1;
    }

    if ex.delay_ns.is_none() {
        return Err(SdcDiag::new(line, format!("{} missing numeric delay value", toks[0])));
    }
    out.exceptions.push(ex);
    Ok(())
}

fn parse_clock_groups(toks: &[String], line: u32, out: &mut SdcConstraints) -> Result<(), SdcDiag> {
    let mut ex = SdcException {
        kind: "clock_groups".to_string(),
        from: Vec::new(),
        to: Vec::new(),
        through: Vec::new(),
        multiplier: 0,
        delay_ns: None,
        async_groups: false,
        source_line: line,
    };
    let mut groups: Vec<Vec<String>> = Vec::new();

    let mut i = 1usize;
    while i < toks.len() {
        let arg = toks[i].as_str();
        match arg {
            "-asynchronous" => ex.async_groups = true,
            "-group" => {
                i += 1;
                if i >= toks.len() {
                    return Err(SdcDiag::new(line, "-group requires a clock list"));
                }
                let mut grp = Vec::new();
                extract_targets(&toks[i], line, &mut grp);
                groups.push(grp);
            }
            "-name" | "-comment" if i + 1 < toks.len() => {
                i += 1;
            }
            _ => {}
        }
        i += 1;
    }

    if let Some((first, rest)) = groups.split_first() {
        for item in first {
            append_unique(&mut ex.from, item);
        }
        for grp in rest {
            for item in grp {
                append_unique(&mut ex.to, item);
            }
        }
    }

    out.exceptions.push(ex);
    Ok(())
}

/// Parses an SDC 2.1 text buffer into structured timing constraints tagged with `mode_name`.
pub fn parse_sdc(source: &str, mode_name: &str) -> Result<SdcConstraints, SdcDiag> {
    let mut result = SdcConstraints {
        mode_name: if mode_name.is_empty() { "default".to_string() } else { mode_name.to_string() },
        ..SdcConstraints::default()
    };

    let cmds = split_commands(source)?;
    for cmd in cmds {
        let toks = tokenize_command(&cmd.text, cmd.line)?;
        if toks.is_empty() {
            continue;
        }
        match toks[0].as_str() {
            "create_clock" => parse_create_clock(&toks, cmd.line, false, &mut result)?,
            "create_generated_clock" => parse_create_clock(&toks, cmd.line, true, &mut result)?,
            "set_input_delay" => parse_io_delay(&toks, cmd.line, true, &mut result)?,
            "set_output_delay" => parse_io_delay(&toks, cmd.line, false, &mut result)?,
            "set_false_path" => parse_false_path(&toks, cmd.line, &mut result)?,
            "set_multicycle_path" => parse_multicycle_path(&toks, cmd.line, &mut result)?,
            "set_max_delay" => parse_max_min_delay(&toks, cmd.line, true, &mut result)?,
            "set_min_delay" => parse_max_min_delay(&toks, cmd.line, false, &mut result)?,
            "set_clock_groups" => parse_clock_groups(&toks, cmd.line, &mut result)?,
            _ => {}
        }
    }
    Ok(result)
}

/// Parses an SDC 2.1 text buffer, automatically inferring the mode (`func`,
/// `scan`, `mbist`, or `default`) from `source_path`.
pub fn parse_sdc_for_path(source: &str, source_path: &str) -> Result<SdcConstraints, SdcDiag> {
    let mode = infer_sdc_mode_from_path(source_path);
    parse_sdc(source, &mode)
}

// ---- Deterministic JSON export ----------------------------------------------

pub(crate) fn format_f64_json(v: f64, out: &mut String) {
    use std::fmt::Write as _;
    if !v.is_finite() {
        out.push_str("null");
    } else if v == 0.0 {
        out.push('0');
    } else {
        let _ = write!(out, "{v}");
    }
}

pub(crate) fn append_json_str_array(items: &[String], out: &mut String) {
    out.push('[');
    for (i, item) in items.iter().enumerate() {
        if i > 0 {
            out.push(',');
        }
        escape_json_str(item, out);
    }
    out.push(']');
}

/// Serializes `sdc` to deterministic RFC 8259 JSON.
pub fn dump_sdc_json(sdc: &SdcConstraints) -> String {
    use std::fmt::Write as _;
    let mut out = String::with_capacity(512);
    out.push_str("{\"mode_name\":");
    escape_json_str(&sdc.mode_name, &mut out);

    out.push_str(",\"clocks\":[");
    for (i, clk) in sdc.clocks.iter().enumerate() {
        if i > 0 {
            out.push(',');
        }
        out.push_str("{\"name\":");
        escape_json_str(&clk.name, &mut out);
        out.push_str(",\"period_ns\":");
        format_f64_json(clk.period_ns, &mut out);
        out.push_str(",\"waveform\":[");
        for (w, &edge) in clk.waveform.iter().enumerate() {
            if w > 0 {
                out.push(',');
            }
            format_f64_json(edge, &mut out);
        }
        out.push_str("],\"targets\":");
        append_json_str_array(&clk.targets, &mut out);
        let _ = write!(out, ",\"is_generated\":{},\"source_target\":", clk.is_generated);
        escape_json_str(&clk.source_target, &mut out);
        let _ = write!(out, ",\"source_line\":{}}}", clk.source_line);
    }

    out.push_str("],\"io_delays\":[");
    for (i, io) in sdc.io_delays.iter().enumerate() {
        if i > 0 {
            out.push(',');
        }
        out.push_str("{\"direction\":");
        escape_json_str(if io.is_input { "input" } else { "output" }, &mut out);
        let _ = write!(out, ",\"is_input\":{},\"clock_name\":", io.is_input);
        escape_json_str(&io.clock_name, &mut out);
        out.push_str(",\"delay_ns\":");
        format_f64_json(io.delay_ns, &mut out);
        out.push_str(",\"targets\":");
        append_json_str_array(&io.targets, &mut out);
        let _ = write!(out, ",\"source_line\":{}}}", io.source_line);
    }

    out.push_str("],\"exceptions\":[");
    for (i, ex) in sdc.exceptions.iter().enumerate() {
        if i > 0 {
            out.push(',');
        }
        out.push_str("{\"kind\":");
        escape_json_str(&ex.kind, &mut out);
        out.push_str(",\"from\":");
        append_json_str_array(&ex.from, &mut out);
        out.push_str(",\"to\":");
        append_json_str_array(&ex.to, &mut out);
        out.push_str(",\"through\":");
        append_json_str_array(&ex.through, &mut out);
        let _ = write!(out, ",\"multiplier\":{},\"delay_ns\":", ex.multiplier);
        match ex.delay_ns {
            Some(d) => format_f64_json(d, &mut out),
            None => out.push_str("null"),
        }
        let _ = write!(out, ",\"async_groups\":{},\"source_line\":{}}}", ex.async_groups, ex.source_line);
    }

    out.push_str("]}");
    out
}
