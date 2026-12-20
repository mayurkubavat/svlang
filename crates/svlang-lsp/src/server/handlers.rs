//! Core LSP language-feature handlers (`documentSymbol`, `workspace/symbol`,
//! `definition`, `typeDefinition`, `references`, `documentHighlight`, `hover`,
//! `completion`, `svlang/expandMacro`) and symbol/completion formatting helpers.

use std::collections::{HashMap, HashSet};

use crate::index::{SymKind, Symbol};
use crate::json::{obj, Json};
use crate::proto::ws_range_json as range_in;
use crate::text::{path_to_uri, uri_to_path, word_at};
use crate::workspace::{chain_before, chain_sep, Sep, SymRef, Workspace};

use super::Server;

impl Server {
    /// The file and byte offset of a TextDocumentPositionParams.
    fn at(&self, p: &Json) -> Option<(usize, u32)> {
        let path = uri_to_path(p.at(&["textDocument", "uri"]).as_str()?);
        let f = self.ensure_file(&path)?;
        let line = p.at(&["position", "line"]).as_u32()?;
        let col = p.at(&["position", "character"]).as_u32()?;
        let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
        Some((f, ws.file(f).offset(line, col)))
    }

    pub(super) fn document_symbols(&self, p: &Json) -> Json {
        let Some(uri) = p.at(&["textDocument", "uri"]).as_str() else {
            return Json::Arr(vec![]);
        };
        let path = uri_to_path(uri);
        if let Some((kind, text)) = self.collateral_for_path(&path) {
            return crate::collaterals::collateral_document_symbols(kind, &path, &text);
        }
        let Some(f) = self.ensure_file(&path) else {
            return Json::Arr(vec![]);
        };
        let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
        let file = ws.file(f);
        let mut kids: HashMap<Option<u32>, Vec<u32>> = HashMap::new();
        for (i, s) in file.symbols.iter().enumerate() {
            if !s.local || s.kind == SymKind::EnumMember && s.parent.is_some_and(|p| !file.symbols[p as usize].local) {
                kids.entry(s.parent).or_default().push(i as u32);
            }
        }
        fn build(ws: &Workspace, f: usize, kids: &HashMap<Option<u32>, Vec<u32>>, parent: Option<u32>) -> Vec<Json> {
            let file = ws.file(f);
            let mut out = Vec::new();
            for &i in kids.get(&parent).map(|v| v.as_slice()).unwrap_or(&[]) {
                let s = &file.symbols[i as usize];
                let in_class = s.parent.is_some_and(|p| file.symbols[p as usize].kind == SymKind::Class);
                let mut detail = s.kind.label().to_string();
                if let Some(t) = &s.type_name {
                    if matches!(s.kind, SymKind::Variable | SymKind::Port | SymKind::Instance | SymKind::Parameter) {
                        detail = t.clone();
                    } else if s.kind == SymKind::Class {
                        detail = format!("extends {}", t);
                    }
                }
                let name = match &s.scope_class {
                    Some(c) => format!("{}::{}", c, s.name),
                    None => s.name.clone(),
                };
                out.push(obj(vec![
                    ("name", name.into()),
                    ("detail", detail.into()),
                    ("kind", symbol_kind(s, in_class).into()),
                    ("range", range_in(ws, f, s.start, s.end.max(s.sel_end))),
                    ("selectionRange", range_in(ws, f, s.sel_start, s.sel_end)),
                    ("children", Json::Arr(build(ws, f, kids, Some(i)))),
                ]));
            }
            out
        }
        Json::Arr(build(&ws, f, &kids, None))
    }

    pub(super) fn workspace_symbols(&self, p: &Json) -> Json {
        let q = p.get("query").as_str().unwrap_or("").to_lowercase();
        let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
        let mut hits: Vec<(u32, SymRef)> = Vec::new();
        for (name, refs) in &ws.globals {
            let Some(score) = fuzzy(&q, name) else {
                continue;
            };
            for &r in refs {
                if ws.sym(r).kind == SymKind::EnumMember && q.is_empty() {
                    continue;
                }
                hits.push((score, r));
            }
        }
        hits.sort_by_key(|&(s, r)| (s, !ws.sym(r).kind.is_type(), ws.sym(r).name.len()));
        hits.truncate(500);
        Json::Arr(
            hits.into_iter()
                .map(|(_, r)| {
                    let s = ws.sym(r);
                    let file = ws.file(r.0);
                    let container =
                        s.parent.map(|p| file.symbols[p as usize].name.clone()).or_else(|| s.scope_class.clone());
                    let in_class = s.parent.is_some_and(|p| file.symbols[p as usize].kind == SymKind::Class)
                        || s.scope_class.is_some();
                    let mut kv = vec![
                        ("name", s.name.clone().into()),
                        ("kind", symbol_kind(s, in_class).into()),
                        ("location", location_in(&ws, r)),
                    ];
                    if let Some(c) = container {
                        kv.push(("containerName", c.into()));
                    }
                    obj(kv)
                })
                .collect(),
        )
    }

