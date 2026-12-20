//! Semantic token classification (`textDocument/semanticTokens/full`) and
//! inactive preprocessor conditional regions (`svlang/inactiveRanges`).

use std::cmp::Reverse;
use std::collections::HashMap;

use svlang::syntax::TokenKind;

use crate::index::{SymKind, Symbol};
use crate::json::{obj, Json};
use crate::text::uri_to_path;
use crate::workspace::{chain_sep, Sep, SymRef, Workspace};

// Token type indices in `TOKEN_TYPES` (must stay in sync with `legend()`).
const TT_NAMESPACE: u32 = 0; // module, program, package, checker
const TT_CLASS: u32 = 1; // class
const TT_INTERFACE: u32 = 2; // interface, modport
const TT_TYPE: u32 = 3; // typedef
const TT_ENUM_MEMBER: u32 = 4; // enum value
const TT_PARAMETER: u32 = 5; // parameter, localparam, genvar
const TT_VARIABLE: u32 = 6; // variable, signal, local
const TT_PROPERTY: u32 = 7; // class property, port, instance
const TT_FUNCTION: u32 = 8; // standalone/package/module function or task, system task
const TT_METHOD: u32 = 9; // class method, constraint, covergroup, property, sequence
const TT_MACRO: u32 = 10; // `define / `macro use

/// Semantic token type legend advertised in `ServerCapabilities`.
pub const TOKEN_TYPES: &[&str] = &[
    "namespace",
    "class",
    "interface",
    "type",
    "enumMember",
    "parameter",
    "variable",
    "property",
    "function",
    "method",
    "macro",
];

// Token modifier bit positions in `TOKEN_MODIFIERS`.
const MOD_DECLARATION: u32 = 1 << 0;
const MOD_READONLY: u32 = 1 << 1;
const MOD_STATIC: u32 = 1 << 2;
const MOD_MODIFICATION: u32 = 1 << 3;

/// Semantic token modifier legend advertised in `ServerCapabilities`.
pub const TOKEN_MODIFIERS: &[&str] = &["declaration", "readonly", "static", "modification"];

/// LSP `SemanticTokensOptions` capability advertisement.
pub fn capabilities() -> Json {
    let types = Json::Arr(TOKEN_TYPES.iter().map(|&s| s.into()).collect());
    let mods = Json::Arr(TOKEN_MODIFIERS.iter().map(|&s| s.into()).collect());
    obj(vec![("legend", obj(vec![("tokenTypes", types), ("tokenModifiers", mods)])), ("full", true.into())])
}

fn classify_symbol(s: &Symbol, in_class: bool, is_decl: bool) -> (u32, u32) {
    let mut mods = if is_decl { MOD_DECLARATION } else { 0 };
    if s.detail.split_whitespace().any(|w| w == "static") {
        mods |= MOD_STATIC;
    }
    if s.detail.split_whitespace().any(|w| matches!(w, "const" | "parameter" | "localparam")) {
        mods |= MOD_READONLY;
    }
    if s.detail.split_whitespace().any(|w| matches!(w, "rand" | "randc")) {
        mods |= MOD_MODIFICATION;
    }
    let ty = match s.kind {
        SymKind::Module | SymKind::Program | SymKind::Package | SymKind::Checker => TT_NAMESPACE,
        SymKind::Class => TT_CLASS,
        SymKind::Interface | SymKind::Modport => TT_INTERFACE,
        SymKind::Typedef => TT_TYPE,
        SymKind::EnumMember => {
            mods |= MOD_READONLY;
            TT_ENUM_MEMBER
        }
        SymKind::Parameter | SymKind::Genvar => {
            mods |= MOD_READONLY;
            TT_PARAMETER
        }
        SymKind::Function | SymKind::Task if in_class => TT_METHOD,
        SymKind::Function | SymKind::Task => TT_FUNCTION,
        SymKind::Constraint | SymKind::Covergroup | SymKind::Property | SymKind::Sequence | SymKind::Clocking => {
            TT_METHOD
        }
        SymKind::Macro => TT_MACRO,
        SymKind::Variable if in_class => TT_PROPERTY,
        SymKind::Port | SymKind::Instance => TT_PROPERTY,
        SymKind::Variable => TT_VARIABLE,
    };
    (ty, mods)
}

