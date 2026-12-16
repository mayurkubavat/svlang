//! A project as an editor or a host program sees it: its configuration
//! loaded once, and checked again whenever the sources change.
//!
//! ```no_run
//! let ws = svlang_lint::Workspace::open(std::path::Path::new("."))?;
//! let checked = ws.check(&[])?;
//! for f in &checked.findings {
//!     let (file, line, col) = f.position_in(&checked.files);
//!     println!("{file}:{line}:{col}: {} {}", f.rule, f.message);
//! }
//! # Ok::<(), String>(())
//! ```
//!
//! The findings are the ones the command line reports for the project:
//! the same rule selection, configuration, waivers and baseline. Text set
//! with [`svlang::syntax::overlay`] stands in for files on disk, so a language
//! server checks what is in the editor.

use crate::{project, suppress, Finding, Session};
use std::collections::HashSet;
use std::path::{Path, PathBuf};

/// Editor-supplied configuration overrides (from VS Code / LSP settings).
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct EditorOptions {
    /// Explicit fallback or override config file path (`svlang.lint.configPath`).
    pub config_path: Option<PathBuf>,
    /// `"filesystemFirst"` (default: repo config wins) or `"editorFirst"` (editor settings win).
    pub config_preference: String,
    /// Only run automatic lint when a repo config file exists (`svlang.lint.requireConfig`).
    pub require_config: bool,
    /// Keep IEEE 1800 syntax & semantic compiler checks (`CMP-ERR-001`) active when automatic linting is `off`.
    pub syntax_diagnostics: bool,
    /// Default/override rule preset (`svlang.lint.preset`).
    pub preset: Option<String>,
    /// Explicit rule IDs/names to enable (`svlang.lint.select`).
    pub select: Vec<String>,
    /// Explicit rule IDs/names to silence (`svlang.lint.ignore`).
    pub ignore: Vec<String>,
    /// Extra `.f` filelists (`svlang.compile.filelists`).
    pub filelists: Vec<String>,
    /// Extra preprocessor defines `"NAME"` or `"NAME=VAL"` (`svlang.compile.defines`).
    pub defines: Vec<String>,
    /// Extra `+incdir+` include directories (`svlang.compile.includeDirs`).
    pub include_dirs: Vec<String>,
    /// Optional active build/verification target (`"rtl"`, `"dv"`, `"dv:<tb>"`, `"fpv"`).
    pub target: Option<String>,
}

/// A project folder with its configuration, waivers and baseline.
pub struct Workspace {
    root: PathBuf,
    config: Option<project::Config>,
    has_repo_config: bool,
    extra_args: Vec<String>,
    ignored: HashSet<String>,
    suppress: suppress::Suppress,
    session: Session,
    keep: HashSet<&'static str>,
    auto_discovery: Option<crate::init::Discovery>,
    include_index: Option<svlang::source::owners::IncludeIndex>,
    target: Option<String>,
    /// What loading the configuration and the waivers warned about.
    pub warnings: Vec<String>,
}

/// The result of [`Workspace::check`].
#[derive(Default)]
pub struct Checked {
    /// The file table the findings' locations index.
    pub files: Vec<String>,
    /// What is left after the configuration, waivers and baseline.
    pub findings: Vec<Finding>,
    /// How many findings waivers and the baseline took out.
    pub waived: usize,
}

/// Merge isolated compilations while preserving the file IDs for each finding.
#[derive(Default)]
struct CheckedBatches {
    out: Checked,
    file_map: std::collections::HashMap<PathBuf, u32>,
    seen_keys: HashSet<(String, u32, u32, &'static str)>,
}

impl CheckedBatches {
    fn add(&mut self, batch: Checked, trees: &[svlang::syntax::Tree]) {
        let Checked { files, findings, waived } = batch;
        self.out.waived += waived;
        if self.out.files.is_empty() {
            self.out.files.push(String::new());
        }
        // Include clean sources and headers even if the selected rules never
        // requested a location in them. Shared files count once across targets.
        let mut intern = |path: &Path| {
            if path.as_os_str().is_empty() {
                return 0;
            }
            if let Some(&id) = self.file_map.get(path) {
                return id;
            }
            *self.file_map.entry(canonical(path)).or_insert_with(|| {
                let id = self.out.files.len() as u32;
                self.out.files.push(path.to_string_lossy().into_owned());
                id
            })
        };
        for path in trees.iter().flat_map(|t| &t.files) {
            intern(path);
        }
        let ids: Vec<_> = files.iter().map(|f| intern(Path::new(f))).collect();
        let remap = |id: u32| ids.get(id as usize).copied().unwrap_or_default();

        for mut f in findings {
            for loc in std::iter::once(&mut f.loc).chain(f.related.iter_mut().map(|(loc, _)| loc)) {
                loc.file = remap(loc.file);
                if let Some((ef, _)) = &mut loc.expansion {
                    *ef = remap(*ef);
                }
            }
            let (fname, line, col) = f.position_in(&self.out.files);
            if self.seen_keys.insert((fname.to_owned(), line, col, f.rule)) {
                self.out.findings.push(f);
            }
        }
    }
}

/// The project config in `root` or a folder above it.
fn find_config(root: &Path) -> Option<PathBuf> {
    // `find` looks from the folder of a source: any name in `root` does.
    let probe = root.join("x.sv");
    let abs = if probe.is_relative() { std::env::current_dir().ok()?.join(probe) } else { probe };
    let mut dir = abs.parent();
    while let Some(d) = dir {
        if let Some(f) = project::NAMES.iter().map(|n| d.join(n)).find(|f| f.is_file()) {
            return Some(f);
        }
        dir = d.parent();
    }
    None
}

/// `.svh`, `.vh` and the like: text meant to be included, not compiled.
fn is_header(p: &Path) -> bool {
    p.extension().and_then(|e| e.to_str()).is_some_and(|e| matches!(e, "svh" | "vh" | "h" | "inc" | "svi"))
}

fn canonical(p: &Path) -> PathBuf {
    std::fs::canonicalize(p).unwrap_or_else(|_| p.to_path_buf())
}

const MAX_AUTO_SOURCES: usize = 500;

fn inferred_rtl(disc: &crate::init::Discovery) -> Option<&crate::init::ProjectTarget> {
    let [target] = disc.targets.as_slice() else { return None };
    (target.kind == "rtl"
        && target.filelists_rel.is_empty()
        && (2..=MAX_AUTO_SOURCES).contains(&target.sources_rel.len()))
    .then_some(target)
}

/// Offer closed sources as library candidates so the compiler follows actual
/// instantiations, without compiling unrelated examples as additional tops.
fn add_rtl_candidates(disc: &crate::init::Discovery, roots: &HashSet<PathBuf>, args: &mut Vec<String>) {
    let Some(target) = inferred_rtl(disc) else { return };
    let candidates: Vec<_> = target.sources_rel.iter().map(|s| disc.resolve_path(s)).collect();
    if !roots.iter().all(|p| candidates.contains(p)) {
        return;
    }
    for path in candidates {
        if !roots.contains(&path) && path.is_file() {
            args.extend(["-v".into(), path.display().to_string()]);
        }
    }
}

impl Workspace {
    /// Opens the project of folder `root`: the config found there or above
    /// (none is fine), the waiver file and the baseline next to it.
    pub fn open(root: &Path) -> Result<Workspace, String> {
        Self::open_with_preset(root, None)
    }

