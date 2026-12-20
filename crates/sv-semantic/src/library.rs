//! IEEE 1800-2023 Clause 33 library search and `lib.map` resolution:
//! - `-libmap FILE` parses IEEE §33.3 library declarations (`library <name> <spec>, ... [-incdir ...];`
//!   and `include <spec>;`) and tags parsed trees with their logical library name so multiple libraries
//!   can define identically named cells without collision.
//! - `-v FILE` names a library file and `-y DIR` a library directory (with `+libext+.v+.sv` the
//!   extensions tried). After the sources are parsed, every module, interface, program or primitive
//!   that is instantiated but not defined is looked up, first in the `-v` files (a file is read when
//!   it defines a missing name), then as `DIR/<name><ext>` in each `-y` directory in order (with no
//!   `+libext+`, `DIR/<name>` only). A file read may instantiate more missing names, so the search
//!   repeats until nothing new is found. Names that stay missing are left as they were.
//!
//! Library trees are marked [`Tree::library`]: their modules are never
//! tops, and svlang-lint reports nothing in them.

use std::collections::{BTreeMap, BTreeSet, HashMap, HashSet, VecDeque};
use std::io;
use std::path::{Path, PathBuf};

use sv_source::FileList;
use sv_syntax::{Options, SyntaxKind, Tree};

use crate::{elaborate_with_params, Elaborated, Error};

/// Names of the design units a tree defines (at any depth, so nested
/// modules count).
pub fn defined(tree: &Tree) -> HashSet<String> {
    use SyntaxKind::*;
    let mut out = HashSet::new();
    for n in tree.preorder() {
        if matches!(tree.kind(n), ModuleDecl | InterfaceDecl | ProgramDecl | UdpDecl) {
            if let Some(name) = tree.child(n, Name) {
                out.insert(tree.bare_text(name));
            }
        }
    }
    out
}

/// Names a tree instantiates (`cell u1(...)`, and `bind` targets' units).
pub fn instantiated(tree: &Tree) -> BTreeSet<String> {
    use SyntaxKind::*;
    let mut out = BTreeSet::new();
    for n in tree.preorder() {
        if matches!(tree.kind(n), Instantiation | BindDirective) {
            if let Some((first, _)) = tree.child(n, DataType).and_then(|dt| tree.token_bounds(dt)) {
                out.insert(tree.tokens[first as usize].text.to_string());
            }
        }
    }
    out
}

/// The file `-y` directories give for `name`: `DIR/<name><ext>` for each
/// directory in order and each extension in order (just `DIR/<name>` when
/// there are none).
pub fn find_in_dirs(name: &str, dirs: &[PathBuf], exts: &[String]) -> Option<PathBuf> {
    let none = [String::new()];
    let exts = if exts.is_empty() { &none[..] } else { exts };
    dirs.iter().flat_map(|d| exts.iter().map(move |e| d.join(format!("{name}{e}")))).find(|p| p.is_file())
}

/// Parses the library files the sources need and appends them to `trees`,
/// marked as library trees. Returns how many were added.
pub fn add_library_trees(trees: &mut Vec<Tree>, list: &FileList, opts: &Options) -> usize {
    let dirs: Vec<PathBuf> = list.library_dirs.iter().map(|d| d.value.clone()).collect();
    let files: Vec<PathBuf> = list.library_files.iter().map(|f| f.value.clone()).collect();
    if dirs.is_empty() && files.is_empty() {
        return 0;
    }
    let mut have: HashSet<String> = HashSet::new();
    let mut wanted: BTreeSet<String> = BTreeSet::new();
    for t in trees.iter() {
        // Only default ("work") trees satisfy default `-v`/`-y` library lookups;
        // cells mapped into a distinct named library (via `-libmap`) do not shadow `work`.
        if t.library_name.as_deref().unwrap_or("work") == "work" {
            have.extend(defined(t));
        }
        wanted.extend(instantiated(t));
    }
    let read: HashSet<PathBuf> = trees.iter().flat_map(|t| t.files.iter().cloned()).collect();
    let mut read: HashSet<PathBuf> = read.iter().map(|p| canon(p)).collect();
    // -v files are parsed once, when first needed, and kept until then.
    let mut pending: Vec<(PathBuf, Option<Tree>)> = files.into_iter().map(|f| (f, None)).collect();
    let mut added = 0;
    loop {
        let missing: Vec<String> = wanted.iter().filter(|n| !have.contains(*n)).cloned().collect();
        if missing.is_empty() {
            break;
        }
        let mut new: Vec<Tree> = Vec::new();
        for (path, slot) in pending.iter_mut() {
            if read.contains(&canon(path)) || !path.is_file() {
                continue;
            }
            let t = slot.get_or_insert_with(|| parse_lib(path, opts));
            let defs = defined(t);
            if missing.iter().any(|m| defs.contains(m)) {
                read.insert(canon(path));
                new.push(slot.take().expect("parsed above"));
            }
        }
        for t in &new {
            have.extend(defined(t));
        }
        for name in &missing {
            if have.contains(name) {
                continue;
            }
            let Some(p) = find_in_dirs(name, &dirs, &list.library_exts) else { continue };
            if !read.insert(canon(&p)) {
                continue;
            }
            let t = parse_lib(&p, opts);
            have.extend(defined(&t));
            new.push(t);
        }
        if new.is_empty() {
            break;
        }
        for t in &new {
            wanted.extend(instantiated(t));
        }
        added += new.len();
        trees.extend(new);
    }
    added
}

fn canon(p: &Path) -> PathBuf {
    p.canonicalize().unwrap_or_else(|_| p.to_path_buf())
}

fn parse_lib(path: &Path, opts: &Options) -> Tree {
    let mut t = sv_syntax::parse_file(path, opts.clone());
    t.library = true;
    t
}

/// One `library <name> <file_path_spec>, ... [-incdir <dir>, ...];` entry in an
/// IEEE 1800-2023 §33.3 library map file (`lib.map`).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct LibMapDecl {
    /// Logical library name (e.g. `"rtl_lib"`, `"gate_lib"`).
    pub name: String,
    /// Resolved file path specifications (may contain `*`, `?`, or `...` wildcards).
    pub file_specs: Vec<String>,
    /// Optional `-incdir` directories for files compiled into this library.
    pub incdirs: Vec<PathBuf>,
}

/// Parsed IEEE 1800-2023 §33.3 library map (`lib.map`).
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct LibMap {
    /// Declarations in source order (earlier/last matching semantics per §33.3.1).
    pub decls: Vec<LibMapDecl>,
}

/// Strips `//` and `/* ... */` comments from a library map source while
/// preserving UTF-8 characters and quoted string paths.
fn strip_libmap_comments(src: &str) -> String {
    let mut out = String::with_capacity(src.len());
    let mut chars = src.char_indices().peekable();
    let mut prev_is_delim = true;
    let mut in_quotes = false;
    while let Some((idx, ch)) = chars.next() {
        if in_quotes {
            out.push(ch);
            if ch == '"' {
                in_quotes = false;
                prev_is_delim = false;
            }
            continue;
        }
        if ch == '"' {
            in_quotes = true;
            out.push(ch);
            prev_is_delim = false;
            continue;
        }
        if prev_is_delim && ch == '/' {
            if let Some(&(_, '/')) = chars.peek() {
                chars.next();
                for (_, c) in chars.by_ref() {
                    if c == '\n' {
                        out.push('\n');
                        prev_is_delim = true;
                        break;
                    }
                }
                continue;
            }
            if let Some(&(_, '*')) = chars.peek() {
                chars.next();
                let mut prev = '\0';
                for (_, c) in chars.by_ref() {
                    if prev == '*' && c == '/' {
                        break;
                    }
                    prev = c;
                }
                out.push(' ');
                prev_is_delim = true;
                continue;
            }
        }
        let _ = idx;
        out.push(ch);
        prev_is_delim = matches!(ch, ' ' | '\t' | '\r' | '\n' | ';' | ',');
    }
    out
}