fn classify_ref(ws: &Workspace, r: SymRef, is_decl: bool) -> (u32, u32) {
    let s = ws.sym(r);
    let tf = ws.file(r.0);
    let in_class = s.parent.is_some_and(|p| tf.symbols[p as usize].kind == SymKind::Class) || s.scope_class.is_some();
    classify_symbol(s, in_class, is_decl)
}

#[derive(Clone, Copy)]
struct RawTok {
    line: u32,
    col: u32,
    len: u32,
    ty: u32,
    mods: u32,
}

/// Computes `textDocument/semanticTokens/full` for `uri` using precomputed per-scope
/// lookup tables (`O(tokens)` instead of `O(tokens × symbols)`).
pub fn semantic_tokens_full(ws: &Workspace, uri: &str) -> Json {
    let path = uri_to_path(uri);
    let Some(f) = ws.file_id(&path) else {
        return obj(vec![("data", Json::Arr(Vec::new()))]);
    };
    let file = ws.file(f);
    let path_str = file.path.to_string_lossy().into_owned();
    let text = &file.text;

    let mut raw: Vec<RawTok> = Vec::new();
    let mut seen_offsets: HashMap<u32, ()> = HashMap::with_capacity(file.symbols.len() * 2);

    for s in &file.symbols {
        if s.sel_end <= s.sel_start {
            continue;
        }
        let in_class =
            s.parent.is_some_and(|p| file.symbols[p as usize].kind == SymKind::Class) || s.scope_class.is_some();
        let (ty, mods) = classify_symbol(s, in_class, true);
        let (l0, c0) = file.position(s.sel_start);
        let (l1, c1) = file.position(s.sel_end);
        if l0 == l1 && c1 > c0 {
            seen_offsets.insert(s.sel_start, ());
            raw.push(RawTok { line: l0, col: c0, len: c1 - c0, ty, mods });
        }
    }

    // Precompute file-level + imported-package scope table once per file.
    let mut base_scope: HashMap<String, (u32, u32)> = HashMap::new();
    for (i, s) in file.children(None) {
        base_scope.entry(s.name.clone()).or_insert_with(|| classify_ref(ws, (f, i), false));
        if s.kind == SymKind::Typedef {
            for (j, e) in file.children(Some(i)) {
                base_scope.entry(e.name.clone()).or_insert_with(|| classify_ref(ws, (f, j), false));
            }
        }
    }
    for pkg in &file.imports {
        for p in ws.scopes_named_near(f, pkg, &[SymKind::Package]).into_iter().take(1) {
            for r in ws.members(p) {
                let s = ws.sym(r);
                base_scope.entry(s.name.clone()).or_insert_with(|| classify_ref(ws, r, false));
            }
        }
    }
    if file.children(None).all(|(_, s)| s.kind != SymKind::Package) {
        for (pf, psym, _) in ws.owning_packages(f).into_iter().take(1) {
            for r in ws.members((pf, psym)) {
                let s = ws.sym(r);
                base_scope.entry(s.name.clone()).or_insert_with(|| classify_ref(ws, r, false));
            }
            for (_, pkg, item) in &ws.file(pf).scoped_imports {
                if let Some(p) = ws.scopes_named_near(pf, pkg, &[SymKind::Package]).into_iter().next() {
                    for r in ws.members(p) {
                        let s = ws.sym(r);
                        if item.as_deref().is_none_or(|it| s.name == it) {
                            base_scope.entry(s.name.clone()).or_insert_with(|| classify_ref(ws, r, false));
                        }
                    }
                }
            }
            for pkg in &ws.file(pf).imports {
                for p in ws.scopes_named_near(pf, pkg, &[SymKind::Package]).into_iter().take(1) {
                    for r in ws.members(p) {
                        let s = ws.sym(r);
                        base_scope.entry(s.name.clone()).or_insert_with(|| classify_ref(ws, r, false));
                    }
                }
            }
        }
    }

    // Compact list of scope spans in this file (typically < 30 entries).
    let mut scope_spans: Vec<(u32, u32, u32)> = file
        .symbols
        .iter()
        .enumerate()
        .filter(|(_, s)| {
            s.kind.is_scope()
                || matches!(s.kind, SymKind::Function | SymKind::Task | SymKind::Covergroup | SymKind::Clocking)
        })
        .map(|(i, s)| (s.start, s.end, i as u32))
        .collect();
    scope_spans.sort_by_key(|&(s0, s1, _)| (s0, Reverse(s1)));

    let mut chain_cache: HashMap<Vec<u32>, HashMap<String, (u32, u32)>> = HashMap::new();
    let mut global_cache: HashMap<String, Option<(u32, u32)>> = HashMap::new();

    // Preprocess with workspace includes/defines when configured (tokens from
    // included files carry `origin.file != 0` and are skipped below).
    let tree = svlang::syntax::parse_source(text, &path_str, ws.preprocessor_options());

    // Macro invocations (`uvm_info, `MY_MACRO, etc.) in this file.
    for m in &tree.macro_uses {
        if m.origin.file != 0 {
            continue;
        }
        let start = m.origin.offset;
        let end = (start as usize + 1 + m.name.len()).min(text.len()) as u32;
        if seen_offsets.insert(start, ()).is_some() {
            continue;
        }
        let (l0, c0) = file.position(start);
        let (l1, c1) = file.position(end);
        if l0 == l1 && c1 > c0 {
            raw.push(RawTok { line: l0, col: c0, len: c1 - c0, ty: TT_MACRO, mods: 0 });
        }
    }

    for tok in &tree.tokens {
        if tok.from_macro || tok.origin.file != 0 {
            continue;
        }
        let start = tok.origin.offset;
        if seen_offsets.contains_key(&start) {
            continue;
        }
        match tok.kind {
            TokenKind::SystemIdentifier => {
                let end = start + tok.text.len() as u32;
                let (l0, c0) = file.position(start);
                let (l1, c1) = file.position(end);
                if l0 == l1 && c1 > c0 {
                    seen_offsets.insert(start, ());
                    raw.push(RawTok { line: l0, col: c0, len: c1 - c0, ty: TT_FUNCTION, mods: 0 });
                }
            }
            TokenKind::Identifier | TokenKind::EscapedIdentifier => {
                let name = tok.text.as_ref();
                let resolved = if chain_sep(text, start as usize) != Sep::None {
                    ws.definitions(f, start).first().copied().map(|r| classify_ref(ws, r, false))
                } else {
                    let enc: Vec<u32> = scope_spans
                        .iter()
                        .filter(|&&(s0, s1, _)| s0 <= start && start <= s1)
                        .map(|&(_, _, i)| i)
                        .collect();
                    let local_hit = if enc.is_empty() {
                        None
                    } else {
                        let local_map = chain_cache.entry(enc.clone()).or_insert_with(|| {
                            let mut m = HashMap::new();
                            for &i in enc.iter().rev() {
                                let r = (f, i);
                                let sk = ws.sym(r).kind;
                                if matches!(
                                    sk,
                                    SymKind::Function | SymKind::Task | SymKind::Covergroup | SymKind::Clocking
                                ) {
                                    for (ci, _) in file.children(Some(i)) {
                                        let cr = (f, ci);
                                        m.entry(ws.sym(cr).name.clone()).or_insert_with(|| classify_ref(ws, cr, false));
                                    }
                                } else {
                                    for mr in ws.members(r) {
                                        m.entry(ws.sym(mr).name.clone()).or_insert_with(|| classify_ref(ws, mr, false));
                                    }
                                }
                                if let Some(c_name) = &ws.sym(r).scope_class {
                                    if let Some(&cls_r) = ws.scopes_named_near(f, c_name, &[SymKind::Class]).first() {
                                        for mr in ws.members(cls_r) {
                                            m.entry(ws.sym(mr).name.clone())
                                                .or_insert_with(|| classify_ref(ws, mr, false));
                                        }
                                    }
                                }
                            }
                            m
                        });
                        local_map.get(name).copied()
                    };
                    local_hit.or_else(|| base_scope.get(name).copied()).or_else(|| {
                        *global_cache
                            .entry(name.to_string())
                            .or_insert_with(|| ws.best_global_near(f, name).map(|r| classify_ref(ws, r, false)))
                    })
                };

                let (ty, mods) = if let Some(pair) = resolved {
                    pair
                } else if name.starts_with("uvm_")
                    && (name.ends_with("_t") || name.ends_with("_e") || name.ends_with("_enum"))
                {
                    (TT_TYPE, 0)
                } else if name == "uvm_pkg" {
                    (TT_NAMESPACE, 0)
                } else if name.starts_with("uvm_") {
                    (TT_CLASS, 0)
                } else if name.starts_with("UVM_") {
                    (TT_ENUM_MEMBER, MOD_READONLY)
                } else {
                    continue;
                };
                let end = start + tok.text.len() as u32;
                let (l0, c0) = file.position(start);
                let (l1, c1) = file.position(end);
                if l0 == l1 && c1 > c0 {
                    seen_offsets.insert(start, ());
                    raw.push(RawTok { line: l0, col: c0, len: c1 - c0, ty, mods });
                }
            }
            _ => {}
        }
    }

    raw.sort_by_key(|t| (t.line, t.col));
    let mut data: Vec<Json> = Vec::with_capacity(raw.len() * 5);
    let mut prev_line = 0u32;
    let mut prev_col = 0u32;
    let mut last_end: Option<(u32, u32)> = None;
    for t in raw {
        if let Some((ll, lc)) = last_end {
            if t.line == ll && t.col < lc {
                continue; // never emit overlapping tokens
            }
        }
        let d_line = t.line - prev_line;
        let d_start = if d_line == 0 { t.col - prev_col } else { t.col };
        data.push(d_line.into());
        data.push(d_start.into());
        data.push(t.len.into());
        data.push(t.ty.into());
        data.push(t.mods.into());
        prev_line = t.line;
        prev_col = t.col;
        last_end = Some((t.line, t.col + t.len));
    }

    obj(vec![("data", Json::Arr(data))])
}