    pub(super) fn definition(&self, p: &Json) -> Json {
        if let Some(uri) = p.at(&["textDocument", "uri"]).as_str() {
            let path = uri_to_path(uri);
            if crate::links::is_filelist_path(&path) {
                let line = p.at(&["position", "line"]).as_u32().unwrap_or(0);
                let col = p.at(&["position", "character"]).as_u32().unwrap_or(0);
                let text = self
                    .open_filelists
                    .get(&path)
                    .map(|(_, t)| t.clone())
                    .or_else(|| std::fs::read_to_string(&path).ok())
                    .unwrap_or_default();
                return crate::links::filelist_definition(&path, &text, line, col);
            }
            if let Some((kind, text)) = self.collateral_for_path(&path) {
                let line = p.at(&["position", "line"]).as_u32().unwrap_or(0);
                let col = p.at(&["position", "character"]).as_u32().unwrap_or(0);
                let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
                return crate::collaterals::collateral_definition(&ws, kind, &path, &text, line, col);
            }
        }
        let Some((f, off)) = self.at(p) else {
            return Json::Null;
        };
        let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
        let special = ws.resolve_special_jumps(f, off);
        if !special.is_empty() {
            return Json::Arr(
                special
                    .into_iter()
                    .take(50)
                    .map(|(path, (l0, c0), (l1, c1))| {
                        obj(vec![
                            ("uri", path_to_uri(&path).into()),
                            (
                                "range",
                                obj(vec![
                                    ("start", obj(vec![("line", l0.into()), ("character", c0.into())])),
                                    ("end", obj(vec![("line", l1.into()), ("character", c1.into())])),
                                ]),
                            ),
                        ])
                    })
                    .collect(),
            );
        }
        let defs = ws.definitions(f, off);
        let mut locs: Vec<Json> = defs.iter().take(50).map(|&r| location_in(&ws, r)).collect();
        // Reverse jump: Ctrl+Clicking a `uvm_reg` / `uvm_reg_block` class declaration jumps to its RDL / IP-XACT spec!
        if let Some(&first) = defs.first() {
            let sy = ws.sym(first);
            if sy.kind == SymKind::Class && first.0 == f && sy.sel_start <= off && off <= sy.sel_end {
                let indexed_cols = self.collateral_files.read().unwrap_or_else(|e| e.into_inner());
                if let Some((spec_path, ln0, _)) =
                    crate::collaterals::find_rdl_spec_for_sv_symbol(&sy.name, &self.open_collaterals, &indexed_cols)
                {
                    locs.insert(
                        0,
                        obj(vec![
                            ("uri", path_to_uri(&spec_path).into()),
                            (
                                "range",
                                obj(vec![
                                    ("start", obj(vec![("line", ln0.into()), ("character", 0u32.into())])),
                                    ("end", obj(vec![("line", ln0.into()), ("character", 0u32.into())])),
                                ]),
                            ),
                        ]),
                    );
                }
            }
        }
        Json::Arr(locs)
    }

    pub(super) fn type_definition(&self, p: &Json) -> Json {
        let Some((f, off)) = self.at(p) else {
            return Json::Null;
        };
        let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
        let defs = ws.definitions(f, off);
        let mut out = Vec::new();
        for r in defs {
            let s = ws.sym(r);
            let (scope, ty) = match s.kind {
                SymKind::Class | SymKind::Module | SymKind::Interface => (None, Some(s.name.clone())),
                SymKind::Typedef => {
                    if s.type_name.is_some() {
                        (s.type_scope.as_deref(), s.type_name.clone())
                    } else {
                        (None, Some(s.name.clone()))
                    }
                }
                _ => (s.type_scope.as_deref(), s.type_name.clone()),
            };
            if let Some(t) = ty {
                for c in ws.resolve_scoped_type(
                    f,
                    scope,
                    &t,
                    &[SymKind::Class, SymKind::Module, SymKind::Interface, SymKind::Program, SymKind::Typedef],
                ) {
                    out.push(location_in(&ws, c));
                }
            }
            if !out.is_empty() {
                break;
            }
        }
        Json::Arr(out)
    }