fn tokenize_libmap(src: &str) -> Vec<String> {
    let clean = strip_libmap_comments(src);
    let mut toks = Vec::new();
    let mut cur = String::new();
    let mut chars = clean.chars().peekable();
    while let Some(c) = chars.next() {
        match c {
            ';' | ',' => {
                if !cur.is_empty() {
                    toks.push(std::mem::take(&mut cur));
                }
                toks.push(c.to_string());
            }
            '"' => {
                if !cur.is_empty() {
                    toks.push(std::mem::take(&mut cur));
                }
                let mut q = String::new();
                for ch in chars.by_ref() {
                    if ch == '"' {
                        break;
                    }
                    q.push(ch);
                }
                toks.push(q);
            }
            c if c.is_whitespace() => {
                if !cur.is_empty() {
                    toks.push(std::mem::take(&mut cur));
                }
            }
            _ => cur.push(c),
        }
    }
    if !cur.is_empty() {
        toks.push(cur);
    }
    toks
}

fn resolve_spec(spec: &str, base_dir: &Path) -> String {
    let p = Path::new(spec);
    if p.is_absolute() {
        spec.to_string()
    } else {
        base_dir.join(spec).to_string_lossy().into_owned()
    }
}

/// Simple wildcard matcher supporting `*`, `?`, and IEEE §33.3 `...` (multi-segment match).
pub fn glob_match(pattern: &str, text: &str) -> bool {
    let norm_pat = pattern.replace("...", "*");
    let p: Vec<char> = norm_pat.chars().collect();
    let t: Vec<char> = text.chars().collect();
    let (mut pi, mut ti) = (0usize, 0usize);
    let (mut star_p, mut star_t) = (None, 0usize);
    while ti < t.len() {
        if pi < p.len() && (p[pi] == '?' || p[pi] == t[ti]) {
            pi += 1;
            ti += 1;
        } else if pi < p.len() && p[pi] == '*' {
            star_p = Some(pi);
            star_t = ti;
            pi += 1;
        } else if let Some(sp) = star_p {
            star_t += 1;
            ti = star_t;
            pi = sp + 1;
        } else {
            return false;
        }
    }
    while pi < p.len() && p[pi] == '*' {
        pi += 1;
    }
    pi == p.len()
}

/// Recursively collects regular files under `dir`, guarding against symlink
/// cycles via canonicalized directory paths in `visited`.
fn collect_files_recursive(dir: &Path, out: &mut Vec<PathBuf>, visited: &mut HashSet<PathBuf>) {
    if !visited.insert(canon(dir)) {
        return;
    }
    let Ok(entries) = std::fs::read_dir(dir) else { return };
    let mut sorted: Vec<PathBuf> = entries.flatten().map(|e| e.path()).collect();
    sorted.sort();
    for p in sorted {
        if p.is_dir() {
            collect_files_recursive(&p, out, visited);
        } else if p.is_file() {
            out.push(p);
        }
    }
}

fn expand_spec(spec: &str) -> Vec<PathBuf> {
    if !spec.contains('*') && !spec.contains('?') && !spec.contains("...") {
        let p = PathBuf::from(spec);
        return if p.is_file() { vec![p] } else { Vec::new() };
    }
    // Find the longest static directory prefix before the first wildcard.
    let first_wc = spec.find(['*', '?']).into_iter().chain(spec.find("...")).min().unwrap_or(spec.len());
    let prefix = &spec[..first_wc];
    let tail = &spec[first_wc..];
    let root = match prefix.rfind(['/', '\\']) {
        Some(idx) if idx > 0 => PathBuf::from(&prefix[..idx]),
        Some(_) => PathBuf::from("/"),
        None => PathBuf::from("."),
    };
    let mut all = Vec::new();
    if spec.contains("...") || tail.contains(['/', '\\']) {
        let mut visited = HashSet::new();
        collect_files_recursive(&root, &mut all, &mut visited);
    } else if let Ok(entries) = std::fs::read_dir(&root) {
        for e in entries.flatten() {
            let p = e.path();
            if p.is_file() {
                all.push(p);
            }
        }
        all.sort();
    }
    all.into_iter().filter(|p| glob_match(spec, &p.to_string_lossy())).collect()
}

/// Parses an IEEE 1800-2023 §33.3 library map (`lib.map`) string relative to `base_dir`.
pub fn parse_lib_map(src: &str, base_dir: &Path) -> LibMap {
    let mut map = LibMap::default();
    let mut visited = HashSet::new();
    parse_lib_map_inner(src, base_dir, &mut map, &mut visited);
    map
}

/// Parses an IEEE 1800-2023 §33.3 library map file from disk.
pub fn parse_lib_map_file(path: &Path) -> std::io::Result<LibMap> {
    let src = std::fs::read_to_string(path)?;
    let base = path.parent().unwrap_or_else(|| Path::new("."));
    let mut map = LibMap::default();
    let mut visited = HashSet::new();
    visited.insert(canon(path));
    parse_lib_map_inner(&src, base, &mut map, &mut visited);
    Ok(map)
}

fn parse_lib_map_inner(src: &str, base_dir: &Path, out: &mut LibMap, visited: &mut HashSet<PathBuf>) {
    let toks = tokenize_libmap(src);
    let mut i = 0;
    while i < toks.len() {
        match toks[i].as_str() {
            "library" => {
                i += 1;
                let Some(name) = toks.get(i).cloned() else { break };
                i += 1;
                let mut file_specs = Vec::new();
                let mut incdirs = Vec::new();
                let mut in_incdir = false;
                while i < toks.len() && toks[i] != ";" {
                    match toks[i].as_str() {
                        "," => {}
                        "-incdir" => in_incdir = true,
                        spec => {
                            let resolved = resolve_spec(spec, base_dir);
                            if in_incdir {
                                incdirs.push(PathBuf::from(resolved));
                            } else {
                                file_specs.push(resolved);
                            }
                        }
                    }
                    i += 1;
                }
                if i < toks.len() && toks[i] == ";" {
                    i += 1;
                }
                out.decls.push(LibMapDecl { name, file_specs, incdirs });
            }
            "include" => {
                i += 1;
                let mut inc_specs = Vec::new();
                while i < toks.len() && toks[i] != ";" {
                    if toks[i] != "," {
                        inc_specs.push(resolve_spec(&toks[i], base_dir));
                    }
                    i += 1;
                }
                if i < toks.len() && toks[i] == ";" {
                    i += 1;
                }
                for spec in inc_specs {
                    for p in expand_spec(&spec) {
                        if visited.insert(canon(&p)) {
                            if let Ok(inc_src) = std::fs::read_to_string(&p) {
                                let inc_base = p.parent().unwrap_or(base_dir);
                                parse_lib_map_inner(&inc_src, inc_base, out, visited);
                            }
                        }
                    }
                }
            }
            _ => {
                i += 1;
            }
        }
    }
}