/// Computes untaken preprocessor conditional regions (`` `ifdef ``, `` `ifndef ``,
/// `` `elsif ``, `` `else ``) in `uri` for editor dimming directly from
/// `sv_preprocessor::Output::skipped`, honoring workspace includes and active `defines`.
pub fn inactive_ranges(ws: &Workspace, uri: &str, defines: &[String]) -> Json {
    let path = uri_to_path(uri);
    let Some(f) = ws.file_id(&path) else {
        return Json::Arr(Vec::new());
    };
    let file = ws.file(f);
    let path_str = file.path.to_string_lossy().into_owned();
    let text = &file.text;
    let lines = &file.lines;
    let opts = ws.preprocessor_options_with_defines(defines);
    let out = svlang::preprocessor::Preprocessor::new(opts).run_source(text, &path_str);

    let next_line_start = |off: u32| -> u32 {
        let mut s = (off as usize).min(text.len());
        while s < text.len() && !text.is_char_boundary(s) {
            s += 1;
        }
        match text[s..].find('\n') {
            Some(nl) => (s + nl + 1) as u32,
            None => text.len() as u32,
        }
    };

    let ranges: Vec<Json> = out
        .skipped
        .iter()
        .filter(|&&(file_id, _, _)| file_id == 0)
        .filter_map(|&(_, start_byte, end_byte)| {
            let body_start = next_line_start(start_byte);
            if end_byte <= body_start {
                return None;
            }
            let (l0, c0) = lines.position(text, body_start);
            let (l1, c1) = lines.position(text, end_byte);
            if (l1, c1) <= (l0, c0) {
                return None;
            }
            Some(obj(vec![
                ("start", obj(vec![("line", l0.into()), ("character", c0.into())])),
                ("end", obj(vec![("line", l1.into()), ("character", c1.into())])),
            ]))
        })
        .collect();
    Json::Arr(ranges)
}

