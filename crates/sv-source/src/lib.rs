//! Simulator file lists, read the way VCS, Xcelium and Slang read them.
//!
//! [`FileList::read`], [`FileList::read_relative`], and [`FileList::read_args`]
//! follow `-f`/`-F` nesting and `-C <dir>` directory changes, expand `$VAR`,
//! `${VAR}` and `$(VAR)`, and sort every token into sources, include
//! directories, defines, library directories and files, library extensions,
//! parameter overrides, timescale, and simulator options. Every item keeps
//! where it came from, and every problem (a missing file or directory, an
//! undefined variable, a list that includes itself) is reported with that
//! origin rather than stopping the read.
//!
//! Path rules: `-f` resolves paths inside the list against the effective
//! working directory; `-F` resolves them against the list's own directory.
//! `-C <dir>` changes the resolution directory for subsequent tokens in the
//! current scope (and any nested `-f` lists included after it), restoring the
//! caller's directory when a nested `-f`/`-F` file list ends. Absolute paths
//! are kept as written.

#![warn(missing_docs)]

pub mod owners;

use std::collections::BTreeMap;
use std::fmt;
use std::path::{Path, PathBuf};

/// Where a token came from: a file list and line, or the command line (line 0).
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Origin {
    /// The file list, or `None` for the command line.
    pub file: Option<PathBuf>,
    /// 1-based line in that list; 0 on the command line.
    pub line: u32,
}

impl fmt::Display for Origin {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match &self.file {
            Some(p) => write!(f, "{}:{}", p.display(), self.line),
            None => f.write_str("<command line>"),
        }
    }
}

/// A value read from a file list, with where it was read.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Item<T> {
    /// The value.
    pub value: T,
    /// Where it was read.
    pub origin: Origin,
}

/// Which simulator's option spellings to accept.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Dialect {
    /// Accept both simulators' spellings (the default).
    Any,
    /// Synopsys VCS only (`-ntb_opts uvm-x.y`).
    Vcs,
    /// Cadence Xcelium only (`-uvm`, `-uvmhome`).
    Xcelium,
}

/// How bad a [`Diagnostic`] is.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Severity {
    /// The list cannot be used as written (a missing file, an undefined variable).
    Error,
    /// Worth a look, but the list still reads.
    Warning,
}

/// A problem found while reading, with where it was found.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Diagnostic {
    /// How bad it is.
    pub severity: Severity,
    /// What is wrong.
    pub message: String,
    /// Where it was found.
    pub origin: Origin,
}

/// What the simulator is asked to do about UVM.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct UvmRequest {
    /// `-uvm` (Xcelium) or `-ntb_opts uvm*` (VCS).
    pub requested: bool,
    /// `-uvmhome <dir>` (Xcelium), or the version in `-ntb_opts uvm-1.2`.
    pub home_or_version: Option<String>,
}

/// IEEE 1800-2023 §3.12.1 compilation-unit grouping mode.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum CompilationUnitMode {
    /// Multi-file compilation unit (`-mfcu` / `--single-unit`): shared preprocessor and `$unit`.
    MultiFile,
    /// Single-file compilation unit (`-sfcu` / `--separate-units`): per-file isolated preprocessor and `$unit`.
    SingleFile,
}

/// Chronological macro define/undefine operation recorded while parsing a file list.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum DefineOp {
    /// Index into [`FileList::defines`].
    Define(usize),
    /// Index into [`FileList::undefines`].
    Undefine(usize),
}

/// Everything a set of compile options names, sorted by what it is. Built by
/// [`FileList::read`] or [`FileList::read_args`]; nothing is lost, so the
/// list can be written back out.
#[derive(Clone, Debug, Default)]
pub struct FileList {
    /// SystemVerilog and Verilog sources, in order.
    pub sources: Vec<Item<PathBuf>>,
    /// C, C++ and object files (`date.c`, `dpi.so`): simulators hand these
    /// to the C compiler or linker, so they are not SystemVerilog sources.
    pub foreign: Vec<Item<PathBuf>>,
    /// `+incdir+` / `-incdir` directories, in order.
    pub include_dirs: Vec<Item<PathBuf>>,
    /// Name and optional value, in order; a later define wins.
    pub defines: Vec<Item<(String, Option<String>)>>,
    /// `+undefine+` names.
    pub undefines: Vec<Item<String>>,
    /// `-y <dir>`: modules are looked up there by name.
    pub library_dirs: Vec<Item<PathBuf>>,
    /// `-v <file>`: a library file, read only for what it defines.
    pub library_files: Vec<Item<PathBuf>>,
    /// `+libext+.v+.sv`, `-libext .sv`: extensions tried in library dirs.
    pub library_exts: Vec<String>,
    /// `-libmap <file>` / `--libmap <file>`: IEEE 1800-2023 §33.3 library map files.
    pub libmaps: Vec<Item<PathBuf>>,
    /// `-top` names.
    pub top: Vec<Item<String>>,
    /// Top-level or hierarchical parameter overrides (`-G name=val`,
    /// `--param name=val`, `-pvalue+name=val`), in order; a later override for
    /// the same parameter wins.
    pub param_overrides: Vec<Item<(String, String)>>,
    /// `-timescale` value, the last one given.
    pub timescale: Option<Item<String>>,
    /// Explicit compilation-unit mode (`-mfcu` / `-sfcu`), the last one given.
    pub compilation_unit: Option<CompilationUnitMode>,
    /// What was asked about UVM.
    pub uvm: UvmRequest,
    /// Simulator options with no meaning to a front end (`-l run.log`,
    /// `+acc`, `-debug_access+all`), kept for reports and round trips.
    pub ignored: Vec<Item<String>>,
    /// Every file list read, in order.
    pub lists: Vec<PathBuf>,
    /// Every problem found, in order.
    pub diagnostics: Vec<Diagnostic>,
    /// Chronological sequence of define and undefine operations so
    /// [`Self::effective_defines`] respects `+undefine+FOO +define+FOO=2`.
    define_ops: Vec<DefineOp>,
}

