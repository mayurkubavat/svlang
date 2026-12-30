//! Specialization argument normalization, formal substitution, and IEEE 1800-2023 canonical
//! literal/type comparison helpers for [`super::SpecVisIndex`].

use crate::fx::FxMap as HashMap;

/// Declared built-in value-parameter kind for specialization argument coercion.
#[derive(Clone, Copy, PartialEq, Eq)]
pub(super) enum ValueParamType {
    Integral(u32, bool),
    String,
}

/// Metadata for one formal parameter of a parameterized class.
pub(super) struct FormalParam {
    pub(super) name: String,
    pub(super) default: Option<String>,
    pub(super) is_type: bool,
    /// Declared built-in value-parameter type (`None` when untyped, typedef'd, unpacked,
    /// non-integral/non-string, or wider than 126 bits).
    pub(super) value_type: Option<ValueParamType>,
}

/// Splits `[pkg::]ClassName[#(args)]` into `(simple_class_name, Option<inner_args>)`.
/// Rejects trailing tokens after `)` (such as `C#(int)::elem_t` or unpacked array dims `C#(int)$[4]`),
/// while allowing spaces and packed dimensions inside `#(...)` (such as `C#(logic [7:0])` or `C#(int unsigned)`).
pub(in crate::typed) fn split_class_spec(raw: &str) -> Option<(&str, Option<&str>)> {
    let s = raw.trim();
    if s.is_empty() {
        return None;
    }
    if let Some(hash) = s.find("#(") {
        let head = s[..hash].trim();
        if head.is_empty() || head.contains(['{', '$', '[', ' ', '(', ')']) || !s.ends_with(')') {
            return None;
        }
        let args = &s[hash + 2..s.len() - 1];
        // Verify the opening `(` of `#(` matches the final `)` (not `C#(1)::D#(2)`).
        let mut depth = 1i32;
        for (i, ch) in args.char_indices() {
            match ch {
                '(' => depth += 1,
                ')' => {
                    depth -= 1;
                    if depth == 0 && i < args.len() {
                        return None;
                    }
                }
                _ => {}
            }
        }
        if depth != 1 {
            return None;
        }
        let cname = head.rsplit(['.', ':']).next().unwrap_or(head).trim();
        (!cname.is_empty()).then_some((cname, Some(args.trim())))
    } else if !s.contains(['{', '$', '[', ' ', '(', ')']) {
        let cname = s.rsplit(['.', ':']).next().unwrap_or(s).trim();
        (!cname.is_empty()).then_some((cname, None))
    } else {
        None
    }
}

pub(super) fn split_top_level_commas(s: &str) -> Vec<&str> {
    let mut out = Vec::new();
    let mut depth = 0i32;
    let mut start = 0usize;
    for (i, ch) in s.char_indices() {
        match ch {
            '(' | '[' | '{' => depth += 1,
            ')' | ']' | '}' => depth -= 1,
            ',' if depth == 0 => {
                out.push(s[start..i].trim());
                start = i + 1;
            }
            _ => {}
        }
    }
    let tail = s[start..].trim();
    if !tail.is_empty() || !out.is_empty() {
        out.push(tail);
    }
    out
}

/// Advances past a quoted string literal starting at `bytes[i] == b'"'`.
fn skip_string_literal(bytes: &[u8], mut i: usize) -> usize {
    i += 1;
    while i < bytes.len() {
        if bytes[i] == b'\\' && i + 1 < bytes.len() {
            i += 2;
            continue;
        }
        if bytes[i] == b'"' {
            return i + 1;
        }
        i += 1;
    }
    i
}

