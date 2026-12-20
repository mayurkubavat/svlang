//! LSP server core: lifecycle, document synchronization, watched-file filtering,
//! and request dispatch.
//!
//! # Architecture
//! - `transport`: Case-insensitive `Content-Length` stdio framing with a 64 MiB
//!   message cap ([`read_message`]).
//! - `indexer`: Preprocessor configuration, bounded eager indexing, lock-safe
//!   background `svlang-index` thread, and subproject warming.
//! - `handlers`: Core LSP language features (`definition`, `references`, `hover`,
//!   `completion`, `documentSymbol`, `workspace/symbol`, `documentHighlight`,
//!   `expandMacro`) plus `fuzzy` scoring.

mod handlers;
mod indexer;
mod transport;

use std::collections::{HashMap, HashSet};
use std::io::{BufRead, Write};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, RwLock};
use std::time::Instant;

use crate::index::FileIndex;
use crate::json::{self, obj, Json};
use crate::text::uri_to_path;
use crate::workspace::Workspace;

pub(crate) use handlers::symbol_kind;
pub use transport::read_message;

/// Stateful SystemVerilog/UVM Language Server instance.
pub struct Server {
    pub ws: Arc<RwLock<Workspace>>,
    pub(super) roots: Vec<PathBuf>,
    pub(super) libraries: Vec<PathBuf>,
    pub(super) exclude: Vec<String>,
    pub(super) open: Arc<RwLock<HashSet<PathBuf>>>,
    pub(super) open_filelists: HashMap<PathBuf, (String, String)>,
    pub(super) open_collaterals: HashMap<PathBuf, (String, crate::collaterals::CollateralKind, String)>,
    pub(super) collateral_files: Arc<RwLock<Vec<(PathBuf, crate::collaterals::CollateralKind)>>>,
    pub(super) code_lens_enabled: bool,
    shutdown: bool,
    pub(super) indexing: Arc<AtomicBool>,
    pub(super) cancel_index: Arc<AtomicBool>,
    pub(super) out: crate::lint::Out,
    /// Diagnostics and quick fixes; None when the editor turned them off.
    pub(super) linter: Option<crate::lint::Linter>,
}

impl Server {
    /// Creates a new [`Server`] writing framed LSP messages to `out`.
    pub fn new(out: Box<dyn Write + Send>) -> Self {
        Server {
            ws: Arc::new(RwLock::new(Workspace::default())),
            roots: Vec::new(),
            libraries: Vec::new(),
            exclude: Vec::new(),
            open: Arc::new(RwLock::new(HashSet::new())),
            open_filelists: HashMap::new(),
            open_collaterals: HashMap::new(),
            collateral_files: Arc::new(RwLock::new(Vec::new())),
            code_lens_enabled: true,
            shutdown: false,
            indexing: Arc::new(AtomicBool::new(false)),
            cancel_index: Arc::new(AtomicBool::new(false)),
            out: Arc::new(std::sync::Mutex::new(out)),
            linter: None,
        }
    }