    /// Every use of the name under the cursor, in all indexed files.
    /// Textual: names are matched, not resolved, so a common name like
    /// `data` finds every `data`.
    pub(super) fn references(&self, p: &Json) -> Json {
        let Some((f, off)) = self.at(p) else {
            return Json::Null;
        };
        let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
        let file = ws.file(f);
        let Some((s, e)) = word_at(&file.text, off) else {
            return Json::Arr(vec![]);
        };
        let word = file.text[s..e].to_string();
        let len = word.len() as u32;
        let mut out = Vec::new();
        for (fi, fx) in ws.files.iter().enumerate() {
            let Some(fx) = fx else { continue };
            if let Some(offs) = fx.idents.get(&word) {
                for &o in offs {
                    out.push(obj(vec![
                        ("uri", path_to_uri(&fx.path).into()),
                        ("range", range_in(&ws, fi, o, o + len)),
                    ]));
                    if out.len() >= 5000 {
                        return Json::Arr(out);
                    }
                }
            }
        }
        Json::Arr(out)
    }

    pub(super) fn highlights(&self, p: &Json) -> Json {
        let Some((f, off)) = self.at(p) else {
            return Json::Null;
        };
        let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
        let file = ws.file(f);
        let Some((s, e)) = word_at(&file.text, off) else {
            return Json::Arr(vec![]);
        };
        let word = &file.text[s..e];
        let len = word.len() as u32;
        let offs = file.idents.get(word).cloned().unwrap_or_default();
        Json::Arr(offs.into_iter().map(|o| obj(vec![("range", range_in(&ws, f, o, o + len))])).collect())
    }

