//! `` `include `` directive handling and directory-cached include path resolution.

use std::collections::{HashMap, HashSet};
use std::ffi::OsString;
use std::path::{Component, Path, PathBuf};
use std::sync::Arc;

use sv_lexer::Kind;

use crate::{overlay, IncludeEdge, Preprocessor, T};

/// Cached directory listing entry for `resolve_include`.
pub(super) enum DirEntries {
    /// Immediate entry filenames present in the directory.
    Entries(HashSet<OsString>),
    /// Directory does not exist or is not a directory.
    Missing,
    /// Directory could not be listed (e.g. execute-only permissions); fall back to `includable`.
    Fallback,
}

impl Preprocessor {
    // ---- `include ---------------------------------------------------------

    pub(super) fn directive_include(&mut self, d: &T) {
        let Some(first) = self.line_next() else {
            self.diag(d.origin, "`include without a file name".into());
            return;
        };
        let (name, angle) = match first.kind {
            Kind::StringLiteral => (first.text[1..first.text.len() - 1].to_string(), false),
            _ if &*first.text == "<" => {
                let mut s = String::new();
                while let Some(t) = self.line_next() {
                    if &*t.text == ">" {
                        break;
                    }
                    if t.space_before && !s.is_empty() {
                        s.push(' ');
                    }
                    s.push_str(&t.text);
                }
                (s, true)
            }
            Kind::Directive => {
                // `include `FILE: expand the macro and take the string it gives.
                let name = first.text[1..].to_string();
                let Some(m) = self.macros.get(&name).cloned() else {
                    self.diag(first.origin, format!("unknown macro `{name} in `include"));
                    return;
                };
                let depth = self.frames.len();
                self.expand(&first, &name, &m, false);
                let mut text = None;
                // Take the expansion's tokens only: `raw_next` would go on to the token after
                // the directive once the expansion is used up (and past the end of the file,
                // dropping the frame the include is resolved against).
                while self.frames.len() > depth {
                    let f = self.frames.last_mut().expect("deeper than depth");
                    let Some(t) = f.toks.pop_front() else {
                        self.frames.pop();
                        continue;
                    };
                    if t.kind == Kind::StringLiteral && text.is_none() {
                        text = Some(t.text[1..t.text.len() - 1].to_string());
                    }
                }
                match text {
                    Some(s) => (s, false),
                    None => {
                        self.diag(first.origin, "`include macro gives no file name".into());
                        return;
                    }
                }
            }
            _ => {
                self.diag(first.origin, "`include needs \"file\" or <file>".into());
                return;
            }
        };
        if self.frames.iter().filter(|f| f.file.is_some()).count() >= self.opts.max_include_depth {
            self.diag(d.origin, "`include nested too deeply".into());
            return;
        }
        match self.resolve_include(&name, angle) {
            Some(path) => match overlay::read(&path) {
                Ok(src) => {
                    let id = self.add_file(path, &src);
                    self.out.includes.push(IncludeEdge {
                        origin: d.origin,
                        target_file: id,
                        raw_name: Arc::from(name.as_str()),
                    });
                    self.push_file(id);
                }
                Err(e) => self.diag(d.origin, format!("cannot read {}: {e}", path.display())),
            },
            None => self.diag(d.origin, format!("cannot find include file \"{name}\"")),
        }
    }

    fn resolve_include(&mut self, name: &str, angle: bool) -> Option<PathBuf> {
        let p = Path::new(name);
        if p.is_absolute() {
            return (overlay::get(p).is_some() || includable(p)).then(|| p.to_path_buf());
        }
        if !angle {
            if let Some(f) = self.current_file() {
                if let Some(dir) = self.paths[f as usize].parent() {
                    if let Some(c) = resolve_in_dir(&mut self.dir_cache, dir, p) {
                        return Some(c);
                    }
                }
            }
        }
        for dir in &self.opts.include_dirs {
            if let Some(c) = resolve_in_dir(&mut self.dir_cache, dir, p) {
                return Some(c);
            }
        }
        None
    }
}

fn dir_entries<'a>(cache: &'a mut HashMap<PathBuf, DirEntries>, dir: &Path) -> &'a DirEntries {
    if !cache.contains_key(dir) {
        let entry = match std::fs::read_dir(dir) {
            Ok(rd) => {
                let mut names = HashSet::new();
                for item in rd.flatten() {
                    names.insert(item.file_name());
                }
                DirEntries::Entries(names)
            }
            Err(e) if e.kind() == std::io::ErrorKind::NotFound || !dir.is_dir() => DirEntries::Missing,
            Err(_) => DirEntries::Fallback,
        };
        cache.insert(dir.to_path_buf(), entry);
    }
    cache.get(dir).expect("just inserted")
}

/// Resolves relative include `rel` inside `dir`, checking in-memory overlays
/// first, then filtering via the cached `read_dir` filename set before calling
/// `includable`.
fn resolve_in_dir(cache: &mut HashMap<PathBuf, DirEntries>, dir: &Path, rel: &Path) -> Option<PathBuf> {
    let candidate = dir.join(rel);
    if overlay::get(&candidate).is_some() {
        return Some(candidate);
    }
    let first_normal = rel.components().find(|c| !matches!(c, Component::CurDir)).and_then(|c| match c {
        Component::Normal(name) => Some(name),
        _ => None,
    });
    if let Some(first) = first_normal {
        let lookup_dir = if dir.as_os_str().is_empty() { Path::new(".") } else { dir };
        match dir_entries(cache, lookup_dir) {
            DirEntries::Missing => return None,
            DirEntries::Entries(names) if !names.contains(first) => return None,
            DirEntries::Entries(_) | DirEntries::Fallback => {}
        }
    }
    includable(&candidate).then_some(candidate)
}

/// A file `include can read: anything but a directory, so device files
/// such as `/dev/null` work too.
fn includable(p: &Path) -> bool {
    p.exists() && !p.is_dir()
}