#[cfg(test)]
mod tests {
    use std::path::Path;

    use super::*;
    use crate::index::FileIndex;
    use crate::text::path_to_uri;

    fn ranges_of(ws: &Workspace, uri: &str, defines: &[&str]) -> Vec<((u32, u32), (u32, u32))> {
        let defs: Vec<String> = defines.iter().map(|s| s.to_string()).collect();
        let json = inactive_ranges(ws, uri, &defs);
        json.as_arr()
            .iter()
            .map(|r| {
                let s = (r.at(&["start", "line"]).as_u32().unwrap(), r.at(&["start", "character"]).as_u32().unwrap());
                let e = (r.at(&["end", "line"]).as_u32().unwrap(), r.at(&["end", "character"]).as_u32().unwrap());
                (s, e)
            })
            .collect()
    }

    fn ws_with_file(path: &Path, src: &str) -> (Workspace, String) {
        let mut ws = Workspace::default();
        ws.insert(FileIndex::build(path, src.to_string()));
        (ws, path_to_uri(path))
    }

    #[test]
    fn inactive_ranges_elsif_chain_all_branches() {
        let src = "\
module m;
`ifdef A
  logic a;
`elsif B
  logic b;
`else
  logic c;
`endif
endmodule
";
        let (ws, uri) = ws_with_file(Path::new("/tmp/svlang_inact_elsif.sv"), src);

        // Neither A nor B defined: lines 2..3 (a) and 4..5 (b) are inactive; `else` is active.
        assert_eq!(ranges_of(&ws, &uri, &[]), vec![((2, 0), (3, 0)), ((4, 0), (5, 0))]);
        // A defined: `elsif` (4..5) and `else` (6..7) are inactive.
        assert_eq!(ranges_of(&ws, &uri, &["A"]), vec![((4, 0), (5, 0)), ((6, 0), (7, 0))]);
        // B defined: `ifdef A` (2..3) and `else` (6..7) are inactive.
        assert_eq!(ranges_of(&ws, &uri, &["B"]), vec![((2, 0), (3, 0)), ((6, 0), (7, 0))]);
    }