    pub(super) fn hover(&self, p: &Json) -> Json {
        if let Some(uri) = p.at(&["textDocument", "uri"]).as_str() {
            let path = uri_to_path(uri);
            if crate::links::is_filelist_path(&path) {
                let line = p.at(&["position", "line"]).as_u32().unwrap_or(0);
                let col = p.at(&["position", "character"]).as_u32().unwrap_or(0);
                let text = self
                    .open_filelists
                    .get(&path)
                    .map(|(_, t)| t.clone())
                    .or_else(|| std::fs::read_to_string(&path).ok())
                    .unwrap_or_default();
                return crate::links::filelist_hover(&path, &text, line, col);
            }
            if let Some((kind, text)) = self.collateral_for_path(&path) {
                let line = p.at(&["position", "line"]).as_u32().unwrap_or(0);
                let col = p.at(&["position", "character"]).as_u32().unwrap_or(0);
                let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
                return crate::collaterals::collateral_hover(&ws, kind, &path, &text, line, col);
            }
        }
        let Some((f, off)) = self.at(p) else {
            return Json::Null;
        };
        let doc_uri = p.at(&["textDocument", "uri"]).as_str().unwrap_or("").to_string();
        let req_line = p.at(&["position", "line"]).as_u32().unwrap_or(0);
        let req_col = p.at(&["position", "character"]).as_u32().unwrap_or(0);
        let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
        let file_here = ws.file(f);
        let macro_exp = file_here.macro_expansions.iter().find(|m| m.start <= off && off <= m.end);

        let defs = ws.definitions(f, off);
        if defs.is_empty() {
            if let Some(m) = macro_exp {
                let (ml, mc) = file_here.position(m.start);
                let expand_args = crate::collaterals::encode_command_args(&Json::Arr(vec![obj(vec![
                    ("uri", doc_uri.into()),
                    ("line", ml.into()),
                    ("character", mc.into()),
                ])]));
                let mut md = format!("### $(symbol-constant) Macro `` `{}` ``\n", m.name);
                if !m.call_text.is_empty() {
                    md.push_str(&format!("\nInvocation: `{}`\n", m.call_text));
                }
                if !m.expanded.is_empty() {
                    md.push_str(&format!(
                        "\n**$(layers) Preprocessor Expansion:**\n```systemverilog\n{}\n```",
                        m.expanded
                    ));
                }
                md.push_str(&format!(
                    "\n\n---\n[$(open-preview) Open Full Expansion](command:svlang.expandMacro?{expand_args})"
                ));
                return obj(vec![
                    ("contents", obj(vec![("kind", "markdown".into()), ("value", md.into())])),
                    ("range", range_in(&ws, f, m.start, m.end)),
                ]);
            }
            return Json::Null;
        }
        let r = defs[0];
        let s = ws.sym(r);
        let file = ws.file(r.0);
        let codicon = match s.kind {
            SymKind::Module | SymKind::Program | SymKind::Checker => "$(circuit-board)",
            SymKind::Interface | SymKind::Modport => "$(plug)",
            SymKind::Package => "$(package)",
            SymKind::Class => "$(symbol-class)",
            SymKind::Function | SymKind::Task => "$(symbol-method)",
            SymKind::Port => "$(symbol-interface)",
            SymKind::Instance => "$(symbol-Namespace)",
            SymKind::Parameter => "$(symbol-constant)",
            SymKind::Macro => "$(symbol-constant)",
            _ => "$(symbol-variable)",
        };
        let mut md = format!("```systemverilog\n{}\n```\n", s.detail);
        let container = s
            .parent
            .map(|p| &file.symbols[p as usize])
            .map(|c| format!("{} `{}`", c.kind.label(), c.name))
            .or_else(|| s.scope_class.as_ref().map(|c| format!("class `{}`", c)));
        let kind_label =
            if s.kind == SymKind::Class && s.is_interface_class { "interface class" } else { s.kind.label() };
        let (line, _) = file.position(s.sel_start);
        let fname = file.path.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default();
        md.push_str(&format!(
            "\n{codicon} *{}*{} · {}:{}",
            kind_label,
            container.map(|c| format!(" in {}", c)).unwrap_or_default(),
            fname,
            line + 1
        ));
        if s.kind == SymKind::Class && (!s.extra_bases.is_empty() || !s.implements.is_empty()) {
            let mut clauses = Vec::new();
            let mut ext = Vec::new();
            if let Some(b) = &s.type_name {
                ext.push(match &s.type_scope {
                    Some(sc) => format!("{sc}::{b}"),
                    None => b.clone(),
                });
            }
            ext.extend(s.extra_bases.iter().cloned());
            if !ext.is_empty() {
                clauses.push(format!("extends `{}`", ext.join("`, `")));
            }
            if !s.implements.is_empty() {
                clauses.push(format!("implements `{}`", s.implements.join("`, `")));
            }
            if !clauses.is_empty() {
                md.push_str(&format!("\n\n{}", clauses.join(" · ")));
            }
        } else if s.detail.contains("#(") || s.detail.contains("virtual interface ") {
            let formatted = svlang::semantic::model::format_type(&s.detail);
            if formatted != s.detail {
                md.push_str(&format!("\n\nCanonical: `{formatted}`"));
            }
        }

        let mut actions: Vec<String> = Vec::new();

        if let Some(m) = macro_exp {
            if !m.expanded.is_empty() {
                md.push_str(&format!(
                    "\n\n---\n\n**$(layers) Preprocessor Expansion** (`{}`):\n```systemverilog\n{}\n```",
                    if m.call_text.is_empty() { format!("`{}", m.name) } else { m.call_text.clone() },
                    m.expanded
                ));
            }
            let (ml, mc) = file_here.position(m.start);
            let expand_args = crate::collaterals::encode_command_args(&Json::Arr(vec![obj(vec![
                ("uri", doc_uri.clone().into()),
                ("line", ml.into()),
                ("character", mc.into()),
            ])]));
            actions.push(format!("[$(open-preview) Open Full Expansion](command:svlang.expandMacro?{expand_args})"));
        }

        if matches!(s.kind, SymKind::Port | SymKind::Variable)
            && s.parent.is_some_and(|p| matches!(file.symbols[p as usize].kind, SymKind::Module | SymKind::Interface))
        {
            let trace_args = crate::collaterals::encode_command_args(&Json::Arr(vec![obj(vec![
                ("uri", doc_uri.clone().into()),
                ("line", req_line.into()),
                ("character", req_col.into()),
            ])]));
            actions.push(format!(
                "[$(type-hierarchy-sub) Trace Drivers & Loads](command:svlang.traceSignal?{trace_args})"
            ));
        }

        if matches!(s.kind, SymKind::Class | SymKind::Variable | SymKind::Instance) {
            let spec_lookup_name =
                if s.kind == SymKind::Class { Some(s.name.as_str()) } else { s.type_name.as_deref() };
            if let Some(nm) = spec_lookup_name {
                let indexed_cols = self.collateral_files.read().unwrap_or_else(|e| e.into_inner());
                if let Some((spec_path, spec_ln, spec_md)) =
                    crate::collaterals::find_rdl_spec_for_sv_symbol(nm, &self.open_collaterals, &indexed_cols)
                {
                    let sfn = spec_path.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default();
                    let spec_uri = path_to_uri(&spec_path);
                    let jump_args = crate::collaterals::encode_command_args(&Json::Arr(vec![
                        spec_uri.into(),
                        obj(vec![("line", spec_ln.into()), ("character", 0u32.into())]),
                    ]));
                    md.push_str(&format!("\n\n---\n\n{spec_md}\n*Spec: {}:{}*", sfn, spec_ln + 1));
                    actions.push(format!(
                        "[$(go-to-file) Jump to Linked Spec ({sfn})](command:svlang.openLocation?{jump_args})"
                    ));
                }
            }
        }
        if !s.doc.is_empty() {
            md.push_str("\n\n---\n\n");
            md.push_str(&s.doc);
        }
        if defs.len() > 1 {
            md.push_str(&format!("\n\n*{} more definitions*", defs.len() - 1));
        }
        if !actions.is_empty() {
            md.push_str(&format!("\n\n---\n{}", actions.join(" &nbsp;·&nbsp; ")));
        }
        let word_span = word_at(&file_here.text, off).unwrap_or((off as usize, off as usize));
        obj(vec![
            ("contents", obj(vec![("kind", "markdown".into()), ("value", md.into())])),
            ("range", range_in(&ws, f, word_span.0 as u32, word_span.1 as u32)),
        ])
    }

