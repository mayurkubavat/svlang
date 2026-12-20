//! Workspace preprocessor configuration, bounded eager indexing, lock-safe
//! background indexing (`svlang-index`), and on-demand subproject warming.
//!
//! # Locking & Race Prevention
//! Background threads read and parse files without holding the workspace write
//! lock, then acquire `ws.write()` and re-check `open.read()` before inserting
//! each [`FileIndex`] so stale disk contents never overwrite an open dirty
//! editor buffer. Tombstoned files are checked via [`Workspace::file_id`].

use std::path::{Path, PathBuf};
use std::sync::atomic::Ordering;
use std::time::{Duration, Instant};

use crate::index::FileIndex;
use crate::json::{obj, Json};
use crate::workspace::Workspace;

use super::{is_explicit_project_root, Server};

impl Server {
    pub(super) fn configure_workspace_preprocessor(&self, root: &Path, editor: &svlang_lint::EditorOptions) {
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

    pub(super) fn active_defines(&self) -> Vec<String> {
        self.linter
            .as_ref()
            .map(|l| {
                l.editor_options().defines.into_iter().map(|d| d.trim().to_string()).filter(|d| !d.is_empty()).collect()
            })
            .unwrap_or_default()
    }

    pub(super) fn current_status(&self) -> Json {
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

    pub(super) fn index_workspace(&mut self) {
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
                (initial_paths.into_iter().filter(|p| ws.file_id(p).is_none()).collect(), ws.preprocessor_options())
            };
            let built = Workspace::build_batch_with_options(&to_build, &opts);
            let (n, syms) = {
                let mut ws = self.ws.write().unwrap_or_else(|e| e.into_inner());
                let open = self.open.read().unwrap_or_else(|e| e.into_inner());
                for r in &eager_roots {
                    ws.mark_warmed(r.clone());
                }
                let safe_built: Vec<FileIndex> = built.into_iter().filter(|idx| !open.contains(&idx.path)).collect();
                let n = ws.insert_batch(safe_built);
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

    pub(super) fn spawn_background_index(&mut self, roots: Vec<PathBuf>, exclude: Vec<String>, t0: Instant) {
        self.indexing.store(true, Ordering::SeqCst);
        self.notify("svlang/status", obj(vec![("state", "indexing".into())]));

        let ws_arc = self.ws.clone();
        let open_arc = self.open.clone();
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
                    let open = open_arc.read().unwrap_or_else(|e| e.into_inner());
                    (
                        chunk.iter().filter(|p| !open.contains(*p) && ws.file_id(p).is_none()).cloned().collect(),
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
                let open = open_arc.read().unwrap_or_else(|e| e.into_inner());
                let safe_built: Vec<FileIndex> = built.into_iter().filter(|idx| !open.contains(&idx.path)).collect();
                inserted_total += ws.insert_batch(safe_built);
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
    pub(super) fn warm_subproject_async(&mut self, path: &Path) {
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
                (quick.into_iter().filter(|p| ws.file_id(p).is_none()).collect(), ws.preprocessor_options())
            };
            let built = Workspace::build_batch_with_options(&missing, &opts);
            {
                let mut ws = self.ws.write().unwrap_or_else(|e| e.into_inner());
                let open = self.open.read().unwrap_or_else(|e| e.into_inner());
                ws.mark_warmed(sub_root);
                let safe_built: Vec<FileIndex> = built.into_iter().filter(|idx| !open.contains(&idx.path)).collect();
                ws.insert_batch(safe_built);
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
    pub(super) fn ensure_file(&self, path: &Path) -> Option<usize> {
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
                cand.into_iter().filter(|p| p != path && ws.file_id(p).is_none()).collect()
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
}