/// Advances past a SystemVerilog numeric literal (decimal, scientific, or based `'b`/`'d`/`'h`/`'o`)
/// so literal suffixes like `b0`, `d1`, `hFF`, `e5` are never scanned as identifiers.
fn skip_numeric_literal(bytes: &[u8], mut i: usize) -> usize {
    while i < bytes.len() && (bytes[i].is_ascii_digit() || bytes[i] == b'_') {
        i += 1;
    }
    if i < bytes.len() && bytes[i] == b'\'' {
        i += 1;
        if i < bytes.len() && matches!(bytes[i], b's' | b'S') {
            i += 1;
        }
        if i < bytes.len() && matches!(bytes[i], b'b' | b'B' | b'd' | b'D' | b'h' | b'H' | b'o' | b'O') {
            i += 1;
            while i < bytes.len()
                && (bytes[i].is_ascii_hexdigit() || matches!(bytes[i], b'_' | b'x' | b'X' | b'z' | b'Z' | b'?'))
            {
                i += 1;
            }
        } else if i < bytes.len() && matches!(bytes[i], b'0' | b'1' | b'x' | b'X' | b'z' | b'Z') {
            i += 1;
        }
        return i;
    }
    if i < bytes.len() && bytes[i] == b'.' && bytes.get(i + 1).is_some_and(u8::is_ascii_digit) {
        i += 1;
        while i < bytes.len() && (bytes[i].is_ascii_digit() || bytes[i] == b'_') {
            i += 1;
        }
    }
    if i < bytes.len() && matches!(bytes[i], b'e' | b'E') {
        let mut j = i + 1;
        if j < bytes.len() && matches!(bytes[j], b'+' | b'-') {
            j += 1;
        }
        if j < bytes.len() && bytes[j].is_ascii_digit() {
            i = j;
            while i < bytes.len() && (bytes[i].is_ascii_digit() || bytes[i] == b'_') {
                i += 1;
            }
        }
    }
    i
}

/// Visits every unqualified identifier token in `expr`, skipping string literals, numeric literal
/// suffixes (`1'b0`, `'d1`, `1e5`), and `.`/`::`-qualified names; calls `on_ident(ident, &mut out)`
/// or copies verbatim when `out` is provided.
fn scan_unqualified_idents<F>(expr: &str, mut on_ident: F)
where
    F: FnMut(usize, usize, &str),
{
    let bytes = expr.as_bytes();
    let mut i = 0usize;
    while i < bytes.len() {
        if bytes[i] == b'"' {
            i = skip_string_literal(bytes, i);
        } else if bytes[i].is_ascii_digit()
            || (bytes[i] == b'\''
                && bytes.get(i + 1).is_some_and(|b| {
                    matches!(b, b's' | b'S' | b'b' | b'B' | b'd' | b'D' | b'h' | b'H' | b'o' | b'O' | b'0' | b'1')
                }))
        {
            i = skip_numeric_literal(bytes, i);
        } else if bytes[i].is_ascii_alphabetic() || bytes[i] == b'_' || bytes[i] == b'$' {
            let start = i;
            i += 1;
            while i < bytes.len() && (bytes[i].is_ascii_alphanumeric() || bytes[i] == b'_' || bytes[i] == b'$') {
                i += 1;
            }
            let prev = expr[..start].trim_end();
            if !(prev.ends_with('.') || prev.ends_with("::") || prev.ends_with('\'')) {
                on_ident(start, i, &expr[start..i]);
            }
        } else {
            let ch = expr[i..].chars().next().unwrap();
            i += ch.len_utf8();
        }
    }
}

/// Replaces unqualified whole-identifier occurrences according to `env` (e.g. `REQ -> my_item`),
/// skipping `.`/`::`-qualified identifiers, string literals, and numeric literal suffixes.
pub(super) fn substitute_idents(expr: &str, env: &[(String, String)]) -> String {
    if env.is_empty() {
        return expr.to_string();
    }
    let mut out = String::with_capacity(expr.len());
    let mut last = 0usize;
    scan_unqualified_idents(expr, |start, end, ident| {
        if let Some((_, rep)) = env.iter().find(|(k, _)| k == ident) {
            out.push_str(&expr[last..start]);
            out.push_str(rep);
            last = end;
        }
    });
    out.push_str(&expr[last..]);
    out
}