impl LibMap {
    /// Returns the logical library name matching `path`, if any (last matching rule wins per §33.3.1).
    pub fn match_library(&self, path: &Path) -> Option<&str> {
        let p_str = path.to_string_lossy();
        let c_path = canon(path);
        let c_str = c_path.to_string_lossy();
        let mut matched = None;
        for d in &self.decls {
            for spec in &d.file_specs {
                let c_spec = canon(Path::new(spec));
                let c_spec_str = c_spec.to_string_lossy();
                if glob_match(spec, &p_str)
                    || glob_match(spec, &c_str)
                    || glob_match(&c_spec_str, &c_str)
                    || (!spec.contains('/')
                        && !spec.contains('\\')
                        && path.file_name().is_some_and(|f| glob_match(spec, &f.to_string_lossy())))
                {
                    matched = Some(d.name.as_str());
                }
            }
        }
        matched
    }

    /// Expands all file specifications in declaration order into `(library_name, file_path, incdirs)`.
    pub fn expand_files(&self) -> Vec<(String, PathBuf, Vec<PathBuf>)> {
        let mut out = Vec::new();
        for d in &self.decls {
            for spec in &d.file_specs {
                for p in expand_spec(spec) {
                    out.push((d.name.clone(), p, d.incdirs.clone()));
                }
            }
        }
        out
    }
}

/// Applies `-libmap` files from `list`: tags already-parsed source trees with their mapped
/// logical library names and parses any additional files declared in the library map so
/// IEEE 1800-2023 §33 configurations can resolve multi-library views without name collision.
pub fn apply_lib_maps(trees: &mut Vec<Tree>, list: &FileList, opts: &Options) -> usize {
    if list.libmaps.is_empty() {
        return 0;
    }
    let mut combined = LibMap::default();
    for lm in &list.libmaps {
        if let Ok(m) = parse_lib_map_file(&lm.value) {
            combined.decls.extend(m.decls);
        }
    }
    if combined.decls.is_empty() {
        return 0;
    }
    let mut loaded: HashSet<(String, PathBuf)> = HashSet::new();
    for t in trees.iter_mut() {
        if let Some(first_file) = t.files.first() {
            if let Some(lib) = combined.match_library(first_file) {
                t.library_name = Some(lib.to_string());
                loaded.insert((lib.to_string(), canon(first_file)));
            }
        }
    }
    let mut added = 0;
    for (lib, path, incdirs) in combined.expand_files() {
        let key = (lib.clone(), canon(&path));
        if !loaded.insert(key) {
            continue;
        }
        let mut fopts = opts.clone();
        for inc in incdirs {
            if !fopts.include_dirs.contains(&inc) {
                fopts.include_dirs.push(inc);
            }
        }
        let mut t = sv_syntax::parse_file(&path, fopts);
        t.library = true;
        t.library_name = Some(lib);
        trees.push(t);
        added += 1;
    }
    added
}

// =============================================================================
// Persistent Logical Library Store (Separate Analyze -> Elaborate Workflow)
// =============================================================================

/// On-disk manifest format version for [`LogicalLibraryStore`].
pub const LOGICAL_LIBRARY_STORE_VERSION: u32 = 1;

const FNV_OFFSET_BASIS: u64 = 0xcbf2_9ce4_8422_2325;
const FNV_PRIME: u64 = 0x0100_0000_01b3;

fn fnv1a_bytes(bytes: &[u8]) -> u64 {
    let mut h = FNV_OFFSET_BASIS;
    for &b in bytes {
        h ^= u64::from(b);
        h = h.wrapping_mul(FNV_PRIME);
    }
    h
}

fn fnv1a_update(h: &mut u64, bytes: &[u8]) {
    for &b in bytes {
        *h ^= u64::from(b);
        *h = h.wrapping_mul(FNV_PRIME);
    }
    *h ^= 0xff;
    *h = h.wrapping_mul(FNV_PRIME);
}

fn escape_field(s: &str) -> String {
    let mut out = String::with_capacity(s.len());
    for ch in s.chars() {
        match ch {
            '\\' => out.push_str("\\\\"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            '\t' => out.push_str("\\t"),
            _ => out.push(ch),
        }
    }
    out
}

fn unescape_field(s: &str) -> io::Result<String> {
    let mut out = String::with_capacity(s.len());
    let mut chars = s.chars();
    while let Some(ch) = chars.next() {
        if ch == '\\' {
            match chars.next() {
                Some('\\') => out.push('\\'),
                Some('n') => out.push('\n'),
                Some('r') => out.push('\r'),
                Some('t') => out.push('\t'),
                _ => {
                    return Err(io::Error::new(
                        io::ErrorKind::InvalidData,
                        "invalid escape sequence in logical library manifest",
                    ));
                }
            }
        } else {
            out.push(ch);
        }
    }
    Ok(out)
}

fn hash_source_and_opts(source: &[u8], library: &str, opts: &Options) -> u64 {
    let mut h = FNV_OFFSET_BASIS;
    fnv1a_update(&mut h, library.as_bytes());
    fnv1a_update(&mut h, source);
    let mut inc_strs: Vec<String> = opts.include_dirs.iter().map(|p| p.to_string_lossy().into_owned()).collect();
    inc_strs.sort();
    for inc in &inc_strs {
        fnv1a_update(&mut h, inc.as_bytes());
    }
    let mut defs = opts.defines.clone();
    defs.sort();
    for d in &defs {
        fnv1a_update(&mut h, d.as_bytes());
    }
    h
}

/// Kind of dependency edge connecting two analyzed logical-library units.
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub enum LibraryDepKind {
    /// Package import or scoped package reference (`import pkg::*;` or `pkg::sym`).
    PackageImport,
    /// Module, interface, program, UDP, or `bind` instantiation.
    CellInstantiation,
    /// Preprocessor `` `include `` dependency.
    IncludeFile,
}

impl LibraryDepKind {
    fn as_str(self) -> &'static str {
        match self {
            Self::PackageImport => "package_import",
            Self::CellInstantiation => "cell_instantiation",
            Self::IncludeFile => "include_file",
        }
    }
}

/// Directed dependency edge between analyzed units across logical libraries.
#[derive(Clone, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub struct LibraryDependencyEdge {
    /// Dependent unit's logical library (e.g. `"work"` or `"vip_lib"`).
    pub from_library: String,
    /// Dependent unit's source path.
    pub from_unit: PathBuf,
    /// Provider unit's logical library (e.g. `"rtl_lib"`).
    pub to_library: String,
    /// Provider unit's source path.
    pub to_unit: PathBuf,
    /// Relationship kind.
    pub kind: LibraryDepKind,
    /// Referenced package, cell, or header name.
    pub symbol: String,
}