/// Options that take the next token as their value and mean nothing to a
/// front end. Matched case-sensitively, as the simulators do.
const SKIP_WITH_VALUE: &[&str] = &[
    "-l",
    "-o",
    "-log",
    "-logfile",
    "-work",
    "-access",
    "-cm",
    "-cm_dir",
    "-cm_name",
    "-licqueue_timeout",
    "-xmlibdirname",
    "-xmlibdirpath",
    "-input",
    "-ucli",
    "-do",
    "-gui_config",
    "-assert",
    "-covfile",
    "-covtest",
    "-covworkdir",
    "-seed",
    "-svseed",
    "-snapshot",
    "-reflib",
    "-makelib",
    "-lib",
    "-Mdir",
    "-P",
    "-ntb_define",
    "-ntb_incdir",
    "-errormax",
    "-timeout",
    "-profile",
];

/// A C, C++ or object file by its extension.
pub fn is_foreign(p: &Path) -> bool {
    let ext = p.extension().and_then(|e| e.to_str()).unwrap_or("").to_ascii_lowercase();
    matches!(ext.as_str(), "c" | "cc" | "cpp" | "cxx" | "c++" | "o" | "a" | "so" | "dylib" | "dll")
}

/// Variables for `$VAR` expansion; the process environment by default.
pub trait Env {
    /// The value of variable `name`, if set.
    fn get(&self, name: &str) -> Option<String>;
}

/// The process environment ([`std::env::var`]).
pub struct ProcessEnv;

impl Env for ProcessEnv {
    fn get(&self, name: &str) -> Option<String> {
        std::env::var(name).ok()
    }
}

impl Env for BTreeMap<String, String> {
    fn get(&self, name: &str) -> Option<String> {
        BTreeMap::get(self, name).cloned()
    }
}

struct Token {
    text: String,
    line: u32,
}

/// Splits a file list into tokens: whitespace separated, `"..."` and `'...'`
/// quoting, `//` and `#` line comments, `/* */` block comments.
fn tokenize(text: &str) -> Vec<Token> {
    let mut out = Vec::new();
    let mut cur = String::new();
    let mut cur_line = 1;
    let mut line = 1u32;
    let mut chars = text.chars().peekable();
    let mut quote: Option<char> = None;
    let flush = |cur: &mut String, out: &mut Vec<Token>, l: u32| {
        if !cur.is_empty() {
            out.push(Token { text: std::mem::take(cur), line: l });
        }
    };
    while let Some(ch) = chars.next() {
        if let Some(q) = quote {
            if ch == q {
                quote = None;
            } else {
                if ch == '\n' {
                    line += 1;
                }
                cur.push(ch);
            }
            continue;
        }
        match ch {
            '"' | '\'' => {
                if cur.is_empty() {
                    cur_line = line;
                }
                quote = Some(ch);
            }
            '\n' => {
                flush(&mut cur, &mut out, cur_line);
                line += 1;
            }
            c if c.is_whitespace() => flush(&mut cur, &mut out, cur_line),
            '/' if cur.is_empty() && chars.peek() == Some(&'/') => {
                for c in chars.by_ref() {
                    if c == '\n' {
                        line += 1;
                        break;
                    }
                }
            }
            '/' if cur.is_empty() && chars.peek() == Some(&'*') => {
                chars.next();
                let mut prev = ' ';
                for c in chars.by_ref() {
                    if c == '\n' {
                        line += 1;
                    }
                    if prev == '*' && c == '/' {
                        break;
                    }
                    prev = c;
                }
            }
            '#' if cur.is_empty() => {
                for c in chars.by_ref() {
                    if c == '\n' {
                        line += 1;
                        break;
                    }
                }
            }
            c => {
                if cur.is_empty() {
                    cur_line = line;
                }
                cur.push(c);
            }
        }
    }
    flush(&mut cur, &mut out, cur_line);
    out
}

/// Expands `$VAR`, `${VAR}` and `$(VAR)`; returns the names it could not find.
fn expand(text: &str, env: &dyn Env) -> (String, Vec<String>) {
    let mut out = String::with_capacity(text.len());
    let mut missing = Vec::new();
    let bytes: Vec<char> = text.chars().collect();
    let mut i = 0;
    while i < bytes.len() {
        if bytes[i] != '$' || i + 1 >= bytes.len() {
            out.push(bytes[i]);
            i += 1;
            continue;
        }
        let (name, next) = match bytes[i + 1] {
            open @ ('{' | '(') => {
                let close = if open == '{' { '}' } else { ')' };
                match bytes[i + 2..].iter().position(|&c| c == close) {
                    Some(n) => (bytes[i + 2..i + 2 + n].iter().collect::<String>(), i + 3 + n),
                    None => {
                        out.push('$');
                        i += 1;
                        continue;
                    }
                }
            }
            c if c.is_ascii_alphabetic() || c == '_' => {
                let n = bytes[i + 1..].iter().take_while(|c| c.is_ascii_alphanumeric() || **c == '_').count();
                (bytes[i + 1..i + 1 + n].iter().collect::<String>(), i + 1 + n)
            }
            _ => {
                out.push('$');
                i += 1;
                continue;
            }
        };
        match env.get(&name) {
            Some(v) => out.push_str(&v),
            None => {
                missing.push(name.clone());
                out.push_str(&format!("${{{name}}}"));
            }
        }
        i = next;
    }
    (out, missing)
}

fn split_define(d: &str) -> (String, Option<String>) {
    match d.split_once('=') {
        Some((n, v)) => (n.to_string(), Some(v.to_string())),
        None => (d.to_string(), None),
    }
}

/// A plus-option's values: `+incdir+a+b` gives ["a", "b"].
fn plus_values<'a>(tok: &'a str, prefix: &str) -> Option<Vec<&'a str>> {
    let rest = tok.strip_prefix(prefix)?;
    Some(rest.split('+').filter(|s| !s.is_empty()).collect())
}

struct Reader<'e> {
    env: &'e dyn Env,
    dialect: Dialect,
    out: FileList,
    stack: Vec<PathBuf>,
}