    /// `svlang/expandMacro`: returns the complete untruncated formatted SystemVerilog
    /// preprocessor expansion for the macro at `(uri, position)`, for display in a
    /// side-by-side virtual document (`svlang-macro:` URI scheme).
    pub(super) fn expand_macro_rpc(&self, p: &Json) -> Json {
        let Some(uri) = p.at(&["textDocument", "uri"]).as_str() else {
            return obj(vec![("ok", false.into()), ("error", "missing textDocument.uri".into())]);
        };
        let line = p.at(&["position", "line"]).as_u32().unwrap_or(0);
        let col = p.at(&["position", "character"]).as_u32().unwrap_or(0);
        let path = uri_to_path(uri);
        let Some(f) = self.ensure_file(&path) else {
            return obj(vec![("ok", false.into()), ("error", "file could not be indexed".into())]);
        };
        let (text, opts) = {
            let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
            (ws.file(f).text.clone(), ws.preprocessor_options())
        };
        let Some(exp) = crate::index::expand_macro_full(&path, &text, opts, line, col) else {
            return obj(vec![
                ("ok", false.into()),
                ("error", "no preprocessor macro invocation found at cursor".into()),
            ]);
        };
        let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
        let mut def_info = Json::Null;
        for &r in ws.named(&exp.name) {
            let sy = ws.sym(r);
            if sy.kind == SymKind::Macro {
                let fx = ws.file(r.0);
                let (dl, _) = fx.position(sy.sel_start);
                def_info = obj(vec![
                    ("uri", path_to_uri(&fx.path).into()),
                    ("path", fx.path.to_string_lossy().into_owned().into()),
                    ("line", (dl + 1).into()),
                    ("detail", sy.detail.clone().into()),
                ]);
                break;
            }
        }
        obj(vec![
            ("ok", true.into()),
            ("name", exp.name.into()),
            ("callText", exp.call_text.into()),
            ("expanded", exp.expanded.into()),
            ("definition", def_info),
        ])
    }

