//! Clickable cross-file `DocumentLink`s (`textDocument/documentLink`), first-class
//! `.f` / `.F` / `.vc` simulator filelist navigation & diagnostics, and declaration
//! `CodeLens` pills (`textDocument/codeLens`).

use std::path::{Path, PathBuf};

use crate::index::SymKind;
use crate::json::{obj, Json};
use crate::proto::{location_json, range_json as range_coords};
use crate::text::{path_to_uri, uri_to_path, LineIndex};
use crate::workspace::Workspace;

/// Returns `true` when `path` has a `.f`, `.F`, or `.vc` filelist extension.
pub fn is_filelist_path(path: &Path) -> bool {
    path.extension().and_then(|e| e.to_str()).is_some_and(|e| matches!(e, "f" | "F" | "vc"))
}

fn expand_filelist_token(raw: &str) -> Result<String, String> {
    let mut out = String::new();
    let b = raw.as_bytes();
    let mut i = 0;
    if raw.starts_with("~/") {
        if let Some(h) = std::env::var_os("HOME") {
            out.push_str(&h.to_string_lossy());
            i = 1;
        }
    }
    while i < b.len() {
        if b[i] != b'$' {
            let ch = raw[i..].chars().next().unwrap();
            out.push(ch);
            i += ch.len_utf8();
            continue;
        }
        let (close_ch, start) = match b.get(i + 1) {
            Some(b'{') => (Some('}'), i + 2),
            Some(b'(') => (Some(')'), i + 2),
            _ => (None, i + 1),
        };
        let end = if let Some(cc) = close_ch {
            let rel = raw[start..].find(cc).ok_or_else(|| format!("unclosed variable in '{raw}'"))?;
            start + rel
        } else {
            start + raw[start..].bytes().take_while(|c| c.is_ascii_alphanumeric() || *c == b'_').count()
        };
        if end == start {
            out.push('$');
            i += 1;
            continue;
        }
        let var_name = &raw[start..end];
        let val = std::env::var(var_name).map_err(|_| format!("environment variable '${var_name}' is not set"))?;
        out.push_str(&val);
        i = if close_ch.is_some() { end + 1 } else { end };
    }
    Ok(out)
}

#[derive(Debug)]
struct FilelistSpan {
    line: u32,
    col_start: u32,
    col_end: u32,
    raw: String,
    resolved: Result<PathBuf, String>,
    expect_dir: bool,
}