    /// Like [`Self::open`], using `default_preset` when the project config does
    /// not specify a `"preset"` (e.g., an LSP client passing `initializationOptions.preset`).
    pub fn open_with_preset(root: &Path, default_preset: Option<&str>) -> Result<Workspace, String> {
        let ed = EditorOptions { preset: default_preset.map(String::from), ..Default::default() };
        Self::open_with_editor(root, &ed)
    }

    /// Opens `root` merging repository `.svlang-lint` config with `editor` settings
    /// according to `editor.config_preference` (`"filesystemFirst"` vs `"editorFirst"`).
    pub fn open_with_editor(root: &Path, editor: &EditorOptions) -> Result<Workspace, String> {
        let mut warnings = Vec::new();
        let editor_first = editor.config_preference.eq_ignore_ascii_case("editorFirst");
        let repo_cfg_file = find_config(root);
        let has_repo_config = repo_cfg_file.is_some();
        let explicit_cfg = editor.config_path.clone().filter(|p| p.is_file());
        let chosen_file = if editor_first { explicit_cfg.or(repo_cfg_file) } else { repo_cfg_file.or(explicit_cfg) };
        let config = match chosen_file {
            Some(file) => {
                let cfg = project::Config::load(&file)?;
                warnings.extend(cfg.warnings.iter().map(|w| format!("{}: {w}", file.display())));
                Some(cfg)
            }
            None => None,
        };
        let ws_root = if has_repo_config {
            config
                .as_ref()
                .map(|c| c.root.clone())
                .filter(|r| !r.as_os_str().is_empty())
                .unwrap_or_else(|| root.to_path_buf())
        } else {
            root.to_path_buf()
        };
        let suppress = suppress::Suppress::load_in(&ws_root, config.as_ref(), None, None, false)?;
        warnings.extend(suppress.warnings.iter().cloned());
        let mut session = Session::new();
        if let Some(c) = &config {
            session
                .set_options(&c.options)
                .set_str_options(&c.str_options)
                .set_list_options(&c.list_options)
                .set_style(&c.style)
                .set_naming(&c.naming);
        }

        let target_name = editor.target.as_deref().map(str::trim).filter(|s| !s.is_empty());
        let cfg_target_preset =
            config.as_ref().and_then(|c| c.active_target(target_name)).and_then(|t| t.preset.as_deref());
        let cfg_preset = cfg_target_preset.or_else(|| config.as_ref().and_then(|c| c.preset.as_deref()));
        let ed_preset = editor.preset.as_deref().filter(|s| !s.is_empty());
        let preset = if editor_first || !has_repo_config { ed_preset.or(cfg_preset) } else { cfg_preset.or(ed_preset) };
        let selected = crate::rule_selection(preset, false)?;
        let apply_editor_rules = editor_first || !has_repo_config;
        let sel_list: Vec<&str> = editor.select.iter().map(|s| s.trim()).filter(|s| !s.is_empty()).collect();
        let ign_set: HashSet<String> = if apply_editor_rules {
            editor.ignore.iter().map(|s| s.trim().to_string()).filter(|s| !s.is_empty()).collect()
        } else {
            HashSet::new()
        };
        let matches_any = |patterns: &[&str], id: &str, name: &str| {
            patterns.iter().any(|p| crate::rule_selector_matches(p, id, name))
        };
        let matches_ign = |id: &str, name: &str| ign_set.iter().any(|p| crate::rule_selector_matches(p, id, name));
        let matches_sel_or_sub = |id: &str, name: &str| {
            matches_any(&sel_list, id, name)
                || crate::sub_rules(id)
                    .iter()
                    .any(|s| matches_any(&sel_list, s.id, s.name) || matches_any(&sel_list, s.id, s.finding_name))
        };

        let keep = crate::rules()
            .into_iter()
            .filter(|r| {
                if apply_editor_rules && matches_ign(r.id, r.name) {
                    return false;
                }
                if apply_editor_rules
                    && !sel_list.is_empty()
                    && !editor_first
                    && editor.preset.is_none()
                    && config.is_none()
                {
                    return matches_sel_or_sub(r.id, r.name);
                }
                selected(r.id)
                    || config.as_ref().is_some_and(|c| c.selects(r.id, r.name))
                    || (apply_editor_rules && matches_sel_or_sub(r.id, r.name))
            })
            .map(|r| r.id)
            .collect();

        let mut extra_args = Vec::new();
        for inc in &editor.include_dirs {
            let p = Path::new(inc);
            let resolved = if p.is_relative() { ws_root.join(p) } else { p.to_path_buf() };
            extra_args.push(format!("+incdir+{}", resolved.display()));
        }
        for def in &editor.defines {
            let d = def.trim();
            if !d.is_empty() {
                extra_args.push(format!("+define+{d}"));
            }
        }
        if !has_repo_config || editor_first {
            for fl in &editor.filelists {
                let p = Path::new(fl);
                let resolved = if p.is_relative() { ws_root.join(p) } else { p.to_path_buf() };
                if resolved.is_file() {
                    extra_args.push("-F".to_string());
                    extra_args.push(resolved.display().to_string());
                }
            }
        }

        // Bounded workspace probe (<= 2,500 SV files within 40 ms): eagerly build AutoProject
        // discovery and reverse `include` ownership for single-IP/UVM repos while avoiding
        // full-disk crawls when an umbrella parent folder (`~/Silicon`) is opened.
        // Pre-configured `.svlang/project.json` has `auto_discover == false` by default, so no
        // auto-scan runs when a locked repo config exists beforehand.
        let allow_auto_discover = config.as_ref().map_or(!has_repo_config, |c| c.auto_discover);
        let eager_scan_ok = has_repo_config
            || ws_root.join(".git").exists()
            || bounded_sv_probe(&ws_root, 2_500, std::time::Duration::from_millis(40));

        let auto_discovery = if eager_scan_ok && allow_auto_discover && editor.filelists.is_empty() && ws_root.is_dir()
        {
            Some(crate::init::discover(&ws_root, &[]))
        } else {
            None
        };
        let include_index = if eager_scan_ok && ws_root.is_dir() {
            let inc_dirs = auto_discovery.as_ref().map(|d| d.include_dir_paths()).unwrap_or_default();
            Some(svlang::source::owners::IncludeIndex::scan(std::slice::from_ref(&ws_root), &inc_dirs))
        } else {
            None
        };

        Ok(Workspace {
            root: ws_root,
            config,
            has_repo_config,
            extra_args,
            ignored: ign_set,
            suppress,
            session,
            keep,
            auto_discovery,
            include_index,
            target: target_name.map(String::from),
            warnings,
        })
    }