impl Reader<'_> {
    fn diag(&mut self, severity: Severity, message: String, origin: &Origin) {
        self.out.diagnostics.push(Diagnostic { severity, message, origin: origin.clone() });
    }

    fn path(&self, raw: &str, base: &Path) -> PathBuf {
        let p = PathBuf::from(raw);
        if p.is_absolute() {
            p
        } else {
            base.join(p)
        }
    }

    fn check_exists(&mut self, p: &Path, what: &str, origin: &Origin) {
        if !p.exists() {
            self.diag(Severity::Error, format!("{what} not found: {}", p.display()), origin);
        }
    }

    fn check_dir(&mut self, p: &Path, what: &str, origin: &Origin) {
        if !p.exists() {
            self.diag(Severity::Error, format!("{what} not found: {}", p.display()), origin);
        } else if !p.is_dir() {
            self.diag(Severity::Error, format!("{what} is not a directory: {}", p.display()), origin);
        }
    }

    fn push_define(&mut self, value: (String, Option<String>), origin: Origin) {
        let idx = self.out.defines.len();
        self.out.defines.push(Item { value, origin });
        self.out.define_ops.push(DefineOp::Define(idx));
    }

    fn push_undefine(&mut self, value: String, origin: Origin) {
        let idx = self.out.undefines.len();
        self.out.undefines.push(Item { value, origin });
        self.out.define_ops.push(DefineOp::Undefine(idx));
    }

    fn push_libext(&mut self, ext: &str) {
        if !ext.is_empty() && !self.out.library_exts.iter().any(|e| e == ext) {
            self.out.library_exts.push(ext.to_string());
        }
    }

    fn push_param(&mut self, raw: &str, origin: &Origin) {
        match raw.split_once('=') {
            Some((name, val)) if !name.trim().is_empty() => {
                self.out
                    .param_overrides
                    .push(Item { value: (name.trim().to_string(), val.trim().to_string()), origin: origin.clone() });
            }
            _ => {
                self.diag(Severity::Error, format!("parameter override needs '<name>=<value>': {raw}"), origin);
            }
        }
    }

    fn read_list(&mut self, list: &Path, relative_to_list: bool, cwd: &Path, origin: &Origin) {
        let canon = list.canonicalize().unwrap_or_else(|_| list.to_path_buf());
        if self.stack.contains(&canon) {
            self.diag(Severity::Error, format!("file list includes itself: {}", list.display()), origin);
            return;
        }
        let text = match std::fs::read_to_string(list) {
            Ok(t) => t,
            Err(e) => {
                self.diag(Severity::Error, format!("cannot read file list {}: {e}", list.display()), origin);
                return;
            }
        };
        self.out.lists.push(list.to_path_buf());
        self.stack.push(canon);
        let base = if relative_to_list {
            list.parent().map(Path::to_path_buf).unwrap_or_else(|| cwd.to_path_buf())
        } else {
            cwd.to_path_buf()
        };
        let tokens = tokenize(&text);
        self.process(tokens, Some(list), &base, cwd);
        self.stack.pop();
    }

    fn process(&mut self, tokens: Vec<Token>, list: Option<&Path>, base: &Path, cwd: &Path) {
        let mut base = base.to_path_buf();
        let mut eff_cwd = cwd.to_path_buf();
        let mut i = 0;
        while i < tokens.len() {
            let origin = Origin { file: list.map(Path::to_path_buf), line: tokens[i].line };
            let (tok, missing) = expand(&tokens[i].text, self.env);
            for m in missing {
                self.diag(Severity::Error, format!("undefined variable ${m}"), &origin);
            }
            // The value of an option written as two tokens.
            let value = |i: &mut usize, me: &mut Self| -> Option<String> {
                if *i + 1 < tokens.len() {
                    *i += 1;
                    let (v, missing) = expand(&tokens[*i].text, me.env);
                    for m in missing {
                        me.diag(Severity::Error, format!("undefined variable ${m}"), &origin);
                    }
                    Some(v)
                } else {
                    me.diag(Severity::Error, format!("{tok} needs a value"), &origin);
                    None
                }
            };
            let item = |v: PathBuf| Item { value: v, origin: origin.clone() };
            let xcelium = self.dialect != Dialect::Vcs;
            let vcs = self.dialect != Dialect::Xcelium;

            if tok == "-C" {
                if let Some(v) = value(&mut i, self) {
                    let p = self.path(&v, &base);
                    self.check_dir(&p, "working directory", &origin);
                    base = p.clone();
                    eff_cwd = p;
                }
            } else if tok == "-f" || tok == "-F" {
                if let Some(v) = value(&mut i, self) {
                    let p = self.path(&v, &base);
                    self.read_list(&p, tok == "-F", &eff_cwd, &origin);
                }
            } else if let Some(dirs) = plus_values(&tok, "+incdir+") {
                for d in dirs {
                    let p = self.path(d, &base);
                    self.check_exists(&p, "include directory", &origin);
                    self.out.include_dirs.push(item(p));
                }
            } else if (xcelium && tok == "-incdir") || tok == "-I" || tok == "-i" {
                if let Some(v) = value(&mut i, self) {
                    let p = self.path(&v, &base);
                    self.check_exists(&p, "include directory", &origin);
                    self.out.include_dirs.push(item(p));
                }
            } else if let Some(rest) = tok.strip_prefix("-I").filter(|r| !r.is_empty()) {
                let p = self.path(rest, &base);
                self.check_exists(&p, "include directory", &origin);
                self.out.include_dirs.push(item(p));
            } else if let Some(defs) = plus_values(&tok, "+define+") {
                for d in defs {
                    self.push_define(split_define(d), origin.clone());
                }
            } else if (xcelium && tok == "-define") || tok == "-D" {
                if let Some(v) = value(&mut i, self) {
                    self.push_define(split_define(&v), origin.clone());
                }
            } else if let Some(rest) = tok.strip_prefix("-D").filter(|r| !r.is_empty()) {
                self.push_define(split_define(rest), origin.clone());
            } else if let Some(names) = plus_values(&tok, "+undefine+") {
                for n in names {
                    self.push_undefine(n.to_string(), origin.clone());
                }
            } else if xcelium && tok == "-undefine" {
                if let Some(v) = value(&mut i, self) {
                    self.push_undefine(v, origin.clone());
                }
            } else if tok == "-y" {
                if let Some(v) = value(&mut i, self) {
                    let p = self.path(&v, &base);
                    self.check_exists(&p, "library directory", &origin);
                    self.out.library_dirs.push(item(p));
                }
            } else if tok == "-v" {
                if let Some(v) = value(&mut i, self) {
                    let p = self.path(&v, &base);
                    self.check_exists(&p, "library file", &origin);
                    self.out.library_files.push(item(p));
                }
            } else if let Some(exts) = plus_values(&tok, "+libext+") {
                for ext in exts {
                    self.push_libext(ext);
                }
            } else if xcelium && tok == "-libext" {
                if let Some(v) = value(&mut i, self) {
                    for ext in v.split(',') {
                        self.push_libext(ext);
                    }
                }
            } else if tok == "-libmap" || tok == "--libmap" {
                if let Some(v) = value(&mut i, self) {
                    let p = self.path(&v, &base);
                    self.check_exists(&p, "library map file", &origin);
                    self.out.libmaps.push(item(p));
                }
            } else if tok == "-top" || tok == "-toplevel" || tok == "--top" {
                if let Some(v) = value(&mut i, self) {
                    self.out.top.push(Item { value: v, origin: origin.clone() });
                }
            } else if tok == "-G" || tok == "--param" {
                if let Some(v) = value(&mut i, self) {
                    self.push_param(&v, &origin);
                }
            } else if let Some(rest) = tok.strip_prefix("-G").filter(|r| !r.is_empty()) {
                self.push_param(rest, &origin);
            } else if let Some(rest) = tok.strip_prefix("--param=").filter(|r| !r.is_empty()) {
                self.push_param(rest, &origin);
            } else if let Some(rest) = tok.strip_prefix("-pvalue+").filter(|r| !r.is_empty()) {
                self.push_param(rest, &origin);
            } else if let Some(ts) = tok.strip_prefix("-timescale=").or_else(|| tok.strip_prefix("--timescale=")) {
                if ts.is_empty() {
                    self.diag(Severity::Error, format!("{tok} needs a value"), &origin);
                } else {
                    self.out.timescale = Some(Item { value: ts.to_string(), origin: origin.clone() });
                }
            } else if tok == "-mfcu" || tok == "--single-unit" {
                self.out.compilation_unit = Some(CompilationUnitMode::MultiFile);
            } else if tok == "-sfcu" || tok == "--separate-units" {
                self.out.compilation_unit = Some(CompilationUnitMode::SingleFile);
            } else if tok == "-timescale" || tok == "--timescale" {
                if let Some(v) = value(&mut i, self) {
                    self.out.timescale = Some(Item { value: v, origin: origin.clone() });
                }
            } else if xcelium && (tok == "-uvm" || tok == "--uvm") {
                self.out.uvm.requested = true;
            } else if xcelium && (tok == "-uvmhome" || tok == "--uvmhome") {
                if let Some(v) = value(&mut i, self) {
                    self.out.uvm.requested = true;
                    self.out.uvm.home_or_version = Some(v);
                }
            } else if vcs && (tok == "-ntb_opts" || tok == "--ntb_opts") {
                if let Some(v) = value(&mut i, self) {
                    if let Some(u) = v.split('+').find(|o| o.starts_with("uvm")) {
                        self.out.uvm.requested = true;
                        if let Some(ver) = u.strip_prefix("uvm-") {
                            self.out.uvm.home_or_version = Some(ver.to_string());
                        }
                    }
                    self.out.ignored.push(Item { value: format!("-ntb_opts {v}"), origin: origin.clone() });
                }
            } else if SKIP_WITH_VALUE.contains(&tok.as_str()) {
                let v = value(&mut i, self).unwrap_or_default();
                self.out.ignored.push(Item { value: format!("{tok} {v}"), origin: origin.clone() });
            } else if tok.starts_with('-') || tok.starts_with('+') {
                self.out.ignored.push(Item { value: tok.clone(), origin: origin.clone() });
            } else {
                let p = self.path(&tok, &base);
                self.check_exists(&p, "source file", &origin);
                if is_foreign(&p) {
                    self.out.foreign.push(item(p));
                } else {
                    self.out.sources.push(item(p));
                }
            }
            i += 1;
        }
    }
}