/// Serialized metadata for a single analyzed compilation unit in a logical library.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct AnalyzedUnitRecord {
    /// Logical library name (`"work"`, `"rtl_lib"`, `"vip_lib"`, ...).
    pub library: String,
    /// Source file path (or logical path for in-memory analyzed units).
    pub source_path: PathBuf,
    /// FNV-1a 64-bit hash of source bytes and effective preprocessor options.
    pub content_hash: u64,
    /// FNV-1a 64-bit hash of the unit's exported declarations and signatures.
    pub interface_hash: u64,
    /// Include directories used when analyzing this unit.
    pub include_dirs: Vec<PathBuf>,
    /// Preprocessor macro definitions (`NAME` or `NAME=VAL`) used when analyzing this unit.
    pub defines: Vec<String>,
    /// Resolved `` `include `` files and their content hashes at analysis time.
    pub included_files: Vec<(PathBuf, u64)>,
    /// Modules, interfaces, programs, UDPs, and checkers defined by this unit.
    pub defined_modules: Vec<String>,
    /// Packages defined by this unit.
    pub defined_packages: Vec<String>,
    /// IEEE 1800-2023 Clause 33 `config` declarations defined by this unit.
    pub defined_configs: Vec<String>,
    /// Packages imported via `import` declarations.
    pub imported_packages: Vec<String>,
    /// Scoped qualifier prefixes (`qual::ident`) referenced in this unit.
    pub scoped_refs: Vec<String>,
    /// Module/interface/program/bind targets instantiated by this unit.
    pub instantiated_cells: Vec<String>,
    /// True when analyzed from an in-memory buffer rather than an on-disk path.
    pub is_virtual: bool,
    /// Relative path inside the store directory containing a persisted source snapshot.
    pub snapshot_rel_path: Option<String>,
}

fn extract_unit_metadata(
    tree: &Tree,
    library: &str,
    source_path: PathBuf,
    content_hash: u64,
    opts: &Options,
    is_virtual: bool,
) -> AnalyzedUnitRecord {
    use SyntaxKind::*;
    let mut defined_modules = BTreeSet::new();
    let mut defined_packages = BTreeSet::new();
    let mut defined_configs = BTreeSet::new();
    let mut imported_packages = BTreeSet::new();
    let mut instantiated_cells = BTreeSet::new();
    let mut iface_hash = FNV_OFFSET_BASIS;
    fnv1a_update(&mut iface_hash, library.as_bytes());

    for n in tree.preorder() {
        match tree.kind(n) {
            ModuleDecl | InterfaceDecl | ProgramDecl | UdpDecl | CheckerDecl => {
                if let Some(name) = tree.child(n, Name) {
                    let txt = tree.bare_text(name);
                    fnv1a_update(&mut iface_hash, b"M:");
                    fnv1a_update(&mut iface_hash, txt.as_bytes());
                    defined_modules.insert(txt);
                }
                for c in tree.children(n) {
                    if matches!(tree.kind(c), ParamList | PortList | ParamDecl) {
                        if let Some((lo, hi)) = tree.token_bounds(c) {
                            for tok in &tree.tokens[lo as usize..=hi as usize] {
                                fnv1a_update(&mut iface_hash, tok.text.as_bytes());
                            }
                        }
                    }
                }
            }
            PackageDecl => {
                if let Some(name) = tree.child(n, Name) {
                    let txt = tree.bare_text(name);
                    fnv1a_update(&mut iface_hash, b"P:");
                    fnv1a_update(&mut iface_hash, txt.as_bytes());
                    defined_packages.insert(txt);
                }
                if let Some((lo, hi)) = tree.token_bounds(n) {
                    for tok in &tree.tokens[lo as usize..=hi as usize] {
                        fnv1a_update(&mut iface_hash, tok.text.as_bytes());
                    }
                }
            }
            ConfigDecl => {
                if let Some(name) = tree.child(n, Name) {
                    let txt = tree.bare_text(name);
                    fnv1a_update(&mut iface_hash, b"C:");
                    fnv1a_update(&mut iface_hash, txt.as_bytes());
                    defined_configs.insert(txt);
                }
            }
            ImportDecl => {
                if let Some((lo, hi)) = tree.token_bounds(n) {
                    let slice = &tree.tokens[lo as usize..=hi as usize];
                    let mut i = 0;
                    while i + 2 < slice.len() {
                        if slice[i + 1].text.as_ref() == "::" {
                            let pkg = slice[i].text.as_ref();
                            if pkg != "std" && pkg != "$unit" {
                                imported_packages.insert(pkg.to_string());
                            }
                            i += 3;
                        } else {
                            i += 1;
                        }
                    }
                }
            }
            Instantiation | BindDirective => {
                if let Some((first, _)) = tree.child(n, DataType).and_then(|dt| tree.token_bounds(dt)) {
                    instantiated_cells.insert(tree.tokens[first as usize].text.to_string());
                }
            }
            _ => {}
        }
    }

    // Collect scoped `qualifier::symbol` references so direct `pkg::SYM` uses without
    // an explicit `import` statement also participate in the cross-library dependency graph.
    let mut scoped_refs = BTreeSet::new();
    let mut i = 0;
    while i + 2 < tree.tokens.len() {
        if tree.tokens[i + 1].text.as_ref() == "::" {
            let qual = tree.tokens[i].text.as_ref();
            if qual != "std" && qual != "$unit" && !qual.is_empty() {
                scoped_refs.insert(qual.to_string());
            }
            i += 2;
        } else {
            i += 1;
        }
    }

    let mut included_files = Vec::new();
    for idx in 1..tree.files.len() {
        let inc_path = canon(&tree.files[idx]);
        let inc_hash = tree.sources.get(idx).map_or(0, |s| fnv1a_bytes(s.as_bytes()));
        included_files.push((inc_path, inc_hash));
    }
    included_files.sort();
    included_files.dedup();

    AnalyzedUnitRecord {
        library: library.to_string(),
        source_path,
        content_hash,
        interface_hash: iface_hash,
        include_dirs: opts.include_dirs.clone(),
        defines: opts.defines.clone(),
        included_files,
        defined_modules: defined_modules.into_iter().collect(),
        defined_packages: defined_packages.into_iter().collect(),
        defined_configs: defined_configs.into_iter().collect(),
        imported_packages: imported_packages.into_iter().collect(),
        scoped_refs: scoped_refs.into_iter().collect(),
        instantiated_cells: instantiated_cells.into_iter().collect(),
        is_virtual,
        snapshot_rel_path: None,
    }
}

/// Persistent multi-library compilation store supporting separate analyze and elaborate stages,
/// cross-library module/package resolution (`work`, `rtl_lib`, `vip_lib`, ...), and sound
/// transitive dependency invalidation when a source unit or header changes.
#[derive(Clone, Debug)]
pub struct LogicalLibraryStore {
    store_dir: PathBuf,
    search_order: Vec<String>,
    units: BTreeMap<(String, PathBuf), AnalyzedUnitRecord>,
    snapshots: HashMap<(String, PathBuf), String>,
    stale: BTreeSet<(String, PathBuf)>,
    analyze_hits: usize,
    analyze_misses: usize,
}

impl LogicalLibraryStore {
    /// Creates an empty persistent logical library store rooted at `store_dir`.
    pub fn new(store_dir: impl Into<PathBuf>) -> Self {
        Self {
            store_dir: store_dir.into(),
            search_order: vec!["work".to_string()],
            units: BTreeMap::new(),
            snapshots: HashMap::new(),
            stale: BTreeSet::new(),
            analyze_hits: 0,
            analyze_misses: 0,
        }
    }