    /// Runs until `exit`; returns the process exit code.
    pub fn run(&mut self, input: &mut impl BufRead) -> i32 {
        while let Some(raw) = read_message(input) {
            let Ok(msg) = json::parse(&raw) else { continue };
            let method = msg.get("method").as_str().unwrap_or("").to_string();
            if method == "exit" {
                return if self.shutdown { 0 } else { 1 };
            }
            let id = msg.get("id").clone();
            let params = msg.get("params");
            let t0 = Instant::now();
            let result = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| self.handle(&method, params)));
            match result {
                Ok(Some(r)) if !id.is_null() => self.reply(&id, r),
                Ok(None) if !id.is_null() && !method.is_empty() => {
                    self.send(obj(vec![
                        ("jsonrpc", "2.0".into()),
                        ("id", id),
                        (
                            "error",
                            obj(vec![
                                ("code", Json::Num(-32601.0)),
                                ("message", format!("unhandled method {}", method).into()),
                            ]),
                        ),
                    ]));
                }
                Err(_) if !id.is_null() => {
                    self.send(obj(vec![
                        ("jsonrpc", "2.0".into()),
                        ("id", id),
                        ("error", obj(vec![("code", Json::Num(-32603.0)), ("message", "internal error".into())])),
                    ]));
                }
                _ => {}
            }
            let ms = t0.elapsed().as_millis();
            if ms > 200 {
                eprintln!("[svlang-lsp] {} took {} ms", method, ms);
            }
        }
        1
    }

    /// Answers a request (Some) or handles a notification (None).
    pub fn handle(&mut self, method: &str, p: &Json) -> Option<Json> {
        match method {
            "initialize" => Some(self.initialize(p)),
            "initialized" => {
                self.index_workspace();
                None
            }
            "shutdown" => {
                self.shutdown = true;
                self.cancel_index.store(true, Ordering::SeqCst);
                Some(Json::Null)
            }
            "textDocument/didOpen" => {
                let uri = p.at(&["textDocument", "uri"]).as_str()?;
                let path = uri_to_path(uri);
                let text = p.at(&["textDocument", "text"]).as_str()?.to_string();
                if crate::links::is_filelist_path(&path) {
                    self.open_filelists.insert(path.clone(), (uri.to_string(), text.clone()));
                    self.publish_filelist_diagnostics(&path, uri, &text);
                    return None;
                }
                if let Some(kind) = crate::collaterals::classify_collateral(&path, Some(&text)) {
                    self.open_collaterals.insert(path.clone(), (uri.to_string(), kind, text.clone()));
                    self.publish_collateral_diagnostics(kind, &path, uri, &text);
                    return None;
                }
                self.open.write().unwrap_or_else(|e| e.into_inner()).insert(path.clone());
                if let Some(l) = &self.linter {
                    l.opened(&path, uri, &text);
                }
                let opts = self.ws.read().unwrap_or_else(|e| e.into_inner()).preprocessor_options();
                let built = FileIndex::build_with_options(&path, text, opts);
                self.ws.write().unwrap_or_else(|e| e.into_inner()).insert(built);
                self.warm_subproject_async(&path);
                None
            }
            "textDocument/didChange" => {
                let uri = p.at(&["textDocument", "uri"]).as_str()?;
                let path = uri_to_path(uri);
                // Full sync: the last change holds the whole text.
                let text = p.get("contentChanges").as_arr().last()?.get("text").as_str()?.to_string();
                if crate::links::is_filelist_path(&path) {
                    self.open_filelists.insert(path.clone(), (uri.to_string(), text.clone()));
                    self.publish_filelist_diagnostics(&path, uri, &text);
                    return None;
                }
                if let Some(kind) = self
                    .open_collaterals
                    .get(&path)
                    .map(|(_, k, _)| *k)
                    .or_else(|| crate::collaterals::classify_collateral(&path, Some(&text)))
                {
                    self.open_collaterals.insert(path.clone(), (uri.to_string(), kind, text.clone()));
                    self.publish_collateral_diagnostics(kind, &path, uri, &text);
                    return None;
                }
                if let Some(l) = &self.linter {
                    l.changed(&path, uri, &text);
                }
                let opts = self.ws.read().unwrap_or_else(|e| e.into_inner()).preprocessor_options();
                let built = FileIndex::build_with_options(&path, text, opts);
                self.ws.write().unwrap_or_else(|e| e.into_inner()).insert(built);
                self.warm_subproject_async(&path);
                None
            }
            "textDocument/didClose" => {
                let uri = p.at(&["textDocument", "uri"]).as_str()?;
                let path = uri_to_path(uri);
                if crate::links::is_filelist_path(&path) {
                    self.open_filelists.remove(&path);
                    self.notify(
                        "textDocument/publishDiagnostics",
                        obj(vec![("uri", uri.into()), ("diagnostics", Json::Arr(Vec::new()))]),
                    );
                    return None;
                }
                if self.open_collaterals.remove(&path).is_some() {
                    self.notify(
                        "textDocument/publishDiagnostics",
                        obj(vec![("uri", uri.into()), ("diagnostics", Json::Arr(Vec::new()))]),
                    );
                    return None;
                }
                self.open.write().unwrap_or_else(|e| e.into_inner()).remove(&path);
                if let Some(l) = &self.linter {
                    l.closed(&path, uri);
                }
                match std::fs::read_to_string(&path) {
                    Ok(t) if self.in_scope(&path) => {
                        let opts = self.ws.read().unwrap_or_else(|e| e.into_inner()).preprocessor_options();
                        let built = FileIndex::build_with_options(&path, t, opts);
                        self.ws.write().unwrap_or_else(|e| e.into_inner()).insert(built);
                    }
                    _ => self.ws.write().unwrap_or_else(|e| e.into_inner()).remove(&path),
                }
                None
            }
            "textDocument/didSave" => {
                // A saved file may be one other open files include.
                if let Some(l) = &self.linter {
                    l.saved();
                }
                None
            }
            "textDocument/codeAction" => {
                let uri = p.at(&["textDocument", "uri"]).as_str()?;
                let first = p.at(&["range", "start", "line"]).as_u32()?;
                let last = p.at(&["range", "end", "line"]).as_u32().unwrap_or(first);
                let only: Vec<String> =
                    p.at(&["context", "only"]).as_arr().iter().filter_map(|v| v.as_str().map(String::from)).collect();
                Some(match &self.linter {
                    Some(l) => l.code_actions(&uri_to_path(uri), uri, first, last, &only),
                    None => Json::Arr(Vec::new()),
                })
            }
            "workspace/didChangeWatchedFiles" => {
                // A source, a config or a waiver file changed on disk.
                if let Some(l) = &self.linter {
                    l.request();
                }
                let mut updates: Vec<FileIndex> = Vec::new();
                let mut removals: Vec<PathBuf> = Vec::new();
                let opts = self.ws.read().unwrap_or_else(|e| e.into_inner()).preprocessor_options();
                let open_snapshot = self.open.read().unwrap_or_else(|e| e.into_inner()).clone();
                for ch in p.get("changes").as_arr() {
                    let Some(uri) = ch.get("uri").as_str() else {
                        continue;
                    };
                    let path = uri_to_path(uri);
                    if crate::links::is_filelist_path(&path) {
                        continue;
                    }
                    // Route RDL/IP-XACT collateral changes to `collateral_files` instead of SV `Workspace`.
                    if let Some(kind) = crate::collaterals::classify_collateral(&path, None) {
                        if matches!(
                            kind,
                            crate::collaterals::CollateralKind::SystemRdl | crate::collaterals::CollateralKind::IpXact
                        ) {
                            let mut cols = self.collateral_files.write().unwrap_or_else(|e| e.into_inner());
                            match ch.get("type").as_u32() {
                                Some(3) => cols.retain(|(p, _)| p != &path),
                                _ => {
                                    if !cols.iter().any(|(p, _)| p == &path) {
                                        cols.push((path, kind));
                                    }
                                }
                            }
                        }
                        continue;
                    }
                    // Ignore configs, waivers, `.json`, `.md`, and any other non-SV files.
                    if !crate::proto::is_sv_source_path(&path) {
                        continue;
                    }
                    if open_snapshot.contains(&path) {
                        continue;
                    }
                    match ch.get("type").as_u32() {
                        Some(3) => removals.push(path),
                        _ => {
                            if let Ok(t) = std::fs::read_to_string(&path) {
                                updates.push(FileIndex::build_with_options(&path, t, opts.clone()));
                            }
                        }
                    }
                }
                if !updates.is_empty() || !removals.is_empty() {
                    let mut ws = self.ws.write().unwrap_or_else(|e| e.into_inner());
                    for path in removals {
                        ws.remove(&path);
                    }
                    ws.insert_batch(updates);
                }
                None
            }
            "textDocument/documentSymbol" => Some(self.document_symbols(p)),
            "workspace/symbol" => Some(self.workspace_symbols(p)),
            "textDocument/definition" | "textDocument/declaration" => Some(self.definition(p)),
            "textDocument/typeDefinition" => Some(self.type_definition(p)),
            "textDocument/references" => Some(self.references(p)),
            "textDocument/documentHighlight" => Some(self.highlights(p)),
            "textDocument/hover" => Some(self.hover(p)),
            "textDocument/completion" => Some(self.completion(p)),
            "textDocument/documentLink" => {
                let uri = p.at(&["textDocument", "uri"]).as_str().unwrap_or("");
                let path = uri_to_path(uri);
                if let Some((kind, text)) = self.collateral_for_path(&path) {
                    return Some(crate::collaterals::collateral_document_links(kind, &path, &text));
                }
                if !uri.is_empty() && !crate::links::is_filelist_path(&path) {
                    let _ = self.ensure_file(&path);
                }
                let fl_text = self.open_filelists.get(&path).map(|(_, t)| t.as_str());
                let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
                Some(crate::links::document_links(&ws, uri, fl_text))
            }
            "textDocument/codeLens" => {
                if !self.code_lens_enabled {
                    return Some(Json::Arr(Vec::new()));
                }
                let uri = p.at(&["textDocument", "uri"]).as_str().unwrap_or("");
                let path = uri_to_path(uri);
                if !uri.is_empty() && !crate::links::is_filelist_path(&path) {
                    let _ = self.ensure_file(&path);
                }
                let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
                Some(crate::links::code_lenses(&ws, &self.libraries, uri))
            }
            "textDocument/semanticTokens/full" => {
                let uri = p.at(&["textDocument", "uri"]).as_str().unwrap_or("");
                if !uri.is_empty() {
                    let _ = self.ensure_file(&uri_to_path(uri));
                }
                let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
                Some(crate::semantic_tokens::semantic_tokens_full(&ws, uri))
            }
            "textDocument/prepareTypeHierarchy" => {
                if let Some(uri) = p.at(&["textDocument", "uri"]).as_str() {
                    let _ = self.ensure_file(&uri_to_path(uri));
                }
                let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
                Some(crate::hierarchy::prepare_type_hierarchy(&ws, p))
            }
            "typeHierarchy/supertypes" => {
                let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
                Some(crate::hierarchy::supertypes(&ws, p))
            }
            "typeHierarchy/subtypes" => {
                let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
                Some(crate::hierarchy::subtypes(&ws, p))
            }
            "textDocument/prepareCallHierarchy" => {
                if let Some(uri) = p.at(&["textDocument", "uri"]).as_str() {
                    let _ = self.ensure_file(&uri_to_path(uri));
                }
                let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
                Some(crate::hierarchy::prepare_call_hierarchy(&ws, p))
            }
            "callHierarchy/incomingCalls" => {
                let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
                Some(crate::hierarchy::incoming_calls(&ws, p))
            }
            "callHierarchy/outgoingCalls" => {
                let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
                Some(crate::hierarchy::outgoing_calls(&ws, p))
            }
            "svlang/inactiveRanges" => {
                let uri = p.at(&["textDocument", "uri"]).as_str().unwrap_or("");
                if !uri.is_empty() {
                    let _ = self.ensure_file(&uri_to_path(uri));
                }
                let defs = self.active_defines();
                let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
                Some(crate::semantic_tokens::inactive_ranges(&ws, uri, &defs))
            }
            "svlang/rtlHierarchy" => {
                if let Some(uri) = p.get("activeUri").as_str().filter(|s| !s.is_empty()) {
                    let _ = self.ensure_file(&uri_to_path(uri));
                }
                let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
                Some(crate::rtl_trace::rtl_hierarchy(&ws, &self.libraries, p))
            }
            "svlang/traceSignal" => {
                if let Some(uri) = p.at(&["textDocument", "uri"]).as_str() {
                    let _ = self.ensure_file(&uri_to_path(uri));
                }
                let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
                Some(crate::rtl_trace::trace_signal(&ws, p))
            }
            "svlang/lintNow" => {
                if let Some(l) = &self.linter {
                    l.lint_now();
                }
                Some(obj(vec![("ok", true.into())]))
            }
            "svlang/setLintOptions" => {
                if !p.get("codeLens").is_null() {
                    self.code_lens_enabled = p.get("codeLens").as_bool() != Some(false);
                }
                let reload_ws_pp =
                    !p.get("filelists").is_null() || !p.get("includeDirs").is_null() || !p.get("target").is_null();
                let mut updated_ed = None;
                if let Some(l) = &self.linter {
                    let trig = p.get("trigger").as_str().map(crate::lint::LintTrigger::from_str);
                    let mut ed = l.editor_options();
                    apply_editor_json(&mut ed, p);
                    if reload_ws_pp {
                        updated_ed = Some(ed.clone());
                    }
                    l.set_options(trig, Some(ed));
                }
                if let Some(ed) = updated_ed {
                    let root = self.default_root();
                    self.configure_workspace_preprocessor(&root, &ed);
                }
                Some(obj(vec![("ok", true.into())]))
            }
            "svlang/status" => Some(self.current_status()),
            "svlang/projectInfo" => {
                let root = self.default_root();
                let ed = self.linter.as_ref().map(|l| l.editor_options()).unwrap_or_default();
                let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
                Some(crate::project_rpc::project_info(&ws, &self.libraries, &root, &ed, p))
            }
            "svlang/initProject" => {
                let root = self.default_root();
                let ed = self.linter.as_ref().map(|l| l.editor_options()).unwrap_or_default();
                let res = {
                    let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
                    crate::project_rpc::init_project(&ws, &root, &ed, p)
                };
                match res {
                    // Preflight conflicts do not change the workspace or trigger lint.
                    Ok(json_res) if json_res.get("ok").as_bool() == Some(false) => Some(json_res),
                    Ok(json_res) => {
                        self.configure_workspace_preprocessor(&root, &ed);
                        if let Some(l) = &self.linter {
                            l.set_options(None, Some(ed));
                            l.lint_now();
                        }
                        Some(json_res)
                    }
                    Err(e) => Some(obj(vec![("ok", false.into()), ("error", e.into())])),
                }
            }
            "svlang/waiveFinding" => {
                let root = self.default_root();
                let res = {
                    let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
                    crate::project_rpc::waive_finding(&ws, &root, p)
                };
                match res {
                    Ok(json_res) => {
                        if let Some(l) = &self.linter {
                            l.saved();
                        }
                        Some(json_res)
                    }
                    Err(e) => Some(obj(vec![("ok", false.into()), ("error", e.into())])),
                }
            }
            "svlang/updateBaseline" => {
                let root = self.default_root();
                let ed = self.linter.as_ref().map(|l| l.editor_options()).unwrap_or_default();
                let res = {
                    let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
                    crate::project_rpc::update_baseline(&ws, &root, &ed, p)
                };
                match res {
                    Ok(json_res) => {
                        if let Some(l) = &self.linter {
                            l.saved();
                        }
                        Some(json_res)
                    }
                    Err(e) => Some(obj(vec![("ok", false.into()), ("error", e.into())])),
                }
            }
            "svlang/lintProject" => {
                let root = self.default_root();
                let ed = self.linter.as_ref().map(|l| l.editor_options()).unwrap_or_default();
                let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
                match crate::project_rpc::lint_project(&ws, &root, &ed, p) {
                    Ok(r) => Some(r),
                    Err(e) => Some(obj(vec![("ok", false.into()), ("error", e.into())])),
                }
            }
            "svlang/uvmHierarchy" => {
                if let Some(uri) = p.get("activeUri").as_str().filter(|s| !s.is_empty()) {
                    let path = uri_to_path(uri);
                    if !crate::links::is_filelist_path(&path) {
                        let _ = self.ensure_file(&path);
                    }
                }
                let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
                Some(crate::project_rpc::uvm_hierarchy(&ws, &self.libraries, p))
            }
            "svlang/explainRule" => match crate::project_rpc::explain_rule(p) {
                Ok(r) => Some(r),
                Err(e) => Some(obj(vec![("ok", false.into()), ("error", e.into())])),
            },
            "svlang/expandMacro" => Some(self.expand_macro_rpc(p)),
            _ => None,
        }
    }

    fn in_scope(&self, path: &std::path::Path) -> bool {
        self.roots.iter().chain(&self.libraries).any(|r| path.starts_with(r))
    }

    fn initialize(&mut self, p: &Json) -> Json {
        for f in p.get("workspaceFolders").as_arr() {
            if let Some(u) = f.get("uri").as_str() {
                self.roots.push(uri_to_path(u));
            }
        }
        if self.roots.is_empty() {
            if let Some(u) = p.get("rootUri").as_str() {
                self.roots.push(uri_to_path(u));
            } else if let Some(r) = p.get("rootPath").as_str() {
                self.roots.push(PathBuf::from(r));
            }
        }
        let opts = p.get("initializationOptions");
        for l in opts.get("libraryPaths").as_arr() {
            if let Some(s) = l.as_str() {
                self.libraries.push(PathBuf::from(expand_env(s)));
            }
        }
        // $UVM_HOME/src gives UVM's own classes (uvm_component, ...); fall back to
        // ~/.cache/svlang/uvm-core-*/src when GUI editors don't inherit shell UVM_HOME.
        if opts.get("useUvmHome").as_bool() != Some(false) {
            if let Some(src) = discover_uvm_src() {
                if !self.libraries.contains(&src) {
                    self.libraries.push(src);
                }
            }
        }
        self.ws.write().unwrap_or_else(|e| e.into_inner()).libraries = self.libraries.clone();
        for e in opts.get("exclude").as_arr() {
            if let Some(s) = e.as_str() {
                self.exclude.push(s.trim_matches('/').trim_start_matches("**/").trim_end_matches("/**").to_string());
            }
        }
        // Always start the background lint worker unless explicitly disabled with
        // `"lint": false` AND no trigger given, so `svlang/lintNow` and dynamic
        // `svlang/setLintOptions` work without restarting the language server.
        let lint_enabled = opts.get("lint").as_bool() != Some(false);
        let initial_trigger = if !lint_enabled {
            crate::lint::LintTrigger::Off
        } else if let Some(t) = opts.get("lintTrigger").as_str() {
            crate::lint::LintTrigger::from_str(t)
        } else {
            crate::lint::LintTrigger::OnType
        };
        let root = self.roots.first().cloned().or_else(|| std::env::current_dir().ok()).unwrap_or_default();
        let mut editor = svlang_lint::EditorOptions::default();
        apply_editor_json(&mut editor, opts);
        self.configure_workspace_preprocessor(&root, &editor);
        self.linter = Some(crate::lint::Linter::start_with_options(root, initial_trigger, editor, self.out.clone()));

        let sync = obj(vec![("openClose", true.into()), ("change", 1u32.into()), ("save", true.into())]);
        // Code browsing, unless the editor asks for lint only
        // (`"navigation": false`).
        let nav = opts.get("navigation").as_bool() != Some(false);
        let sem_hl = opts.get("semanticHighlighting").as_bool() != Some(false);
        self.code_lens_enabled = opts.get("codeLens").as_bool() != Some(false);
        let completion = obj(vec![
            ("triggerCharacters", Json::Arr(vec![".".into(), ":".into(), "`".into(), "$".into()])),
            ("resolveProvider", false.into()),
        ]);
        let mut caps = vec![("textDocumentSync", sync)];
        if nav {
            for c in [
                "documentSymbolProvider",
                "workspaceSymbolProvider",
                "definitionProvider",
                "declarationProvider",
                "typeDefinitionProvider",
                "referencesProvider",
                "documentHighlightProvider",
                "hoverProvider",
                "typeHierarchyProvider",
                "callHierarchyProvider",
            ] {
                caps.push((c, true.into()));
            }
            caps.push(("documentLinkProvider", obj(vec![("resolveProvider", false.into())])));
            if self.code_lens_enabled {
                caps.push(("codeLensProvider", obj(vec![("resolveProvider", false.into())])));
            }
            caps.push(("completionProvider", completion));
            if sem_hl {
                caps.push(("semanticTokensProvider", crate::semantic_tokens::capabilities()));
            }
        }
        caps.push((
            "experimental",
            obj(vec![
                ("svlangProjectPreflight", true.into()),
                ("svlangAuditPreset", true.into()),
                ("svlangAllTargetBaseline", true.into()),
            ]),
        ));
        caps.push((
            "codeActionProvider",
            obj(vec![(
                "codeActionKinds",
                Json::Arr(vec!["quickfix".into(), "source.fixAll".into(), "source.fixAll.svlang".into()]),
            )]),
        ));
        obj(vec![
            ("capabilities", obj(caps)),
            ("serverInfo", obj(vec![("name", "svlang".into()), ("version", env!("CARGO_PKG_VERSION").into())])),
        ])
    }

    fn default_root(&self) -> PathBuf {
        self.roots.first().cloned().or_else(|| std::env::current_dir().ok()).unwrap_or_default()
    }

    fn publish_filelist_diagnostics(&mut self, path: &Path, uri: &str, text: &str) {
        let diags_on =
            self.linter.as_ref().is_some_and(|l| l.editor_options().syntax_diagnostics || l.status().state != "off");
        let diags = if diags_on { crate::links::filelist_diagnostics(path, text) } else { Vec::new() };
        self.notify(
            "textDocument/publishDiagnostics",
            obj(vec![("uri", uri.into()), ("diagnostics", Json::Arr(diags))]),
        );
    }

    fn publish_collateral_diagnostics(
        &mut self,
        kind: crate::collaterals::CollateralKind,
        path: &Path,
        uri: &str,
        text: &str,
    ) {
        let diags_on =
            self.linter.as_ref().is_none_or(|l| l.editor_options().syntax_diagnostics || l.status().state != "off");
        let diags = if diags_on { crate::collaterals::collateral_diagnostics(kind, path, text) } else { Vec::new() };
        self.notify(
            "textDocument/publishDiagnostics",
            obj(vec![("uri", uri.into()), ("diagnostics", Json::Arr(diags))]),
        );
    }

    pub(super) fn collateral_for_path(&self, path: &Path) -> Option<(crate::collaterals::CollateralKind, String)> {
        if let Some((_, kind, txt)) = self.open_collaterals.get(path) {
            return Some((*kind, txt.clone()));
        }
        let kind = crate::collaterals::classify_collateral(path, None)?;
        let txt = std::fs::read_to_string(path).ok()?;
        Some((kind, txt))
    }
}

