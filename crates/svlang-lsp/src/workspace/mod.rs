//! Multi-file symbol index, scope/inheritance resolution, and cross-file
//! navigation for `svlang-lsp`.
//!
//! # Architecture
//! - `mod.rs`: [`Workspace`] storage, preprocessor configuration, bounded
//!   directory scanning, tombstone-reusing insertion/removal, and proximity scoring.
//! - `resolve`: Include graph, scope chains, class inheritance, member lookup,
//!   and chained `pkg::` / `obj.member` resolution.
//! - `jumps`: Definition lookup, named pin connection resolution, special
//!   `` `include `` / macro / `bind` jumps, and chain tokenization ([`Sep`],
//!   [`chain_before`], [`chain_sep`]).

mod jumps;
mod resolve;

use std::collections::{HashMap, HashSet};
use std::path::{Path, PathBuf};
use std::time::Instant;

use crate::index::{FileIndex, Symbol};

pub use jumps::{chain_before, chain_sep, Sep};
/// A symbol: file id and index in that file.
pub type SymRef = (usize, u32);
/// Cross-file target location `(path, start_line_col, end_line_col)`.
pub type JumpSpan = (PathBuf, (u32, u32), (u32, u32));

/// Multi-file indexed SystemVerilog workspace and global symbol table.
#[derive(Default)]
pub struct Workspace {
    pub files: Vec<Option<FileIndex>>,
    pub file_roots: Vec<Option<PathBuf>>,
    pub by_path: HashMap<PathBuf, usize>,
    /// File basename (e.g. `"my_item.svh"`) -> file ids with that basename.
    pub by_filename: HashMap<String, Vec<usize>>,
    /// Name -> every non-local symbol with that name.
    pub globals: HashMap<String, Vec<SymRef>>,
    /// Configured library roots (`libraryPaths`, `$UVM_HOME/src`).
    pub libraries: Vec<PathBuf>,
    /// Filelist/config-supplied `+incdir+` / `-I` include directories.
    pub include_dirs: Vec<PathBuf>,
    /// Filelist/config-supplied `+define+` / `-D` macros (`NAME` or `NAME=VALUE`).
    pub defines: Vec<String>,
    /// Directories / project roots already quick-warmed on demand.
    warmed_roots: HashSet<PathBuf>,
    /// Memoized directory -> nearest ancestor git / `.svlang-lint` root.
    dir_root_cache: HashMap<PathBuf, Option<PathBuf>>,
    /// Tombstoned `files` slot indices available for reuse after [`Self::remove`].
    free_slots: Vec<usize>,
}

/// Recognized SystemVerilog and Verilog source file extensions.
pub const SV_EXTENSIONS: &[&str] = &["sv", "svh", "v", "vh", "svi", "svp"];
/// Directory names skipped during recursive workspace scanning.
pub const SKIP_DIRS: &[&str] = &[
    "node_modules",
    "target",
    "__pycache__",
    "out",
    "dist",
    "build",
    "references",
    "corpus",
    "third_party",
    "vendor",
    "venv",
    "obj_dir",
    "csrc",
    "simv.daidir",
    "xcelium.d",
    "work",
    "informal_work",
];

/// Returns `true` when directory `name` should be skipped during workspace walks.
pub fn is_skipped_dir_name(name: &str) -> bool {
    name.starts_with('.') || SKIP_DIRS.contains(&name) || name.starts_with("build-") || name.starts_with("cmake-build-")
}

impl Workspace {
    /// Returns the indexed [`Symbol`] identified by `r`.
    pub fn sym(&self, r: SymRef) -> &Symbol {
        &self.files[r.0].as_ref().expect("live file").symbols[r.1 as usize]
    }

    /// Returns the live [`FileIndex`] stored at slot `f`.
    pub fn file(&self, f: usize) -> &FileIndex {
        self.files[f].as_ref().expect("live file")
    }

    /// Returns the live slot ID for `path`, or `None` if unindexed or removed.
    pub fn file_id(&self, path: &Path) -> Option<usize> {
        self.by_path.get(path).copied().filter(|&f| self.files[f].is_some())
    }

    /// Returns the nearest enclosing project root directory for `path`.
    pub fn project_root_for_path(&self, path: &Path) -> Option<PathBuf> {
        if let Some(f) = self.file_id(path) {
            if let Some(r) = self.file_roots.get(f).and_then(|r| r.clone()) {
                return Some(r);
            }
        }
        discover_project_root(path.parent().unwrap_or(path))
    }

