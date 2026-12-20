//! Tcl lexical splitting, tokenization, and nested target extraction for SDC 2.1.
//!
//! Handles Tcl line continuations (`\` + newline), `#` comments, `;` command
//! separators, nested `{...}` brace groups (including `\{` / `\}` escapes),
//! `"..."` quoted strings, `[...]` command substitutions, and backslash escapes
//! in bare tokens (`u/reg\[0\]/Q`, `\"`).

use super::SdcDiag;

/// One logical SDC command after line-continuation folding and comment stripping.
pub(super) struct LogicalCommand {
    /// 1-based source line where the command began.
    pub line: u32,
    /// Trimmed command text.
    pub text: String,
}

/// Parses a finite `f64` scalar, rejecting empty strings, `NaN`, and infinities.
pub(super) fn parse_f64_exact(s: &str) -> Option<f64> {
    let trimmed = s.trim();
    if trimmed.is_empty() {
        return None;
    }
    let v: f64 = trimmed.parse().ok()?;
    v.is_finite().then_some(v)
}

/// Parses an unsigned 32-bit integer scalar.
pub(super) fn parse_u32_exact(s: &str) -> Option<u32> {
    let trimmed = s.trim();
    if trimmed.is_empty() {
        return None;
    }
    trimmed.parse::<u32>().ok()
}

/// Splits raw SDC text into logical commands while preserving line numbers and
/// validating balanced quotes, braces, and command-substitution brackets.
pub(super) fn split_commands(source: &str) -> Result<Vec<LogicalCommand>, SdcDiag> {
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

        // Backslash-newline continuation and Tcl backslash escapes everywhere
        // (inside quotes, inside braces `\{`/`\}`, and in bare words `u/reg\[0\]/Q`, `\"`).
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
            if i + 1 < bytes.len() {
                if at_cmd_start {
                    cmd_start_line = line;
                    at_cmd_start = false;
                }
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

/// Tokenizes one logical Tcl/SDC command into words.
pub(super) fn tokenize_command(cmd: &str, line: u32) -> Result<Vec<String>, SdcDiag> {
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
                    if ch == '\\' && i < bytes.len() {
                        // In Tcl braces, `\{`, `\}`, and `\\` do not alter brace nesting.
                        let esc = cmd[i..].chars().next().expect("non-empty slice");
                        i += esc.len_utf8();
                        buf.push('\\');
                        buf.push(esc);
                    } else if ch == '{' {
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
                let mut brace_depth = 0i32;
                let mut in_q = false;
                let mut buf = String::new();
                while i < bytes.len() {
                    let ch = cmd[i..].chars().next().expect("non-empty slice");
                    i += ch.len_utf8();
                    buf.push(ch);
                    if ch == '\\' && i < bytes.len() {
                        let esc = cmd[i..].chars().next().expect("non-empty slice");
                        i += esc.len_utf8();
                        buf.push(esc);
                        continue;
                    }
                    if in_q {
                        if ch == '"' {
                            in_q = false;
                        }
                        continue;
                    }
                    if brace_depth > 0 {
                        if ch == '{' {
                            brace_depth += 1;
                        } else if ch == '}' {
                            brace_depth -= 1;
                        }
                        continue;
                    }
                    if ch == '"' {
                        in_q = true;
                    } else if ch == '{' {
                        brace_depth += 1;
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
                    if bytes[i] == b'\\' {
                        i += 1;
                        if i < bytes.len() {
                            let esc = cmd[i..].chars().next().expect("non-empty slice");
                            i += esc.len_utf8();
                            // Preserve glob escapes `\*`, `\?`, `\\`; unescape Tcl syntax delimiters
                            // such as `\[`, `\]`, `\"`, `\{`, `\}`, `\;`, `\ `.
                            if matches!(esc, '*' | '?' | '\\') {
                                buf.push('\\');
                            }
                            buf.push(esc);
                        } else {
                            buf.push('\\');
                        }
                    } else if bytes[i] == b'[' {
                        let mut depth = 0i32;
                        while i < bytes.len() {
                            let ch = cmd[i..].chars().next().expect("non-empty slice");
                            i += ch.len_utf8();
                            buf.push(ch);
                            if ch == '\\' && i < bytes.len() {
                                let esc = cmd[i..].chars().next().expect("non-empty slice");
                                i += esc.len_utf8();
                                buf.push(esc);
                            } else if ch == '[' {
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

/// Appends `val` to `out` if non-empty and not already present.
pub(super) fn append_unique(out: &mut Vec<String>, val: &str) {
    if val.is_empty() {
        return;
    }
    if !out.iter().any(|existing| existing == val) {
        out.push(val.to_string());
    }
}

/// Returns `true` iff `s` is wrapped in a single matching `[` ... `]` pair
/// (so `"[get_clocks a] [get_clocks b]"` returns `false`).
fn is_single_bracketed(s: &str) -> bool {
    let bytes = s.as_bytes();
    if bytes.len() < 2 || bytes[0] != b'[' || bytes[bytes.len() - 1] != b']' {
        return false;
    }
    let mut depth = 0i32;
    let mut in_quotes = false;
    let mut brace_depth = 0i32;
    let mut i = 0usize;
    while i < bytes.len() {
        let b = bytes[i];
        if b == b'\\' && i + 1 < bytes.len() {
            let next = s[i + 1..].chars().next().expect("non-empty slice");
            i += 1 + next.len_utf8();
            continue;
        }
        if in_quotes {
            if b == b'"' {
                in_quotes = false;
            }
        } else if brace_depth > 0 {
            if b == b'{' {
                brace_depth += 1;
            } else if b == b'}' {
                brace_depth -= 1;
            }
        } else {
            match b {
                b'"' => in_quotes = true,
                b'{' => brace_depth += 1,
                b'[' => depth += 1,
                b']' => {
                    depth -= 1;
                    if depth == 0 {
                        return i + 1 == bytes.len();
                    }
                }
                _ => {}
            }
        }
        i += 1;
    }
    false
}

/// Recursively unwraps SDC target expressions (`[get_ports ...]`, `[list ...]`,
/// braced/quoted lists, and multi-command lists like `"[get_clocks a] [get_clocks b]"`).
pub(super) fn extract_targets(expr: &str, line: u32, out: &mut Vec<String>) {
    let trimmed = expr.trim();
    if trimmed.is_empty() {
        return;
    }

    if is_single_bracketed(trimmed) {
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
        if is_single_bracketed(&item) || item.contains([' ', '\t']) {
            extract_targets(&item, line, out);
        } else {
            append_unique(out, &item);
        }
    }
}