pub(super) fn default_tuple(formals: &[FormalParam]) -> Option<String> {
    let mut env: Vec<(String, String)> = Vec::with_capacity(formals.len());
    let mut vals: Vec<String> = Vec::with_capacity(formals.len());
    for fp in formals {
        let resolved = substitute_idents(fp.default.as_deref()?, &env);
        env.push((fp.name.clone(), resolved.clone()));
        vals.push(resolved);
    }
    Some(vals.join(","))
}

pub(super) fn normalize_spec_args(arg_str: &str, formals: &[FormalParam]) -> Option<String> {
    let trimmed = arg_str.trim();
    if trimmed.is_empty() {
        return default_tuple(formals);
    }
    let parts = split_top_level_commas(trimmed);
    let mut slots: Vec<Option<String>> = vec![None; formals.len()];
    let mut named_mode = false;
    for (idx, part) in parts.iter().enumerate() {
        if let Some(rest) = part.strip_prefix('.') {
            named_mode = true;
            let open = rest.find('(')?;
            if !rest.ends_with(')') {
                return None;
            }
            let pname = rest[..open].trim();
            let pval = rest[open + 1..rest.len() - 1].trim();
            let pos = formals.iter().position(|fp| fp.name == pname)?;
            slots[pos] = Some(pval.to_string());
        } else {
            if named_mode || idx >= formals.len() {
                return None;
            }
            if !part.is_empty() {
                slots[idx] = Some((*part).to_string());
            }
        }
    }
    let mut env: Vec<(String, String)> = Vec::with_capacity(formals.len());
    let mut resolved = Vec::with_capacity(formals.len());
    for (i, slot) in slots.into_iter().enumerate() {
        let val = if let Some(v) = slot { v } else { substitute_idents(formals[i].default.as_ref()?, &env) };
        env.push((formals[i].name.clone(), val.clone()));
        resolved.push(val);
    }
    Some(resolved.join(","))
}

pub(super) fn is_same_as_formals(norm: &str, formals: &[FormalParam]) -> bool {
    let parts = split_top_level_commas(norm);
    parts.len() == formals.len() && parts.iter().zip(formals).all(|(p, fp)| *p == fp.name.as_str())
}

pub(super) fn mentions_any_formal(norm: &str, formals: &[FormalParam]) -> bool {
    let mut found = false;
    scan_unqualified_idents(norm, |_, _, ident| {
        if formals.iter().any(|fp| fp.name == ident) {
            found = true;
        }
    });
    found
}