    /// Returns `true` when `root` has already been scanned/warmed.
    pub fn is_warmed(&self, root: &Path) -> bool {
        self.warmed_roots.contains(root)
    }

    /// Marks `root` as scanned/warmed so repeated opens do not re-crawl it.
    pub fn mark_warmed(&mut self, root: PathBuf) {
        self.warmed_roots.insert(root);
    }

    /// Sets workspace-level include directories and preprocessor defines.
    pub fn configure_preprocessor(&mut self, include_dirs: Vec<PathBuf>, defines: Vec<String>) {
        self.include_dirs = include_dirs;
        self.defines = defines;
    }

    /// Configures workspace `include_dirs` and `defines` from a parsed `sv-source` [`svlang::source::FileList`].
    pub fn configure_from_filelist(&mut self, fl: &svlang::source::FileList) {
        self.include_dirs = fl.include_dir_paths();
        self.defines = fl.preprocessor_defines();
    }

    /// Parses simulator compile arguments (`-f`, `-F`, `-C`, `+incdir+`, `+define+`, ...)
    /// via `sv-source` and configures workspace `include_dirs` and `defines`.
    pub fn configure_from_args<I, S>(&mut self, args: I, cwd: &Path)
    where
        I: IntoIterator<Item = S>,
        S: AsRef<str>,
    {
        let fl =
            svlang::source::FileList::read_args(args, cwd, svlang::source::Dialect::Any, &svlang::source::ProcessEnv);
        self.configure_from_filelist(&fl);
    }

    /// Builds [`svlang::syntax::Options`] for preprocessing workspace files.
    ///
    /// When `include_dirs` are configured from filelists/config, enables full `` `include ``
    /// resolution (using `sv-preprocessor`'s cached `dir_cache` and `overlay::read` so unsaved
    /// buffers are included cleanly). When no workspace includes are configured, falls back to
    /// `max_include_depth: 1` for fast standalone parsing without filesystem include crawling.
    pub fn preprocessor_options(&self) -> svlang::syntax::Options {
        if self.include_dirs.is_empty() {
            svlang::syntax::Options {
                include_dirs: Vec::new(),
                defines: self.defines.clone(),
                max_include_depth: 1,
                ..Default::default()
            }
        } else {
            svlang::syntax::Options {
                include_dirs: self.include_dirs.clone(),
                defines: self.defines.clone(),
                max_include_depth: 0,
                ..Default::default()
            }
        }
    }

    /// Like [`Self::preprocessor_options`], appending extra defines (later entries take precedence).
    pub fn preprocessor_options_with_defines(&self, extra_defines: &[String]) -> svlang::syntax::Options {
        let mut opts = self.preprocessor_options();
        for d in extra_defines {
            let trimmed = d.trim();
            if !trimmed.is_empty() {
                opts.defines.push(trimmed.to_string());
            }
        }
        opts
    }

    fn resolve_dir_root(&mut self, dir: &Path) -> Option<PathBuf> {
        if let Some(cached) = self.dir_root_cache.get(dir) {
            return cached.clone();
        }
        let found = discover_project_root(dir);
        self.dir_root_cache.insert(dir.to_path_buf(), found.clone());
        found
    }

    fn unlink(&mut self, f: usize) {
        if let Some(old) = self.files[f].take() {
            if let Some(fname) = old.path.file_name().map(|n| n.to_string_lossy().into_owned()) {
                if let Some(ids) = self.by_filename.get_mut(&fname) {
                    ids.retain(|&id| id != f);
                    if ids.is_empty() {
                        self.by_filename.remove(&fname);
                    }
                }
            }
            for s in old.symbols.iter().filter(|s| !s.local) {
                if let Some(v) = self.globals.get_mut(&s.name) {
                    v.retain(|r| r.0 != f);
                    if v.is_empty() {
                        self.globals.remove(&s.name);
                    }
                }
            }
        }
    }