pub(super) fn is_explicit_project_root(dir: &Path) -> bool {
    dir.join(".git").exists()
        || dir.join(".svlang").exists()
        || dir.join("svlang.json").exists()
        || dir.join(".svlang-lint").exists()
        || dir.join("svlang_lint_config.py").exists()
        || dir.join(".svlang-lint.py").exists()
        || dir.join(".svlang-lint.json").exists()
        || dir.join("svlang-lint.json").exists()
}

fn discover_uvm_src() -> Option<PathBuf> {
    if let Some(h) = std::env::var_os("UVM_HOME") {
        let p = PathBuf::from(&h);
        let src = p.join("src");
        if src.is_dir() {
            return Some(src);
        }
        if p.join("uvm_pkg.sv").is_file() {
            return Some(p);
        }
    }
    let cache_base = std::env::var_os("XDG_CACHE_HOME")
        .map(PathBuf::from)
        .or_else(|| std::env::var_os("HOME").map(|h| PathBuf::from(h).join(".cache")))?;
    let svlang_cache = cache_base.join("svlang");
    let rd = std::fs::read_dir(&svlang_cache).ok()?;
    let mut dirs: Vec<PathBuf> = rd
        .flatten()
        .map(|e| e.path())
        .filter(|p| p.file_name().and_then(|n| n.to_str()).is_some_and(|n| n.starts_with("uvm-core")))
        .collect();
    dirs.sort();
    dirs.reverse();
    for d in dirs {
        let src = d.join("src");
        if src.join("uvm_pkg.sv").is_file() {
            return Some(src);
        }
    }
    None
}