    #[test]
    fn inactive_ranges_nested_ifdef_in_taken_and_untaken_branches() {
        let src = "\
module m;
`ifdef OUTER
  `ifdef INNER
    logic inner_live;
  `else
    logic inner_else;
  `endif
`else
  `ifdef NESTED_IN_SKIPPED
    logic deep_dead;
  `endif
  logic outer_else;
`endif
endmodule
";
        let (ws, uri) = ws_with_file(Path::new("/tmp/svlang_inact_nested.sv"), src);

        // OUTER not defined: entire `ifdef OUTER` body (2..7, including its nested `ifdef/`else)
        // is one skipped region, and inside the taken `else` branch `ifdef NESTED_IN_SKIPPED (9..10) is skipped.
        assert_eq!(ranges_of(&ws, &uri, &[]), vec![((2, 0), (7, 0)), ((9, 0), (10, 2))]);
        // OUTER not defined, NESTED_IN_SKIPPED defined: only `ifdef OUTER` body (2..7) is skipped.
        assert_eq!(ranges_of(&ws, &uri, &["NESTED_IN_SKIPPED"]), vec![((2, 0), (7, 0))]);
        // OUTER defined, INNER not defined: inner `ifdef` body (3..4) and outer `else` (8..12).
        assert_eq!(ranges_of(&ws, &uri, &["OUTER"]), vec![((3, 0), (4, 2)), ((8, 0), (12, 0))]);
        // Both OUTER and INNER defined: inner `else` (5..6) and outer `else` (8..12).
        assert_eq!(ranges_of(&ws, &uri, &["OUTER", "INNER"]), vec![((5, 0), (6, 2)), ((8, 0), (12, 0))]);
    }

