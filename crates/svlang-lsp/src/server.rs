//! The LSP side: message framing on stdio, document sync, and the
//! requests (symbols, definition, references, hover, completion).

use std::collections::{HashMap, HashSet};
use std::io::{BufRead, Write};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, RwLock};
use std::time::{Duration, Instant};

use crate::index::{FileIndex, SymKind, Symbol};
use crate::json::{self, obj, Json};
use crate::text::{path_to_uri, uri_to_path, word_at};
use crate::workspace::{chain_before, chain_sep, Sep, SymRef, Workspace};

pub struct Server {
    pub ws: Arc<RwLock<Workspace>>,
    roots: Vec<PathBuf>,
    libraries: Vec<PathBuf>,
    exclude: Vec<String>,
    open: HashSet<PathBuf>,
    open_filelists: HashMap<PathBuf, (String, String)>,
    open_collaterals: HashMap<PathBuf, (String, crate::collaterals::CollateralKind, String)>,
    collateral_files: Arc<RwLock<Vec<(PathBuf, crate::collaterals::CollateralKind)>>>,
    code_lens_enabled: bool,
    shutdown: bool,
    indexing: Arc<AtomicBool>,
    cancel_index: Arc<AtomicBool>,
    out: crate::lint::Out,
    /// Diagnostics and quick fixes; None when the editor turned them off.
    linter: Option<crate::lint::Linter>,
}

/// Reads one `Content-Length` framed message; None at end of input.
pub fn read_message(r: &mut impl BufRead) -> Option<String> {
    let mut len: Option<usize> = None;
    loop {
        let mut line = String::new();
        if r.read_line(&mut line).ok()? == 0 {
            return None;
        }
        let line = line.trim_end();
        if line.is_empty() {
            if len.is_some() {
                break;
            }
            continue;
        }
        if let Some(v) = line.strip_prefix("Content-Length:") {
            len = v.trim().parse().ok();
        }
    }
    let mut buf = vec![0u8; len?];
    r.read_exact(&mut buf).ok()?;
    Some(String::from_utf8_lossy(&buf).into_owned())
}