    pub(super) fn completion(&self, p: &Json) -> Json {
        let Some((f, off)) = self.at(p) else {
            return Json::Null;
        };
        let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
        let text = &ws.file(f).text;
        // The word typed so far, up to the cursor.
        let b = text.as_bytes();
        let mut s = (off as usize).min(b.len());
        while s > 0 && crate::text::is_ident_byte(b[s - 1]) && b[s - 1] != b'$' {
            s -= 1;
        }
        let prefix = text[s..off as usize].to_string();
        let before = if s > 0 { b[s - 1] } else { b'\n' };
        let mut items: Vec<Json> = Vec::new();
        let mut seen: HashSet<String> = HashSet::new();
        let mut add = |items: &mut Vec<Json>, label: &str, kind: u32, detail: &str, doc: &str, sort: &str| {
            if !seen.insert(label.to_string()) {
                return;
            }
            let mut kv =
                vec![("label", label.into()), ("kind", kind.into()), ("sortText", format!("{}{}", sort, label).into())];
            if !detail.is_empty() {
                kv.push(("detail", detail.into()));
            }
            if !doc.is_empty() {
                kv.push(("documentation", obj(vec![("kind", "markdown".into()), ("value", doc.into())])));
            }
            items.push(obj(kv));
        };
        if before == b'`' {
            let mut macros: Vec<SymRef> =
                ws.globals.values().flatten().copied().filter(|&r| ws.sym(r).kind == SymKind::Macro).collect();
            macros.sort_by_key(|&r| ws.proximity(f, r.0));
            for r in macros {
                let sy = ws.sym(r);
                add(&mut items, &sy.name, 15, sy.detail.lines().next().unwrap_or(""), &sy.doc, "1");
            }
            for &(m, d) in UVM_MACROS {
                add(&mut items, m, 15, d, "", "2");
            }
            for d in DIRECTIVES {
                add(&mut items, d, 14, "directive", "", "3");
            }
            return obj(vec![("isIncomplete", false.into()), ("items", Json::Arr(items))]);
        }
        if before == b'$' {
            for &(t, d) in SYSTEM_TASKS {
                add(&mut items, t, 3, d, "", "1");
            }
            return obj(vec![("isIncomplete", false.into()), ("items", Json::Arr(items))]);
        }
        let sep = chain_sep(text, s);
        if sep != Sep::None {
            let chain = chain_before(text, s);
            if chain.last().is_some_and(|(_, n)| n == "type_id") {
                for (m, d) in [("create", "static function T create(string name, uvm_component parent = null)"), ("get", "static function type_id get()"), ("set_type_override", "static function void set_type_override(uvm_object_wrapper override_type, bit replace = 1)"), ("set_inst_override", "static function void set_inst_override(uvm_object_wrapper override_type, string inst_path, uvm_component parent = null)")] {
                    add(&mut items, m, 2, d, "", "1");
                }
                return obj(vec![("isIncomplete", false.into()), ("items", Json::Arr(items))]);
            }
            if let Some(scope) = ws.resolve_chain(f, off, &chain, sep) {
                let is_class = ws.sym(scope).kind == SymKind::Class;
                for (depth, r) in ws.members(scope).into_iter().enumerate() {
                    let sy = ws.sym(r);
                    if sy.kind == SymKind::Macro {
                        continue;
                    }
                    let own = r.0 == scope.0 && sy.parent == Some(scope.1);
                    add(
                        &mut items,
                        &sy.name,
                        completion_kind(sy, true),
                        &sy.detail,
                        &sy.doc,
                        if own { "1" } else { "2" },
                    );
                    let _ = depth;
                }
                if is_class && sep == Sep::Scope {
                    add(&mut items, "type_id", 7, "factory registration (`uvm_*_utils)", "", "0");
                }
            }
            return obj(vec![("isIncomplete", false.into()), ("items", Json::Arr(items))]);
        }
        // Plain names: scope first, then workspace types, then keywords.
        let low = prefix.to_lowercase();
        let matches = |n: &str| low.is_empty() || fuzzy(&low, n).is_some();
        let vis = ws.visible(f, off);
        for r in vis {
            let sy = ws.sym(r);
            if sy.kind == SymKind::Macro || !matches(&sy.name) {
                continue;
            }
            let in_class = sy.parent.is_some_and(|p| ws.file(r.0).symbols[p as usize].kind == SymKind::Class);
            add(&mut items, &sy.name, completion_kind(sy, in_class), &sy.detail, &sy.doc, "1");
        }
        let mut capped = false;
        if !low.is_empty() {
            let mut types: Vec<SymRef> = ws
                .globals
                .iter()
                .filter(|(n, _)| matches(n))
                .flat_map(|(_, v)| v.iter().copied())
                .filter(|&r| {
                    let sy = ws.sym(r);
                    sy.parent.is_none() && sy.kind != SymKind::Macro
                })
                .collect();
            types.sort_by_key(|&r| (!ws.sym(r).kind.is_type(), ws.proximity(f, r.0), ws.sym(r).name.len()));
            if types.len() > 400 {
                types.truncate(400);
                capped = true;
            }
            for r in types {
                let sy = ws.sym(r);
                add(&mut items, &sy.name, completion_kind(sy, false), &sy.detail, &sy.doc, "2");
            }
        }
        for k in KEYWORDS {
            if matches(k) {
                add(&mut items, k, 14, "", "", "3");
            }
        }
        obj(vec![("isIncomplete", capped.into()), ("items", Json::Arr(items))])
    }
}

fn location_in(ws: &Workspace, r: SymRef) -> Json {
    let s = ws.sym(r);
    obj(vec![("uri", path_to_uri(&ws.file(r.0).path).into()), ("range", range_in(ws, r.0, s.sel_start, s.sel_end))])
}

/// Scores fuzzy subsequence match of query `q` against symbol `name` (lower is better).
pub fn fuzzy(q: &str, name: &str) -> Option<u32> {
    if q.is_empty() {
        return Some(0);
    }
    let n = name.to_lowercase();
    if n == q {
        return Some(0);
    }
    if n.starts_with(q) {
        return Some(1);
    }
    if n.contains(q) {
        return Some(2);
    }
    let mut it = n.chars();
    for c in q.chars() {
        it.by_ref().find(|&x| x == c)?;
    }
    Some(3)
}