/// Parses a `.f` / `.F` / `.vc` buffer line-by-line, tracking `-C <dir>` and
/// recording every file or directory reference with its exact LSP line/character span.
fn parse_filelist_spans(fl_path: &Path, text: &str) -> Vec<FilelistSpan> {
    let base_dir = fl_path.parent().unwrap_or_else(|| Path::new(".")).to_path_buf();
    let mut cur_dir = base_dir;
    let mut spans = Vec::new();
    let mut in_block_comment = false;
    let line_index = LineIndex::new(text);

    let mut line_byte_start = 0usize;
    for (line_idx, raw_line) in text.split_inclusive('\n').enumerate() {
        let ln = line_idx as u32;
        let line_no_nl = raw_line.trim_end_matches(['\r', '\n']);

        // Tokenize comments, whitespace, and quotes in a single pass so `//` inside
        // paths (`$REPO//rtl/top.sv`) and `/* comment // */ foo.sv` stay intact.
        let bytes = line_no_nl.as_bytes();
        let mut i = 0usize;
        let mut toks: Vec<(usize, usize, String)> = Vec::new();
        while i < bytes.len() {
            if in_block_comment {
                if i + 1 < bytes.len() && bytes[i] == b'*' && bytes[i + 1] == b'/' {
                    in_block_comment = false;
                    i += 2;
                } else {
                    i += 1;
                }
                continue;
            }
            if bytes[i].is_ascii_whitespace() {
                i += 1;
                continue;
            }
            if i + 1 < bytes.len() && bytes[i] == b'/' && bytes[i + 1] == b'*' {
                in_block_comment = true;
                i += 2;
                continue;
            }
            if (i + 1 < bytes.len() && bytes[i] == b'/' && bytes[i + 1] == b'/') || bytes[i] == b'#' {
                break;
            }
            let start = i;
            if bytes[i] == b'"' {
                i += 1;
                let inner_s = i;
                while i < bytes.len() && bytes[i] != b'"' {
                    if bytes[i] == b'\\' && i + 1 < bytes.len() {
                        i += 2;
                    } else {
                        i += 1;
                    }
                }
                let inner_e = i;
                if i < bytes.len() {
                    i += 1;
                }
                toks.push((inner_s, inner_e, line_no_nl[inner_s..inner_e].to_string()));
            } else {
                while i < bytes.len() && !bytes[i].is_ascii_whitespace() {
                    if i + 1 < bytes.len() && bytes[i] == b'/' && bytes[i + 1] == b'*' {
                        break;
                    }
                    i += 1;
                }
                toks.push((start, i, line_no_nl[start..i].to_string()));
            }
        }

        let to_cols = |b0: usize, b1: usize| -> (u32, u32) {
            let (_, c0) = line_index.position(text, (line_byte_start + b0) as u32);
            let (_, c1) = line_index.position(text, (line_byte_start + b1) as u32);
            (c0, c1)
        };
        let resolve_against = |expanded: String, dir: &Path| -> PathBuf {
            let p = Path::new(&expanded);
            if p.is_absolute() {
                p.to_path_buf()
            } else {
                dir.join(p)
            }
        };

        let mut ti = 0usize;
        while ti < toks.len() {
            let (b0, b1, ref tok) = toks[ti];
            if matches!(tok.as_str(), "-C" | "-cd") {
                if let Some(&(nb0, nb1, ref next_tok)) = toks.get(ti + 1) {
                    let (c0, c1) = to_cols(nb0, nb1);
                    let res = expand_filelist_token(next_tok).map(|e| resolve_against(e, &cur_dir));
                    if let Ok(ref d) = res {
                        if d.is_dir() {
                            cur_dir = d.clone();
                        }
                    }
                    spans.push(FilelistSpan {
                        line: ln,
                        col_start: c0,
                        col_end: c1,
                        raw: next_tok.clone(),
                        resolved: res,
                        expect_dir: true,
                    });
                    ti += 2;
                    continue;
                }
            } else if matches!(tok.as_str(), "-f" | "-F" | "-v") {
                if let Some(&(nb0, nb1, ref next_tok)) = toks.get(ti + 1) {
                    let (c0, c1) = to_cols(nb0, nb1);
                    let res = expand_filelist_token(next_tok).map(|e| resolve_against(e, &cur_dir));
                    spans.push(FilelistSpan {
                        line: ln,
                        col_start: c0,
                        col_end: c1,
                        raw: next_tok.clone(),
                        resolved: res,
                        expect_dir: false,
                    });
                    ti += 2;
                    continue;
                }
            } else if matches!(tok.as_str(), "-y" | "-incdir" | "-I" | "-uvmhome") {
                if let Some(&(nb0, nb1, ref next_tok)) = toks.get(ti + 1) {
                    let (c0, c1) = to_cols(nb0, nb1);
                    let res = expand_filelist_token(next_tok).map(|e| resolve_against(e, &cur_dir));
                    spans.push(FilelistSpan {
                        line: ln,
                        col_start: c0,
                        col_end: c1,
                        raw: next_tok.clone(),
                        resolved: res,
                        expect_dir: true,
                    });
                    ti += 2;
                    continue;
                }
            } else if let Some(rest) = tok.strip_prefix("+incdir+") {
                let mut sub_off = b0 + "+incdir+".len();
                for seg in rest.split('+') {
                    let seg_len = seg.len();
                    if !seg.is_empty() {
                        let (c0, c1) = to_cols(sub_off, sub_off + seg_len);
                        let res = expand_filelist_token(seg).map(|e| resolve_against(e, &cur_dir));
                        spans.push(FilelistSpan {
                            line: ln,
                            col_start: c0,
                            col_end: c1,
                            raw: seg.to_string(),
                            resolved: res,
                            expect_dir: true,
                        });
                    }
                    sub_off += seg_len + 1;
                }
            } else if let Some(rest) = tok.strip_prefix("-I") {
                if !rest.is_empty() {
                    let (c0, c1) = to_cols(b0 + 2, b1);
                    let res = expand_filelist_token(rest).map(|e| resolve_against(e, &cur_dir));
                    spans.push(FilelistSpan {
                        line: ln,
                        col_start: c0,
                        col_end: c1,
                        raw: rest.to_string(),
                        resolved: res,
                        expect_dir: true,
                    });
                }
            } else if matches!(
                tok.as_str(),
                "-top" | "--top" | "-timescale" | "-ntb_opts" | "-G" | "-pvalue" | "-o" | "-l"
            ) {
                ti += 2;
                continue;
            } else if !tok.starts_with(['-', '+']) {
                let (c0, c1) = to_cols(b0, b1);
                let res = expand_filelist_token(tok).map(|e| resolve_against(e, &cur_dir));
                spans.push(FilelistSpan {
                    line: ln,
                    col_start: c0,
                    col_end: c1,
                    raw: tok.clone(),
                    resolved: res,
                    expect_dir: false,
                });
            }
            ti += 1;
        }
        line_byte_start += raw_line.len();
    }
    spans
}