    /// Root directory where the manifest and per-library indexes are persisted.
    pub fn store_dir(&self) -> &Path {
        &self.store_dir
    }

    /// Default logical library search order used for cross-library resolution.
    pub fn search_order(&self) -> &[String] {
        &self.search_order
    }

    /// Sets the default logical library search order (e.g. `["work", "rtl_lib", "vip_lib"]`).
    pub fn set_search_order<I, S>(&mut self, order: I)
    where
        I: IntoIterator<Item = S>,
        S: Into<String>,
    {
        self.search_order = order.into_iter().map(Into::into).collect();
        if self.search_order.is_empty() {
            self.search_order.push("work".to_string());
        }
    }

    /// Returns all logical library names currently populated in this store (sorted).
    pub fn libraries(&self) -> Vec<String> {
        let libs: BTreeSet<&str> = self.units.keys().map(|(lib, _)| lib.as_str()).collect();
        libs.into_iter().map(str::to_string).collect()
    }

    /// Iterates over all analyzed unit records in deterministic `(library, path)` order.
    pub fn units(&self) -> impl Iterator<Item = &AnalyzedUnitRecord> {
        self.units.values()
    }

    /// Returns all analyzed units belonging to `library`.
    pub fn units_in_library(&self, library: &str) -> Vec<&AnalyzedUnitRecord> {
        self.units.iter().filter(|((lib, _), _)| lib == library).map(|(_, rec)| rec).collect()
    }

    /// Looks up an analyzed unit record by `(library, path)`.
    pub fn get_unit(&self, library: &str, path: &Path) -> Option<&AnalyzedUnitRecord> {
        let key = (library.to_string(), canon(path));
        self.units.get(&key).or_else(|| self.units.get(&(library.to_string(), path.to_path_buf())))
    }

    /// Number of analyze calls satisfied from the unchanged unit cache.
    pub fn analyze_hits(&self) -> usize {
        self.analyze_hits
    }

    /// Number of analyze calls that parsed a fresh or modified unit.
    pub fn analyze_misses(&self) -> usize {
        self.analyze_misses
    }

    /// Units currently marked stale (invalidated directly or transitively).
    pub fn stale_keys(&self) -> Vec<(String, PathBuf)> {
        self.stale.iter().cloned().collect()
    }

    fn ensure_library_in_search_order(&mut self, library: &str) {
        if !self.search_order.iter().any(|l| l == library) {
            self.search_order.push(library.to_string());
        }
    }

    fn unit_includes_unchanged(rec: &AnalyzedUnitRecord) -> bool {
        for (inc_path, expected_hash) in &rec.included_files {
            let Ok(bytes) = std::fs::read(inc_path) else { return false };
            if fnv1a_bytes(&bytes) != *expected_hash {
                return false;
            }
        }
        true
    }

    /// Analyzes an on-disk SystemVerilog file into logical library `library`.
    ///
    /// Reuses the cached analysis record when content hash and all resolved include
    /// files are unchanged and the unit is not marked stale; otherwise re-parses the
    /// unit and invalidates any transitive cross-library dependents when its content changes.
    pub fn analyze_file(&mut self, library: &str, path: &Path, opts: &Options) -> Result<&AnalyzedUnitRecord, Error> {
        let cpath = canon(path);
        let source =
            std::fs::read_to_string(&cpath).map_err(|e| Error(format!("failed to read '{}': {e}", cpath.display())))?;
        let hash = hash_source_and_opts(source.as_bytes(), library, opts);
        let key = (library.to_string(), cpath.clone());

        if !self.stale.contains(&key) {
            if let Some(existing) = self.units.get(&key) {
                if existing.content_hash == hash && Self::unit_includes_unchanged(existing) {
                    self.analyze_hits += 1;
                    return Ok(self.units.get(&key).expect("checked above"));
                }
            }
        }

        let changed = self.units.get(&key).is_some_and(|prev| prev.content_hash != hash);
        if changed {
            let _ = self.invalidate_unit(library, &cpath);
        }

        let mut tree = sv_syntax::parse_file(&cpath, opts.clone());
        tree.library = library != "work";
        tree.library_name = Some(library.to_string());
        if !tree.errors.is_empty() {
            return Err(Error(format!(
                "syntax error analyzing '{}' into library '{library}': {}",
                cpath.display(),
                tree.errors[0].message
            )));
        }

        let mut rec = extract_unit_metadata(&tree, library, cpath.clone(), hash, opts, false);
        rec.snapshot_rel_path = Some(format!("snapshots/{}/{:016x}.sv", sanitize_lib_segment(library), hash));

        self.analyze_misses += 1;
        self.ensure_library_in_search_order(library);
        self.stale.remove(&key);
        self.snapshots.insert(key.clone(), source);
        self.units.insert(key.clone(), rec);
        Ok(self.units.get(&key).expect("inserted above"))
    }

    /// Analyzes an in-memory SystemVerilog source buffer into logical library `library`.
    pub fn analyze_source(
        &mut self,
        library: &str,
        logical_path: impl Into<PathBuf>,
        source: &str,
        opts: &Options,
    ) -> Result<&AnalyzedUnitRecord, Error> {
        let path = logical_path.into();
        let hash = hash_source_and_opts(source.as_bytes(), library, opts);
        let key = (library.to_string(), path.clone());

        if !self.stale.contains(&key) {
            if let Some(existing) = self.units.get(&key) {
                if existing.content_hash == hash {
                    self.analyze_hits += 1;
                    return Ok(self.units.get(&key).expect("checked above"));
                }
            }
        }

        let changed = self.units.get(&key).is_some_and(|prev| prev.content_hash != hash);
        if changed {
            let _ = self.invalidate_unit(library, &path);
        }

        let mut tree = sv_syntax::parse_source(source, path.to_string_lossy().as_ref(), opts.clone());
        tree.library = library != "work";
        tree.library_name = Some(library.to_string());
        if !tree.errors.is_empty() {
            return Err(Error(format!(
                "syntax error analyzing '{}' into library '{library}': {}",
                path.display(),
                tree.errors[0].message
            )));
        }

        let mut rec = extract_unit_metadata(&tree, library, path.clone(), hash, opts, true);
        rec.snapshot_rel_path = Some(format!("snapshots/{}/{:016x}.sv", sanitize_lib_segment(library), hash));

        self.analyze_misses += 1;
        self.ensure_library_in_search_order(library);
        self.stale.remove(&key);
        self.snapshots.insert(key.clone(), source.to_string());
        self.units.insert(key.clone(), rec);
        Ok(self.units.get(&key).expect("inserted above"))
    }

    /// Analyzes every file expanded from an IEEE 1800-2023 §33.3 [`LibMap`] into its
    /// mapped logical library.
    pub fn analyze_libmap(&mut self, libmap: &LibMap, opts: &Options) -> Result<usize, Error> {
        let mut count = 0;
        for (lib, path, incdirs) in libmap.expand_files() {
            let mut fopts = opts.clone();
            for inc in incdirs {
                if !fopts.include_dirs.contains(&inc) {
                    fopts.include_dirs.push(inc);
                }
            }
            self.analyze_file(&lib, &path, &fopts)?;
            count += 1;
        }
        Ok(count)
    }