pub(crate) fn symbol_kind(s: &Symbol, in_class: bool) -> u32 {
    match s.kind {
        SymKind::Module | SymKind::Program | SymKind::Checker => 2,
        SymKind::Interface => 11,
        SymKind::Package => 4,
        SymKind::Class => 5,
        SymKind::Function | SymKind::Task if s.name == "new" => 9,
        SymKind::Function | SymKind::Task if in_class => 6,
        SymKind::Function | SymKind::Task => 12,
        SymKind::Typedef if s.detail.contains("enum") => 10,
        SymKind::Typedef if s.detail.contains("struct") || s.detail.contains("union") => 23,
        SymKind::Typedef => 26,
        SymKind::EnumMember => 22,
        SymKind::Constraint => 7,
        SymKind::Covergroup => 19,
        SymKind::Property | SymKind::Sequence | SymKind::Clocking => 24,
        SymKind::Parameter | SymKind::Macro | SymKind::Genvar => 14,
        SymKind::Variable if in_class => 8,
        SymKind::Variable | SymKind::Port => 13,
        SymKind::Instance => 19,
        SymKind::Modport => 11,
    }
}

fn completion_kind(s: &Symbol, in_class: bool) -> u32 {
    match s.kind {
        SymKind::Module | SymKind::Program | SymKind::Checker => 9,
        SymKind::Interface | SymKind::Modport => 8,
        SymKind::Package => 9,
        SymKind::Class => 7,
        SymKind::Function | SymKind::Task if s.name == "new" => 4,
        SymKind::Function | SymKind::Task if in_class => 2,
        SymKind::Function | SymKind::Task => 3,
        SymKind::Typedef if s.detail.contains("enum") => 13,
        SymKind::Typedef => 22,
        SymKind::EnumMember => 20,
        SymKind::Constraint | SymKind::Covergroup => 10,
        SymKind::Property | SymKind::Sequence | SymKind::Clocking => 23,
        SymKind::Parameter | SymKind::Genvar => 21,
        SymKind::Macro => 15,
        SymKind::Variable if in_class => 5,
        SymKind::Variable | SymKind::Port | SymKind::Instance => 6,
    }
}

const KEYWORDS: &[&str] = &[
    "module",
    "endmodule",
    "interface",
    "endinterface",
    "program",
    "endprogram",
    "package",
    "endpackage",
    "class",
    "endclass",
    "function",
    "endfunction",
    "task",
    "endtask",
    "begin",
    "end",
    "fork",
    "join",
    "join_any",
    "join_none",
    "if",
    "else",
    "case",
    "endcase",
    "default",
    "for",
    "foreach",
    "forever",
    "repeat",
    "while",
    "do",
    "return",
    "break",
    "continue",
    "always",
    "always_comb",
    "always_ff",
    "always_latch",
    "initial",
    "final",
    "assign",
    "posedge",
    "negedge",
    "logic",
    "bit",
    "byte",
    "int",
    "integer",
    "longint",
    "shortint",
    "real",
    "string",
    "time",
    "void",
    "event",
    "wire",
    "reg",
    "input",
    "output",
    "inout",
    "ref",
    "const",
    "static",
    "automatic",
    "virtual",
    "pure",
    "extern",
    "local",
    "protected",
    "rand",
    "randc",
    "constraint",
    "solve",
    "before",
    "dist",
    "inside",
    "with",
    "soft",
    "unique",
    "priority",
    "typedef",
    "enum",
    "struct",
    "union",
    "packed",
    "parameter",
    "localparam",
    "import",
    "export",
    "extends",
    "implements",
    "new",
    "this",
    "super",
    "null",
    "covergroup",
    "endgroup",
    "coverpoint",
    "cross",
    "bins",
    "illegal_bins",
    "ignore_bins",
    "property",
    "endproperty",
    "sequence",
    "endsequence",
    "assert",
    "assume",
    "cover",
    "disable",
    "iff",
    "wait",
    "clocking",
    "endclocking",
    "modport",
    "generate",
    "endgenerate",
    "genvar",
    "signed",
    "unsigned",
    "type",
];

const DIRECTIVES: &[&str] = &[
    "include",
    "define",
    "ifdef",
    "ifndef",
    "elsif",
    "else",
    "endif",
    "undef",
    "timescale",
    "default_nettype",
    "resetall",
    "pragma",
    "line",
    "celldefine",
    "endcelldefine",
];