    /// Inserts or replaces a [`FileIndex`], reusing any freed tombstone slot.
    pub fn insert(&mut self, idx: FileIndex) -> usize {
        let proj_root = idx.path.parent().and_then(|d| self.resolve_dir_root(d));
        let f = match self.by_path.get(&idx.path) {
            Some(&f) => {
                self.unlink(f);
                self.file_roots[f] = proj_root;
                f
            }
            None => {
                let f = match self.free_slots.pop() {
                    Some(slot) => {
                        self.file_roots[slot] = proj_root;
                        slot
                    }
                    None => {
                        self.files.push(None);
                        self.file_roots.push(proj_root);
                        self.files.len() - 1
                    }
                };
                self.by_path.insert(idx.path.clone(), f);
                f
            }
        };
        if let Some(fname) = idx.path.file_name().map(|n| n.to_string_lossy().into_owned()) {
            let entry = self.by_filename.entry(fname).or_default();
            if !entry.contains(&f) {
                entry.push(f);
            }
        }
        for (i, s) in idx.symbols.iter().enumerate() {
            if !s.local {
                self.globals.entry(s.name.clone()).or_default().push((f, i as u32));
            }
        }
        self.files[f] = Some(idx);
        f
    }

    /// Inserts every [`FileIndex`] in `built` and returns the number inserted.
    pub fn insert_batch(&mut self, built: Vec<FileIndex>) -> usize {
        let count = built.len();
        for idx in built {
            self.insert(idx);
        }
        count
    }

    /// Removes `path` from the workspace, freeing its slot and clearing `by_path`
    /// so later re-indexing is never blocked by a tombstone.
    pub fn remove(&mut self, path: &Path) {
        if let Some(f) = self.by_path.remove(path) {
            self.unlink(f);
            self.file_roots[f] = None;
            self.free_slots.push(f);
        }
    }

    /// Collects SV files under `roots` without locking `Workspace`.
    pub fn collect_paths_lockfree(
        roots: &[PathBuf],
        exclude: &[String],
        limit: usize,
        deadline: Option<Instant>,
    ) -> (Vec<PathBuf>, bool) {
        let mut paths = Vec::new();
        let mut seen = HashSet::new();
        let mut truncated = false;
        for r in roots {
            if !collect(r, exclude, &mut paths, &mut seen, 0, limit, deadline, &mut truncated) {
                break;
            }
        }
        (paths, truncated)
    }

    /// Collects unindexed SV files under `roots`, optionally bounded by `limit` and `deadline`.
    pub fn collect_unindexed_bounded(
        &self,
        roots: &[PathBuf],
        exclude: &[String],
        limit: usize,
        deadline: Option<Instant>,
    ) -> (Vec<PathBuf>, bool) {
        let (mut paths, truncated) = Self::collect_paths_lockfree(roots, exclude, limit, deadline);
        paths.retain(|p| self.file_id(p).is_none());
        (paths, truncated)
    }

    /// Reads and parses `paths` into `FileIndex` values in parallel using `opts`,
    /// preferring unsaved editor buffers in `svlang::syntax::overlay` over disk.
    pub fn build_batch_with_options(paths: &[PathBuf], opts: &svlang::syntax::Options) -> Vec<FileIndex> {
        if paths.is_empty() {
            return Vec::new();
        }
        let n = std::thread::available_parallelism().map(|n| n.get()).unwrap_or(4).min(16);
        let chunk = paths.len().div_ceil(n.max(1)).max(1);
        std::thread::scope(|s| {
            let handles: Vec<_> = paths
                .chunks(chunk)
                .map(|ps| {
                    s.spawn(move || {
                        ps.iter()
                            .filter_map(|p| {
                                let text = if let Some(ov) = svlang::syntax::overlay::get(p) {
                                    if ov.len() > 8 << 20 {
                                        return None;
                                    }
                                    ov.to_string()
                                } else {
                                    let bytes = std::fs::read(p).ok()?;
                                    if bytes.len() > 8 << 20 {
                                        return None;
                                    }
                                    String::from_utf8_lossy(&bytes).into_owned()
                                };
                                let file_opts = opts.clone();
                                // A parser bug must not take the server down.
                                std::panic::catch_unwind(|| FileIndex::build_with_options(p, text, file_opts)).ok()
                            })
                            .collect::<Vec<_>>()
                    })
                })
                .collect();
            handles.into_iter().flat_map(|h| h.join().unwrap_or_default()).collect()
        })
    }

    /// Indexes every SV file under the roots, in parallel.
    pub fn scan(&mut self, roots: &[PathBuf], exclude: &[String]) -> usize {
        let (paths, _) = self.collect_unindexed_bounded(roots, exclude, 50_000, None);
        let opts = self.preprocessor_options();
        let built = Self::build_batch_with_options(&paths, &opts);
        self.insert_batch(built)
    }

