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

use std::collections::{BTreeSet, HashSet};
use std::path::{Path, PathBuf};

use sv_source::FileList;
use sv_syntax::{Options, SyntaxKind, Tree};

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

fn strip_libmap_comments(src: &str) -> String {
    let bytes = src.as_bytes();
    let mut out = String::with_capacity(src.len());
    let mut i = 0;
    while i < bytes.len() {
        let prev_is_delim = i == 0 || matches!(bytes[i - 1], b' ' | b'\t' | b'\r' | b'\n' | b';' | b',');
        if prev_is_delim && i + 1 < bytes.len() && bytes[i] == b'/' && bytes[i + 1] == b'/' {
            i += 2;
            while i < bytes.len() && bytes[i] != b'\n' {
                i += 1;
            }
        } else if prev_is_delim && i + 1 < bytes.len() && bytes[i] == b'/' && bytes[i + 1] == b'*' {
            i += 2;
            while i + 1 < bytes.len() && !(bytes[i] == b'*' && bytes[i + 1] == b'/') {
                i += 1;
            }
            if i + 1 < bytes.len() {
                i += 2;
            }
        } else {
            out.push(bytes[i] as char);
            i += 1;
        }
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

fn collect_files_recursive(dir: &Path, out: &mut Vec<PathBuf>) {
    let Ok(entries) = std::fs::read_dir(dir) else { return };
    let mut sorted: Vec<PathBuf> = entries.flatten().map(|e| e.path()).collect();
    sorted.sort();
    for p in sorted {
        if p.is_dir() {
            collect_files_recursive(&p, out);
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
    let root = match prefix.rfind(['/', '\\']) {
        Some(idx) if idx > 0 => PathBuf::from(&prefix[..idx]),
        Some(_) => PathBuf::from("/"),
        None => PathBuf::from("."),
    };
    let mut all = Vec::new();
    if spec.contains("...") {
        collect_files_recursive(&root, &mut all);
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