/// Canonical representation of a provably-concrete specialization argument.
/// Unevaluated parameters, typedefs, or complex expressions return `None` so comparisons fail open.
#[derive(PartialEq, Eq)]
enum CanonicalArg {
    Int(i128),
    Str(String),
    Builtin { base: &'static str, signed: bool, dims: Vec<(i128, i128)> },
    Class(usize, Vec<CanonicalArg>),
}

fn coerce_int_to_param(v: i128, w: u32, signed: bool) -> i128 {
    let masked = (v as u128) & ((1u128 << w) - 1);
    if signed && (masked & (1u128 << (w - 1))) != 0 {
        (masked as i128) - (1i128 << w)
    } else {
        masked as i128
    }
}

/// Classifies `raw` if it is a built-in `string` or fixed-width integral type (`1..=126` bits).
pub(super) fn builtin_value_param_type(raw: &str) -> Option<ValueParamType> {
    let CanonicalArg::Builtin { base, signed, dims } = parse_builtin_type(raw)? else {
        return None;
    };
    if base == "string" && dims.is_empty() {
        return Some(ValueParamType::String);
    }
    if !matches!(base, "bit" | "logic") {
        return None;
    }
    let mut total = 1u128;
    for (hi, lo) in dims {
        let len = hi.abs_diff(lo).checked_add(1)?;
        total = total.checked_mul(len)?;
        if total > 126 {
            return None;
        }
    }
    let w = u32::try_from(total).ok()?;
    (1..=126).contains(&w).then_some(ValueParamType::Integral(w, signed))
}

fn parse_sv_int_literal(raw: &str) -> Option<i128> {
    let s = raw.trim();
    let (neg, body) = match s.strip_prefix('-') {
        Some(r) => (true, r.trim()),
        None => (false, s.strip_prefix('+').unwrap_or(s).trim()),
    };
    if body.is_empty() {
        return None;
    }
    let val = if let Some(tick) = body.find('\'') {
        let width_s = body[..tick].trim();
        let width = if width_s.is_empty() {
            None
        } else if width_s.bytes().all(|b| b.is_ascii_digit()) {
            let w = width_s.parse::<u32>().ok()?;
            if w == 0 || w > 126 {
                return None;
            }
            Some(w)
        } else {
            return None;
        };
        let after = &body[tick + 1..];
        let (is_signed, after) = match after.strip_prefix('s').or_else(|| after.strip_prefix('S')) {
            Some(rest) => (true, rest),
            None => (false, after),
        };
        if width.is_none() && !is_signed && after == "0" {
            return Some(0);
        }
        let (radix, digits) = match after.as_bytes().first().copied() {
            Some(b'd' | b'D') => (10, &after[1..]),
            Some(b'h' | b'H') => (16, &after[1..]),
            Some(b'b' | b'B') => (2, &after[1..]),
            Some(b'o' | b'O') => (8, &after[1..]),
            _ => return None,
        };
        let clean: String = digits.chars().filter(|&c| c != '_').collect();
        if clean.is_empty() {
            return None;
        }
        let raw_u = u128::from_str_radix(&clean, radix).ok()?;
        if let Some(w) = width {
            let v = coerce_int_to_param(raw_u as i128, w, is_signed);
            // Fail open on unary `-` applied to unsigned sized literals (e.g. `-4'd1`) or signed-MIN (`-4'sb1000`).
            if neg && (!is_signed || v == -(1i128 << (w - 1))) {
                return None;
            }
            v
        } else if is_signed && raw_u > i32::MAX as u128 {
            return None;
        } else {
            i128::try_from(raw_u).ok()?
        }
    } else {
        if !body.as_bytes().first().is_some_and(u8::is_ascii_digit) {
            return None;
        }
        let clean: String = body.chars().filter(|&c| c != '_').collect();
        if clean.is_empty() || !clean.bytes().all(|b| b.is_ascii_digit()) {
            return None;
        }
        clean.parse::<i128>().ok()?
    };
    if neg {
        val.checked_neg()
    } else {
        Some(val)
    }
}

fn parse_builtin_type(raw: &str) -> Option<CanonicalArg> {
    let s = raw.trim();
    let (head_part, dims_part) = match s.find('[') {
        Some(i) => (s[..i].trim(), &s[i..]),
        None => (s, ""),
    };
    let words: Vec<&str> = head_part.split_whitespace().collect();
    if words.is_empty() || words.len() > 2 {
        return None;
    }
    let (base, def_signed, imp_dim): (&'static str, bool, Option<(i128, i128)>) = match words[0] {
        "bit" => ("bit", false, None),
        "logic" | "reg" => ("logic", false, None),
        "byte" => ("bit", true, Some((7, 0))),
        "shortint" => ("bit", true, Some((15, 0))),
        "int" => ("bit", true, Some((31, 0))),
        "longint" => ("bit", true, Some((63, 0))),
        "integer" => ("logic", true, Some((31, 0))),
        "time" => ("logic", false, Some((63, 0))),
        "real" | "realtime" => ("real", true, None),
        "shortreal" => ("shortreal", true, None),
        "string" => ("string", false, None),
        "chandle" => ("chandle", false, None),
        "event" => ("event", false, None),
        "void" => ("void", false, None),
        _ => return None,
    };
    let signed = match words.get(1).copied() {
        None => def_signed,
        Some("signed") => true,
        Some("unsigned") => false,
        _ => return None,
    };
    let mut dims = Vec::new();
    let mut rest = dims_part.trim();
    while !rest.is_empty() {
        let inner_start = rest.strip_prefix('[')?;
        let close = inner_start.find(']')?;
        let (hi_s, lo_s) = inner_start[..close].trim().split_once(':')?;
        dims.push((parse_sv_int_literal(hi_s)?, parse_sv_int_literal(lo_s)?));
        rest = inner_start[close + 1..].trim();
    }
    if let Some(d) = imp_dim {
        dims.push(d);
    }
    Some(CanonicalArg::Builtin { base, signed, dims })
}

fn canonicalize_arg_for_formal(
    raw: &str,
    formal: Option<&FormalParam>,
    any_class: &HashMap<String, Option<usize>>,
    params: &HashMap<usize, Vec<FormalParam>>,
    depth: u8,
) -> Option<CanonicalArg> {
    if depth > 8 {
        return None;
    }
    let s = raw.trim();
    if s.is_empty() {
        return None;
    }
    if let Some(v) = parse_sv_int_literal(s) {
        if let Some(fp) = formal {
            if !fp.is_type {
                let Some(ValueParamType::Integral(w, signed)) = fp.value_type else {
                    return None;
                };
                return Some(CanonicalArg::Int(coerce_int_to_param(v, w, signed)));
            }
        }
        return Some(CanonicalArg::Int(v));
    }
    if s.len() >= 2
        && s.starts_with('"')
        && skip_string_literal(s.as_bytes(), 0) == s.len()
        && !s.contains('\\')
        && matches!(
            formal.and_then(|fp| (!fp.is_type).then_some(fp.value_type)).flatten(),
            Some(ValueParamType::String)
        )
    {
        return Some(CanonicalArg::Str(s.to_string()));
    }
    if let Some(bt) = parse_builtin_type(s) {
        return Some(bt);
    }
    if let Some((cname, opt_args)) = split_class_spec(s) {
        if let Some(&Some(cs)) = any_class.get(cname) {
            if let Some(c_formals) = params.get(&cs) {
                let norm = match opt_args {
                    Some(a) => normalize_spec_args(a, c_formals)?,
                    None => default_tuple(c_formals)?,
                };
                let parts = split_top_level_commas(&norm);
                if parts.len() != c_formals.len() {
                    return None;
                }
                let mut cargs = Vec::with_capacity(parts.len());
                for (part, fp) in parts.iter().zip(c_formals.iter()) {
                    cargs.push(canonicalize_arg_for_formal(part, Some(fp), any_class, params, depth + 1)?);
                }
                return Some(CanonicalArg::Class(cs, cargs));
            } else if opt_args.is_none() {
                return Some(CanonicalArg::Class(cs, Vec::new()));
            }
        }
    }
    None
}

/// Returns `true` iff two normalized arg tuples are provably distinct (same arity, and at least one
/// position has canonical concrete arguments that differ after value-parameter coercion).
/// Unevaluated params, untyped/typedef'd value formals, or typedefs fail open.
pub(super) fn args_provably_distinct(
    a: &str,
    b: &str,
    formals: &[FormalParam],
    any_class: &HashMap<String, Option<usize>>,
    params: &HashMap<usize, Vec<FormalParam>>,
) -> bool {
    let pa = split_top_level_commas(a);
    let pb = split_top_level_commas(b);
    if pa.len() != pb.len() || pa.len() != formals.len() {
        return false;
    }
    for ((xa, xb), fp) in pa.iter().zip(pb.iter()).zip(formals.iter()) {
        if xa == xb {
            continue;
        }
        if let (Some(ca), Some(cb)) = (
            canonicalize_arg_for_formal(xa, Some(fp), any_class, params, 0),
            canonicalize_arg_for_formal(xb, Some(fp), any_class, params, 0),
        ) {
            if ca != cb {
                return true;
            }
        }
    }
    false
}