    /// Ranks how close `cand_f` is to `from_f` (lower tuple = closer/better match).
    /// Tiers: 0 = same file, 1 = same directory, 2 = same git/project root,
    /// 3 = configured library (`$UVM_HOME/src`), 4 = other workspace directory.
    pub fn proximity(&self, from_f: usize, cand_f: usize) -> (u8, usize, u8) {
        if from_f == cand_f {
            return (0, 0, 0);
        }
        let from_p = &self.file(from_f).path;
        let cand_p = &self.file(cand_f).path;
        let testdata_pen = u8::from(!is_testdata_path(from_p) && is_testdata_path(cand_p));
        if from_p.parent() == cand_p.parent() {
            return (1, 0, testdata_pen);
        }
        let shared = shared_components(from_p, cand_p);
        let inv_shared = usize::MAX - shared;
        if let Some(Some(from_root)) = self.file_roots.get(from_f) {
            let cand_root = self.file_roots.get(cand_f).and_then(|r| r.as_ref());
            if cand_root == Some(from_root) || (cand_root.is_none() && cand_p.starts_with(from_root)) {
                return (2, inv_shared, testdata_pen);
            }
        }
        if self.libraries.iter().any(|lib| cand_p.starts_with(lib)) {
            return (3, inv_shared, testdata_pen);
        }
        (4, inv_shared, testdata_pen)
    }
}

fn discover_project_root(start_dir: &Path) -> Option<PathBuf> {
    for anc in start_dir.ancestors() {
        if anc.join(".git").exists()
            || anc.join(".svlang").exists()
            || anc.join("svlang.json").exists()
            || anc.join(".svlang-lint").exists()
            || anc.join("svlang_lint_config.py").exists()
            || anc.join(".svlang-lint.json").exists()
            || anc.join("svlang-lint.json").exists()
        {
            return Some(anc.to_path_buf());
        }
    }
    None
}

fn is_testdata_path(p: &Path) -> bool {
    p.components().any(|c| c.as_os_str() == "testdata")
}

fn shared_components(a: &Path, b: &Path) -> usize {
    a.components().zip(b.components()).take_while(|(x, y)| x == y).count()
}

/// SV files under `dir`, skipping hidden, build-output, corpus, and excluded
/// directories (an exclude matches a directory name or a path suffix).
#[allow(clippy::too_many_arguments)]
fn collect(
    dir: &Path,
    exclude: &[String],
    out: &mut Vec<PathBuf>,
    seen: &mut HashSet<PathBuf>,
    depth: usize,
    limit: usize,
    deadline: Option<Instant>,
    truncated: &mut bool,
) -> bool {
    if out.len() >= limit {
        *truncated = true;
        return false;
    }
    if let Some(dl) = deadline {
        if Instant::now() >= dl {
            *truncated = true;
            return false;
        }
    }
    if depth > 32 {
        return true;
    }
    let Ok(canon) = dir.canonicalize() else {
        return true;
    };
    if !seen.insert(canon) {
        return true;
    }
    let Ok(rd) = std::fs::read_dir(dir) else {
        return true;
    };
    let mut entries: Vec<_> = rd.flatten().collect();
    entries.sort_by_key(|e| e.file_name());
    for e in entries {
        if out.len() >= limit {
            *truncated = true;
            return false;
        }
        if let Some(dl) = deadline {
            if Instant::now() >= dl {
                *truncated = true;
                return false;
            }
        }
        let p = e.path();
        let name = e.file_name().to_string_lossy().into_owned();
        let Ok(ft) = e.file_type() else { continue };
        let is_dir = ft.is_dir() || (ft.is_symlink() && p.is_dir());
        if is_dir {
            if is_skipped_dir_name(&name) {
                continue;
            }
            let ps = p.to_string_lossy();
            if exclude.iter().any(|x| !x.is_empty() && (name == *x || ps.ends_with(x.as_str()))) {
                continue;
            }
            if !collect(&p, exclude, out, seen, depth + 1, limit, deadline, truncated) {
                return false;
            }
        } else if p.extension().and_then(|x| x.to_str()).is_some_and(|x| SV_EXTENSIONS.contains(&x)) {
            out.push(p);
        }
    }
    true
}