    fn effective_search_order(&self, override_order: &[&str]) -> Vec<String> {
        let mut order: Vec<String> = if override_order.is_empty() {
            self.search_order.clone()
        } else {
            override_order.iter().map(|s| (*s).to_string()).collect()
        };
        for lib in self.libraries() {
            if !order.contains(&lib) {
                order.push(lib);
            }
        }
        order
    }

    /// Resolves a module, interface, program, package, or config symbol across logical
    /// libraries using `preferred_library` first, then `search_order`.
    pub fn resolve_symbol(
        &self,
        preferred_library: Option<&str>,
        symbol: &str,
        search_order: &[&str],
    ) -> Option<&AnalyzedUnitRecord> {
        let matches_sym = |rec: &AnalyzedUnitRecord| {
            rec.defined_packages.iter().any(|p| p == symbol)
                || rec.defined_modules.iter().any(|m| m == symbol)
                || rec.defined_configs.iter().any(|c| c == symbol)
        };
        if let Some(pref) = preferred_library {
            if let Some(rec) = self.units_in_library(pref).into_iter().find(|r| matches_sym(r)) {
                return Some(rec);
            }
        }
        for lib in self.effective_search_order(search_order) {
            if let Some(rec) = self.units_in_library(&lib).into_iter().find(|r| matches_sym(r)) {
                return Some(rec);
            }
        }
        None
    }

    /// Computes the deterministic cross-library and intra-library dependency graph over
    /// all analyzed units in this store.
    pub fn dependency_graph(&self) -> Vec<LibraryDependencyEdge> {
        let order = self.effective_search_order(&[]);
        let mut pkg_providers: HashMap<&str, Vec<(&str, &Path)>> = HashMap::new();
        let mut cell_providers: HashMap<&str, Vec<(&str, &Path)>> = HashMap::new();
        for rec in self.units.values() {
            for p in &rec.defined_packages {
                pkg_providers.entry(p.as_str()).or_default().push((rec.library.as_str(), rec.source_path.as_path()));
            }
            for m in &rec.defined_modules {
                cell_providers.entry(m.as_str()).or_default().push((rec.library.as_str(), rec.source_path.as_path()));
            }
        }

        let pick_provider = |from_lib: &str, cands: &[(&str, &Path)]| -> Option<(String, PathBuf)> {
            // Prefer provider in same library, then first match in `search_order`, then deterministic first.
            if let Some(&(lib, p)) = cands.iter().find(|&&(l, _)| l == from_lib) {
                return Some((lib.to_string(), p.to_path_buf()));
            }
            for lib_name in &order {
                if let Some(&(lib, p)) = cands.iter().find(|&&(l, _)| l == lib_name.as_str()) {
                    return Some((lib.to_string(), p.to_path_buf()));
                }
            }
            cands.first().map(|&(l, p)| (l.to_string(), p.to_path_buf()))
        };

        let mut edges = BTreeSet::new();
        for rec in self.units.values() {
            let mut pkg_refs: BTreeSet<&str> = rec.imported_packages.iter().map(String::as_str).collect();
            for qual in &rec.scoped_refs {
                if pkg_providers.contains_key(qual.as_str()) {
                    pkg_refs.insert(qual.as_str());
                }
            }
            for pkg in pkg_refs {
                if let Some(cands) = pkg_providers.get(pkg) {
                    if let Some((to_lib, to_unit)) = pick_provider(&rec.library, cands) {
                        if to_lib != rec.library || to_unit != rec.source_path {
                            edges.insert(LibraryDependencyEdge {
                                from_library: rec.library.clone(),
                                from_unit: rec.source_path.clone(),
                                to_library: to_lib,
                                to_unit,
                                kind: LibraryDepKind::PackageImport,
                                symbol: pkg.to_string(),
                            });
                        }
                    }
                }
            }
            for cell in &rec.instantiated_cells {
                if let Some(cands) = cell_providers.get(cell.as_str()) {
                    if let Some((to_lib, to_unit)) = pick_provider(&rec.library, cands) {
                        if to_lib != rec.library || to_unit != rec.source_path {
                            edges.insert(LibraryDependencyEdge {
                                from_library: rec.library.clone(),
                                from_unit: rec.source_path.clone(),
                                to_library: to_lib,
                                to_unit,
                                kind: LibraryDepKind::CellInstantiation,
                                symbol: cell.clone(),
                            });
                        }
                    }
                }
            }
        }
        edges.into_iter().collect()
    }

    fn reverse_dependents(&self, seeds: &[(String, PathBuf)]) -> Vec<(String, PathBuf)> {
        let edges = self.dependency_graph();
        let mut rev: HashMap<(String, PathBuf), Vec<(String, PathBuf)>> = HashMap::new();
        for e in edges {
            rev.entry((e.to_library, e.to_unit)).or_default().push((e.from_library, e.from_unit));
        }

        let mut visited: BTreeSet<(String, PathBuf)> = BTreeSet::new();
        let mut queue: VecDeque<(String, PathBuf)> = VecDeque::new();
        for seed in seeds {
            if visited.insert(seed.clone()) {
                queue.push_back(seed.clone());
            }
        }
        while let Some(cur) = queue.pop_front() {
            if let Some(deps) = rev.get(&cur) {
                for dep in deps {
                    if visited.insert(dep.clone()) {
                        queue.push_back(dep.clone());
                    }
                }
            }
        }
        visited.into_iter().collect()
    }

    /// Invalidates `(library, path)` and every transitively dependent unit across all
    /// logical libraries, evicting their cached parse trees and marking them stale.
    /// Returns the deterministic list of all invalidated `(library, path)` units.
    pub fn invalidate_unit(&mut self, library: &str, path: &Path) -> Vec<(String, PathBuf)> {
        let canonical_key = (library.to_string(), canon(path));
        let raw_key = (library.to_string(), path.to_path_buf());
        let seed = if self.units.contains_key(&canonical_key) { canonical_key } else { raw_key };
        let impacted = self.reverse_dependents(&[seed]);
        for key in &impacted {
            self.stale.insert(key.clone());
        }
        impacted
    }

    /// Scans all on-disk units and their resolved `` `include `` headers for content changes
    /// and returns the full transitive set of stale `(library, path)` units.
    pub fn detect_stale_units(&self) -> Vec<(String, PathBuf)> {
        let mut direct_stale: Vec<(String, PathBuf)> = self.stale.iter().cloned().collect();
        for (key, rec) in &self.units {
            if rec.is_virtual {
                continue;
            }
            let opts =
                Options { include_dirs: rec.include_dirs.clone(), defines: rec.defines.clone(), ..Options::default() };
            let source_changed = match std::fs::read(&rec.source_path) {
                Ok(bytes) => hash_source_and_opts(&bytes, &rec.library, &opts) != rec.content_hash,
                Err(_) => true,
            };
            if source_changed || !Self::unit_includes_unchanged(rec) {
                direct_stale.push(key.clone());
            }
        }
        if direct_stale.is_empty() {
            return Vec::new();
        }
        self.reverse_dependents(&direct_stale)
    }