impl FileList {
    /// Reads command-line style arguments (which may name `-f` lists),
    /// resolving relative paths against `cwd`.
    ///
    /// # Examples
    ///
    /// ```
    /// use std::path::Path;
    /// use sv_source::{Dialect, FileList, ProcessEnv};
    ///
    /// let list = FileList::read_args(
    ///     ["+define+SYNTH=1", "+define+FAST", "-G", "WIDTH=16", "--top", "dut"],
    ///     Path::new("."),
    ///     Dialect::Any,
    ///     &ProcessEnv,
    /// );
    /// assert!(!list.has_errors());
    /// assert_eq!(list.effective_defines().get("SYNTH"), Some(&Some("1".to_string())));
    /// assert_eq!(list.param_overrides[0].value, ("WIDTH".to_string(), "16".to_string()));
    /// ```
    pub fn read_args<I, S>(args: I, cwd: &Path, dialect: Dialect, env: &dyn Env) -> FileList
    where
        I: IntoIterator<Item = S>,
        S: AsRef<str>,
    {
        let tokens = args.into_iter().map(|a| Token { text: a.as_ref().to_string(), line: 0 }).collect();
        let mut r = Reader { env, dialect, out: FileList::default(), stack: Vec::new() };
        r.process(tokens, None, cwd, cwd);
        r.out
    }