    #[test]
    fn inactive_ranges_trailing_eof_without_endif_and_utf16_columns() {
        // Unterminated `ifdef + `elsif reaching EOF (no trailing newline on last line).
        let eof_src = "`ifdef UNDEF\n  logic dead1;\n`elsif ALSO_UNDEF\n  logic dead2;";
        let (ws, uri) = ws_with_file(Path::new("/tmp/svlang_inact_eof.sv"), eof_src);
        assert_eq!(ranges_of(&ws, &uri, &[]), vec![((1, 0), (2, 0)), ((3, 0), (3, 14))]);

        // Empty unterminated `ifdef right at EOF produces no empty range.
        let empty_eof = "module m; endmodule\n`ifdef UNDEF";
        let (ws2, uri2) = ws_with_file(Path::new("/tmp/svlang_inact_empty_eof.sv"), empty_eof);
        assert!(ranges_of(&ws2, &uri2, &[]).is_empty());

        // Indented directive + non-ASCII (UTF-16 surrogate pair) prefix on closing line + CRLF.
        let utf16_src = "module m;\r\n  `ifdef NOPE\r\n    logic dead;\r\n  /* \u{1F600} */ `endif\r\nendmodule\r\n";
        let (ws3, uri3) = ws_with_file(Path::new("/tmp/svlang_inact_utf16.sv"), utf16_src);
        // Line 3 prefix `  /* 😀 */ ` has 2 + 3 + 2(UTF-16 surrogate) + 4 = 11 UTF-16 code units.
        assert_eq!(ranges_of(&ws3, &uri3, &[]), vec![((2, 0), (3, 11))]);
    }

    #[test]
    fn inactive_ranges_honor_included_header_overlay_without_leaking_header_skips() {
        let root = std::env::temp_dir().join(format!("svlang-lsp-inact-inc-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&root);
        let inc = root.join("inc");
        std::fs::create_dir_all(&inc).unwrap();
        let hdr = inc.join("defs.svh");
        std::fs::write(&hdr, "// empty on disk\n").unwrap();
        let top = root.join("top.sv");
        let src = "\
`include \"defs.svh\"
module top;
`ifdef FROM_OVERLAY
  logic live_sig;
`else
  logic dead_sig;
`endif
endmodule
";
        let mut ws = Workspace::default();
        ws.configure_preprocessor(vec![inc.clone()], Vec::new());
        ws.insert(FileIndex::build_with_options(&top, src.to_string(), ws.preprocessor_options()));
        let uri = path_to_uri(&top);

        // Unsaved overlay header defines FROM_OVERLAY and also has its own skipped `ifdef.
        svlang::syntax::overlay::set(&hdr, "`define FROM_OVERLAY 1\n`ifdef HEADER_DEAD\n  logic unused;\n`endif\n");
        let got = ranges_of(&ws, &uri, &[]);
        svlang::syntax::overlay::clear(&hdr);

        // Only top.sv's `else` branch (line 5..6) is reported; header's skipped branch is not leaked.
        assert_eq!(got, vec![((5, 0), (6, 0))]);
        let _ = std::fs::remove_dir_all(&root);
    }
}