#[cfg(test)]
mod tests {
    use super::jumps::is_type_clause_before;
    use super::*;

    #[test]
    fn chains() {
        let t = "x = a.b().c::d";
        let s = t.len() - 1;
        let c = chain_before(t, s);
        let names: Vec<&str> = c.iter().map(|(_, n)| n.as_str()).collect();
        assert_eq!(names, vec!["a", "b", "c"]);
        let seps: Vec<Sep> = c.iter().map(|(s, _)| *s).collect();
        assert_eq!(seps, vec![Sep::None, Sep::Dot, Sep::Dot]);
        assert_eq!(chain_sep(t, s), Sep::Scope);
        assert!(chain_before("foo", 0).is_empty());
        let t2 = "p::c::f";
        let c2 = chain_before(t2, 6);
        assert_eq!(c2, vec![(Sep::None, "p".to_string()), (Sep::Scope, "c".to_string())]);
        assert!(is_type_clause_before("class A extends B;", 16));
        assert!(is_type_clause_before("class A implements I1 #(8), pkg::I2;", 28));
        assert!(!is_type_clause_before("class A; B x;", 9));
    }

    #[test]
    fn preprocessor_options_fallback_and_filelist_wiring() {
        let root = std::env::temp_dir().join(format!("svlang-lsp-ws-pp-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&root);
        let sub = root.join("sub");
        let inc = sub.join("inc");
        std::fs::create_dir_all(&inc).unwrap();
        let hdr = inc.join("defs.svh");
        std::fs::write(&hdr, "`define FROM_INC 1\n").unwrap();
        let top = root.join("top.sv");
        std::fs::write(
            &top,
            "`include \"defs.svh\"\nmodule top;\n`ifdef FROM_INC\n  logic from_inc_sig;\n`endif\n`ifdef FROM_FL\n  logic from_fl_sig;\n`endif\nendmodule\n",
        )
        .unwrap();
        let fl_path = root.join("compile.f");
        std::fs::write(&fl_path, "-C sub\n+incdir+inc\n+define+FROM_FL=1\n").unwrap();

        // Default workspace without include_dirs uses safe fast fallback (max_include_depth == 1).
        let mut ws = Workspace::default();
        let fallback = ws.preprocessor_options();
        assert_eq!(fallback.max_include_depth, 1);
        assert!(fallback.include_dirs.is_empty());

        // Configure from filelist using -C +incdir+ +define+: enables full include resolution.
        ws.configure_from_args(["-f", &fl_path.display().to_string()], &root);
        let opts = ws.preprocessor_options();
        assert_eq!(opts.max_include_depth, 0);
        assert_eq!(opts.include_dirs, vec![inc.clone()]);
        assert_eq!(opts.defines, vec!["FROM_FL=1".to_string()]);

        ws.scan(std::slice::from_ref(&root), &[]);
        let f = ws.file_id(&top).expect("top indexed");
        let names: Vec<&str> = ws.file(f).symbols.iter().map(|s| s.name.as_str()).collect();
        assert!(names.contains(&"from_inc_sig"), "{names:?}");
        assert!(names.contains(&"from_fl_sig"), "{names:?}");
        let _ = std::fs::remove_dir_all(&root);
    }

    #[test]
    fn remove_clears_tombstone_so_file_can_be_reindexed() {
        let dir = std::env::temp_dir().join(format!("svlang_lsp_tombstone_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let file = dir.join("m.sv");
        std::fs::write(&file, "module m; endmodule\n").unwrap();
        let canon = file.canonicalize().unwrap();

        let mut ws = Workspace::default();
        ws.insert(FileIndex::build(&canon, "module m; endmodule\n".into()));
        let id1 = ws.file_id(&canon).expect("indexed");
        ws.remove(&canon);
        assert!(ws.file_id(&canon).is_none());
        assert!(!ws.by_path.contains_key(&canon));

        let canon_dir = dir.canonicalize().unwrap();
        let (unindexed, _) = ws.collect_unindexed_bounded(&[canon_dir], &[], 100, None);
        assert!(unindexed.contains(&canon), "removed file must reappear as unindexed: {unindexed:?}");

        let id2 = ws.insert(FileIndex::build(&canon, "module m; endmodule\n".into()));
        assert_eq!(id2, id1, "freed slot should be reused");
        assert!(ws.file_id(&canon).is_some());
        let _ = std::fs::remove_dir_all(&dir);
    }
}