fn expand_env(s: &str) -> String {
    let mut out = String::new();
    let mut rest = s;
    while let Some(i) = rest.find('$') {
        out.push_str(&rest[..i]);
        let r = &rest[i + 1..];
        let (name, tail) = if let Some(r2) = r.strip_prefix('{') {
            match r2.find('}') {
                Some(j) => (&r2[..j], &r2[j + 1..]),
                None => (r2, ""),
            }
        } else {
            let n = r.bytes().take_while(|b| b.is_ascii_alphanumeric() || *b == b'_').count();
            (&r[..n], &r[n..])
        };
        out.push_str(&std::env::var(name).unwrap_or_default());
        rest = tail;
    }
    out.push_str(rest);
    if let Some(r) = out.strip_prefix("~/") {
        if let Some(h) = std::env::var_os("HOME") {
            return format!("{}/{}", h.to_string_lossy(), r);
        }
    }
    out
}

fn str_list(j: &Json, key: &str) -> Option<Vec<String>> {
    let v = j.get(key);
    if v.is_null() {
        return None;
    }
    Some(v.as_arr().iter().filter_map(|x| x.as_str().map(|s| expand_env(s.trim()))).filter(|s| !s.is_empty()).collect())
}

fn apply_editor_json(ed: &mut svlang_lint::EditorOptions, j: &Json) {
    if !j.get("preset").is_null() {
        ed.preset = j.get("preset").as_str().map(str::trim).filter(|s| !s.is_empty()).map(String::from);
    }
    if let Some(cp) = j.get("configPath").as_str() {
        let expanded = expand_env(cp.trim());
        ed.config_path = if expanded.is_empty() { None } else { Some(PathBuf::from(expanded)) };
    }
    if let Some(pref) = j.get("configPreference").as_str() {
        ed.config_preference = pref.trim().to_string();
    }
    if let Some(req) = j.get("requireConfig").as_bool() {
        ed.require_config = req;
    }
    if let Some(sd) = j.get("syntaxDiagnostics").as_bool() {
        ed.syntax_diagnostics = sd;
    }
    if let Some(sel) = str_list(j, "select") {
        ed.select = sel;
    }
    if let Some(ign) = str_list(j, "ignore") {
        ed.ignore = ign;
    }
    if let Some(fl) = str_list(j, "filelists") {
        ed.filelists = fl;
    }
    if let Some(defs) = str_list(j, "defines") {
        ed.defines = defs;
    }
    if let Some(incs) = str_list(j, "includeDirs") {
        ed.include_dirs = incs;
    }
    if !j.get("target").is_null() {
        ed.target = j.get("target").as_str().map(str::trim).filter(|s| !s.is_empty()).map(String::from);
    }
}