    /// True when a repository config file (`.svlang-lint/config.py`, etc.) was discovered in or above `root`.
    pub fn has_repo_config(&self) -> bool {
        self.has_repo_config
    }

    /// Auto-discovered project layout when running in zero-config `AutoProject` mode.
    pub fn discovery(&self) -> Option<&crate::init::Discovery> {
        self.auto_discovery.as_ref()
    }

    /// Reverse `` `include `` header-to-owner index for this workspace, if available.
    pub fn include_index(&self) -> Option<&svlang::source::owners::IncludeIndex> {
        self.include_index.as_ref()
    }

    /// The project's folder (the config's, when there is one).
    pub fn root(&self) -> &Path {
        &self.root
    }

    /// The config file in use.
    pub fn config_file(&self) -> Option<&Path> {
        self.config.as_ref().map(|c| c.file.as_path())
    }

    /// Effective compile arguments for the active target (explicit config + editor args,
    /// falling back to `AutoProject` discovery when unconfigured or `auto_discover == true`).
    pub fn compile_args_resolved(&self) -> Vec<String> {
        let mut combined: Vec<String> = if let Some(c) = &self.config {
            if let Some(t) = c.active_target(self.target.as_deref()) {
                t.compile_args.clone()
            } else {
                c.compile_args.clone()
            }
        } else {
            Vec::new()
        };
        combined.extend(self.extra_args.iter().cloned());
        let allow_auto = self.config.as_ref().map_or(!self.has_repo_config, |c| c.auto_discover);
        let cwd = std::env::current_dir().unwrap_or_else(|_| self.root.clone());
        let list = svlang::source::FileList::read_args(
            &combined,
            &cwd,
            svlang::source::Dialect::Any,
            &svlang::source::ProcessEnv,
        );
        if list.sources.is_empty() && !list.has_errors() && allow_auto {
            let disc = self.auto_discovery.clone().unwrap_or_else(|| crate::init::discover(&self.root, &[]));
            let mut auto_args = if let Some(t) = disc.active_target(self.target.as_deref()) {
                disc.compile_args_for_target(t)
            } else {
                disc.compile_args()
            };
            auto_args.extend(self.extra_args.iter().cloned());
            return auto_args;
        }
        combined
    }