    /// Re-analyzes every stale on-disk unit (including transitively invalidated dependents)
    /// and returns the list of refreshed `(library, path)` units.
    pub fn refresh_stale(&mut self, fallback_opts: &Options) -> Result<Vec<(String, PathBuf)>, Error> {
        let stale_units = self.detect_stale_units();
        for key in &stale_units {
            self.stale.insert(key.clone());
        }
        let mut refreshed = Vec::new();
        for (lib, path) in stale_units {
            let Some(rec) = self.units.get(&(lib.clone(), path.clone())).cloned() else {
                continue;
            };
            if rec.is_virtual {
                continue;
            }
            let mut opts = fallback_opts.clone();
            if !rec.include_dirs.is_empty() {
                opts.include_dirs = rec.include_dirs;
            }
            if !rec.defines.is_empty() {
                opts.defines = rec.defines;
            }
            self.analyze_file(&lib, &path, &opts)?;
            refreshed.push((lib, path));
        }
        Ok(refreshed)
    }

    /// Persists the logical library manifest, per-library indexes, dependency graph, and
    /// unit source snapshots to `self.store_dir`.
    pub fn save(&self) -> io::Result<()> {
        std::fs::create_dir_all(&self.store_dir)?;
        let libs_dir = self.store_dir.join("libraries");
        std::fs::create_dir_all(&libs_dir)?;

        // Write source snapshots so a fresh session can reload virtual or on-disk units.
        for (key, rec) in &self.units {
            if let (Some(rel), Some(src)) = (&rec.snapshot_rel_path, self.snapshots.get(key)) {
                let snap_path = self.store_dir.join(rel);
                if let Some(parent) = snap_path.parent() {
                    std::fs::create_dir_all(parent)?;
                }
                std::fs::write(&snap_path, src)?;
            }
        }

        // Write per-library unit index files (`libraries/<lib>.svlib`).
        for lib in self.libraries() {
            let mut lib_body = String::new();
            lib_body.push_str(&format!("SVLIB_LIB_V{LOGICAL_LIBRARY_STORE_VERSION}\n"));
            lib_body.push_str(&format!("library\t{}\n", escape_field(&lib)));
            for rec in self.units_in_library(&lib) {
                lib_body.push_str(&format!(
                    "unit\t{}\t{:016x}\t{:016x}\n",
                    escape_field(&rec.source_path.to_string_lossy()),
                    rec.content_hash,
                    rec.interface_hash
                ));
            }
            std::fs::write(libs_dir.join(format!("{}.svlib", sanitize_lib_segment(&lib))), lib_body)?;
        }

        // Build canonical manifest body and append an FNV-1a integrity checksum.
        let mut body = String::new();
        body.push_str(&format!("SVLIB_V{LOGICAL_LIBRARY_STORE_VERSION}\n"));
        body.push_str("search_order");
        for lib in &self.search_order {
            body.push('\t');
            body.push_str(&escape_field(lib));
        }
        body.push('\n');

        for rec in self.units.values() {
            body.push_str(&format!(
                "unit\t{}\t{}\t{:016x}\t{:016x}\t{}\t{}\n",
                escape_field(&rec.library),
                escape_field(&rec.source_path.to_string_lossy()),
                rec.content_hash,
                rec.interface_hash,
                if rec.is_virtual { "1" } else { "0" },
                escape_field(rec.snapshot_rel_path.as_deref().unwrap_or("")),
            ));
            for inc in &rec.include_dirs {
                body.push_str(&format!("incdir\t{}\n", escape_field(&inc.to_string_lossy())));
            }
            for def in &rec.defines {
                body.push_str(&format!("define\t{}\n", escape_field(def)));
            }
            for (inc_p, inc_h) in &rec.included_files {
                body.push_str(&format!("include\t{}\t{:016x}\n", escape_field(&inc_p.to_string_lossy()), inc_h));
            }
            for m in &rec.defined_modules {
                body.push_str(&format!("def_mod\t{}\n", escape_field(m)));
            }
            for p in &rec.defined_packages {
                body.push_str(&format!("def_pkg\t{}\n", escape_field(p)));
            }
            for c in &rec.defined_configs {
                body.push_str(&format!("def_cfg\t{}\n", escape_field(c)));
            }
            for p in &rec.imported_packages {
                body.push_str(&format!("imp_pkg\t{}\n", escape_field(p)));
            }
            for r in &rec.scoped_refs {
                body.push_str(&format!("scoped_ref\t{}\n", escape_field(r)));
            }
            for cell in &rec.instantiated_cells {
                body.push_str(&format!("inst_cell\t{}\n", escape_field(cell)));
            }
            body.push_str("end_unit\n");
        }

        for edge in self.dependency_graph() {
            body.push_str(&format!(
                "dep\t{}\t{}\t{}\t{}\t{}\t{}\n",
                escape_field(&edge.from_library),
                escape_field(&edge.from_unit.to_string_lossy()),
                escape_field(&edge.to_library),
                escape_field(&edge.to_unit.to_string_lossy()),
                edge.kind.as_str(),
                escape_field(&edge.symbol),
            ));
        }

        let checksum = fnv1a_bytes(body.as_bytes());
        let mut full = body;
        full.push_str(&format!("checksum\t{checksum:016x}\n"));
        std::fs::write(self.store_dir.join("manifest.svlib"), full)?;
        Ok(())
    }