#[cfg(test)]
mod tests {
    use super::transport::MAX_MESSAGE_BYTES;
    use super::*;
    use crate::text::path_to_uri;

    #[test]
    fn server_wires_filelist_and_editor_preprocessor_options() {
        let root = std::env::temp_dir().join(format!("svlang-lsp-srv-pp-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&root);
        let inc = root.join("inc");
        std::fs::create_dir_all(&inc).unwrap();
        let hdr = inc.join("defs.svh");
        std::fs::write(&hdr, "`define FROM_HDR 1\n").unwrap();
        let fl = root.join("proj.f");
        std::fs::write(&fl, "-C inc\n+incdir+.\n+define+FROM_FL=1\n").unwrap();
        let top = root.join("top.sv");
        let src = "\
`include \"defs.svh\"
module top(input logic a, output logic y);
  logic sig;
`ifdef FROM_HDR
  assign sig = a;
`else
  assign sig = 1'b0;
`endif
`ifdef FROM_FL
  logic fl_sig;
`endif
`ifdef FROM_ED
  logic ed_sig;
`endif
  assign y = sig;
endmodule
";
        std::fs::write(&top, src).unwrap();

        let mut srv = Server::new(Box::new(std::io::sink()));
        let init_params = obj(vec![
            ("rootUri", path_to_uri(&root).into()),
            (
                "initializationOptions",
                obj(vec![
                    ("lint", false.into()),
                    ("syntaxDiagnostics", false.into()),
                    ("useUvmHome", false.into()),
                    ("filelists", Json::Arr(vec!["proj.f".into()])),
                    ("defines", Json::Arr(vec!["FROM_ED".into()])),
                ]),
            ),
        ]);
        srv.handle("initialize", &init_params);

        let uri = path_to_uri(&top);
        srv.handle(
            "textDocument/didOpen",
            &obj(vec![("textDocument", obj(vec![("uri", uri.clone().into()), ("text", src.into())]))]),
        );

        {
            let ws = srv.ws.read().unwrap();
            let f = ws.file_id(&top).expect("top indexed on didOpen");
            let names: Vec<&str> = ws.file(f).symbols.iter().map(|s| s.name.as_str()).collect();
            assert!(names.contains(&"fl_sig"), "{names:?}");
            assert!(names.contains(&"ed_sig"), "{names:?}");
        }

        let inact = srv
            .handle("svlang/inactiveRanges", &obj(vec![("textDocument", obj(vec![("uri", uri.clone().into())]))]))
            .unwrap();
        assert_eq!(inact.as_arr().len(), 1, "{inact:?}");
        assert_eq!(inact.as_arr()[0].at(&["start", "line"]).as_u32(), Some(6));
        assert_eq!(inact.as_arr()[0].at(&["end", "line"]).as_u32(), Some(7));

        let trace = srv
            .handle(
                "svlang/traceSignal",
                &obj(vec![
                    ("textDocument", obj(vec![("uri", uri.clone().into())])),
                    ("position", obj(vec![("line", 2u32.into()), ("character", 9u32.into())])),
                ]),
            )
            .unwrap();
        assert_eq!(trace.get("drivers").as_arr().len(), 1, "{trace:?}");
        assert_eq!(trace.get("drivers").as_arr()[0].get("line").as_u32(), Some(5));

        srv.handle("textDocument/didClose", &obj(vec![("textDocument", obj(vec![("uri", uri.into())]))]));
        let _ = std::fs::remove_dir_all(&root);
    }

    #[test]
    fn class_body_import_and_scoped_specialization_hover_and_definition() {
        let root = std::env::temp_dir().join(format!("svlang-lsp-srv-w3b-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&root);
        std::fs::create_dir_all(&root).unwrap();
        let sv = root.join("design.sv");
        let src = "\
package my_pkg;
  typedef logic [7:0] byte_t;
  class uvm_object_registry #(type T = int);
    static function T get(); return null; endfunction
  endclass
  class uvm_config_db #(type T = int);
    static function bit get(string k, inout T v); return 1; endfunction
  endclass
  class seq_base;
    typedef uvm_object_registry#(seq_base) type_id;
  endclass
endpackage

class with_pkg_import;
  import my_pkg::*;
  byte_t payload;
  uvm_config_db#(int) cfg;
  function void run();
    int v;
    void'(uvm_config_db#(int)::get(\"v\", v));
    void'(seq_base::type_id::get());
  endfunction
endclass

class without_pkg_import;
  byte_t missing_here;
endclass
";
        std::fs::write(&sv, src).unwrap();
        let mut srv = Server::new(Box::new(std::io::sink()));
        srv.handle(
            "initialize",
            &obj(vec![
                ("rootUri", path_to_uri(&root).into()),
                ("initializationOptions", obj(vec![("lint", false.into()), ("useUvmHome", false.into())])),
            ]),
        );
        let uri = path_to_uri(&sv);
        srv.handle(
            "textDocument/didOpen",
            &obj(vec![("textDocument", obj(vec![("uri", uri.clone().into()), ("text", src.into())]))]),
        );

        let pos = |needle: &str| {
            let off = src.find(needle).unwrap_or_else(|| panic!("missing needle {needle}"));
            let before = &src[..off];
            let line = before.bytes().filter(|&b| b == b'\n').count() as u32;
            let col = match before.rfind('\n') {
                Some(nl) => (before.len() - nl - 1) as u32,
                None => before.len() as u32,
            };
            obj(vec![("line", line.into()), ("character", col.into())])
        };

        // 1. Class-body import resolves `byte_t` inside `with_pkg_import` to line 1 (`typedef logic [7:0] byte_t`).
        let def_in_class = srv
            .handle(
                "textDocument/definition",
                &obj(vec![
                    ("textDocument", obj(vec![("uri", uri.clone().into())])),
                    ("position", pos("byte_t payload")),
                ]),
            )
            .unwrap();
        assert_eq!(def_in_class.as_arr()[0].at(&["range", "start", "line"]).as_u32(), Some(1), "{def_in_class:?}");

        // 2. Class-body `import my_pkg::*` makes `byte_t` visible inside `with_pkg_import`
        //    but does NOT leak into `without_pkg_import`.
        {
            let ws = srv.ws.read().unwrap();
            let f = ws.file_id(&sv).unwrap();
            let off_in = src.find("byte_t payload").unwrap() as u32;
            let off_out = src.find("byte_t missing_here").unwrap() as u32;
            assert!(
                ws.visible(f, off_in).iter().any(|&r| ws.sym(r).name == "byte_t"),
                "expected byte_t visible inside with_pkg_import"
            );
            assert!(
                !ws.visible(f, off_out).iter().any(|&r| ws.sym(r).name == "byte_t"),
                "class-body import must not leak into without_pkg_import"
            );
        }

        // 3. `uvm_config_db#(int)::get` definition jumps to `get` in `uvm_config_db` (line 6).
        let def_cfg_get = srv
            .handle(
                "textDocument/definition",
                &obj(vec![("textDocument", obj(vec![("uri", uri.clone().into())])), ("position", pos("get(\"v\""))]),
            )
            .unwrap();
        assert_eq!(def_cfg_get.as_arr()[0].at(&["range", "start", "line"]).as_u32(), Some(6), "{def_cfg_get:?}");

        // 4. `seq_base::type_id::get()` definition jumps to `get` in `uvm_object_registry` (line 3),
        //    and clicking `type_id` jumps to `typedef ... type_id;` (line 9).
        let def_tid = srv
            .handle(
                "textDocument/definition",
                &obj(vec![
                    ("textDocument", obj(vec![("uri", uri.clone().into())])),
                    ("position", pos("type_id::get()")),
                ]),
            )
            .unwrap();
        assert_eq!(def_tid.as_arr()[0].at(&["range", "start", "line"]).as_u32(), Some(9), "{def_tid:?}");

        let def_tid_get = srv
            .handle(
                "textDocument/definition",
                &obj(vec![("textDocument", obj(vec![("uri", uri.clone().into())])), ("position", pos("get());"))]),
            )
            .unwrap();
        assert_eq!(def_tid_get.as_arr()[0].at(&["range", "start", "line"]).as_u32(), Some(3), "{def_tid_get:?}");

        // 5. Hover over `uvm_config_db#(int) cfg` renders canonical `uvm_config_db#(int)`.
        let hov = srv
            .handle(
                "textDocument/hover",
                &obj(vec![("textDocument", obj(vec![("uri", uri.clone().into())])), ("position", pos("cfg;"))]),
            )
            .unwrap();
        let hov_text = hov.at(&["contents", "value"]).as_str().unwrap_or("");
        assert!(hov_text.contains("uvm_config_db#(int)"), "hover was: {hov_text:?}");

        srv.handle("textDocument/didClose", &obj(vec![("textDocument", obj(vec![("uri", uri.into())]))]));
        let _ = std::fs::remove_dir_all(&root);
    }

    #[test]
    fn interface_class_multi_extends_and_implements_type_hierarchy() {
        let root = std::env::temp_dir().join(format!("svlang-lsp-srv-hier-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&root);
        std::fs::create_dir_all(&root).unwrap();
        let sv = root.join("iface.sv");
        let src = "\
package iface_pkg;
  interface class ibase1;
    pure virtual function void f1();
  endclass
  interface class ibase2;
    pure virtual function void f2();
  endclass
  interface class imerged extends ibase1, ibase2;
  endclass
endpackage

virtual class base_cls;
endclass

class impl_cls extends base_cls implements iface_pkg::imerged;
  function void f1(); endfunction
  function void f2(); endfunction
endclass
";
        std::fs::write(&sv, src).unwrap();
        let mut srv = Server::new(Box::new(std::io::sink()));
        srv.handle(
            "initialize",
            &obj(vec![
                ("rootUri", path_to_uri(&root).into()),
                ("initializationOptions", obj(vec![("lint", false.into()), ("useUvmHome", false.into())])),
            ]),
        );
        let uri = path_to_uri(&sv);
        srv.handle(
            "textDocument/didOpen",
            &obj(vec![("textDocument", obj(vec![("uri", uri.clone().into()), ("text", src.into())]))]),
        );

        let pos = |needle: &str| {
            let off = src.find(needle).unwrap();
            let before = &src[..off];
            let line = before.bytes().filter(|&b| b == b'\n').count() as u32;
            let col = match before.rfind('\n') {
                Some(nl) => (before.len() - nl - 1) as u32,
                None => before.len() as u32,
            };
            obj(vec![("line", line.into()), ("character", col.into())])
        };

        // 1. `prepareTypeHierarchy` on `imerged` and check both `ibase1` and `ibase2` as supertypes.
        let prep_imerged = srv
            .handle(
                "textDocument/prepareTypeHierarchy",
                &obj(vec![
                    ("textDocument", obj(vec![("uri", uri.clone().into())])),
                    ("position", pos("imerged extends")),
                ]),
            )
            .unwrap();
        let item_imerged = &prep_imerged.as_arr()[0];
        assert!(item_imerged.get("detail").as_str().is_some_and(|d| d.contains("interface class")), "{item_imerged:?}");
        let supers_imerged =
            srv.handle("typeHierarchy/supertypes", &obj(vec![("item", item_imerged.clone())])).unwrap();
        let super_names: Vec<&str> = supers_imerged.as_arr().iter().filter_map(|x| x.get("name").as_str()).collect();
        assert_eq!(super_names, vec!["ibase1", "ibase2"], "{supers_imerged:?}");

        // 2. `subtypes` of `imerged` includes `impl_cls`.
        let subs_imerged = srv.handle("typeHierarchy/subtypes", &obj(vec![("item", item_imerged.clone())])).unwrap();
        let sub_names: Vec<&str> = subs_imerged.as_arr().iter().filter_map(|x| x.get("name").as_str()).collect();
        assert_eq!(sub_names, vec!["impl_cls"], "{subs_imerged:?}");

        // 3. `supertypes` of `impl_cls` includes both `base_cls` and `imerged`.
        let prep_impl = srv
            .handle(
                "textDocument/prepareTypeHierarchy",
                &obj(vec![
                    ("textDocument", obj(vec![("uri", uri.clone().into())])),
                    ("position", pos("impl_cls extends")),
                ]),
            )
            .unwrap();
        let item_impl = &prep_impl.as_arr()[0];
        let supers_impl = srv.handle("typeHierarchy/supertypes", &obj(vec![("item", item_impl.clone())])).unwrap();
        let impl_super_names: Vec<&str> = supers_impl.as_arr().iter().filter_map(|x| x.get("name").as_str()).collect();
        assert_eq!(impl_super_names, vec!["base_cls", "imerged"], "{supers_impl:?}");

        // 4. Hover on `imerged` shows `interface class` and multi-`extends`.
        let hov = srv
            .handle(
                "textDocument/hover",
                &obj(vec![
                    ("textDocument", obj(vec![("uri", uri.clone().into())])),
                    ("position", pos("imerged extends")),
                ]),
            )
            .unwrap();
        let hov_text = hov.at(&["contents", "value"]).as_str().unwrap_or("");
        assert!(hov_text.contains("interface class") && hov_text.contains("ibase1, ibase2"), "hover was: {hov_text:?}");

        srv.handle("textDocument/didClose", &obj(vec![("textDocument", obj(vec![("uri", uri.into())]))]));
        let _ = std::fs::remove_dir_all(&root);
    }

    #[test]
    fn read_message_handles_case_insensitive_header_and_caps_size() {
        let body = r#"{"jsonrpc":"2.0","method":"exit"}"#;
        let framed = format!("content-length: {}\r\n\r\n{body}", body.len());
        let mut cursor = std::io::Cursor::new(framed.as_bytes());
        assert_eq!(read_message(&mut cursor).as_deref(), Some(body));

        let huge = format!("Content-Length: {}\r\n\r\n", MAX_MESSAGE_BYTES + 1);
        let mut cursor = std::io::Cursor::new(huge.as_bytes());
        assert_eq!(read_message(&mut cursor), None);
    }

    #[test]
    fn did_change_watched_files_ignores_non_sv_files() {
        let dir = std::env::temp_dir().join(format!("svlang-lsp-watch-filter-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let json_f = dir.join("config.json");
        let md_f = dir.join("README.md");
        let sv_f = dir.join("dut.sv");
        std::fs::write(&json_f, r#"{"preset":"default"}"#).unwrap();
        std::fs::write(
            &md_f,
            "# readme
",
        )
        .unwrap();
        std::fs::write(
            &sv_f,
            "module dut; endmodule
",
        )
        .unwrap();

        let mut srv = Server::new(Box::new(Vec::<u8>::new()));
        let params = obj(vec![(
            "changes",
            Json::Arr(vec![
                obj(vec![("uri", path_to_uri(&json_f).into()), ("type", 2u32.into())]),
                obj(vec![("uri", path_to_uri(&md_f).into()), ("type", 2u32.into())]),
                obj(vec![("uri", path_to_uri(&sv_f).into()), ("type", 2u32.into())]),
            ]),
        )]);
        srv.handle("workspace/didChangeWatchedFiles", &params);

        let ws = srv.ws.read().unwrap();
        assert!(ws.file_id(&json_f).is_none(), "JSON file must not be indexed into SV Workspace");
        assert!(ws.file_id(&md_f).is_none(), "Markdown file must not be indexed into SV Workspace");
        assert!(ws.file_id(&sv_f).is_some(), "SV file should be indexed");
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn background_indexer_never_overwrites_open_dirty_buffer() {
        let dir = std::env::temp_dir().join(format!("svlang-lsp-bg-toctou-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let sv_f = dir.join("top.sv");
        std::fs::write(
            &sv_f,
            "module disk_ver; endmodule
",
        )
        .unwrap();
        let canon = sv_f.canonicalize().unwrap();

        let mut srv = Server::new(Box::new(Vec::<u8>::new()));
        // Open dirty buffer with `editor_ver` (different from disk `disk_ver`).
        srv.handle(
            "textDocument/didOpen",
            &obj(vec![(
                "textDocument",
                obj(vec![
                    ("uri", path_to_uri(&canon).into()),
                    (
                        "text",
                        "module editor_ver; endmodule
"
                        .into(),
                    ),
                ]),
            )]),
        );
        // Spawn background indexer over `dir` and wait for it to finish.
        srv.spawn_background_index(vec![dir.clone()], Vec::new(), Instant::now());
        let deadline = Instant::now() + std::time::Duration::from_secs(5);
        while srv.indexing.load(Ordering::SeqCst) && Instant::now() < deadline {
            std::thread::sleep(std::time::Duration::from_millis(5));
        }
        let ws = srv.ws.read().unwrap();
        let fid = ws.file_id(&canon).expect("file indexed");
        let names: Vec<&str> = ws.file(fid).symbols.iter().map(|s| s.name.as_str()).collect();
        assert!(names.contains(&"editor_ver"), "open dirty buffer must not be overwritten: {names:?}");
        assert!(!names.contains(&"disk_ver"), "disk version must not clobber open buffer: {names:?}");
        let _ = std::fs::remove_dir_all(&dir);
    }
}