/// Validates a `.f` / `.F` / `.vc` filelist buffer and returns LSP `Diagnostic` items.
pub fn filelist_diagnostics(fl_path: &Path, text: &str) -> Vec<Json> {
    let mut diags = Vec::new();
    for sp in parse_filelist_spans(fl_path, text) {
        let msg = match &sp.resolved {
            Err(e) => Some((1u32, e.clone())),
            Ok(p) if sp.expect_dir && !p.is_dir() => {
                Some((2u32, format!("include/library directory does not exist: {}", p.display())))
            }
            Ok(p) if !sp.expect_dir && !p.is_file() => {
                // Skip glob patterns like `rtl/*.sv`.
                if sp.raw.contains(['*', '?']) {
                    None
                } else {
                    Some((1u32, format!("referenced file does not exist: {}", p.display())))
                }
            }
            Ok(_) => None,
        };
        if let Some((sev, message)) = msg {
            diags.push(obj(vec![
                ("range", range_coords(sp.line, sp.col_start, sp.line, sp.col_end.max(sp.col_start + 1))),
                ("severity", sev.into()),
                ("code", "FL-PATH-001".into()),
                ("source", "svlang".into()),
                ("message", message.into()),
            ]));
        }
    }
    diags
}

/// `textDocument/documentLink` for both `.sv`/`.svh` (`include` headers) and `.f`/`.vc` filelists.
pub fn document_links(ws: &Workspace, uri: &str, open_filelist_text: Option<&str>) -> Json {
    let path = uri_to_path(uri);
    if is_filelist_path(&path) {
        let owned;
        let text = match open_filelist_text {
            Some(t) => t,
            None => {
                owned = std::fs::read_to_string(&path).unwrap_or_default();
                &owned
            }
        };
        let mut links = Vec::new();
        for sp in parse_filelist_spans(&path, text) {
            if let Ok(resolved) = sp.resolved {
                if !sp.expect_dir && resolved.is_file() {
                    let canon = resolved.canonicalize().unwrap_or(resolved);
                    links.push(obj(vec![
                        ("range", range_coords(sp.line, sp.col_start, sp.line, sp.col_end)),
                        ("target", path_to_uri(&canon).into()),
                        ("tooltip", format!("Open {}", canon.display()).into()),
                    ]));
                }
            }
        }
        return Json::Arr(links);
    }

    let Some(f) = ws.file_id(&path) else {
        return Json::Arr(Vec::new());
    };
    let file = ws.file(f);
    let mut links = Vec::new();
    let mut byte_off = 0usize;
    for (line_idx, raw_line) in file.text.split_inclusive('\n').enumerate() {
        let trimmed = raw_line.trim_start();
        if let Some(after_inc) = trimmed.strip_prefix("`include") {
            let lead = raw_line.len() - trimmed.len() + "`include".len();
            let ws_len = after_inc.len() - after_inc.trim_start().len();
            let q_part = after_inc.trim_start();
            let parsed = if let Some(r) = q_part.strip_prefix('"') {
                r.find('"').map(|end| (&r[..end], lead + ws_len + 1, lead + ws_len + 1 + end))
            } else if let Some(r) = q_part.strip_prefix('<') {
                r.find('>').map(|end| (&r[..end], lead + ws_len + 1, lead + ws_len + 1 + end))
            } else {
                None
            };
            if let Some((inc_str, s_rel, e_rel)) = parsed {
                let target_path = ws
                    .resolve_include_file(f, inc_str)
                    .map(|tf| ws.file(tf).path.clone())
                    .or_else(|| resolve_include_on_disk(&file.path, &ws.include_dirs, inc_str));
                if let Some(tp) = target_path {
                    let (_, c0) = file.position((byte_off + s_rel) as u32);
                    let (_, c1) = file.position((byte_off + e_rel) as u32);
                    let ln = line_idx as u32;
                    links.push(obj(vec![
                        ("range", range_coords(ln, c0, ln, c1)),
                        ("target", path_to_uri(&tp).into()),
                        ("tooltip", format!("Open included header {}", tp.display()).into()),
                    ]));
                }
            }
        }
        byte_off += raw_line.len();
    }
    Json::Arr(links)
}