    /// Returns the name of the currently active target, if any.
    pub fn active_target_name(&self) -> Option<String> {
        if let Some(c) = &self.config {
            if let Some(t) = c.active_target(self.target.as_deref()) {
                return Some(t.name.clone());
            }
        }
        if let Some(d) = &self.auto_discovery {
            if let Some(t) = d.active_target(self.target.as_deref()) {
                return Some(t.name.clone());
            }
        }
        None
    }

    /// Lints the entire configured or auto-discovered project (all project sources,
    /// not only open editor buffers).
    pub fn check_all_project(&self) -> Result<Checked, String> {
        self.run_project_check(true, None)
    }

    /// Lints all selected targets with a one-off preset, keeping target isolation,
    /// excludes, waivers and the baseline without changing the editor's settings.
    pub fn check_all_project_with_preset(&self, preset: &str) -> Result<Checked, String> {
        self.run_project_check(true, Some(preset))
    }

    /// Runs a full project lint check (applying config and waivers, ignoring any old baseline)
    /// and writes a v2.0 FNV-1a fingerprint baseline to `baseline_path`.
    /// Returns the number of findings recorded in the baseline.
    pub fn write_baseline(&self, baseline_path: &Path) -> Result<usize, String> {
        let checked = self.run_project_check(false, None)?;
        // Never baseline compiler syntax/semantic errors (`CMP-ERR-001` / `SVL-WVR-002`).
        let baselineable: Vec<Finding> = checked
            .findings
            .into_iter()
            .filter(|f| !matches!(f.rule, "CMP-ERR-001" | "CMP-ERR-002" | "SVL-WVR-002"))
            .collect();
        self.suppress.save_baseline(baseline_path, &baselineable, &checked.files)?;
        Ok(baselineable.len())
    }

    fn run_project_check(&self, apply_baseline: bool, preset: Option<&str>) -> Result<Checked, String> {
        let audit = preset.map(|p| crate::rule_selection(Some(p), false)).transpose()?;
        // When no single target is pinned and the project declares (or auto-discovers) multiple
        // distinct targets (e.g. `rtl`, `dv:dma_tb`, `dv:pcie_tb`), lint each target in its own
        // isolated compilation unit so separate testbenches with identically named `tb_top` or
        // `tb_defs.svh` never collide, then merge and deduplicate findings!
        let mut target_batches: Vec<(Vec<String>, Option<String>, Option<String>)> = Vec::new();
        if self.target.is_none() {
            if let Some(c) = &self.config {
                if c.targets.len() >= 2 {
                    for t in &c.targets {
                        let mut a = t.compile_args.clone();
                        a.extend(self.extra_args.iter().cloned());
                        target_batches.push((a, t.preset.clone(), Some(t.kind.clone())));
                    }
                }
            } else if let Some(disc) = &self.auto_discovery {
                if disc.targets.len() >= 2 {
                    for t in &disc.targets {
                        let mut a = disc.compile_args_for_target(t);
                        a.extend(self.extra_args.iter().cloned());
                        target_batches.push((a, Some(t.preset.clone()), Some(t.kind.clone())));
                    }
                }
            }
        }
        if target_batches.is_empty() {
            let kind = self
                .config
                .as_ref()
                .and_then(|c| c.active_target(self.target.as_deref()).map(|t| t.kind.clone()))
                .or_else(|| {
                    self.auto_discovery
                        .as_ref()
                        .and_then(|d| d.active_target(self.target.as_deref()).map(|t| t.kind.clone()))
                });
            target_batches.push((self.compile_args_resolved(), None, kind));
        }

        let cwd = std::env::current_dir().unwrap_or_else(|_| self.root.clone());
        let mut merged = CheckedBatches::default();

        for (args, batch_preset, batch_kind) in target_batches {
            let list = svlang::source::FileList::read_args(
                &args,
                &cwd,
                svlang::source::Dialect::Any,
                &svlang::source::ProcessEnv,
            );
            // Let the compiler report unreadable filelists even if they
            // contributed no sources. A partial scan cannot be called clean.
            if list.sources.is_empty() && !list.has_errors() {
                continue;
            }
            let trees = svlang::semantic::parse_args(&args).map_err(|e| e.to_string())?.0;
            if trees.is_empty() {
                continue;
            }
            let batch = batch_preset.as_deref().map(|p| crate::rule_selection(Some(p), false)).transpose()?;
            let select = audit.as_ref().or(batch.as_ref());
            let is_rtl_only = batch_kind.as_deref() == Some("rtl");

            let design = svlang_model::design_of(&trees, 0.0);
            self.session.reset_waivers();
            let (files, mut findings) = self.session.lint_all(&design, &trees, |id| {
                if is_rtl_only && id.starts_with("UVM-") {
                    return false;
                }
                match select {
                    Some(keep) => keep(id) && !self.ignored.iter().any(|p| crate::rule_selector_matches(p, id, "")),
                    None => self.keep.contains(id),
                }
            });
            if !self.ignored.is_empty() {
                findings.retain(|f| !self.ignored.iter().any(|p| crate::rule_selector_matches(p, f.rule, f.name)));
            }
            let inline = self.session.inline_waived();
            crate::fix::guard_macro_calls(&mut findings);
            let sources: Vec<PathBuf> = trees.iter().filter_map(|t| t.files.first().cloned()).collect();
            crate::library::Library::detect(&sources).hide(
                &mut findings,
                &files,
                self.config.as_ref().is_some_and(|c| c.reports_library_macros()),
            );
            if let Some(c) = &self.config {
                c.apply(&mut findings, &files);
            }
            let waived = if apply_baseline {
                inline + self.suppress.apply_in_session(&self.session, &mut findings, &files)
            } else {
                let waivers_only =
                    suppress::Suppress::load_in(&self.root, self.config.as_ref(), None, Some(""), false)?;
                inline + waivers_only.apply_in_session(&self.session, &mut findings, &files)
            };
            crate::expansions::name_macros(&mut findings, &files);
            merged.add(Checked { files, findings, waived }, &trees);
        }
        Ok(merged.out)
    }