const UVM_MACROS: &[(&str, &str)] = &[
    ("uvm_info", "`uvm_info(ID, MSG, VERBOSITY)"),
    ("uvm_warning", "`uvm_warning(ID, MSG)"),
    ("uvm_error", "`uvm_error(ID, MSG)"),
    ("uvm_fatal", "`uvm_fatal(ID, MSG)"),
    ("uvm_component_utils", "`uvm_component_utils(T)"),
    ("uvm_component_param_utils", "`uvm_component_param_utils(T #(P))"),
    ("uvm_component_utils_begin", "`uvm_component_utils_begin(T)"),
    ("uvm_component_utils_end", "`uvm_component_utils_end"),
    ("uvm_object_utils", "`uvm_object_utils(T)"),
    ("uvm_object_param_utils", "`uvm_object_param_utils(T #(P))"),
    ("uvm_object_utils_begin", "`uvm_object_utils_begin(T)"),
    ("uvm_object_utils_end", "`uvm_object_utils_end"),
    ("uvm_field_int", "`uvm_field_int(ARG, FLAG)"),
    ("uvm_field_object", "`uvm_field_object(ARG, FLAG)"),
    ("uvm_field_string", "`uvm_field_string(ARG, FLAG)"),
    ("uvm_field_enum", "`uvm_field_enum(T, ARG, FLAG)"),
    ("uvm_field_array_int", "`uvm_field_array_int(ARG, FLAG)"),
    ("uvm_field_queue_int", "`uvm_field_queue_int(ARG, FLAG)"),
    ("uvm_do", "`uvm_do(SEQ_OR_ITEM)"),
    ("uvm_do_with", "`uvm_do_with(SEQ_OR_ITEM, CONSTRAINTS)"),
    ("uvm_do_on", "`uvm_do_on(SEQ_OR_ITEM, SEQR)"),
    ("uvm_create", "`uvm_create(SEQ_OR_ITEM)"),
    ("uvm_send", "`uvm_send(SEQ_OR_ITEM)"),
    ("uvm_rand_send", "`uvm_rand_send(SEQ_OR_ITEM)"),
    ("uvm_declare_p_sequencer", "`uvm_declare_p_sequencer(SEQUENCER)"),
    ("uvm_analysis_imp_decl", "`uvm_analysis_imp_decl(SFX)"),
    ("uvm_register_cb", "`uvm_register_cb(T, CB)"),
    ("uvm_do_callbacks", "`uvm_do_callbacks(T, CB, METHOD)"),
];

const SYSTEM_TASKS: &[(&str, &str)] = &[
    ("display", "$display(fmt, ...)"),
    ("write", "$write(fmt, ...)"),
    ("sformatf", "$sformatf(fmt, ...) -> string"),
    ("sformat", "$sformat(str, fmt, ...)"),
    ("time", "$time -> time"),
    ("realtime", "$realtime -> realtime"),
    ("finish", "$finish"),
    ("stop", "$stop"),
    ("random", "$random"),
    ("urandom", "$urandom -> int unsigned"),
    ("urandom_range", "$urandom_range(max, min = 0)"),
    ("cast", "$cast(dest, src) -> int"),
    ("bits", "$bits(expr)"),
    ("clog2", "$clog2(n)"),
    ("size", "$size(array)"),
    ("isunknown", "$isunknown(expr)"),
    ("onehot", "$onehot(expr)"),
    ("onehot0", "$onehot0(expr)"),
    ("countones", "$countones(expr)"),
    ("past", "$past(expr, n = 1)"),
    ("rose", "$rose(expr)"),
    ("fell", "$fell(expr)"),
    ("stable", "$stable(expr)"),
    ("changed", "$changed(expr)"),
    ("fopen", "$fopen(name, mode)"),
    ("fclose", "$fclose(fd)"),
    ("fdisplay", "$fdisplay(fd, fmt, ...)"),
    ("fwrite", "$fwrite(fd, fmt, ...)"),
    ("readmemh", "$readmemh(file, mem)"),
    ("readmemb", "$readmemb(file, mem)"),
    ("value$plusargs", "$value$plusargs(fmt, var)"),
    ("test$plusargs", "$test$plusargs(name)"),
    ("typename", "$typename(expr)"),
    ("error", "$error(fmt, ...)"),
    ("warning", "$warning(fmt, ...)"),
    ("info", "$info(fmt, ...)"),
    ("fatal", "$fatal(level, fmt, ...)"),
    ("dumpfile", "$dumpfile(name)"),
    ("dumpvars", "$dumpvars(levels, scope)"),
    ("signed", "$signed(expr)"),
    ("unsigned", "$unsigned(expr)"),
];