impl Server {
    pub fn new(out: Box<dyn Write + Send>) -> Self {
        Server {
            ws: Arc::new(RwLock::new(Workspace::default())),
            roots: Vec::new(),
            libraries: Vec::new(),
            exclude: Vec::new(),
            open: HashSet::new(),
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

    fn send(&mut self, msg: Json) {
        crate::lint::send(&self.out, &msg);
    }

    fn reply(&mut self, id: &Json, result: Json) {
        self.send(obj(vec![("jsonrpc", "2.0".into()), ("id", id.clone()), ("result", result)]));
    }

    fn notify(&mut self, method: &str, params: Json) {
        self.send(obj(vec![("jsonrpc", "2.0".into()), ("method", method.into()), ("params", params)]));
    }

    fn log(&mut self, msg: &str) {
        self.notify("window/logMessage", obj(vec![("type", 4u32.into()), ("message", msg.into())]));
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
                self.open.insert(path.clone());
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
                self.open.remove(&path);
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
                for ch in p.get("changes").as_arr() {
                    let Some(uri) = ch.get("uri").as_str() else {
                        continue;
                    };
                    let path = uri_to_path(uri);
                    if crate::links::is_filelist_path(&path) {
                        continue;
                    }
                    if self.open.contains(&path) {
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

    fn collateral_for_path(&self, path: &Path) -> Option<(crate::collaterals::CollateralKind, String)> {
        if let Some((_, kind, txt)) = self.open_collaterals.get(path) {
            return Some((*kind, txt.clone()));
        }
        let kind = crate::collaterals::classify_collateral(path, None)?;
        let txt = std::fs::read_to_string(path).ok()?;
        Some((kind, txt))
    }

    fn configure_workspace_preprocessor(&self, root: &Path, editor: &svlang_lint::EditorOptions) {
        let mut args: Vec<String> = Vec::new();
        let editor_first = editor.config_preference.eq_ignore_ascii_case("editorFirst");
        let mut allow_auto_discover = true;

        // 1. Pull compile args from repository `.svlang/project.json` (or legacy `.svlang-lint/*`) when present.
        if !editor_first || editor.filelists.is_empty() {
            let repo_cfg = svlang_lint::project::NAMES
                .iter()
                .map(|rel| root.join(rel))
                .find(|p| p.is_file())
                .or_else(|| editor.config_path.clone().filter(|p| p.is_file()));
            if let Some(cfg_file) = repo_cfg {
                if let Ok(cfg) = svlang_lint::project::Config::load(&cfg_file) {
                    allow_auto_discover = cfg.auto_discover;
                    if let Some(t) = cfg.active_target(editor.target.as_deref()) {
                        args.extend(t.compile_args.clone());
                    } else {
                        args.extend(cfg.compile_args);
                    }
                }
            }
        }

        // 2. Layer explicit editor `filelists`, `includeDirs`, and `defines`.
        for fl in &editor.filelists {
            let p = Path::new(fl);
            let resolved = if p.is_relative() { root.join(p) } else { p.to_path_buf() };
            if resolved.is_file() {
                args.push("-F".to_string());
                args.push(resolved.display().to_string());
            }
        }
        for inc in &editor.include_dirs {
            let p = Path::new(inc);
            let resolved = if p.is_relative() { root.join(p) } else { p.to_path_buf() };
            args.push(format!("+incdir+{}", resolved.display()));
        }
        for def in &editor.defines {
            let d = def.trim();
            if !d.is_empty() {
                args.push(format!("+define+{d}"));
            }
        }

        // 3. Zero-config AutoProject fallback (skipped when a pre-configured `.svlang/project.json` sets `auto_discover: false`).
        let has_inc_or_fl = args.iter().any(|a| a == "-f" || a == "-F" || a.starts_with("+incdir+"));
        if allow_auto_discover && !has_inc_or_fl && root.is_dir() {
            let single_proj = is_explicit_project_root(root) || {
                let roots_buf = [root.to_path_buf()];
                let (_, over_cap) = Workspace::collect_paths_lockfree(
                    &roots_buf,
                    &self.exclude,
                    1_500,
                    Some(Instant::now() + Duration::from_millis(30)),
                );
                !over_cap
            };
            if single_proj {
                let disc = svlang_lint::init::discover(root, &[]);
                if let Some(t) = editor.target.as_deref().and_then(|req| disc.target_named(req)) {
                    for inc_rel in &t.include_dirs_rel {
                        let p = disc.resolve_path(inc_rel);
                        if p.is_dir() {
                            args.push(format!("+incdir+{}", p.display()));
                        }
                    }
                    for def in &t.defines {
                        if !editor.defines.iter().any(|ed| ed.trim() == def) {
                            args.push(format!("+define+{def}"));
                        }
                    }
                } else {
                    for inc in disc.include_dir_paths() {
                        args.push(format!("+incdir+{}", inc.display()));
                    }
                    for def in disc.effective_defines() {
                        if !editor.defines.iter().any(|ed| ed.trim() == def) {
                            args.push(format!("+define+{def}"));
                        }
                    }
                }
            }
        }

        let mut ws = self.ws.write().unwrap_or_else(|e| e.into_inner());
        if args.is_empty() {
            ws.configure_preprocessor(Vec::new(), Vec::new());
        } else {
            ws.configure_from_args(&args, root);
        }
    }

    fn active_defines(&self) -> Vec<String> {
        self.linter
            .as_ref()
            .map(|l| {
                l.editor_options().defines.into_iter().map(|d| d.trim().to_string()).filter(|d| !d.is_empty()).collect()
            })
            .unwrap_or_default()
    }

    fn current_status(&self) -> Json {
        let (files, symbols) = {
            let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
            let files = ws.files.iter().flatten().count();
            let symbols: usize = ws.files.iter().flatten().map(|f| f.symbols.len()).sum();
            (files, symbols)
        };
        let mut st = match &self.linter {
            Some(l) => l.status(),
            None => crate::lint::LintStatus::default(),
        };
        if self.indexing.load(Ordering::Relaxed) {
            st.state = "indexing".into();
        }
        st.to_json(Some((files, symbols)))
    }

    fn index_workspace(&mut self) {
        let t0 = Instant::now();
        let exclude = self.exclude.clone();

        // Partition roots: locked pre-configured `.svlang/project.json` roots (`auto_discover: false`),
        // auto-discoverable project roots (`.git` / `.svlang-lint` / `auto_discover: true`),
        // and multi-repo umbrella parent folders (e.g. `~/Silicon`).
        let mut eager_roots: Vec<PathBuf> = self.libraries.clone();
        let mut scan_collateral_roots: Vec<PathBuf> = Vec::new();
        let mut locked_sv_paths: Vec<PathBuf> = Vec::new();
        let mut configured_collaterals: Vec<(PathBuf, crate::collaterals::CollateralKind)> = Vec::new();
        let mut umbrella_roots: Vec<PathBuf> = Vec::new();

        for r in &self.roots {
            let loaded_cfg = svlang_lint::project::NAMES
                .iter()
                .map(|rel| r.join(rel))
                .find(|p| p.is_file())
                .and_then(|p| svlang_lint::project::Config::load(&p).ok());
            if let Some(cfg) = loaded_cfg.filter(|c| !c.auto_discover) {
                // Locked pre-configured `.svlang/project.json`: index ONLY configured sources, filelists,
                // include_dirs, and declared collaterals (never walk unreferenced directories on disk!).
                let mut all_args = cfg.compile_args.clone();
                for t in &cfg.targets {
                    all_args.extend(t.compile_args.iter().cloned());
                }
                let fl = svlang::source::FileList::read_args(
                    &all_args,
                    r,
                    svlang::source::Dialect::Any,
                    &svlang::source::ProcessEnv,
                );
                for s in &fl.sources {
                    if !locked_sv_paths.contains(&s.value) {
                        locked_sv_paths.push(s.value.clone());
                    }
                }
                let inc_dirs = fl.include_dir_paths();
                if !inc_dirs.is_empty() {
                    let (inc_svs, _) = Workspace::collect_paths_lockfree(&inc_dirs, &exclude, 5_000, None);
                    for p in inc_svs {
                        if !locked_sv_paths.contains(&p) {
                            locked_sv_paths.push(p);
                        }
                    }
                }
                for rel_rdl in &cfg.collaterals_rdl {
                    let p = r.join(rel_rdl);
                    if p.is_file() {
                        configured_collaterals.push((p, crate::collaterals::CollateralKind::SystemRdl));
                    }
                }
                for rel_ipx in &cfg.collaterals_ipxact {
                    let p = r.join(rel_ipx);
                    if p.is_file() {
                        configured_collaterals.push((p, crate::collaterals::CollateralKind::IpXact));
                    }
                }
                self.ws.write().unwrap_or_else(|e| e.into_inner()).mark_warmed(r.clone());
            } else if is_explicit_project_root(r) {
                eager_roots.push(r.clone());
                scan_collateral_roots.push(r.clone());
            } else {
                umbrella_roots.push(r.clone());
            }
        }

        // For non-git workspace folders: if total SV files <= 1,500, treat as a normal single project
        // and index eagerly; if > 1,500 (multi-repo parent directory), index subprojects on demand as
        // files are opened or navigated so unrelated clones don't burn CPU/RAM or pollute symbols.
        for u in umbrella_roots {
            let (probe, over_cap) = Workspace::collect_paths_lockfree(
                std::slice::from_ref(&u),
                &exclude,
                1_500,
                Some(Instant::now() + Duration::from_millis(40)),
            );
            if !over_cap {
                eager_roots.push(u.clone());
                scan_collateral_roots.push(u);
            } else {
                let _ = probe;
                let msg = format!(
                    "svlang: multi-repo parent workspace detected at {}; indexing subprojects on demand",
                    u.display()
                );
                eprintln!("[{}]", msg);
                self.log(&msg);
            }
        }

        if !scan_collateral_roots.is_empty() {
            configured_collaterals.extend(crate::collaterals::collect_rdl_ipxact_files(
                &scan_collateral_roots,
                &exclude,
                250,
            ));
        }
        *self.collateral_files.write().unwrap_or_else(|e| e.into_inner()) = configured_collaterals;

        if eager_roots.is_empty() && locked_sv_paths.is_empty() {
            let status = self.current_status();
            self.notify("svlang/status", status);
            return;
        }

        // Fast bounded scan (<= 300 files, <= 30 ms): finishes small/medium single-IP repos
        // deterministically in a single step while never blocking large workspaces.
        let (mut initial_paths, truncated) = if eager_roots.is_empty() {
            (Vec::new(), false)
        } else {
            Workspace::collect_paths_lockfree(
                &eager_roots,
                &exclude,
                300,
                Some(Instant::now() + Duration::from_millis(30)),
            )
        };
        for lp in locked_sv_paths {
            if !initial_paths.contains(&lp) {
                initial_paths.push(lp);
            }
        }

        if !truncated {
            let (to_build, opts): (Vec<PathBuf>, svlang::syntax::Options) = {
                let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
                (initial_paths.into_iter().filter(|p| !ws.by_path.contains_key(p)).collect(), ws.preprocessor_options())
            };
            let built = Workspace::build_batch_with_options(&to_build, &opts);
            let (n, syms) = {
                let mut ws = self.ws.write().unwrap_or_else(|e| e.into_inner());
                for r in &eager_roots {
                    ws.mark_warmed(r.clone());
                }
                let n = ws.insert_batch(built);
                let syms: usize = ws.globals.values().map(|v| v.len()).sum();
                (n, syms)
            };
            let msg = format!("svlang: indexed {} files ({} symbols) in {} ms", n, syms, t0.elapsed().as_millis());
            eprintln!("[{}]", msg);
            self.log(&msg);
            let status = self.current_status();
            self.notify("svlang/status", status);
            return;
        }

        self.spawn_background_index(eager_roots, exclude, t0);
    }

    fn spawn_background_index(&mut self, roots: Vec<PathBuf>, exclude: Vec<String>, t0: Instant) {
        self.indexing.store(true, Ordering::SeqCst);
        self.notify("svlang/status", obj(vec![("state", "indexing".into())]));

        let ws_arc = self.ws.clone();
        let indexing_flag = self.indexing.clone();
        let cancel_flag = self.cancel_index.clone();
        let out_arc = self.out.clone();
        let status_handle = self.linter.as_ref().map(|l| l.status_handle());

        let _ = std::thread::Builder::new().name("svlang-index".into()).spawn(move || {
            let (all_paths, _) = Workspace::collect_paths_lockfree(&roots, &exclude, 50_000, None);
            let mut inserted_total = 0usize;
            for chunk in all_paths.chunks(250) {
                if cancel_flag.load(Ordering::Relaxed) {
                    break;
                }
                let (missing, opts): (Vec<PathBuf>, svlang::syntax::Options) = {
                    let ws = ws_arc.read().unwrap_or_else(|e| e.into_inner());
                    (
                        chunk.iter().filter(|p| !ws.by_path.contains_key(*p)).cloned().collect(),
                        ws.preprocessor_options(),
                    )
                };
                if missing.is_empty() {
                    continue;
                }
                let built = Workspace::build_batch_with_options(&missing, &opts);
                if cancel_flag.load(Ordering::Relaxed) {
                    break;
                }
                let mut ws = ws_arc.write().unwrap_or_else(|e| e.into_inner());
                inserted_total += ws.insert_batch(built);
            }
            {
                let mut ws = ws_arc.write().unwrap_or_else(|e| e.into_inner());
                for r in roots {
                    ws.mark_warmed(r);
                }
            }
            indexing_flag.store(false, Ordering::SeqCst);
            if cancel_flag.load(Ordering::Relaxed) {
                return;
            }
            let (files, symbols, global_syms) = {
                let ws = ws_arc.read().unwrap_or_else(|e| e.into_inner());
                let files = ws.files.iter().flatten().count();
                let symbols: usize = ws.files.iter().flatten().map(|f| f.symbols.len()).sum();
                let global_syms: usize = ws.globals.values().map(|v| v.len()).sum();
                (files, symbols, global_syms)
            };
            let msg = format!(
                "svlang: indexed {} files ({} symbols) in {} ms",
                inserted_total,
                global_syms,
                t0.elapsed().as_millis()
            );
            eprintln!("[{}]", msg);
            crate::lint::send(
                &out_arc,
                &obj(vec![
                    ("jsonrpc", "2.0".into()),
                    ("method", "window/logMessage".into()),
                    ("params", obj(vec![("type", 4u32.into()), ("message", msg.into())])),
                ]),
            );
            let st = status_handle.map(|h| h.snapshot()).unwrap_or_default();
            crate::lint::send(
                &out_arc,
                &obj(vec![
                    ("jsonrpc", "2.0".into()),
                    ("method", "svlang/status".into()),
                    ("params", st.to_json(Some((files, symbols)))),
                ]),
            );
        });
    }

    /// Returns an unwarmed subproject root to index on demand for `path`, or `None` if
    /// `path` already sits inside an indexed workspace/subproject tree.
    fn unwarmed_subproject_for(&self, path: &Path) -> Option<PathBuf> {
        let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
        let enclosing_wr = self.roots.iter().find(|wr| path.starts_with(wr));

        let in_skipped_under = |base: &Path| -> bool {
            path.strip_prefix(base).ok().is_some_and(|rel| {
                rel.parent()
                    .into_iter()
                    .flat_map(|p| p.components())
                    .any(|c| c.as_os_str().to_str().is_some_and(crate::workspace::is_skipped_dir_name))
            })
        };

        if let Some(wr) = enclosing_wr {
            if ws.is_warmed(wr) && !in_skipped_under(wr) {
                return None;
            }
        }

        let cand = if let Some(proj) = ws.project_root_for_path(path) {
            let within_ws = enclosing_wr.is_none_or(|wr| proj.starts_with(wr));
            if within_ws && !in_skipped_under(&proj) {
                Some(proj)
            } else {
                None
            }
        } else {
            None
        }
        .or_else(|| {
            let p1 = path.parent()?;
            if let Some(p2) = p1.parent() {
                if enclosing_wr.is_none_or(|wr| p2 != wr && p2.starts_with(wr)) {
                    return Some(p2.to_path_buf());
                }
            }
            if enclosing_wr.is_none_or(|wr| p1 != wr && p1.starts_with(wr)) {
                return Some(p1.to_path_buf());
            }
            None
        })?;

        (!ws.is_warmed(&cand)).then_some(cand)
    }

    /// Indexes the enclosing subproject of `path` when opened inside an unindexed
    /// multi-repo parent workspace.
    fn warm_subproject_async(&mut self, path: &Path) {
        let Some(sub_root) = self.unwarmed_subproject_for(path) else {
            return;
        };
        let exclude = self.exclude.clone();
        let (quick, truncated) = Workspace::collect_paths_lockfree(
            std::slice::from_ref(&sub_root),
            &exclude,
            200,
            Some(Instant::now() + Duration::from_millis(20)),
        );
        if !truncated {
            let (missing, opts): (Vec<PathBuf>, svlang::syntax::Options) = {
                let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
                (quick.into_iter().filter(|p| !ws.by_path.contains_key(p)).collect(), ws.preprocessor_options())
            };
            let built = Workspace::build_batch_with_options(&missing, &opts);
            {
                let mut ws = self.ws.write().unwrap_or_else(|e| e.into_inner());
                ws.mark_warmed(sub_root);
                ws.insert_batch(built);
            }
            let status = self.current_status();
            self.notify("svlang/status", status);
        } else {
            self.ws.write().unwrap_or_else(|e| e.into_inner()).mark_warmed(sub_root.clone());
            self.spawn_background_index(vec![sub_root], exclude, Instant::now());
        }
    }

    /// Ensures `path` is indexed, and warms up to 200 sibling/subproject files on demand
    /// when `path`'s enclosing subproject hasn't been indexed yet.
    fn ensure_file(&self, path: &Path) -> Option<usize> {
        let warm_root = self.unwarmed_subproject_for(path);
        if warm_root.is_none() {
            let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
            if let Some(f) = ws.file_id(path) {
                return Some(f);
            }
        }

        let mut to_insert: Vec<FileIndex> = Vec::new();
        let (need_main, opts) = {
            let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
            (ws.file_id(path).is_none(), ws.preprocessor_options())
        };
        if need_main {
            let t = std::fs::read_to_string(path).ok()?;
            to_insert.push(FileIndex::build_with_options(path, t, opts.clone()));
        }

        if let Some(ref wroot) = warm_root {
            let (cand, _) = Workspace::collect_paths_lockfree(
                std::slice::from_ref(wroot),
                &self.exclude,
                200,
                Some(Instant::now() + Duration::from_millis(25)),
            );
            let missing: Vec<PathBuf> = {
                let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
                cand.into_iter().filter(|p| p != path && !ws.by_path.contains_key(p)).collect()
            };
            to_insert.extend(Workspace::build_batch_with_options(&missing, &opts));
        }

        let mut ws = self.ws.write().unwrap_or_else(|e| e.into_inner());
        if let Some(wroot) = warm_root {
            ws.mark_warmed(wroot);
        }
        ws.insert_batch(to_insert);
        ws.file_id(path)
    }

    /// The file and byte offset of a TextDocumentPositionParams.
    fn at(&self, p: &Json) -> Option<(usize, u32)> {
        let path = uri_to_path(p.at(&["textDocument", "uri"]).as_str()?);
        let f = self.ensure_file(&path)?;
        let line = p.at(&["position", "line"]).as_u32()?;
        let col = p.at(&["position", "character"]).as_u32()?;
        let ws = self.ws.read().unwrap_or_else(|e| e.into_inner());
        Some((f, ws.file(f).offset(line, col)))
    }

    fn document_symbols(&self, p: &Json) -> Json {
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

    fn workspace_symbols(&self, p: &Json) -> Json {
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

    fn definition(&self, p: &Json) -> Json {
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

    fn type_definition(&self, p: &Json) -> Json {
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
    fn references(&self, p: &Json) -> Json {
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

    fn highlights(&self, p: &Json) -> Json {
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

    fn hover(&self, p: &Json) -> Json {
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
    fn expand_macro_rpc(&self, p: &Json) -> Json {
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

    fn completion(&self, p: &Json) -> Json {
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

fn range_in(ws: &Workspace, f: usize, a: u32, b: u32) -> Json {
    let file = ws.file(f);
    let (l0, c0) = file.position(a);
    let (l1, c1) = file.position(b);
    obj(vec![
        ("start", obj(vec![("line", l0.into()), ("character", c0.into())])),
        ("end", obj(vec![("line", l1.into()), ("character", c1.into())])),
    ])
}

fn location_in(ws: &Workspace, r: SymRef) -> Json {
    let s = ws.sym(r);
    obj(vec![("uri", path_to_uri(&ws.file(r.0).path).into()), ("range", range_in(ws, r.0, s.sel_start, s.sel_end))])
}

fn is_explicit_project_root(dir: &Path) -> bool {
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

/// Subsequence match of a lowercase query; lower scores are better.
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

#[cfg(test)]
mod tests {
    use super::*;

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
}