    /// Reads one file list as `-f <list>` would (resolving relative paths
    /// inside `list` against `cwd`).
    pub fn read(list: &Path, cwd: &Path, dialect: Dialect) -> FileList {
        let l = list.display().to_string();
        FileList::read_args(["-f", l.as_str()], cwd, dialect, &ProcessEnv)
    }

    /// Reads one file list as `-F <list>` would (resolving relative paths
    /// inside `list` against `list`'s parent directory).
    pub fn read_relative(list: &Path, cwd: &Path, dialect: Dialect) -> FileList {
        let l = list.display().to_string();
        FileList::read_args(["-F", l.as_str()], cwd, dialect, &ProcessEnv)
    }

    /// True when any diagnostic is an error.
    pub fn has_errors(&self) -> bool {
        self.diagnostics.iter().any(|d| d.severity == Severity::Error)
    }

    /// Resolved SystemVerilog/Verilog source paths in compilation order.
    pub fn source_paths(&self) -> Vec<PathBuf> {
        self.sources.iter().map(|s| s.value.clone()).collect()
    }

    /// Resolved include directory paths in search order, deduplicated while
    /// preserving first-seen precedence.
    pub fn include_dir_paths(&self) -> Vec<PathBuf> {
        let mut out = Vec::with_capacity(self.include_dirs.len());
        for d in &self.include_dirs {
            if !out.contains(&d.value) {
                out.push(d.value.clone());
            }
        }
        out
    }

    /// The defines after `+undefine+` and redefinition in chronological order:
    /// the last define or undefine for a given macro name wins.
    pub fn effective_defines(&self) -> BTreeMap<String, Option<String>> {
        let mut m = BTreeMap::new();
        let mut max_def = 0usize;
        let mut max_undef = 0usize;
        for &op in &self.define_ops {
            match op {
                DefineOp::Define(idx) => {
                    if let Some(d) = self.defines.get(idx) {
                        m.insert(d.value.0.clone(), d.value.1.clone());
                    }
                    max_def = max_def.max(idx + 1);
                }
                DefineOp::Undefine(idx) => {
                    if let Some(u) = self.undefines.get(idx) {
                        m.remove(&u.value);
                    }
                    max_undef = max_undef.max(idx + 1);
                }
            }
        }
        // Apply any defines/undefines pushed directly onto the public vectors
        // outside `FileList::read_args`.
        for d in self.defines.iter().skip(max_def) {
            m.insert(d.value.0.clone(), d.value.1.clone());
        }
        for u in self.undefines.iter().skip(max_undef) {
            m.remove(&u.value);
        }
        m
    }

    /// Merges `other` into `self`, preserving chronological ordering for all
    /// lists, define/undefine operations, and last-wins scalar options.
    pub fn extend(&mut self, other: FileList) {
        let def_base = self.defines.len();
        let undef_base = self.undefines.len();
        self.sources.extend(other.sources);
        self.foreign.extend(other.foreign);
        self.include_dirs.extend(other.include_dirs);
        self.defines.extend(other.defines);
        self.undefines.extend(other.undefines);
        for op in other.define_ops {
            match op {
                DefineOp::Define(i) => self.define_ops.push(DefineOp::Define(def_base + i)),
                DefineOp::Undefine(i) => self.define_ops.push(DefineOp::Undefine(undef_base + i)),
            }
        }
        self.library_dirs.extend(other.library_dirs);
        self.library_files.extend(other.library_files);
        for ext in other.library_exts {
            if !self.library_exts.iter().any(|e| e == &ext) {
                self.library_exts.push(ext);
            }
        }
        self.libmaps.extend(other.libmaps);
        self.top.extend(other.top);
        self.param_overrides.extend(other.param_overrides);
        if other.timescale.is_some() {
            self.timescale = other.timescale;
        }
        if other.compilation_unit.is_some() {
            self.compilation_unit = other.compilation_unit;
        }
        if other.uvm.requested {
            self.uvm.requested = true;
        }
        if other.uvm.home_or_version.is_some() {
            self.uvm.home_or_version = other.uvm.home_or_version;
        }
        self.ignored.extend(other.ignored);
        self.lists.extend(other.lists);
        self.diagnostics.extend(other.diagnostics);
    }

    /// Effective defines formatted as `NAME` or `NAME=VALUE` strings, ready
    /// for `sv_preprocessor::Options::defines`.
    pub fn preprocessor_defines(&self) -> Vec<String> {
        self.effective_defines()
            .into_iter()
            .map(|(name, val)| match val {
                Some(v) => format!("{name}={v}"),
                None => name,
            })
            .collect()
    }

    /// Effective `-timescale` value (`<unit>/<prec>`), if specified.
    pub fn timescale_value(&self) -> Option<&str> {
        self.timescale.as_ref().map(|t| t.value.as_str())
    }

    /// Serializes the resolved front-end compile arguments in normalized flag form.
    ///
    /// Emits `+incdir+<dir>`, `+define+<name>[=<val>]` from [`Self::effective_defines`],
    /// `-y <dir>`, `-v <file>`, `+libext+<exts>`, `-libmap <file>`, `--top <name>`,
    /// `-G <name>=<val>`, `--timescale <ts>`, `-mfcu`/`-sfcu`, and each path in
    /// [`Self::sources`]. Simulator-only flags in [`Self::ignored`], foreign inputs
    /// in [`Self::foreign`], and [`Self::uvm`] are omitted.
    pub fn to_compile_args(&self) -> Vec<String> {
        let mut a = Vec::new();
        for d in &self.include_dirs {
            a.push(format!("+incdir+{}", d.value.display()));
        }
        for (n, v) in self.effective_defines() {
            a.push(match v {
                Some(v) => format!("+define+{n}={v}"),
                None => format!("+define+{n}"),
            });
        }
        for d in &self.library_dirs {
            a.push("-y".into());
            a.push(d.value.display().to_string());
        }
        for f in &self.library_files {
            a.push("-v".into());
            a.push(f.value.display().to_string());
        }
        if !self.library_exts.is_empty() {
            a.push(format!("+libext+{}", self.library_exts.join("+")));
        }
        for lm in &self.libmaps {
            a.push("-libmap".into());
            a.push(lm.value.display().to_string());
        }
        for t in &self.top {
            a.push("--top".into());
            a.push(t.value.clone());
        }
        for p in &self.param_overrides {
            a.push("-G".into());
            a.push(format!("{}={}", p.value.0, p.value.1));
        }
        if let Some(ts) = &self.timescale {
            a.push("--timescale".into());
            a.push(ts.value.clone());
        }
        if let Some(cu) = self.compilation_unit {
            a.push(match cu {
                CompilationUnitMode::MultiFile => "-mfcu".into(),
                CompilationUnitMode::SingleFile => "-sfcu".into(),
            });
        }
        for s in &self.sources {
            a.push(s.value.display().to_string());
        }
        a
    }
}