    /// Appends (or deduplicates) an external waiver entry in `<root>/.svlang/waivers.json`
    /// (or `<root>/.svlang-lint/waivers.json` for legacy folders), returning `(waiver_file_path, total_waiver_entries)`.
    pub fn append_waiver(
        root: &Path,
        rule: &str,
        file_path: &Path,
        line: Option<u32>,
        reason: &str,
    ) -> Result<(PathBuf, usize), String> {
        let canon_root = canonical(root);
        let canon_file = canonical(file_path);
        let rel_path = canon_file.strip_prefix(&canon_root).unwrap_or(file_path).to_string_lossy().replace('\\', "/");
        let waiver_file = crate::project::resolve_collateral_file(root, "waivers.json");
        if let Some(dot_dir) = waiver_file.parent() {
            std::fs::create_dir_all(dot_dir).map_err(|e| format!("{}: {e}", dot_dir.display()))?;
        }
        let target_line = line.unwrap_or(0);

        let mut entries: Vec<crate::json::Json> = if waiver_file.is_file() {
            let txt = std::fs::read_to_string(&waiver_file).map_err(|e| format!("{}: {e}", waiver_file.display()))?;
            let parsed = crate::json::parse(&txt).map_err(|e| format!("{}: {e}", waiver_file.display()))?;
            match parsed {
                crate::json::Json::Arr(a) => a,
                crate::json::Json::Obj(_) => parsed.get("waivers").as_arr().to_vec(),
                _ => Vec::new(),
            }
        } else {
            Vec::new()
        };

        let already_exists = entries.iter().any(|w| {
            let r = w.get("rule").as_str().or(w.get("id").as_str()).unwrap_or("");
            let p = w.get("path").as_str().or(w.get("file").as_str()).unwrap_or("");
            let l = w.get("line").as_u32().unwrap_or(0);
            r == rule && p == rel_path && l == target_line
        });

        if !already_exists {
            let mut kv = vec![
                ("rule".to_string(), crate::json::Json::Str(rule.to_string())),
                ("path".to_string(), crate::json::Json::Str(rel_path)),
            ];
            if target_line > 0 {
                kv.push(("line".to_string(), crate::json::Json::Num(f64::from(target_line))));
            }
            let rsn = if reason.trim().is_empty() { "Waived in editor" } else { reason.trim() };
            kv.push(("reason".to_string(), crate::json::Json::Str(rsn.to_string())));
            entries.push(crate::json::Json::Obj(kv));
        }

        let esc = |s: &str| crate::json::Json::Str(s.to_string()).to_string();
        let mut out = String::from("{\n  \"waivers\": [\n");
        for (idx, w) in entries.iter().enumerate() {
            let r = w.get("rule").as_str().or(w.get("id").as_str()).unwrap_or("");
            let p = w.get("path").as_str().or(w.get("file").as_str()).unwrap_or("");
            let l = w.get("line").as_u32().unwrap_or(0);
            let rsn = w.get("reason").as_str().unwrap_or("Waived");
            let own = w.get("owner").as_str().unwrap_or("");
            let msg = w.get("message").as_str().unwrap_or("");
            let sev = w.get("severity").as_str().unwrap_or("");
            let comma = if idx + 1 < entries.len() { "," } else { "" };
            let mut fields = vec![format!("\"rule\": {}", esc(r)), format!("\"path\": {}", esc(p))];
            if l > 0 {
                fields.push(format!("\"line\": {l}"));
            }
            if !msg.is_empty() {
                fields.push(format!("\"message\": {}", esc(msg)));
            }
            if !sev.is_empty() {
                fields.push(format!("\"severity\": {}", esc(sev)));
            }
            if !own.is_empty() {
                fields.push(format!("\"owner\": {}", esc(own)));
            }
            fields.push(format!("\"reason\": {}", esc(rsn)));
            out.push_str(&format!("    {{ {} }}{comma}\n", fields.join(", ")));
        }
        out.push_str("  ]\n}\n");
        std::fs::write(&waiver_file, out).map_err(|e| format!("{}: {e}", waiver_file.display()))?;
        Ok((waiver_file, entries.len()))
    }

    /// Lints the project's sources, and each of `open` the project does not
    /// compile as a file of its own (every one of them when the config names
    /// no sources). Included headers (`.svh`, `.vh`, ...) are compiled inside
    /// their owning package/module root via `IncludeIndex`.
    pub fn check(&self, open: &[PathBuf]) -> Result<Checked, String> {
        self.check_inner(open, false)
    }

    /// Runs only IEEE 1800-2023 syntax and semantic compiler checks (`CMP-ERR-001`)
    /// without invoking static lint rules (used in Mode 1 when automatic linting is off).
    pub fn check_compiler_only(&self, open: &[PathBuf]) -> Result<Checked, String> {
        self.check_inner(open, true)
    }