fn resolve_include_on_disk(from_file: &Path, include_dirs: &[PathBuf], inc: &str) -> Option<PathBuf> {
    let norm = inc.trim().replace('\\', "/");
    if let Some(dir) = from_file.parent() {
        let cand = dir.join(&norm);
        if cand.is_file() {
            return Some(cand.canonicalize().unwrap_or(cand));
        }
    }
    for dir in include_dirs {
        let cand = dir.join(&norm);
        if cand.is_file() {
            return Some(cand.canonicalize().unwrap_or(cand));
        }
    }
    None
}

/// Go-to-Definition inside a `.f` / `.F` / `.vc` filelist.
pub fn filelist_definition(fl_path: &Path, text: &str, line: u32, col: u32) -> Json {
    for sp in parse_filelist_spans(fl_path, text) {
        if sp.line == line && sp.col_start <= col && col <= sp.col_end {
            if let Ok(resolved) = sp.resolved {
                if resolved.is_file() {
                    let canon = resolved.canonicalize().unwrap_or(resolved);
                    return Json::Arr(vec![location_json(&path_to_uri(&canon), 0, 0, 0, 0)]);
                }
            }
        }
    }
    Json::Null
}

/// Hover inside a `.f` / `.F` / `.vc` filelist showing expanded `$ENV_VAR` paths and status.
pub fn filelist_hover(fl_path: &Path, text: &str, line: u32, col: u32) -> Json {
    for sp in parse_filelist_spans(fl_path, text) {
        if sp.line == line && sp.col_start <= col && col <= sp.col_end {
            let md = match &sp.resolved {
                Ok(p) => {
                    let canon = p.canonicalize().unwrap_or_else(|_| p.clone());
                    let status = if sp.expect_dir {
                        if canon.is_dir() {
                            "directory exists"
                        } else {
                            "missing directory"
                        }
                    } else if canon.is_file() {
                        "file exists"
                    } else {
                        "missing file"
                    };
                    format!("**Filelist Path** ({status})\n\n`{}`", canon.display())
                }
                Err(e) => format!("**Unresolved Filelist Path**\n\n{e}"),
            };
            return obj(vec![
                ("contents", obj(vec![("kind", "markdown".into()), ("value", md.into())])),
                ("range", range_coords(sp.line, sp.col_start, sp.line, sp.col_end)),
            ]);
        }
    }
    Json::Null
}

fn bare_name(raw: &str) -> &str {
    let no_p = raw.split('#').next().unwrap_or(raw).trim();
    no_p.rsplit("::").next().unwrap_or(no_p).trim()
}