/// Ends the program quietly when its reader closes the pipe (`tool | head`),
/// as command line tools do, where `println!` would panic with "failed
/// printing to stdout: Broken pipe". Call first in `main`. The exit status
/// is 141, what a shell reports for a program the closed pipe stopped.
pub fn exit_on_closed_pipe() {
    let default = std::panic::take_hook();
    std::panic::set_hook(Box::new(move |info| {
        let payload = info.payload();
        let message =
            payload.downcast_ref::<String>().map(String::as_str).or_else(|| payload.downcast_ref::<&str>().copied());
        if message.is_some_and(|m| m.starts_with("failed printing to std") && m.contains("Broken pipe")) {
            std::process::exit(141);
        }
        default(info);
    }));
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::fs;

    struct Dir(PathBuf);
    impl Drop for Dir {
        fn drop(&mut self) {
            let _ = fs::remove_dir_all(&self.0);
        }
    }
    fn tmp(name: &str) -> Dir {
        let d = std::env::temp_dir().join(format!("sv-source-{name}-{}", std::process::id()));
        let _ = fs::remove_dir_all(&d);
        fs::create_dir_all(&d).unwrap();
        Dir(d)
    }
    fn touch(p: &Path) {
        fs::create_dir_all(p.parent().unwrap()).unwrap();
        fs::write(p, "").unwrap();
    }

    #[test]
    fn tokenizer_handles_comments_and_quotes() {
        let t: Vec<String> =
            tokenize("a.sv // x\n# y\n/* z\n */ \"b c.sv\" +define+X\n").into_iter().map(|t| t.text).collect();
        assert_eq!(t, ["a.sv", "b c.sv", "+define+X"]);
        let lines: Vec<u32> = tokenize("a\n\n/*\n*/ b").into_iter().map(|t| t.line).collect();
        assert_eq!(lines, [1, 4]);
    }

    #[test]
    fn expands_all_three_spellings() {
        let env: BTreeMap<String, String> = [("A".into(), "x".into()), ("B_2".into(), "y".into())].into();
        assert_eq!(expand("$A/${B_2}/$(A)/$$", &env).0, "x/y/x/$$");
        let (s, missing) = expand("$NOPE/a", &env);
        assert_eq!((s.as_str(), missing), ("${NOPE}/a", vec!["NOPE".to_string()]));
    }

    #[test]
    fn dash_f_and_dash_capital_f_resolve_differently() {
        let d = tmp("rel");
        let root = &d.0;
        touch(&root.join("sub/a.sv"));
        touch(&root.join("b.sv"));
        fs::write(root.join("sub/rel.f"), "a.sv\n").unwrap();
        fs::write(root.join("sub/cwd.f"), "b.sv\n").unwrap();
        fs::write(root.join("top.f"), "-F sub/rel.f\n-f sub/cwd.f\n").unwrap();
        let fl = FileList::read(&root.join("top.f"), root, Dialect::Any);
        assert!(!fl.has_errors(), "{:?}", fl.diagnostics);
        assert_eq!(fl.sources.len(), 2);
        assert_eq!(fl.sources[0].value, root.join("sub/a.sv"));
        assert_eq!(fl.sources[1].value, root.join("b.sv"));
        assert_eq!(fl.lists.len(), 3);
        assert_eq!(fl.sources[0].origin.line, 1);
    }

    #[test]
    fn sorts_options_from_both_simulators() {
        let d = tmp("opts");
        let root = &d.0;
        for p in ["inc", "inc2", "lib"] {
            fs::create_dir_all(root.join(p)).unwrap();
        }
        touch(&root.join("cells.v"));
        touch(&root.join("tb.sv"));
        let env: BTreeMap<String, String> = [("ROOT".into(), root.display().to_string())].into();
        let fl = FileList::read_args(
            [
                "+incdir+$ROOT/inc+${ROOT}/inc2",
                "-incdir",
                "inc",
                "+define+A=1+B",
                "-define",
                "C=x",
                "-DA=2",
                "+undefine+B",
                "-y",
                "lib",
                "-v",
                "cells.v",
                "+libext+.v+.sv",
                "-l",
                "run.log",
                "+acc",
                "-ntb_opts",
                "uvm-1.2",
                "-timescale=1ns/1ps",
                "-top",
                "tb",
                "tb.sv",
            ],
            root,
            Dialect::Any,
            &env,
        );
        assert!(!fl.has_errors(), "{:?}", fl.diagnostics);
        assert_eq!(fl.include_dirs.len(), 3);
        let defs = fl.effective_defines();
        assert_eq!(defs.get("A"), Some(&Some("2".to_string())));
        assert_eq!(defs.get("C"), Some(&Some("x".to_string())));
        assert!(!defs.contains_key("B"));
        assert_eq!(fl.library_dirs[0].value, root.join("lib"));
        assert_eq!(fl.library_files[0].value, root.join("cells.v"));
        assert_eq!(fl.library_exts, [".v", ".sv"]);
        assert_eq!(fl.uvm, UvmRequest { requested: true, home_or_version: Some("1.2".into()) });
        assert_eq!(fl.timescale.as_ref().unwrap().value, "1ns/1ps");
        assert_eq!(fl.top[0].value, "tb");
        assert_eq!(fl.sources.len(), 1);
        let ignored: Vec<&str> = fl.ignored.iter().map(|i| i.value.as_str()).collect();
        assert_eq!(ignored, ["-l run.log", "+acc", "-ntb_opts uvm-1.2"]);
        let args = fl.to_compile_args();
        assert!(args.contains(&"+define+A=2".to_string()));
        assert!(args.contains(&"+libext+.v+.sv".to_string()));
        assert_eq!(args.last().unwrap(), &root.join("tb.sv").display().to_string());
    }

    #[test]
    fn reports_problems_with_their_origin() {
        let d = tmp("bad");
        let root = &d.0;
        fs::write(root.join("loop.f"), "-f loop.f\n").unwrap();
        fs::write(root.join("top.f"), "missing.sv\n$UNSET_SV_SOURCE_VAR/x.sv\n-F loop.f\n").unwrap();
        let fl =
            FileList::read_args(["-F", &root.join("top.f").display().to_string()], root, Dialect::Any, &ProcessEnv);
        let msgs: Vec<String> = fl.diagnostics.iter().map(|d| format!("{} {}", d.origin.line, d.message)).collect();
        assert!(msgs.iter().any(|m| m.starts_with("1 source file not found")), "{msgs:?}");
        assert!(msgs.iter().any(|m| m.starts_with("2 undefined variable $UNSET_SV_SOURCE_VAR")), "{msgs:?}");
        assert!(msgs.iter().any(|m| m.contains("includes itself")), "{msgs:?}");
    }

    #[test]
    fn dialect_limits_spellings() {
        let d = tmp("dialect");
        let fl = FileList::read_args(["-uvm"], &d.0, Dialect::Vcs, &ProcessEnv);
        assert!(!fl.uvm.requested);
        assert_eq!(fl.ignored[0].value, "-uvm");
        let fl = FileList::read_args(["-uvm"], &d.0, Dialect::Xcelium, &ProcessEnv);
        assert!(fl.uvm.requested);
    }

    #[test]
    fn parses_parameter_overrides() {
        let d = tmp("params");
        let root = &d.0;
        touch(&root.join("top.sv"));
        let fl = FileList::read_args(
            [
                "-G",
                "WIDTH=16",
                "-GDEPTH=32",
                "--param",
                "top.MODE=1",
                "--param=SIGNED=0",
                "-pvalue+INIT=8'hff",
                "top.sv",
            ],
            root,
            Dialect::Any,
            &ProcessEnv,
        );
        assert!(!fl.has_errors(), "{:?}", fl.diagnostics);
        let got: Vec<(&str, &str)> =
            fl.param_overrides.iter().map(|i| (i.value.0.as_str(), i.value.1.as_str())).collect();
        assert_eq!(got, [("WIDTH", "16"), ("DEPTH", "32"), ("top.MODE", "1"), ("SIGNED", "0"), ("INIT", "8'hff")]);
        let args = fl.to_compile_args();
        assert!(args.windows(2).any(|w| w == ["-G", "WIDTH=16"]), "{args:?}");

        let bad = FileList::read_args(["-G", "NO_EQUALS", "top.sv"], root, Dialect::Any, &ProcessEnv);
        assert!(bad.has_errors());
        assert!(bad.diagnostics[0].message.contains("parameter override needs"));
    }

    #[test]
    fn dash_c_changes_dir_with_scoping_and_var_expansion() {
        let d = tmp("dash-c");
        let root = &d.0;
        fs::create_dir_all(root.join("ip_a/inc")).unwrap();
        fs::create_dir_all(root.join("ip_a/rtl/nested")).unwrap();
        fs::create_dir_all(root.join("ip_b/inc")).unwrap();
        touch(&root.join("top.sv"));
        touch(&root.join("ip_a/a.sv"));
        touch(&root.join("ip_a/rtl/b.sv"));
        touch(&root.join("ip_a/rtl/nested/c.sv"));
        touch(&root.join("ip_b/d.sv"));

        // Nested -f inherits -C from caller; nested -F resolves relative to its own dir.
        fs::write(root.join("ip_a/rtl/child_f.f"), "b.sv\n").unwrap();
        fs::write(root.join("ip_a/rtl/nested/child_cap_f.f"), "c.sv\n").unwrap();
        // -C inside a nested filelist is scoped to that filelist and does not leak out.
        fs::write(
            root.join("ip_a/inner.f"),
            "-C ${SUB_A}\n+incdir+inc\na.sv\n-C rtl\n-f child_f.f\n-F nested/child_cap_f.f\n",
        )
        .unwrap();
        // Relative -C inside -F starts from the -F filelist's own directory.
        fs::write(root.join("ip_b/rel_c.f"), "-C .\n+incdir+inc\nd.sv\n").unwrap();
        fs::write(root.join("top.f"), "-f ip_a/inner.f\n-F ip_b/rel_c.f\ntop.sv\n").unwrap();

        let env: BTreeMap<String, String> = [("SUB_A".into(), "ip_a".into())].into();
        let fl = FileList::read_args(["-f", &root.join("top.f").display().to_string()], root, Dialect::Any, &env);
        assert!(!fl.has_errors(), "{:?}", fl.diagnostics);
        assert_eq!(
            fl.source_paths(),
            vec![
                root.join("ip_a/a.sv"),
                root.join("ip_a/rtl/b.sv"),
                root.join("ip_a/rtl/nested/c.sv"),
                root.join("ip_b/./d.sv"),
                root.join("top.sv"),
            ]
        );
        assert_eq!(fl.include_dir_paths(), vec![root.join("ip_a/inc"), root.join("ip_b/./inc")]);

        // -C with absolute path from $VAR and error reporting for missing/non-dir targets.
        let env2: BTreeMap<String, String> = [("ABS_B".into(), root.join("ip_b").display().to_string())].into();
        let fl_abs = FileList::read_args(["-C", "$ABS_B", "d.sv"], root, Dialect::Any, &env2);
        assert!(!fl_abs.has_errors(), "{:?}", fl_abs.diagnostics);
        assert_eq!(fl_abs.source_paths(), vec![root.join("ip_b/d.sv")]);

        let fl_missing = FileList::read_args(["-C", "no_such_dir"], root, Dialect::Any, &ProcessEnv);
        assert!(fl_missing.has_errors());
        assert!(fl_missing.diagnostics[0].message.contains("working directory not found"));

        let fl_file = FileList::read_args(["-C", "top.sv"], root, Dialect::Any, &ProcessEnv);
        assert!(fl_file.has_errors());
        assert!(fl_file.diagnostics[0].message.contains("is not a directory"));

        let fl_noval = FileList::read_args(["-C"], root, Dialect::Any, &ProcessEnv);
        assert!(fl_noval.has_errors());
        assert!(fl_noval.diagnostics[0].message.contains("-C needs a value"));

        // Ensure unrelated VCS/C++ flags starting with -C are not misparsed as -C <dir>.
        let fl_cflags = FileList::read_args(["-CFLAGS", "top.sv"], root, Dialect::Any, &ProcessEnv);
        assert!(!fl_cflags.has_errors(), "{:?}", fl_cflags.diagnostics);
        assert_eq!(fl_cflags.source_paths(), vec![root.join("top.sv")]);
    }

    #[test]
    fn parses_libext_and_timescale_variants_and_round_trips() {
        let d = tmp("libext-ts");
        let root = &d.0;
        fs::create_dir_all(root.join("inc")).unwrap();
        fs::create_dir_all(root.join("lib")).unwrap();
        touch(&root.join("dut.sv"));

        let fl = FileList::read_args(
            [
                "+incdir+inc",
                "+incdir+inc",
                "+define+FOO=1+BAR",
                "+libext+.v+.sv+",
                "+libext+.sv+.svh",
                "-libext",
                ".vh,.v",
                "-y",
                "lib",
                "-timescale",
                "10ns/1ps",
                "-timescale=1ns/1ps",
                "dut.sv",
            ],
            root,
            Dialect::Any,
            &ProcessEnv,
        );
        assert!(!fl.has_errors(), "{:?}", fl.diagnostics);
        assert_eq!(fl.library_exts, [".v", ".sv", ".svh", ".vh"]);
        assert_eq!(fl.timescale_value(), Some("1ns/1ps"));
        assert_eq!(fl.include_dir_paths(), vec![root.join("inc")]);
        assert_eq!(fl.preprocessor_defines(), vec!["BAR".to_string(), "FOO=1".to_string()]);

        // Round-trip normalized args (which emit `--timescale 1ns/1ps` and `+libext+...`).
        let args = fl.to_compile_args();
        let rt = FileList::read_args(&args, root, Dialect::Any, &ProcessEnv);
        assert!(!rt.has_errors(), "{:?}", rt.diagnostics);
        assert_eq!(rt.timescale_value(), Some("1ns/1ps"));
        assert_eq!(rt.library_exts, [".v", ".sv", ".svh", ".vh"]);
        assert_eq!(rt.source_paths(), vec![root.join("dut.sv")]);

        // --timescale=<val> and empty -timescale= diagnostic.
        let eq = FileList::read_args(["--timescale=100ps/10ps", "dut.sv"], root, Dialect::Any, &ProcessEnv);
        assert!(!eq.has_errors(), "{:?}", eq.diagnostics);
        assert_eq!(eq.timescale_value(), Some("100ps/10ps"));

        let empty_ts = FileList::read_args(["-timescale="], root, Dialect::Any, &ProcessEnv);
        assert!(empty_ts.has_errors());
        assert!(empty_ts.diagnostics[0].message.contains("needs a value"));

        // FileList::read_relative resolves against list parent dir.
        fs::create_dir_all(root.join("sub")).unwrap();
        touch(&root.join("sub/sub_dut.sv"));
        fs::write(root.join("sub/sub.f"), "sub_dut.sv\n-timescale 1ns/10ps\n").unwrap();
        let rel = FileList::read_relative(&root.join("sub/sub.f"), root, Dialect::Any);
        assert!(!rel.has_errors(), "{:?}", rel.diagnostics);
        assert_eq!(rel.source_paths(), vec![root.join("sub/sub_dut.sv")]);
        assert_eq!(rel.timescale_value(), Some("1ns/10ps"));
    }

    #[test]
    fn covoverwrite_does_not_swallow_following_source() {
        let d = tmp("covoverwrite");
        let root = &d.0;
        touch(&root.join("dut.sv"));
        let fl = FileList::read_args(["-covoverwrite", "dut.sv"], root, Dialect::Any, &ProcessEnv);
        assert!(!fl.has_errors(), "{:?}", fl.diagnostics);
        assert_eq!(fl.source_paths(), vec![root.join("dut.sv")]);
        assert_eq!(fl.ignored.iter().map(|i| i.value.as_str()).collect::<Vec<_>>(), ["-covoverwrite"]);
    }

    #[test]
    fn effective_defines_preserves_chronological_order() {
        let d = tmp("define-order");
        let fl = FileList::read_args(
            ["+define+FOO=1", "+undefine+FOO", "+define+FOO=2", "+define+BAR=3", "+undefine+BAR"],
            &d.0,
            Dialect::Any,
            &ProcessEnv,
        );
        let defs = fl.effective_defines();
        assert_eq!(defs.get("FOO"), Some(&Some("2".to_string())));
        assert!(!defs.contains_key("BAR"));
    }

    #[test]
    fn to_compile_args_emits_compilation_unit_mode() {
        let d = tmp("cu-roundtrip");
        let root = &d.0;
        touch(&root.join("a.sv"));
        let mf = FileList::read_args(["-mfcu", "a.sv"], root, Dialect::Any, &ProcessEnv);
        assert!(mf.to_compile_args().contains(&"-mfcu".to_string()));
        let sf = FileList::read_args(["-sfcu", "a.sv"], root, Dialect::Any, &ProcessEnv);
        assert!(sf.to_compile_args().contains(&"-sfcu".to_string()));
    }
}