    fn check_inner(&self, open: &[PathBuf], compiler_only: bool) -> Result<Checked, String> {
        // The first file determines the compilation target for a batch. Keep
        // sibling testbenches and unrelated scratch buffers in separate batches.
        if self.target.is_none() && open.len() > 1 {
            let mut groups = std::collections::BTreeMap::<_, Vec<PathBuf>>::new();
            for path in open {
                groups.entry(self.live_target(path)).or_default().push(path.clone());
            }
            if groups.len() > 1 {
                let mut merged = CheckedBatches::default();
                for paths in groups.values() {
                    merged.add(self.check_batch(paths, compiler_only)?, &[]);
                }
                return Ok(merged.out);
            }
        }
        self.check_batch(open, compiler_only)
    }

    fn live_target(&self, path: &Path) -> Option<&str> {
        if let Some(c) = &self.config {
            return c.target_for_file(path).map(|t| t.name.as_str());
        }
        let disc = self.auto_discovery.as_ref()?;
        if let Some(target) = inferred_rtl(disc) {
            // target_for_file falls back to the default even for a non-member.
            let owner = self.include_index.as_ref().and_then(|idx| idx.owners(path).into_iter().next());
            let root = canonical(owner.as_ref().map_or(path, |o| &o.root));
            return target.sources_rel.iter().any(|s| disc.resolve_path(s) == root).then_some(&target.name);
        }
        if disc.targets.iter().filter(|t| t.kind == "dv").count() >= 2 {
            return disc.target_for_file(path).map(|t| t.name.as_str());
        }
        None
    }