/// `textDocument/codeLens`: clickable navigation pills above included `.svh` headers,
/// RTL `module`/`interface` declarations (`N instances` / `Top module`), and SV/UVM `class`
/// declarations (`N subclasses` / cross-file `base: <Class>`).
pub fn code_lenses(ws: &Workspace, libraries: &[PathBuf], uri: &str) -> Json {
    let path = uri_to_path(uri);
    if is_filelist_path(&path) || libraries.iter().any(|lib| path.starts_with(lib)) {
        return Json::Arr(Vec::new());
    }
    let Some(f) = ws.file_id(&path) else {
        return Json::Arr(Vec::new());
    };
    let file = ws.file(f);
    let mut lenses: Vec<Json> = Vec::new();

    // 1. Top-of-file header ownership CodeLens: `Included in package axi_pkg (axi_pkg.sv:14)`
    if let Some((pf, psym, inc_line)) = ws.owning_packages(f).into_iter().next() {
        let pfile = ws.file(pf);
        let pkg_name = &pfile.symbols[psym as usize].name;
        let pbase = pfile.path.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default();
        let target_uri = path_to_uri(&pfile.path);
        lenses.push(obj(vec![
            ("range", range_coords(0, 0, 0, 0)),
            (
                "command",
                obj(vec![
                    ("title", format!("Included in package {pkg_name} ({pbase}:{})", inc_line + 1).into()),
                    ("command", "svlang.openLocation".into()),
                    (
                        "arguments",
                        Json::Arr(vec![
                            target_uri.into(),
                            obj(vec![("line", inc_line.into()), ("character", 0u32.into())]),
                        ]),
                    ),
                ]),
            ),
        ]));
    } else if file
        .children(None)
        .all(|(_, s)| !matches!(s.kind, SymKind::Module | SymKind::Package | SymKind::Interface | SymKind::Program))
    {
        if let Some((inc_f, _, inc_line)) = ws.direct_includers(f).into_iter().next() {
            let ifile = ws.file(inc_f);
            let ibase = ifile.path.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default();
            let target_uri = path_to_uri(&ifile.path);
            lenses.push(obj(vec![
                ("range", range_coords(0, 0, 0, 0)),
                (
                    "command",
                    obj(vec![
                        ("title", format!("Included by {ibase}:{}", inc_line + 1).into()),
                        ("command", "svlang.openLocation".into()),
                        (
                            "arguments",
                            Json::Arr(vec![
                                target_uri.into(),
                                obj(vec![("line", inc_line.into()), ("character", 0u32.into())]),
                            ]),
                        ),
                    ]),
                ),
            ]));
        }
    }

    // 2. Declaration CodeLenses on modules, interfaces, and classes in this file.
    for sym in &file.symbols {
        if sym.local {
            continue;
        }
        let (decl_line, decl_col) = file.position(sym.sel_start);
        let (end_line, end_col) = file.position(sym.sel_end);
        let lens_range = range_coords(decl_line, decl_col, end_line, end_col);

        match sym.kind {
            SymKind::Module | SymKind::Interface => {
                let mut inst_locs = Vec::new();
                for fx in ws.files.iter().flatten() {
                    if libraries.iter().any(|lib| fx.path.starts_with(lib)) {
                        continue;
                    }
                    for isym in &fx.symbols {
                        if isym.kind == SymKind::Instance
                            && isym.type_name.as_deref().map(bare_name) == Some(sym.name.as_str())
                        {
                            let (l0, c0) = fx.position(isym.sel_start);
                            let (l1, c1) = fx.position(isym.sel_end);
                            inst_locs.push(obj(vec![
                                ("uri", path_to_uri(&fx.path).into()),
                                ("range", range_coords(l0, c0, l1, c1)),
                            ]));
                        }
                    }
                }
                if !inst_locs.is_empty() {
                    let count = inst_locs.len();
                    let label = if count == 1 { "1 instance".to_string() } else { format!("{count} instances") };
                    lenses.push(obj(vec![
                        ("range", lens_range.clone()),
                        (
                            "command",
                            obj(vec![
                                ("title", label.into()),
                                ("command", "svlang.peekLocations".into()),
                                (
                                    "arguments",
                                    Json::Arr(vec![
                                        uri.into(),
                                        obj(vec![("line", decl_line.into()), ("character", decl_col.into())]),
                                        Json::Arr(inst_locs),
                                    ]),
                                ),
                            ]),
                        ),
                    ]));
                } else if sym.kind == SymKind::Module {
                    lenses.push(obj(vec![
                        ("range", lens_range.clone()),
                        (
                            "command",
                            obj(vec![
                                ("title", "Top module".into()),
                                ("command", "svlang.refreshRtlHierarchy".into()),
                                ("arguments", Json::Arr(Vec::new())),
                            ]),
                        ),
                    ]));
                }

                // Bound SVA / checker CodeLens (`bind <this_mod> <chk> <u_chk>(...)`).
                let mut bind_locs = Vec::new();
                let mut bound_names = Vec::new();
                for fx in ws.files.iter().flatten() {
                    for b in &fx.binds {
                        let matches_mod = b.target_chain.first().is_some_and(|t| t == &sym.name)
                            || crate::collaterals::resolve_hier_path_in_ws(ws, &b.target_chain.join("."))
                                .into_iter()
                                .any(|r| {
                                    ws.sym(r).name == sym.name
                                        || ws.target_of(r).is_some_and(|tr| ws.sym(tr).name == sym.name)
                                });
                        if matches_mod {
                            let (l0, c0) = fx.position(b.start);
                            let (l1, c1) = fx.position(b.end.max(b.start));
                            bind_locs.push(obj(vec![
                                ("uri", path_to_uri(&fx.path).into()),
                                ("range", range_coords(l0, c0, l1, c1)),
                            ]));
                            let disp = match &b.bound_scope {
                                Some(sc) => format!("{sc}::{} ({})", b.bound_type, b.inst_name),
                                None => format!("{} ({})", b.bound_type, b.inst_name),
                            };
                            if !bound_names.contains(&disp) {
                                bound_names.push(disp);
                            }
                        }
                    }
                }
                if !bind_locs.is_empty() {
                    let title = if bind_locs.len() == 1 {
                        format!("Bound: {}", bound_names.first().map(String::as_str).unwrap_or("checker"))
                    } else {
                        format!("Bound: {} checkers ({})", bind_locs.len(), bound_names.join(", "))
                    };
                    lenses.push(obj(vec![
                        ("range", lens_range),
                        (
                            "command",
                            obj(vec![
                                ("title", title.into()),
                                ("command", "svlang.peekLocations".into()),
                                (
                                    "arguments",
                                    Json::Arr(vec![
                                        uri.into(),
                                        obj(vec![("line", decl_line.into()), ("character", decl_col.into())]),
                                        Json::Arr(bind_locs),
                                    ]),
                                ),
                            ]),
                        ),
                    ]));
                }
            }
            SymKind::Class => {
                // Subclass count CodeLens.
                let mut sub_locs = Vec::new();
                for (fi, fx_opt) in ws.files.iter().enumerate() {
                    let Some(fx) = fx_opt else { continue };
                    if libraries.iter().any(|lib| fx.path.starts_with(lib)) {
                        continue;
                    }
                    for (si, csym) in fx.symbols.iter().enumerate() {
                        if csym.kind == SymKind::Class && !(fi == f && csym.sel_start == sym.sel_start) {
                            let extends_me = csym.type_name.as_deref().map(bare_name) == Some(sym.name.as_str())
                                || csym.extra_bases.iter().any(|b| bare_name(b) == sym.name)
                                || csym.implements.iter().any(|b| bare_name(b) == sym.name);
                            if extends_me {
                                let _ = si;
                                let (l0, c0) = fx.position(csym.sel_start);
                                let (l1, c1) = fx.position(csym.sel_end);
                                sub_locs.push(obj(vec![
                                    ("uri", path_to_uri(&fx.path).into()),
                                    ("range", range_coords(l0, c0, l1, c1)),
                                ]));
                            }
                        }
                    }
                }
                if !sub_locs.is_empty() {
                    let count = sub_locs.len();
                    let label = if count == 1 { "1 subclass".to_string() } else { format!("{count} subclasses") };
                    lenses.push(obj(vec![
                        ("range", lens_range.clone()),
                        (
                            "command",
                            obj(vec![
                                ("title", label.into()),
                                ("command", "svlang.peekLocations".into()),
                                (
                                    "arguments",
                                    Json::Arr(vec![
                                        uri.into(),
                                        obj(vec![("line", decl_line.into()), ("character", decl_col.into())]),
                                        Json::Arr(sub_locs),
                                    ]),
                                ),
                            ]),
                        ),
                    ]));
                }
                // Cross-file base class jump CodeLens (`base: uvm_driver` or `base: my_base_agent`).
                if let Some(base_ty) = sym.type_name.as_deref().map(bare_name).filter(|b| !b.is_empty()) {
                    if let Some(base_ref) = ws
                        .resolve_scoped_type(f, sym.type_scope.as_deref(), base_ty, &[SymKind::Class])
                        .into_iter()
                        .find(|&r| r.0 != f)
                    {
                        let bf = ws.file(base_ref.0);
                        let bs = ws.sym(base_ref);
                        let (bl, bc) = bf.position(bs.sel_start);
                        lenses.push(obj(vec![
                            ("range", lens_range),
                            (
                                "command",
                                obj(vec![
                                    ("title", format!("base: {}", bs.name).into()),
                                    ("command", "svlang.openLocation".into()),
                                    (
                                        "arguments",
                                        Json::Arr(vec![
                                            path_to_uri(&bf.path).into(),
                                            obj(vec![("line", bl.into()), ("character", bc.into())]),
                                        ]),
                                    ),
                                ]),
                            ),
                        ]));
                    }
                }
            }
            _ => {}
        }
    }
    Json::Arr(lenses)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn filelist_preserves_double_slash_paths_and_block_comments_with_slashes() {
        let text = "/* comment // still comment */ rtl/foo.sv\n./rtl//top.sv // trailing comment\n// full line comment\n# hash comment\n";
        let spans = parse_filelist_spans(Path::new("/tmp/design.f"), text);
        let raws: Vec<&str> = spans.iter().map(|s| s.raw.as_str()).collect();
        assert_eq!(raws, vec!["rtl/foo.sv", "./rtl//top.sv"]);
    }
}