    /// Loads a previously persisted [`LogicalLibraryStore`] from `store_dir` in a fresh session.
    pub fn load(store_dir: impl Into<PathBuf>) -> io::Result<Self> {
        let store_dir = store_dir.into();
        let raw = std::fs::read_to_string(store_dir.join("manifest.svlib"))?;
        let Some(chk_pos) = raw.rfind("checksum\t") else {
            return Err(io::Error::new(io::ErrorKind::InvalidData, "logical library manifest missing checksum"));
        };
        let body = &raw[..chk_pos];
        let chk_line = raw[chk_pos..].trim();
        let expected_hex = chk_line
            .strip_prefix("checksum\t")
            .ok_or_else(|| io::Error::new(io::ErrorKind::InvalidData, "malformed manifest checksum line"))?;
        let expected_chk = u64::from_str_radix(expected_hex, 16)
            .map_err(|_| io::Error::new(io::ErrorKind::InvalidData, "invalid manifest checksum hex"))?;
        let actual_chk = fnv1a_bytes(body.as_bytes());
        if actual_chk != expected_chk {
            return Err(io::Error::new(io::ErrorKind::InvalidData, "logical library manifest checksum mismatch"));
        }

        let mut lines = body.lines();
        let header =
            lines.next().ok_or_else(|| io::Error::new(io::ErrorKind::InvalidData, "empty logical library manifest"))?;
        if header != format!("SVLIB_V{LOGICAL_LIBRARY_STORE_VERSION}") {
            return Err(io::Error::new(
                io::ErrorKind::InvalidData,
                format!("unsupported logical library manifest header '{header}'"),
            ));
        }

        let mut store = Self::new(store_dir.clone());
        store.search_order.clear();
        let mut cur: Option<AnalyzedUnitRecord> = None;

        for line in lines {
            if line.is_empty() {
                continue;
            }
            let parts: Vec<&str> = line.split('\t').collect();
            match parts[0] {
                "search_order" => {
                    for p in &parts[1..] {
                        store.search_order.push(unescape_field(p)?);
                    }
                }
                "unit" => {
                    if parts.len() != 7 {
                        return Err(io::Error::new(io::ErrorKind::InvalidData, "malformed unit record in manifest"));
                    }
                    let library = unescape_field(parts[1])?;
                    let source_path = PathBuf::from(unescape_field(parts[2])?);
                    let content_hash = u64::from_str_radix(parts[3], 16)
                        .map_err(|_| io::Error::new(io::ErrorKind::InvalidData, "invalid unit content hash"))?;
                    let interface_hash = u64::from_str_radix(parts[4], 16)
                        .map_err(|_| io::Error::new(io::ErrorKind::InvalidData, "invalid unit interface hash"))?;
                    let is_virtual = parts[5] == "1";
                    let snap = unescape_field(parts[6])?;
                    cur = Some(AnalyzedUnitRecord {
                        library,
                        source_path,
                        content_hash,
                        interface_hash,
                        include_dirs: Vec::new(),
                        defines: Vec::new(),
                        included_files: Vec::new(),
                        defined_modules: Vec::new(),
                        defined_packages: Vec::new(),
                        defined_configs: Vec::new(),
                        imported_packages: Vec::new(),
                        scoped_refs: Vec::new(),
                        instantiated_cells: Vec::new(),
                        is_virtual,
                        snapshot_rel_path: if snap.is_empty() { None } else { Some(snap) },
                    });
                }
                "incdir" if parts.len() == 2 => {
                    if let Some(u) = &mut cur {
                        u.include_dirs.push(PathBuf::from(unescape_field(parts[1])?));
                    }
                }
                "define" if parts.len() == 2 => {
                    if let Some(u) = &mut cur {
                        u.defines.push(unescape_field(parts[1])?);
                    }
                }
                "include" if parts.len() == 3 => {
                    if let Some(u) = &mut cur {
                        let p = PathBuf::from(unescape_field(parts[1])?);
                        let h = u64::from_str_radix(parts[2], 16)
                            .map_err(|_| io::Error::new(io::ErrorKind::InvalidData, "invalid include hash"))?;
                        u.included_files.push((p, h));
                    }
                }
                "def_mod" if parts.len() == 2 => {
                    if let Some(u) = &mut cur {
                        u.defined_modules.push(unescape_field(parts[1])?);
                    }
                }
                "def_pkg" if parts.len() == 2 => {
                    if let Some(u) = &mut cur {
                        u.defined_packages.push(unescape_field(parts[1])?);
                    }
                }
                "def_cfg" if parts.len() == 2 => {
                    if let Some(u) = &mut cur {
                        u.defined_configs.push(unescape_field(parts[1])?);
                    }
                }
                "imp_pkg" if parts.len() == 2 => {
                    if let Some(u) = &mut cur {
                        u.imported_packages.push(unescape_field(parts[1])?);
                    }
                }
                "scoped_ref" if parts.len() == 2 => {
                    if let Some(u) = &mut cur {
                        u.scoped_refs.push(unescape_field(parts[1])?);
                    }
                }
                "inst_cell" if parts.len() == 2 => {
                    if let Some(u) = &mut cur {
                        u.instantiated_cells.push(unescape_field(parts[1])?);
                    }
                }
                "end_unit" => {
                    if let Some(u) = cur.take() {
                        let key = (u.library.clone(), u.source_path.clone());
                        if let Some(rel) = &u.snapshot_rel_path {
                            let snap_path = store_dir.join(rel);
                            if let Ok(src) = std::fs::read_to_string(&snap_path) {
                                store.snapshots.insert(key.clone(), src);
                            }
                        }
                        store.units.insert(key, u);
                    }
                }
                "dep" => {
                    // Derived deterministically from units; accepted for forward readability.
                }
                _ => {
                    return Err(io::Error::new(
                        io::ErrorKind::InvalidData,
                        format!("unexpected manifest directive '{}'", parts[0]),
                    ));
                }
            }
        }
        if store.search_order.is_empty() {
            store.search_order.push("work".to_string());
        }
        Ok(store)
    }

    /// Reconstructs parsed trees for all units across logical libraries in `lib_search_order`
    /// (auto-refreshing any stale on-disk units first).
    pub fn load_trees(&mut self, lib_search_order: &[&str]) -> Result<Vec<Tree>, Error> {
        let _ = self.refresh_stale(&Options::default())?;
        let order = self.effective_search_order(lib_search_order);
        let mut ordered_keys: Vec<(String, PathBuf)> = Vec::with_capacity(self.units.len());
        for lib in &order {
            for (k_lib, k_path) in self.units.keys() {
                if k_lib == lib {
                    ordered_keys.push((k_lib.clone(), k_path.clone()));
                }
            }
        }

        let mut out = Vec::with_capacity(ordered_keys.len());
        for key in ordered_keys {
            let Some(rec) = self.units.get(&key).cloned() else {
                continue;
            };
            let opts =
                Options { include_dirs: rec.include_dirs.clone(), defines: rec.defines.clone(), ..Options::default() };
            let mut tree = if !rec.is_virtual && rec.source_path.is_file() {
                sv_syntax::parse_file(&rec.source_path, opts)
            } else if let Some(src) = self.snapshots.get(&key) {
                sv_syntax::parse_source(src, rec.source_path.to_string_lossy().as_ref(), opts)
            } else {
                return Err(Error(format!(
                    "missing source or persisted snapshot for '{}:{}'",
                    rec.library,
                    rec.source_path.display()
                )));
            };
            tree.library = rec.library != "work";
            tree.library_name = Some(rec.library.clone());
            out.push(tree);
        }
        Ok(out)
    }

    /// Elaborates `tops` from the persisted logical libraries in `lib_search_order`,
    /// resolving cross-library packages, modules, and IEEE 1800-2023 Clause 33 configs.
    pub fn elaborate(
        &mut self,
        tops: &[String],
        lib_search_order: &[&str],
        overrides: &[(String, String)],
    ) -> Result<Elaborated, Error> {
        let trees = self.load_trees(lib_search_order)?;
        Ok(elaborate_with_params(&trees, tops, overrides))
    }
}

fn sanitize_lib_segment(lib: &str) -> String {
    lib.chars().map(|c| if c.is_ascii_alphanumeric() || c == '_' || c == '-' { c } else { '_' }).collect()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn strip_libmap_comments_is_utf8_safe_and_handles_unterminated_block() {
        let src = "library café /* block // comment */ \"dir/é.sv\"; // line\n/* unclosed";
        let stripped = strip_libmap_comments(src);
        assert!(stripped.contains("café"), "{stripped:?}");
        assert!(stripped.contains("\"dir/é.sv\""), "{stripped:?}");
        assert!(!stripped.contains("unclosed"), "{stripped:?}");
    }

    #[test]
    fn expand_spec_handles_directory_globs_and_symlink_cycles() {
        let dir = std::env::temp_dir().join(format!("sv-lib-glob-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(dir.join("rtl/sub")).unwrap();
        std::fs::write(dir.join("rtl/sub/top.sv"), "module top; endmodule\n").unwrap();
        #[cfg(unix)]
        let _ = std::os::unix::fs::symlink(dir.join("rtl"), dir.join("rtl/sub/loop_dir"));

        let spec = format!("{}/rtl/*/top.sv", dir.display());
        let found = expand_spec(&spec);
        assert_eq!(found, vec![dir.join("rtl/sub/top.sv")]);

        let _ = std::fs::remove_dir_all(&dir);
    }
}