    fn check_batch(&self, open: &[PathBuf], compiler_only: bool) -> Result<Checked, String> {
        let mut combined_args: Vec<String> = if let Some(c) = &self.config {
            if let Some(t) = self
                .target
                .as_deref()
                .and_then(|req| c.target_named(req))
                .or_else(|| open.first().and_then(|p| c.target_for_file(p)))
                .or_else(|| c.active_target(None))
            {
                t.compile_args.clone()
            } else {
                c.compile_args.clone()
            }
        } else {
            Vec::new()
        };
        combined_args.extend(self.extra_args.iter().cloned());
        let cwd = std::env::current_dir().unwrap_or_default();
        let mut list = svlang::source::FileList::read_args(
            &combined_args,
            &cwd,
            svlang::source::Dialect::Any,
            &svlang::source::ProcessEnv,
        );

        // Zero-config AutoProject lookup: skipped automatically when a pre-configured `.svlang/project.json`
        // exists with `auto_discover == false`.
        let allow_auto = self.config.as_ref().map_or(!self.has_repo_config, |c| c.auto_discover);
        let on_demand_disc = if self.auto_discovery.is_none() && allow_auto && list.sources.is_empty() {
            open.first().map(|p| crate::init::discover(&svlang::source::owners::search_root(p), &[]))
        } else {
            None
        };
        let active_disc = self.auto_discovery.as_ref().or(on_demand_disc.as_ref());

        let on_demand_inc_idx = if self.include_index.is_none() && open.iter().any(|p| is_header(p)) {
            open.first().map(|p| {
                let sroot = svlang::source::owners::search_root(p);
                let inc_dirs = active_disc.map(|d| d.include_dir_paths()).unwrap_or_default();
                svlang::source::owners::IncludeIndex::scan(&[sroot], &inc_dirs)
            })
        } else {
            None
        };
        let active_inc_idx = self.include_index.as_ref().or(on_demand_inc_idx.as_ref());

        // Route open files to their matching discovered target when a target is pinned, when a single `.f`
        // filelist exists, or when multiple separate testbenches exist in one repo (preventing sibling TB header/top collisions!).
        let mut used_auto_filelist = false;
        let mut routed_auto_target: Option<&crate::init::ProjectTarget> = None;
        if allow_auto && list.sources.is_empty() {
            if let Some(disc) = active_disc {
                let dv_targets = disc.targets.iter().filter(|t| t.kind == "dv").count();
                let candidate_target = self.target.as_deref().and_then(|req| disc.target_named(req)).or_else(|| {
                    if dv_targets >= 2 {
                        open.first().and_then(|p| disc.target_for_file(p))
                    } else {
                        None
                    }
                });
                if let Some(t) = candidate_target {
                    let mut t_args = disc.compile_args_for_target(t);
                    t_args.extend(self.extra_args.iter().cloned());
                    let t_list = svlang::source::FileList::read_args(
                        &t_args,
                        &disc.root,
                        svlang::source::Dialect::Any,
                        &svlang::source::ProcessEnv,
                    );
                    if !t_list.has_errors() && !t_list.sources.is_empty() && t_list.sources.len() <= MAX_AUTO_SOURCES {
                        combined_args = t_args;
                        list = t_list;
                        used_auto_filelist = true;
                        routed_auto_target = Some(t);
                    }
                } else if disc.filelists_rel.len() == 1 {
                    let mut auto_args = disc.compile_args();
                    auto_args.extend(self.extra_args.iter().cloned());
                    let auto_list = svlang::source::FileList::read_args(
                        &auto_args,
                        &disc.root,
                        svlang::source::Dialect::Any,
                        &svlang::source::ProcessEnv,
                    );
                    if !auto_list.has_errors()
                        && !auto_list.sources.is_empty()
                        && auto_list.sources.len() <= MAX_AUTO_SOURCES
                    {
                        combined_args = auto_args;
                        list = auto_list;
                        used_auto_filelist = true;
                    }
                }
            }
        }

        let standalone_mode = !self.has_repo_config && !used_auto_filelist && list.sources.is_empty();

        // Include folders and defines, for files parsed on their own (scoped to routed target when multi-TB).
        let mut shared_inc_set: HashSet<PathBuf> = HashSet::new();
        let mut shared: Vec<String> = Vec::new();
        for d in &list.include_dirs {
            if shared_inc_set.insert(d.value.clone()) {
                shared.push(format!("+incdir+{}", d.value.display()));
            }
        }
        if let Some(disc) = active_disc {
            if let Some(rt) = routed_auto_target {
                for inc_rel in &rt.include_dirs_rel {
                    let inc = disc.resolve_path(inc_rel);
                    if inc.is_dir() && shared_inc_set.insert(inc.clone()) {
                        shared.push(format!("+incdir+{}", inc.display()));
                    }
                }
            } else {
                for inc in disc.include_dir_paths() {
                    if shared_inc_set.insert(inc.clone()) {
                        shared.push(format!("+incdir+{}", inc.display()));
                    }
                }
            }
        }
        let mut seen_defs: HashSet<String> = HashSet::new();
        for (n, v) in list.effective_defines() {
            let def = match v {
                Some(v) => format!("{n}={v}"),
                None => n,
            };
            if seen_defs.insert(def.clone()) {
                shared.push(format!("+define+{def}"));
            }
        }
        if let Some(disc) = active_disc {
            for def in disc.effective_defines() {
                if seen_defs.insert(def.clone()) {
                    shared.push(format!("+define+{def}"));
                }
            }
        }

        let mut trees = Vec::new();
        if !list.sources.is_empty() {
            trees = svlang::semantic::parse_args(&combined_args).map_err(|e| e.to_string())?.0;
        }
        let compiled: HashSet<PathBuf> = trees.iter().flat_map(|t| t.files.iter().map(|f| canonical(f))).collect();
        let mut seen = HashSet::new();
        let mut target_roots: Vec<PathBuf> = Vec::new();

        for p in open {
            let cp = canonical(p);
            if compiled.contains(&cp) {
                continue;
            }
            // Check whether `p` is an `include`d header (or unitless included `.sv` file) owned by a compile root.
            let owner = active_inc_idx.and_then(|idx| idx.owners(p).into_iter().next());
            if let Some(o) = owner {
                for inc_d in &o.include_dirs {
                    if shared_inc_set.insert(inc_d.clone()) {
                        shared.push(format!("+incdir+{}", inc_d.display()));
                    }
                }
                let croot = canonical(&o.root);
                if !compiled.contains(&croot) && seen.insert(croot.clone()) {
                    target_roots.push(croot);
                }
            } else if !is_header(p) && seen.insert(cp.clone()) {
                target_roots.push(cp);
            }
        }

        if !target_roots.is_empty() {
            let mut alone_files: Vec<String> = Vec::new();
            if let Some(disc) = active_disc {
                if standalone_mode {
                    add_rtl_candidates(disc, &seen, &mut alone_files);
                }
                for pkg_file in disc.package_cone_for_files(&target_roots) {
                    if !compiled.contains(&pkg_file) && seen.insert(pkg_file.clone()) {
                        alone_files.push(pkg_file.display().to_string());
                    }
                }
            }
            alone_files.extend(target_roots.iter().map(|p| p.display().to_string()));
            let flags = shared.len();
            shared.extend(alone_files);
            let parsed = svlang::semantic::parse_args(&shared).map_err(|e| e.to_string())?.0;
            // A closed child can import packages that the open source never mentions.
            if let Some(disc) = active_disc {
                let deps: Vec<_> =
                    parsed.iter().filter(|t| t.library).filter_map(|t| t.files.first().cloned()).collect();
                if !deps.is_empty() {
                    shared.truncate(flags);
                    for pkg in disc.package_cone_for_files(&deps) {
                        if !seen.contains(&pkg) {
                            shared.push(pkg.display().to_string());
                        }
                    }
                    if shared.len() > flags {
                        trees.extend(svlang::semantic::parse_args(&shared).map_err(|e| e.to_string())?.0);
                    }
                }
            }
            trees.extend(parsed);
        }
        if trees.is_empty() {
            return Ok(Checked { files: Vec::new(), findings: Vec::new(), waived: 0 });
        }
        let design = svlang_model::design_of(&trees, 0.0);
        self.session.reset_waivers();
        let (files, mut findings) = self.session.lint_all(&design, &trees, |id| {
            if compiler_only {
                id == "CMP-ERR-001"
                    && !self.ignored.iter().any(|p| crate::rule_selector_matches(p, "CMP-ERR-001", "CompilerError"))
            } else {
                self.keep.contains(id)
            }
        });
        if standalone_mode {
            filter_standalone_compiler_noise(&trees, &files, &mut findings);
        }
        if !self.ignored.is_empty() {
            findings.retain(|f| !self.ignored.iter().any(|p| crate::rule_selector_matches(p, f.rule, f.name)));
        }
        let inline = self.session.inline_waived();
        crate::fix::guard_macro_calls(&mut findings);
        // The editor shows the user's code: never the UVM library's findings.
        let sources: Vec<std::path::PathBuf> = trees.iter().filter_map(|t| t.files.first().cloned()).collect();
        crate::library::Library::detect(&sources).hide(
            &mut findings,
            &files,
            self.config.as_ref().is_some_and(|c| c.reports_library_macros()),
        );
        if let Some(c) = &self.config {
            c.apply(&mut findings, &files);
        }
        let waived = inline + self.suppress.apply_in_session(&self.session, &mut findings, &files);
        crate::expansions::name_macros(&mut findings, &files);
        Ok(Checked { files, findings, waived })
    }
}

fn bounded_sv_probe(dir: &Path, cap: usize, timeout: std::time::Duration) -> bool {
    fn walk_probe(d: &Path, count: &mut usize, cap: usize, deadline: std::time::Instant, depth: usize) -> bool {
        if *count > cap || std::time::Instant::now() >= deadline {
            return false;
        }
        if depth > 24 {
            return true;
        }
        let Ok(rd) = std::fs::read_dir(d) else { return true };
        for e in rd.flatten() {
            if *count > cap || std::time::Instant::now() >= deadline {
                return false;
            }
            let p = e.path();
            let name = e.file_name();
            let ns = name.to_string_lossy();
            if p.is_dir() {
                if ns.starts_with('.')
                    || matches!(
                        ns.as_ref(),
                        "node_modules"
                            | "target"
                            | "build"
                            | "out"
                            | "dist"
                            | "references"
                            | "corpus"
                            | "third_party"
                            | "vendor"
                            | "work"
                            | "obj_dir"
                            | "csrc"
                            | "xcelium.d"
                    )
                {
                    continue;
                }
                if !walk_probe(&p, count, cap, deadline, depth + 1) {
                    return false;
                }
            } else if p
                .extension()
                .and_then(|x| x.to_str())
                .is_some_and(|x| matches!(x, "sv" | "svh" | "v" | "vh" | "svi" | "svp"))
            {
                *count += 1;
            }
        }
        true
    }
    let mut count = 0usize;
    walk_probe(dir, &mut count, cap, std::time::Instant::now() + timeout, 0)
}

/// Suppresses missing-external-context `CMP-ERR-001` noise when standalone files are
/// opened in the editor without a `.svlang-lint/config.py` or `.f` filelist, while
/// preserving all genuine syntax errors and self-contained IEEE 1800 semantic errors.
fn filter_standalone_compiler_noise(trees: &[svlang::syntax::Tree], files: &[String], findings: &mut Vec<Finding>) {
    use svlang::syntax::SyntaxKind::*;

    let mut declared_pkgs: HashSet<String> = HashSet::new();
    let mut declared_classes: HashSet<String> = HashSet::new();
    for t in trees {
        for n in t.preorder() {
            match t.kind(n) {
                PackageDecl => {
                    if let Some(nm) = t.child(n, Name) {
                        declared_pkgs.insert(t.bare_text(nm));
                    }
                }
                ClassDecl => {
                    let hdr = t.child(n, Header);
                    if let Some(nm) = t.child(n, Name).or_else(|| hdr.and_then(|h| t.child(h, Name))) {
                        declared_classes.insert(t.bare_text(nm));
                    }
                }
                _ => {}
            }
        }
    }

    // Per standalone file: track lines with unknown macros and whether unresolved external imports/includes/bases exist.
    let mut external_deps_files: HashSet<PathBuf> = HashSet::new();
    let mut macro_err_lines: HashSet<(PathBuf, u32)> = HashSet::new();

    for t in trees {
        let Some(main_file) = t.files.first().map(|p| canonical(p)) else { continue };
        let mut has_ext = false;
        for d in &t.pp_diagnostics {
            if d.message.starts_with("cannot find include file ") || d.message.starts_with("unknown macro") {
                has_ext = true;
                if d.message.starts_with("unknown macro") {
                    if let Some(src) = t.sources.get(d.origin.file as usize) {
                        let off = (d.origin.offset as usize).min(src.len());
                        let line = src[..off].bytes().filter(|&b| b == b'\n').count() as u32 + 1;
                        macro_err_lines.insert((main_file.clone(), line));
                        macro_err_lines.insert((main_file.clone(), line + 1));
                    }
                }
            }
        }
        for n in t.preorder() {
            match t.kind(n) {
                ImportDecl => {
                    let txt = t.bare_text(n);
                    let body = txt.strip_prefix("import").unwrap_or(&txt).trim().trim_end_matches(';');
                    for item in body.split(',') {
                        let pkg = item.split("::").next().unwrap_or("").trim();
                        if !pkg.is_empty() && !declared_pkgs.contains(pkg) {
                            has_ext = true;
                        }
                    }
                }
                Extends => {
                    if let Some(dt) = t.child(n, DataType).or_else(|| t.child(n, Name)) {
                        let raw = t.bare_text(dt);
                        let base = raw.split('#').next().unwrap_or(&raw).rsplit("::").next().unwrap_or(&raw).trim();
                        if !base.is_empty() && !declared_classes.contains(base) {
                            has_ext = true;
                        }
                    }
                }
                _ => {}
            }
        }
        if has_ext {
            external_deps_files.insert(main_file);
        }
    }

    findings.retain(|f| {
        if f.rule != "CMP-ERR-001" {
            return true;
        }
        let msg = f.message.as_str();
        if msg.starts_with("cannot find include file ") || msg.starts_with("unknown macro") {
            return false;
        }
        let (fname, line, _) = f.position_in(files);
        let cpath = canonical(Path::new(fname));
        if macro_err_lines.contains(&(cpath.clone(), line)) {
            return false;
        }
        if external_deps_files.contains(&cpath)
            && (msg.starts_with("unknown package ")
                || msg.starts_with("unknown class")
                || msg.starts_with("unknown type ")
                || msg.starts_with("no member named ")
                || msg.starts_with("use of undeclared identifier ")
                || msg.starts_with("undeclared identifier ")
                || msg.starts_with("extern constraint ")
                || msg.starts_with("could not resolve hierarchical path name ")
                || msg.starts_with("unknown base covergroup "))
        {
            return false;
        }
        true
    });
}
