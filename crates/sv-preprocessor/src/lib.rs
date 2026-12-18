//! SystemVerilog preprocessor (IEEE 1800-2023 clause 22) on top of sv-lexer:
//! `define/`undef/`undefineall, `ifdef/`ifndef/`elsif/`else/`endif (with
//! 2023 expressions), `include with include directories, `__FILE__ and
//! `__LINE__, and macro expansion with arguments, defaults, `" `\`" and ``.
//!
//! The output is the token stream a parser reads: no trivia and no
//! directives, each token with the place in the source it came from (for a
//! token made by a macro, the macro use).
//!
//! ```
//! let mut pp = sv_preprocessor::Preprocessor::new(sv_preprocessor::Options::default());
//! let out = pp.run_source("`define W 8\nlogic [`W-1:0] x;\n", "t.sv");
//! let text: Vec<_> = out.tokens.iter().map(|t| &*t.text).collect();
//! assert_eq!(text, ["logic", "[", "8", "-", "1", ":", "0", "]", "x", ";"]);
//! ```

pub mod overlay;
pub mod protect;

use std::collections::{HashMap, HashSet};
use std::ffi::OsString;
use std::path::{Component, Path, PathBuf};
use std::rc::Rc;
use std::sync::Arc;

pub use protect::{
    encrypt_protect_envelope, redact_protected_message, ProtectEncoding, ProtectEnvelopeInfo, ProtectErrorHandling,
    ProtectKeyRequest, ProtectKeyStore, ProtectRights, StaticKeyStore, REDACTED_PROTECTED_DIAG,
};
pub use sv_lexer::{EditionDescriptor, EditionPolicy, KeywordVersion, LrmFeature};
use sv_lexer::{Kind, LexOptions};

/// How to preprocess: what `+incdir+` and `+define+` would give.
#[derive(Clone, Debug, Default)]
pub struct Options {
    /// Searched, in order, for `include files after the including file's directory.
    pub include_dirs: Vec<PathBuf>,
    /// `NAME` or `NAME=VALUE`, as +define+ gives them.
    pub defines: Vec<String>,
    /// Deepest `include nesting before an error.
    pub max_include_depth: usize,
    /// Enable VCS/Vera wildcard equality operators `=?=` and `!?=`.
    /// Disabled by default for strict IEEE 1800 compliance.
    pub vcs_compat: bool,
    /// Also record top-level invocations of undefined macros in
    /// [`Output::macro_uses`] (with `defined = false`, `call_end_origin`, and
    /// raw call-site `args`), e.g. for scanning `` `uvm_field_* `` without
    /// expanding UVM headers. Disabled by default.
    pub record_unknown_macro_uses: bool,
    /// Active IEEE 1364 / IEEE 1800 edition policy governing `` `begin_keywords ``
    /// and the default keyword set. Defaults to [`EditionPolicy::all`].
    pub edition_policy: sv_lexer::EditionPolicy,
    /// Optional in-memory IEEE 1735-2014 key store enabling decryption and rights evaluation of
    /// `` `pragma protect `` envelopes. When `None`, protected payload blocks are skipped.
    pub protect_key_store: Option<Arc<dyn ProtectKeyStore>>,
}

/// Where a token came from: a file (index into `Output::files`) and a byte offset.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Origin {
    /// Index into [`Output::files`].
    pub file: u32,
    /// Byte offset in that file's text.
    pub offset: u32,
}

/// A token of the preprocessed stream: what the parser reads.
#[derive(Clone, Debug)]
pub struct PpToken {
    /// Lexer kind (never trivia or a directive).
    pub kind: Kind,
    /// The token's text (shared, so expansions copy cheaply).
    pub text: Arc<str>,
    /// Where the token is: its own place in the file for source text, the macro
    /// use for tokens a macro produced.
    pub origin: Origin,
    /// Made or rearranged by a macro expansion.
    pub from_macro: bool,
    /// Where the token's text was written: inside a `define body or a
    /// macro argument for expanded tokens (slang's "fully original"
    /// location), else the same as `origin`.
    pub written: Origin,
    /// Whitespace or a comment came before it (in the text or the macro body).
    pub space_before: bool,
    /// The last expansion step put it here as a macro argument (slang's
    /// macro-argument location), not as part of a macro body.
    pub from_arg: bool,
}

/// A preprocessor error (unknown macro, missing include, bad directive, ...).
#[derive(Clone, Debug)]
pub struct Diagnostic {
    /// Where it was found.
    pub origin: Origin,
    /// What went wrong.
    pub message: String,
}

/// Everything one run produces.
#[derive(Debug, Default)]
pub struct Output {
    /// The expanded token stream, in order.
    pub tokens: Vec<PpToken>,
    /// Every file read (inputs and includes), indexed by [`Origin::file`].
    pub files: Vec<PathBuf>,
    /// The text of each file in `files`, as read.
    pub sources: Vec<Arc<str>>,
    /// Errors, in the order found.
    pub diagnostics: Vec<Diagnostic>,
    /// Uses of defined macros written in the source text (not inside
    /// another expansion), in order: Slang's top-level macro references.
    pub macro_uses: Vec<MacroUse>,
    /// Macro definitions (`define) encountered during preprocessing, in order.
    pub macro_defs: Vec<MacroDef>,
    /// Resolved `include directive edges, in order.
    pub includes: Vec<IncludeEdge>,
    /// Conditional compilation directive events (`ifdef, `ifndef, `elsif, `else, `endif).
    pub conditionals: Vec<CondEvent>,
    /// The `timescale unit in force from a token index on, as a power of
    /// ten femtoseconds (1ns is 6). The first entry is at token 0.
    pub timescales: Vec<(u32, i32)>,
    /// Active `` `timescale `` `(unit, precision)` pairs (power of ten femtoseconds)
    /// by output token index; `None` indicates no active `` `timescale `` (initial or after `` `resetall ``).
    pub timescale_specs: Vec<(u32, Option<(i32, i32)>)>,
    /// Active `` `default_nettype `` value by output token index (defaults to `"wire"`,
    /// restored to `"wire"` on `` `resetall ``).
    pub default_nettypes: Vec<(u32, Arc<str>)>,
    /// Recorded `` `line `` directives `(tok_idx, line_number, filename, level)` in order.
    pub line_directives: Vec<(u32, u32, Arc<str>, u8)>,
    /// `` `celldefine `` / `` `endcelldefine `` / `` `resetall `` state transitions
    /// indexed by output token position (`(tok_idx, in_celldefine)`).
    pub celldefines: Vec<(u32, bool)>,
    /// Text of conditional branches not taken: a file and the byte range
    /// from the directive that starts skipping to the one that ends it.
    pub skipped: Vec<(u32, u32, u32)>,
    /// The files given to the preprocessor (not included ones), in order.
    pub mains: Vec<u32>,
    /// IEEE 1735-2014 protected envelopes encountered during preprocessing, with token spans and
    /// evaluated rights for zero-leak diagnostic redaction.
    pub protected_regions: Vec<ProtectEnvelopeInfo>,
}

/// A macro definition (`define) recorded in [`Output::macro_defs`].
#[derive(Clone, Debug)]
pub struct MacroDef {
    /// Macro name without the backtick.
    pub name: Arc<str>,
    /// Origin of the `` `define `` directive token.
    pub origin: Origin,
    /// Origin of the macro name token.
    pub name_origin: Origin,
    /// `None` for object-like macros; `Some(param_names)` for function-like macros.
    pub params: Option<Vec<Arc<str>>>,
    /// Replacement body tokens `(kind, text, origin)`.
    pub body: Vec<(Kind, Arc<str>, Origin)>,
}

/// A resolved `` `include `` directive edge recorded in [`Output::includes`].
#[derive(Clone, Debug)]
pub struct IncludeEdge {
    /// Origin of the `` `include `` directive token in the including file.
    pub origin: Origin,
    /// File index of the included file in [`Output::files`].
    pub target_file: u32,
    /// Raw include operand text without quotes/angle brackets.
    pub raw_name: Arc<str>,
}

/// Kind of conditional compilation directive in [`CondEvent`].
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum CondKind {
    Ifdef,
    Ifndef,
    Elsif,
    Else,
    Endif,
}

/// A conditional compilation directive event recorded in [`Output::conditionals`].
#[derive(Clone, Copy, Debug)]
pub struct CondEvent {
    /// Origin of the directive token.
    pub origin: Origin,
    /// Which conditional directive this is.
    pub kind: CondKind,
    /// Whether this branch was taken (`true` for `endif`).
    pub taken: bool,
}

/// One actual argument passed to a function-like macro invocation in [`MacroUse::args`].
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct MacroArg {
    /// Raw argument text as written at the call site (trimmed of outer delimiter whitespace).
    pub text: Arc<str>,
    /// Start position of the first token in this argument (or the delimiter for an empty argument).
    pub origin: Origin,
    /// Exclusive byte offset of the end of this argument in `origin.file`.
    pub end: u32,
}

/// A macro used in the source text: its name without the backtick, its source
/// span, and (for function-like invocations) its raw call-site arguments.
#[derive(Clone, Debug)]
pub struct MacroUse {
    /// Macro name without the backtick.
    pub name: Arc<str>,
    /// Where the backtick is.
    pub origin: Origin,
    /// The macro takes arguments, so a parenthesized list follows the name,
    /// possibly after whitespace. False for `undef.
    pub function_like: bool,
    /// Exclusive end position of the macro invocation in the source text
    /// (past the closing `)` for function-like invocations, or past the macro
    /// name for object-like invocations and `` `undef ``). `None` if a
    /// function-like invocation was missing `(` or unterminated.
    pub call_end_origin: Option<Origin>,
    /// Raw call-site arguments for function-like macro invocations (empty for
    /// object-like macros, 0-argument `M()`, or `` `undef ``).
    pub args: Vec<MacroArg>,
    /// True when the macro was defined at the point of use; false for unknown
    /// macro uses recorded under [`Options::record_unknown_macro_uses`].
    pub defined: bool,
}

/// A token inside the preprocessor: no trivia, but whether trivia came
/// before it (stringification keeps single spaces) and whether a line break
/// did (directives end at the end of their line).
#[derive(Clone, Debug)]
struct T {
    kind: Kind,
    text: Arc<str>,
    space_before: bool,
    /// The whitespace (not comments or line breaks) before the token, as
    /// written; stringification keeps it.
    ws: Arc<str>,
    /// How much of `ws` came before a line continuation. Slang turns a
    /// continuation into trivia for the next token produced, so inside a
    /// define this part follows `" into the stringified text.
    lc_len: u32,
    newline_before: bool,
    origin: Origin,
    from_macro: bool,
    /// Where the text was written (a define body or a macro argument);
    /// None for text a macro made (pasting, stringifying, the command line).
    written: Option<Origin>,
    /// See `PpToken::from_arg`.
    from_arg: bool,
    /// Index into `Output::protected_regions` when this token originated from a decrypted IEEE 1735 envelope.
    protected_region: Option<u32>,
}

#[derive(Clone, Debug)]
struct Macro {
    /// None: an object-like macro; Some: the formal arguments and their defaults.
    params: Option<Vec<(String, Option<Vec<T>>)>>,
    body: Vec<T>,
}

struct Frame {
    toks: Vec<T>,
    idx: usize,
    /// The macro this frame expands, to stop recursion; None for a file.
    macro_name: Option<Arc<str>>,
    /// The file this frame reads, for `include lookup and `__FILE__.
    file: Option<u32>,
    /// Active `` `line `` directive override in this file frame:
    /// `(physical_line_of_directive, logical_filename, next_logical_line)`.
    line_override: Option<(usize, Arc<str>, usize)>,
}

#[derive(Clone, Copy)]
struct Cond {
    /// Some branch of this `ifdef chain has been taken.
    taken: bool,
}

/// Cached directory listing entry for `resolve_include`.
enum DirEntries {
    /// Immediate entry filenames present in the directory.
    Entries(HashSet<OsString>),
    /// Directory does not exist or is not a directory.
    Missing,
    /// Directory could not be listed (e.g. execute-only permissions); fall back to `includable`.
    Fallback,
}

struct ParsedArgs {
    tokens: Vec<Vec<T>>,
    end_origin: Origin,
    arg_delims: Vec<Origin>,
}

/// The preprocessor. One instance is one compilation unit: macros defined by
/// a run stay defined for the next one, which is how
/// `sv_syntax::parse_files` shares macros across files.
pub struct Preprocessor {
    opts: Options,
    macros: HashMap<String, Rc<Macro>>,
    frames: Vec<Frame>,
    conds: Vec<Cond>,
    out: Output,
    paths: Vec<PathBuf>,
    sources: Vec<Arc<str>>,
    /// `begin_keywords versions in force, innermost last.
    keyword_versions: Vec<sv_lexer::KeywordVersion>,
    /// Nesting depth inside module, interface, program or package bodies
    /// (some directives are not allowed there).
    design_element_depth: u32,
    /// Text of the last token handed out, for `extern module` and
    /// `interface class`.
    last_text: Arc<str>,
    /// The last token opened a design element.
    just_opened: bool,
    /// Line start offsets per source, built on the first `__LINE__`.
    line_starts: HashMap<u32, Vec<u32>>,
    /// Inside `expand`: directives met now are in macro arguments.
    expanding: u32,
    /// The `timescale unit in force (see `Output::timescales`).
    time_unit: i32,
    /// Active `` `timescale `` `(unit, precision)` in power-of-10 femtoseconds, or `None` if unset/reset.
    time_spec: Option<(i32, i32)>,
    /// Active `` `default_nettype `` value (IEEE 1800-2023 §22.8).
    default_nettype: Arc<str>,
    /// Whether `` `celldefine `` is currently active (IEEE 1800-2023 §22.10).
    in_celldefine: bool,
    /// Per-directory filename cache for `resolve_include` to avoid repeated
    /// `stat` syscalls across many include directories.
    dir_cache: HashMap<PathBuf, DirEntries>,
    /// Active IEEE 1735-2014 `` `pragma protect `` envelope parsing state.
    protect_state: protect::ProtectParserState,
}

const STANDARD_MACROS: &[(&str, &str)] = &[
    ("SV_COV_START", "0"),
    ("SV_COV_STOP", "1"),
    ("SV_COV_RESET", "2"),
    ("SV_COV_CHECK", "3"),
    ("SV_COV_MODULE", "10"),
    ("SV_COV_HIER", "11"),
    ("SV_COV_ASSERTION", "20"),
    ("SV_COV_FSM_STATE", "21"),
    ("SV_COV_STATEMENT", "22"),
    ("SV_COV_TOGGLE", "23"),
    ("SV_COV_OVERFLOW", "-2"),
    ("SV_COV_ERROR", "-1"),
    ("SV_COV_NOCOV", "0"),
    ("SV_COV_OK", "1"),
    ("SV_COV_PARTIAL", "2"),
];

/// Directives that take the rest of their line and leave nothing behind.
const LINE_DIRECTIVES: &[&str] = &[
    "timescale",
    "default_nettype",
    "resetall",
    "celldefine",
    "endcelldefine",
    "unconnected_drive",
    "nounconnected_drive",
    "pragma",
    "line",
    "default_decay_time",
    "default_trireg_strength",
    "delay_mode_distributed",
    "delay_mode_path",
    "delay_mode_unit",
    "delay_mode_zero",
    "protect",
    "endprotect",
    "protected",
    "endprotected",
    "suppress_faults",
    "nosuppress_faults",
    "enable_portfaults",
    "disable_portfaults",
    "accelerate",
    "noaccelerate",
    "expand_vectornets",
    "noexpand_vectornets",
    "autoexpand_vectornets",
    "uselib",
];

fn empty() -> Arc<str> {
    thread_local!(static EMPTY: Arc<str> = Arc::from(""));
    EMPTY.with(|e| e.clone())
}

fn lex_to_t(src: &str, file: u32, from_macro: bool, origin_override: Option<Origin>, lex_opts: LexOptions) -> Vec<T> {
    let mut out = Vec::new();
    let (mut space, mut newline) = (false, true);
    let mut continuation = false;
    let mut ws = String::new();
    let mut lc_len = 0usize;
    for tok in sv_lexer::lex_with_options(src, lex_opts) {
        match tok.kind {
            Kind::Whitespace => {
                let text = tok.text(src);
                // Leading UTF-8 BOM is transparent trivia; don't inject it into
                // token whitespace or mark token 0 as preceded by a space.
                if tok.start == 0 && text == "\u{FEFF}" {
                    continue;
                }
                ws.push_str(text);
                space = true;
            }
            Kind::BlockComment => space = true,
            // `// note \` inside a `define still continues the macro.
            Kind::LineComment => {
                continuation = tok.text(src).ends_with('\\');
                space = true;
            }
            Kind::LineContinuation => {
                lc_len = ws.len();
                continuation = true;
                space = true;
            }
            Kind::Newline => {
                // A backslash-newline continues the line (a `define body).
                if !continuation {
                    newline = true;
                }
                continuation = false;
                space = true;
            }
            _ => {
                continuation = false;
                out.push(T {
                    kind: tok.kind,
                    text: Arc::from(tok.text(src)),
                    space_before: space,
                    lc_len: std::mem::take(&mut lc_len) as u32,
                    ws: if ws.is_empty() { empty() } else { Arc::from(std::mem::take(&mut ws)) },
                    newline_before: newline,
                    origin: origin_override.unwrap_or(Origin { file, offset: tok.start }),
                    from_macro,
                    written: (!from_macro).then_some(Origin { file, offset: tok.start }),
                    from_arg: false,
                    protected_region: None,
                });
                space = false;
                newline = false;
            }
        }
    }
    out
}

impl Preprocessor {
    /// A preprocessor with the standard macros and `opts.defines` defined.
    /// A `max_include_depth` of 0 means 1024.
    pub fn new(opts: Options) -> Self {
        let mut pp = Preprocessor {
            opts,
            macros: HashMap::new(),
            frames: Vec::new(),
            conds: Vec::new(),
            out: Output::default(),
            paths: Vec::new(),
            sources: Vec::new(),
            keyword_versions: Vec::new(),
            design_element_depth: 0,
            last_text: empty(),
            just_opened: false,
            line_starts: HashMap::new(),
            expanding: 0,
            time_unit: DEFAULT_TIME_UNIT,
            time_spec: None,
            default_nettype: Arc::from("wire"),
            in_celldefine: false,
            dir_cache: HashMap::new(),
            protect_state: protect::ProtectParserState::default(),
        };
        if pp.opts.max_include_depth == 0 {
            pp.opts.max_include_depth = 1024;
        }
        pp.reset_macros();
        pp
    }

    fn lex_opts(&self) -> LexOptions {
        LexOptions { vcs_compat: self.opts.vcs_compat }
    }

    fn reset_macros(&mut self) {
        self.macros.clear();
        for (name, value) in STANDARD_MACROS {
            self.define_text(name, value);
        }
        for d in self.opts.defines.clone() {
            let (name, value) = d.split_once('=').unwrap_or((&d, "1"));
            self.define_text(name, value);
        }
    }

    fn define_text(&mut self, name: &str, value: &str) {
        let body = lex_to_t(value, 0, true, None, self.lex_opts());
        self.macros.insert(name.to_string(), Rc::new(Macro { params: None, body }));
    }

    /// True when macro `name` is currently defined.
    pub fn is_defined(&self, name: &str) -> bool {
        self.macros.contains_key(name)
    }

    /// Preprocesses one file (and what it includes).
    pub fn run_file(&mut self, path: &Path) -> Output {
        match overlay::read(path) {
            Ok(src) => self.run_source(&src, &path.to_string_lossy()),
            Err(e) => {
                // The file goes in the file table, empty, so the
                // diagnostic has a place to point at.
                let id = self.add_file(path.to_path_buf(), "");
                self.diag(Origin { file: id, offset: 0 }, format!("cannot read {}: {e}", path.display()));
                let mut out = std::mem::take(&mut self.out);
                out.files = self.paths.clone();
                out.sources = self.sources.clone();
                out
            }
        }
    }

    /// Preprocesses `src` as if read from a file called `name`. Macros
    /// defined so far stay defined, as in a single compilation unit.
    pub fn run_source(&mut self, src: &str, name: &str) -> Output {
        let id = self.add_file(PathBuf::from(name), src);
        self.out.mains.push(id);
        self.push_file(id);
        self.out.timescales.push((0, self.time_unit));
        self.out.timescale_specs.push((0, self.time_spec));
        self.out.default_nettypes.push((0, self.default_nettype.clone()));
        self.out.celldefines.push((0, self.in_celldefine));
        while let Some(t) = self.next() {
            let tok_idx = self.out.tokens.len() as u32;
            if let Some(reg_idx) = t.protected_region {
                if let Some(reg) = self.out.protected_regions.get_mut(reg_idx as usize) {
                    if reg.token_start == u32::MAX {
                        reg.token_start = tok_idx;
                    }
                    reg.token_end = tok_idx + 1;
                }
            }
            let written = t.written.unwrap_or(t.origin);
            self.out.tokens.push(PpToken {
                kind: t.kind,
                text: t.text,
                origin: t.origin,
                from_macro: t.from_macro,
                written,
                space_before: t.space_before,
                from_arg: t.from_arg,
            });
        }
        if !self.conds.is_empty() {
            self.diag(Origin { file: id, offset: src.len() as u32 }, "missing `endif".into());
            self.conds.clear();
        }
        let mut out = std::mem::take(&mut self.out);
        out.files = self.paths.clone();
        out.sources = self.sources.clone();
        out
    }

    /// Preprocesses files in order into one token stream: one compilation
    /// unit, as slang's `--single-unit` reads a file list.
    pub fn run_files(&mut self, paths: &[impl AsRef<Path>]) -> Output {
        let mut all = Output::default();
        for p in paths {
            let mut out = self.run_file(p.as_ref());
            let base = all.tokens.len() as u32;
            all.tokens.append(&mut out.tokens);
            all.diagnostics.append(&mut out.diagnostics);
            all.macro_uses.append(&mut out.macro_uses);
            all.macro_defs.append(&mut out.macro_defs);
            all.includes.append(&mut out.includes);
            all.conditionals.append(&mut out.conditionals);
            all.skipped.append(&mut out.skipped);
            all.mains.append(&mut out.mains);
            all.timescales.extend(out.timescales.into_iter().map(|(t, u)| (t + base, u)));
            all.timescale_specs.extend(out.timescale_specs.into_iter().map(|(t, s)| (t + base, s)));
            all.default_nettypes.extend(out.default_nettypes.into_iter().map(|(t, d)| (t + base, d)));
            all.line_directives.extend(out.line_directives.into_iter().map(|(t, l, f, lv)| (t + base, l, f, lv)));
            all.celldefines.extend(out.celldefines.into_iter().map(|(t, c)| (t + base, c)));
            all.protected_regions.extend(out.protected_regions.into_iter().map(|mut r| {
                if r.token_start != u32::MAX {
                    r.token_start += base;
                    r.token_end += base;
                }
                r
            }));
            all.files = out.files;
            all.sources = out.sources;
        }
        all.files = self.paths.clone();
        all.sources = self.sources.clone();
        all
    }

    /// Preprocesses in-memory `(name, text)` sources in order as a single
    /// multi-file compilation unit (`-mfcu` / `--single-unit`).
    pub fn run_sources(&mut self, inputs: &[(&str, &str)]) -> Output {
        let mut all = Output::default();
        for &(name, text) in inputs {
            let mut out = self.run_source(text, name);
            let base = all.tokens.len() as u32;
            all.tokens.append(&mut out.tokens);
            all.diagnostics.append(&mut out.diagnostics);
            all.macro_uses.append(&mut out.macro_uses);
            all.macro_defs.append(&mut out.macro_defs);
            all.includes.append(&mut out.includes);
            all.conditionals.append(&mut out.conditionals);
            all.skipped.append(&mut out.skipped);
            all.mains.append(&mut out.mains);
            all.timescales.extend(out.timescales.into_iter().map(|(t, u)| (t + base, u)));
            all.timescale_specs.extend(out.timescale_specs.into_iter().map(|(t, s)| (t + base, s)));
            all.default_nettypes.extend(out.default_nettypes.into_iter().map(|(t, d)| (t + base, d)));
            all.line_directives.extend(out.line_directives.into_iter().map(|(t, l, f, lv)| (t + base, l, f, lv)));
            all.celldefines.extend(out.celldefines.into_iter().map(|(t, c)| (t + base, c)));
            all.protected_regions.extend(out.protected_regions.into_iter().map(|mut r| {
                if r.token_start != u32::MAX {
                    r.token_start += base;
                    r.token_end += base;
                }
                r
            }));
            all.files = out.files;
            all.sources = out.sources;
        }
        all.files = self.paths.clone();
        all.sources = self.sources.clone();
        all
    }

    fn add_file(&mut self, path: PathBuf, src: &str) -> u32 {
        self.paths.push(path);
        self.sources.push(Arc::from(src));
        (self.paths.len() - 1) as u32
    }

    fn push_file(&mut self, id: u32) {
        let src = self.sources[id as usize].clone();
        let toks = lex_to_t(&src, id, false, None, self.lex_opts());
        self.frames.push(Frame { toks, idx: 0, macro_name: None, file: Some(id), line_override: None });
    }

    fn diag(&mut self, origin: Origin, message: String) {
        let active_protect_rights = self
            .frames
            .iter()
            .rev()
            .find_map(|f| f.toks.first().and_then(|t| t.protected_region))
            .and_then(|idx| self.out.protected_regions.get(idx as usize))
            .map(|r| &r.rights);
        let final_msg = match active_protect_rights {
            Some(rights) => protect::redact_protected_message(rights, &message),
            None => message,
        };
        self.out.diagnostics.push(Diagnostic { origin, message: final_msg });
    }

    fn current_file(&self) -> Option<u32> {
        self.frames.iter().rev().find_map(|f| f.file)
    }

    // ---- raw token access -------------------------------------------------

    /// Next token from the stack, popping finished frames.
    fn raw_next(&mut self) -> Option<T> {
        loop {
            let f = self.frames.last_mut()?;
            if f.idx < f.toks.len() {
                f.idx += 1;
                return Some(f.toks[f.idx - 1].clone());
            }
            self.frames.pop();
        }
    }

    fn raw_peek(&self) -> Option<&T> {
        self.frames.iter().rev().find_map(|f| f.toks.get(f.idx))
    }

    /// The next token if it is on the same line in the same frame.
    fn line_next(&mut self) -> Option<T> {
        let f = self.frames.last_mut()?;
        let t = f.toks.get(f.idx)?;
        if t.newline_before {
            return None;
        }
        f.idx += 1;
        Some(t.clone())
    }

    fn line_peek(&self) -> Option<&T> {
        let f = self.frames.last()?;
        f.toks.get(f.idx).filter(|t| !t.newline_before)
    }

    fn rest_of_line(&mut self) -> Vec<T> {
        let mut v = Vec::new();
        while let Some(t) = self.line_next() {
            v.push(t);
        }
        v
    }

    // ---- main loop --------------------------------------------------------

    fn next(&mut self) -> Option<T> {
        loop {
            let mut t = self.raw_next()?;
            if t.kind != Kind::Directive {
                if t.kind == Kind::Keyword {
                    let active_ver =
                        self.keyword_versions.last().copied().unwrap_or(self.opts.edition_policy.default_edition);
                    if !self.opts.edition_policy.is_keyword(active_ver, &t.text) {
                        // Not reserved under the active keyword edition.
                        t.kind = Kind::Identifier;
                    }
                    self.track_design_element(&t);
                }
                self.last_text = t.text.clone();
                return Some(t);
            }
            let name = &t.text[1..];
            match name {
                "define" => self.directive_define(&t),
                "undef" => {
                    if let Some(n) = self.line_next() {
                        let builtin = STANDARD_MACROS.iter().any(|(k, _)| *k == &*n.text);
                        if self.macros.remove(&*n.text).is_some() && !builtin && self.top_level(&t) {
                            let end = Origin { file: n.origin.file, offset: n.origin.offset + n.text.len() as u32 };
                            self.out.macro_uses.push(MacroUse {
                                name: n.text.clone(),
                                origin: t.origin,
                                function_like: false,
                                call_end_origin: Some(end),
                                args: Vec::new(),
                                defined: true,
                            });
                        }
                    }
                }
                "undefineall" => self.reset_macros(),
                "ifdef" | "ifndef" => {
                    let cond = self.condition(&t);
                    let take = if name == "ifdef" { cond } else { !cond };
                    self.out.conditionals.push(CondEvent {
                        origin: t.origin,
                        kind: if name == "ifdef" { CondKind::Ifdef } else { CondKind::Ifndef },
                        taken: take,
                    });
                    self.conds.push(Cond { taken: take });
                    if !take {
                        self.skip_branch(t.origin);
                    }
                }
                "elsif" | "else" => {
                    // We were in a taken branch: skip to `endif.
                    if name == "elsif" {
                        self.condition(&t);
                    }
                    self.out.conditionals.push(CondEvent {
                        origin: t.origin,
                        kind: if name == "elsif" { CondKind::Elsif } else { CondKind::Else },
                        taken: false,
                    });
                    if self.conds.is_empty() {
                        self.diag(t.origin, format!("`{name} without `ifdef"));
                    } else {
                        self.skip_to_endif(t.origin);
                    }
                }
                "endif" => {
                    self.out.conditionals.push(CondEvent { origin: t.origin, kind: CondKind::Endif, taken: true });
                    if self.conds.pop().is_none() {
                        self.diag(t.origin, "`endif without `ifdef".into());
                    }
                }
                "include" => self.directive_include(&t),
                "__FILE__" => {
                    let overridden = self
                        .frames
                        .iter()
                        .rev()
                        .find(|f| f.file.is_some())
                        .and_then(|f| f.line_override.as_ref().map(|(_, fname, _)| fname.to_string()));
                    let file = overridden
                        .or_else(|| self.current_file().map(|f| self.paths[f as usize].to_string_lossy().into_owned()));
                    let text = format!("\"{}\"", file.unwrap_or_default());
                    return Some(T { kind: Kind::StringLiteral, text: Arc::from(text), from_macro: true, ..t });
                }
                "__LINE__" => {
                    let phys = self.line_of(t.origin);
                    let line = self
                        .frames
                        .iter()
                        .rev()
                        .find(|f| f.file.is_some())
                        .and_then(|f| f.line_override.as_ref())
                        .and_then(|&(dir_phys, _, target)| (phys > dir_phys).then_some(target + (phys - dir_phys - 1)))
                        .unwrap_or(phys);
                    return Some(T {
                        kind: Kind::IntegerLiteral,
                        text: Arc::from(line.to_string()),
                        from_macro: true,
                        ..t
                    });
                }
                "begin_keywords" => {
                    let spec = self.line_next();
                    let v =
                        spec.as_ref().and_then(|s| sv_lexer::KeywordVersion::from_specifier(s.text.trim_matches('"')));
                    match v {
                        Some(v) if self.opts.edition_policy.is_edition_enabled(v) => {
                            self.keyword_versions.push(v);
                        }
                        Some(v) => {
                            self.diag(t.origin, format!("{} is disabled by the active EditionPolicy", v.specifier()));
                        }
                        None => self.diag(t.origin, "unknown `begin_keywords version".into()),
                    }
                    self.rest_of_line();
                }
                "end_keywords" => {
                    if self.keyword_versions.pop().is_none() {
                        self.diag(t.origin, "`end_keywords without `begin_keywords".into());
                    }
                    self.rest_of_line();
                }
                "resetall" | "nounconnected_drive" | "default_nettype" | "unconnected_drive"
                    if self.design_element_depth > 0 =>
                {
                    self.diag(t.origin, format!("`{name} inside a design element"));
                    self.directive_args(&t, name);
                }
                _ if LINE_DIRECTIVES.contains(&name) => self.directive_args(&t, name),
                _ => {
                    if let Some(m) = self.macros.get(name).cloned() {
                        let is_top = self.top_level(&t);
                        let (call_end_origin, args) = self.expand(&t, name, &m, is_top);
                        if is_top {
                            self.out.macro_uses.push(MacroUse {
                                name: Arc::from(name),
                                origin: t.origin,
                                function_like: m.params.is_some(),
                                call_end_origin,
                                args,
                                defined: true,
                            });
                        }
                    } else {
                        self.diag(t.origin, format!("unknown macro or directive `{name}"));
                        let record = self.opts.record_unknown_macro_uses && self.top_level(&t);
                        // Like Slang: a parenthesis next means a function-like
                        // use, so its argument list is skipped too.
                        if self.raw_peek().is_some_and(|n| &*n.text == "(") {
                            let parsed = self.actual_args(&t, name);
                            if record {
                                let (call_end_origin, args) = match parsed {
                                    Some(ref p) => (Some(p.end_origin), self.build_macro_args(p)),
                                    None => (None, Vec::new()),
                                };
                                self.out.macro_uses.push(MacroUse {
                                    name: Arc::from(name),
                                    origin: t.origin,
                                    function_like: true,
                                    call_end_origin,
                                    args,
                                    defined: false,
                                });
                            }
                        } else if record {
                            let end = Origin { file: t.origin.file, offset: t.origin.offset + t.text.len() as u32 };
                            self.out.macro_uses.push(MacroUse {
                                name: Arc::from(name),
                                origin: t.origin,
                                function_like: false,
                                call_end_origin: Some(end),
                                args: Vec::new(),
                                defined: false,
                            });
                        }
                    }
                }
            }
        }
    }

    /// Module, interface, program and package bodies, tracking nesting depth
    /// so closing an inner nested module does not re-enable file-level directives.
    fn track_design_element(&mut self, t: &T) {
        let just_opened = std::mem::take(&mut self.just_opened);
        match &*t.text {
            "module" | "macromodule" | "program" | "package" | "interface"
                if !matches!(&*self.last_text, "extern" | "virtual" | "type") =>
            {
                self.design_element_depth += 1;
                self.just_opened = true;
            }
            "class" if just_opened && &*self.last_text == "interface" => {
                self.design_element_depth = self.design_element_depth.saturating_sub(1);
            }
            "endmodule" | "endprogram" | "endpackage" | "endinterface" => {
                self.design_element_depth = self.design_element_depth.saturating_sub(1);
            }
            _ => {}
        }
    }

    fn extract_protected_payload_raw(&mut self, d_origin: Origin, stop_directive: &str) -> String {
        let src = self.sources.get(d_origin.file as usize).cloned().unwrap_or_default();
        let start = {
            let mut p = d_origin.offset as usize;
            while p < src.len() && src.as_bytes()[p] != b'\n' {
                p += 1;
            }
            if p < src.len() && src.as_bytes()[p] == b'\n' {
                p += 1;
            }
            p
        };
        let needle = format!("`{stop_directive}");
        let mut end = src.len();
        while let Some(tok) = self.raw_peek() {
            if tok.kind == Kind::Directive && *tok.text == *needle {
                if tok.origin.file == d_origin.file {
                    end = tok.origin.offset as usize;
                }
                break;
            }
            self.raw_next();
        }
        if start <= end && end <= src.len() {
            src[start..end].to_string()
        } else {
            String::new()
        }
    }

    fn handle_pragma_protect(&mut self, d: &T, rest: &[T], key_store: Arc<dyn ProtectKeyStore>) {
        // Read the raw directive line from the outer source so quoted strings and nested
        // `viewport = (object = "...", access = "...")` attributes parse without lexer loss.
        let raw_line = self
            .sources
            .get(d.origin.file as usize)
            .map(|src| {
                let s = d.origin.offset as usize;
                let tail = src.get(s..).unwrap_or("");
                tail.split('\n').next().unwrap_or("").trim_end_matches('\r').to_string()
            })
            .unwrap_or_default();
        let after_protect = raw_line.find("protect").map(|p| raw_line[p + "protect".len()..].trim()).unwrap_or("");

        let has_kw = |kw: &str| rest[1..].iter().any(|t| &*t.text == kw);
        if has_kw("begin_protected") {
            self.protect_state =
                protect::ProtectParserState { in_envelope: true, start_offset: d.origin.offset, ..Default::default() };
        } else if !self.protect_state.in_envelope {
            self.protect_state.in_envelope = true;
            self.protect_state.start_offset = d.origin.offset;
        }
        self.protect_state.apply_pragma_line(after_protect);

        if has_kw("key_block") {
            let raw_kb = self.extract_protected_payload_raw(d.origin, "pragma");
            if let Ok(decoded) = protect::decode_block_payload(self.protect_state.encoding, &raw_kb) {
                self.protect_state.encrypted_key_block = Some(decoded);
            }
            return;
        }
        if has_kw("digest_block") {
            self.skip_protected_payload("pragma", false);
            return;
        }
        if has_kw("data_block") {
            let raw_payload = self.extract_protected_payload_raw(d.origin, "pragma");
            let envelope_origin = Origin { file: d.origin.file, offset: self.protect_state.start_offset };
            let rights = self.protect_state.rights.clone();

            // Enforce `decrypt_license` before attempting key resolution or decryption.
            if let Some(ref lic) = rights.decrypt_license {
                if !key_store.has_license(lic) {
                    self.out.protected_regions.push(ProtectEnvelopeInfo {
                        file: d.origin.file,
                        start_offset: self.protect_state.start_offset,
                        end_offset: d.origin.offset,
                        token_start: u32::MAX,
                        token_end: u32::MAX,
                        key_owner: self.protect_state.key_owner.clone(),
                        key_name: self.protect_state.key_name.clone(),
                        key_method: self.protect_state.key_method.clone(),
                        data_method: self.protect_state.data_method.clone(),
                        encoding: self.protect_state.encoding,
                        rights: rights.clone(),
                        decrypted: false,
                    });
                    let raw_msg = format!("missing decrypt_license '{lic}' for protected envelope");
                    self.out.diagnostics.push(Diagnostic {
                        origin: envelope_origin,
                        message: protect::redact_protected_message(&rights, &raw_msg),
                    });
                    return;
                }
            }

            let req = ProtectKeyRequest {
                key_owner: self.protect_state.key_owner.as_deref(),
                key_name: self.protect_state.key_name.as_deref(),
                key_method: self.protect_state.key_method.as_deref(),
                data_method: self.protect_state.data_method.as_deref(),
                encrypted_key_block: self.protect_state.encrypted_key_block.as_deref(),
            };
            let Some(mut key) = key_store.resolve_key(&req) else {
                self.out.protected_regions.push(ProtectEnvelopeInfo {
                    file: d.origin.file,
                    start_offset: self.protect_state.start_offset,
                    end_offset: d.origin.offset,
                    token_start: u32::MAX,
                    token_end: u32::MAX,
                    key_owner: self.protect_state.key_owner.clone(),
                    key_name: self.protect_state.key_name.clone(),
                    key_method: self.protect_state.key_method.clone(),
                    data_method: self.protect_state.data_method.clone(),
                    encoding: self.protect_state.encoding,
                    rights: rights.clone(),
                    decrypted: false,
                });
                let raw_msg = "failed to resolve decryption key for IEEE 1735 protected envelope";
                self.out.diagnostics.push(Diagnostic {
                    origin: envelope_origin,
                    message: protect::redact_protected_message(&rights, raw_msg),
                });
                return;
            };

            let method = self.protect_state.data_method.as_deref().unwrap_or("xor-cbc");
            let decoded = protect::decode_block_payload(self.protect_state.encoding, &raw_payload);
            let decrypted = decoded.and_then(|ct| protect::decrypt_payload(method, &key, &ct));
            protect::wipe_bytes(&mut key);

            match decrypted {
                Ok(mut plain_bytes) => {
                    let plain_str = String::from_utf8_lossy(&plain_bytes).into_owned();
                    protect::wipe_bytes(&mut plain_bytes);
                    let reg_idx = self.out.protected_regions.len() as u32;
                    self.out.protected_regions.push(ProtectEnvelopeInfo {
                        file: d.origin.file,
                        start_offset: self.protect_state.start_offset,
                        end_offset: d.origin.offset,
                        token_start: u32::MAX,
                        token_end: u32::MAX,
                        key_owner: self.protect_state.key_owner.clone(),
                        key_name: self.protect_state.key_name.clone(),
                        key_method: self.protect_state.key_method.clone(),
                        data_method: self.protect_state.data_method.clone(),
                        encoding: self.protect_state.encoding,
                        rights,
                        decrypted: true,
                    });
                    // Lex strictly in memory; anchor all tokens to the outer envelope origin so
                    // decrypted plaintext is never added to `Output::sources`.
                    let mut toks = lex_to_t(&plain_str, d.origin.file, true, Some(envelope_origin), self.lex_opts());
                    let mut wipe_str = plain_str.into_bytes();
                    protect::wipe_bytes(&mut wipe_str);
                    for tok in &mut toks {
                        tok.protected_region = Some(reg_idx);
                    }
                    self.frames.push(Frame { toks, idx: 0, macro_name: None, file: None, line_override: None });
                }
                Err(err) => {
                    self.out.protected_regions.push(ProtectEnvelopeInfo {
                        file: d.origin.file,
                        start_offset: self.protect_state.start_offset,
                        end_offset: d.origin.offset,
                        token_start: u32::MAX,
                        token_end: u32::MAX,
                        key_owner: self.protect_state.key_owner.clone(),
                        key_name: self.protect_state.key_name.clone(),
                        key_method: self.protect_state.key_method.clone(),
                        data_method: self.protect_state.data_method.clone(),
                        encoding: self.protect_state.encoding,
                        rights: rights.clone(),
                        decrypted: false,
                    });
                    self.out.diagnostics.push(Diagnostic {
                        origin: envelope_origin,
                        message: protect::redact_protected_message(&rights, &err),
                    });
                }
            }
            return;
        }
        if has_kw("end_protected") {
            let end_off = d.origin.offset + raw_line.len() as u32;
            if let Some(last) = self.out.protected_regions.last_mut() {
                if last.file == d.origin.file {
                    last.end_offset = end_off;
                }
            }
            self.protect_state = protect::ProtectParserState::default();
        }
    }

    fn skip_protected_payload(&mut self, stop_directive: &str, consume_stop: bool) {
        let needle = format!("`{stop_directive}");
        while let Some(tok) = self.raw_peek() {
            if tok.kind == Kind::Directive && *tok.text == *needle {
                if consume_stop {
                    self.raw_next();
                    self.rest_of_line();
                }
                return;
            }
            self.raw_next();
        }
    }

    /// Arguments of the directives that are checked and dropped. Those
    /// without arguments leave the rest of the line to the parser, as
    /// Slang does.
    fn directive_args(&mut self, d: &T, name: &str) {
        match name {
            "resetall" => {
                let tok_idx = self.out.tokens.len() as u32;
                if self.in_celldefine {
                    self.in_celldefine = false;
                    self.out.celldefines.push((tok_idx, false));
                }
                if self.time_spec.is_some() || self.time_unit != DEFAULT_TIME_UNIT {
                    self.time_spec = None;
                    self.time_unit = DEFAULT_TIME_UNIT;
                    self.out.timescales.push((tok_idx, DEFAULT_TIME_UNIT));
                    self.out.timescale_specs.push((tok_idx, None));
                }
                if &*self.default_nettype != "wire" {
                    self.default_nettype = Arc::from("wire");
                    self.out.default_nettypes.push((tok_idx, self.default_nettype.clone()));
                }
            }
            "celldefine" => {
                self.in_celldefine = true;
                self.out.celldefines.push((self.out.tokens.len() as u32, true));
            }
            "endcelldefine" => {
                self.in_celldefine = false;
                self.out.celldefines.push((self.out.tokens.len() as u32, false));
            }
            "nounconnected_drive"
            | "delay_mode_distributed"
            | "delay_mode_path"
            | "delay_mode_unit"
            | "delay_mode_zero"
            | "suppress_faults"
            | "nosuppress_faults"
            | "enable_portfaults"
            | "disable_portfaults"
            | "accelerate"
            | "noaccelerate"
            | "expand_vectornets"
            | "noexpand_vectornets"
            | "autoexpand_vectornets" => {}
            "protect" => {
                self.rest_of_line();
                self.skip_protected_payload("endprotect", true);
            }
            "protected" => {
                self.rest_of_line();
                self.skip_protected_payload("endprotected", true);
            }
            "endprotect" | "endprotected" => {
                self.rest_of_line();
            }
            "default_nettype" => {
                let Some(val) = self.line_next() else {
                    self.diag(d.origin, "`default_nettype needs a value".into());
                    return;
                };
                self.default_nettype = val.text.clone();
                self.out.default_nettypes.push((self.out.tokens.len() as u32, val.text));
            }
            "default_decay_time" | "default_trireg_strength" => {
                if self.line_next().is_none() {
                    self.diag(d.origin, format!("`{name} needs a value"));
                }
            }
            "unconnected_drive" => {
                if !self.line_next().is_some_and(|t| matches!(&*t.text, "pull0" | "pull1")) {
                    self.diag(d.origin, "`unconnected_drive needs pull0 or pull1".into());
                }
            }
            "pragma" => {
                let rest = self.rest_of_line();
                if !rest.first().is_some_and(|t| matches!(t.kind, Kind::Identifier | Kind::Keyword)) {
                    self.diag(d.origin, "`pragma needs a name".into());
                } else if rest.first().is_some_and(|t| &*t.text == "protect") {
                    if let Some(ks) = self.opts.protect_key_store.clone() {
                        self.handle_pragma_protect(d, &rest, ks);
                    } else if rest[1..].iter().any(|t| matches!(&*t.text, "key_block" | "data_block" | "digest_block"))
                    {
                        // IEEE 1800-2023 Clause 34: skip raw encoded payload lines until the next `pragma.
                        self.skip_protected_payload("pragma", false);
                    }
                }
            }
            "line" => {
                let rest = self.rest_of_line();
                let parsed_num = rest.first().and_then(|t| {
                    (t.kind == Kind::IntegerLiteral).then(|| t.text.parse::<usize>().ok().filter(|&n| n >= 1)).flatten()
                });
                let parsed_lvl = rest.get(2).and_then(|t| match &*t.text {
                    "0" => Some(0u8),
                    "1" => Some(1u8),
                    "2" => Some(2u8),
                    _ => None,
                });
                let ok = rest.len() == 3
                    && parsed_num.is_some()
                    && rest[1].kind == Kind::StringLiteral
                    && parsed_lvl.is_some();
                if !ok {
                    self.diag(d.origin, "`line needs a line number, a \"file\" and a level 0, 1 or 2".into());
                } else {
                    let target_line = parsed_num.unwrap();
                    let raw_file = &*rest[1].text;
                    let fname: Arc<str> = Arc::from(raw_file.trim_matches('"'));
                    let level = parsed_lvl.unwrap();
                    let phys = self.line_of(d.origin);
                    if let Some(frame) = self.frames.iter_mut().rev().find(|f| f.file.is_some()) {
                        frame.line_override = Some((phys, fname.clone(), target_line));
                    }
                    self.out.line_directives.push((self.out.tokens.len() as u32, target_line as u32, fname, level));
                }
            }
            "timescale" => {
                let rest = self.rest_of_line();
                if rest.iter().all(|t| t.kind != Kind::Directive) {
                    let spec: String = rest.iter().map(|t| &*t.text).collect();
                    match timescale_spec(&spec) {
                        Ok((u, p)) => {
                            let tok_idx = self.out.tokens.len() as u32;
                            self.time_unit = u;
                            self.time_spec = Some((u, p));
                            self.out.timescales.push((tok_idx, u));
                            self.out.timescale_specs.push((tok_idx, Some((u, p))));
                        }
                        Err(msg) => self.diag(d.origin, msg),
                    }
                }
            }
            _ => {
                self.rest_of_line();
            }
        }
    }

    fn line_of(&mut self, o: Origin) -> usize {
        let src = &self.sources[o.file as usize];
        let off = (o.offset as usize).min(src.len()) as u32;
        let starts = self.line_starts.entry(o.file).or_insert_with(|| {
            std::iter::once(0)
                .chain(src.bytes().enumerate().filter(|&(_, b)| b == b'\n').map(|(i, _)| i as u32 + 1))
                .collect()
        });
        starts.partition_point(|&s| s <= off)
    }

    // ---- `define ----------------------------------------------------------

    fn directive_define(&mut self, d: &T) {
        let Some(name) = self.line_next() else {
            self.diag(d.origin, "`define without a name".into());
            return;
        };
        if is_directive_name(&name.text) {
            self.diag(name.origin, format!("`{} is a directive and cannot be a macro name", name.text));
        }
        let mut params = None;
        if self.line_peek().is_some_and(|t| &*t.text == "(" && !t.space_before) {
            self.line_next();
            let mut list = Vec::new();
            while let Some(p) = self.line_next() {
                if &*p.text == ")" {
                    break;
                }
                if &*p.text == "," {
                    continue;
                }
                let mut default = None;
                if self.line_peek().is_some_and(|t| &*t.text == "=") {
                    self.line_next();
                    let mut toks = Vec::new();
                    let mut depth = 0i32;
                    while let Some(t) = self.line_peek() {
                        let s = &*t.text;
                        if depth == 0 && (s == "," || s == ")") {
                            break;
                        }
                        if matches!(s, "(" | "[" | "{" | "'{") {
                            depth += 1;
                        } else if matches!(s, ")" | "]" | "}") {
                            depth -= 1;
                        }
                        toks.push(self.line_next().unwrap());
                    }
                    default = Some(toks);
                }
                list.push((p.text.to_string(), default));
            }
            params = Some(list);
        }
        let body = self.rest_of_line();
        // Macro text shall not split a string literal (IEEE 1800-2023 22.5.1): a string that
        // opens in the body must close in it.
        if let Some(t) = body.iter().find(|t| t.kind == Kind::Unknown && t.text.starts_with('"')) {
            self.diag(t.origin, format!("unterminated string literal in the text of macro `{}", name.text));
        }
        if self.top_level(d) {
            self.out.macro_defs.push(MacroDef {
                name: name.text.clone(),
                origin: d.origin,
                name_origin: name.origin,
                params: params.as_ref().map(|ps| ps.iter().map(|(n, _)| Arc::from(n.as_str())).collect()),
                body: body.iter().map(|t| (t.kind, t.text.clone(), t.origin)).collect(),
            });
        }
        self.macros.insert(name.text.to_string(), Rc::new(Macro { params, body }));
    }

    // ---- conditionals -----------------------------------------------------

    /// Reads the condition after `ifdef/`ifndef/`elsif: a name or, from
    /// 1800-2023, a parenthesized expression of names, !, &&, ||, -> and <->.
    fn condition(&mut self, d: &T) -> bool {
        let Some(first) = self.line_next() else {
            self.diag(d.origin, "missing macro name".into());
            return false;
        };
        if &*first.text != "(" {
            if !matches!(first.kind, Kind::Identifier | Kind::Keyword) {
                self.diag(
                    first.origin,
                    format!("expected macro name after conditional directive, found '{}'", first.text),
                );
                return false;
            }
            return self.is_defined(&first.text);
        }
        let open_origin = first.origin;
        // Gather to the matching ')' and evaluate.
        let mut toks = vec![first];
        let mut depth = 1;
        while depth > 0 {
            let Some(t) = self.line_next() else { break };
            match &*t.text {
                "(" => depth += 1,
                ")" => depth -= 1,
                _ => {}
            }
            toks.push(t);
        }
        if depth > 0 {
            self.diag(open_origin, "unterminated '(' in conditional directive expression".into());
            return false;
        }
        let mut i = 0;
        let mut ok = true;
        let v = self.cond_expr(&toks, &mut i, open_origin, &mut ok);
        if ok && i != toks.len() {
            self.diag(toks[i].origin, format!("unexpected '{}' in conditional directive expression", toks[i].text));
            return false;
        }
        ok && v
    }

    fn cond_expr(&mut self, t: &[T], i: &mut usize, fallback: Origin, ok: &mut bool) -> bool {
        let mut v = self.cond_and(t, i, fallback, ok);
        while *ok && *i < t.len() && matches!(&*t[*i].text, "||" | "->" | "<->") {
            let op = t[*i].text.clone();
            let op_origin = t[*i].origin;
            *i += 1;
            let r = self.cond_and(t, i, op_origin, ok);
            v = match &*op {
                "||" => v || r,
                "->" => !v || r,
                _ => v == r,
            };
        }
        v
    }

    fn cond_and(&mut self, t: &[T], i: &mut usize, fallback: Origin, ok: &mut bool) -> bool {
        let mut v = self.cond_unary(t, i, fallback, ok);
        while *ok && *i < t.len() && &*t[*i].text == "&&" {
            let op_origin = t[*i].origin;
            *i += 1;
            let r = self.cond_unary(t, i, op_origin, ok);
            v = v && r;
        }
        v
    }

    fn cond_unary(&mut self, t: &[T], i: &mut usize, fallback: Origin, ok: &mut bool) -> bool {
        let Some(tok) = t.get(*i) else {
            if *ok {
                self.diag(fallback, "expected macro name or '(' in conditional directive expression".into());
                *ok = false;
            }
            return false;
        };
        let tok_origin = tok.origin;
        let tok_kind = tok.kind;
        let tok_text = tok.text.clone();
        *i += 1;
        match &*tok_text {
            "!" => !self.cond_unary(t, i, tok_origin, ok),
            "(" => {
                let v = self.cond_expr(t, i, tok_origin, ok);
                if *ok {
                    if t.get(*i).is_some_and(|x| &*x.text == ")") {
                        *i += 1;
                    } else {
                        self.diag(tok_origin, "expected ')' in conditional directive expression".into());
                        *ok = false;
                    }
                }
                v
            }
            ")" | "&&" | "||" | "->" | "<->" => {
                if *ok {
                    self.diag(tok_origin, format!("unexpected '{tok_text}' in conditional directive expression"));
                    *ok = false;
                }
                false
            }
            name => {
                if !matches!(tok_kind, Kind::Identifier | Kind::Keyword) {
                    if *ok {
                        self.diag(
                            tok_origin,
                            format!("expected macro name in conditional directive expression, found '{name}'"),
                        );
                        *ok = false;
                    }
                    return false;
                }
                self.is_defined(name)
            }
        }
    }

    /// Skips the rest of a branch not taken; stops after the `elsif/`else
    /// that takes over, or after the `endif.
    fn skip_branch(&mut self, mut from: Origin) {
        let mut depth = 0;
        while let Some(t) = self.frame_next() {
            if t.kind != Kind::Directive {
                continue;
            }
            let name = &t.text[1..];
            if depth == 0 && matches!(name, "endif" | "elsif" | "else") && t.origin.file == from.file {
                self.out.skipped.push((from.file, from.offset, t.origin.offset));
            }
            match name {
                "ifdef" | "ifndef" => depth += 1,
                "endif" if depth > 0 => depth -= 1,
                "endif" => {
                    self.out.conditionals.push(CondEvent { origin: t.origin, kind: CondKind::Endif, taken: true });
                    self.conds.pop();
                    return;
                }
                "elsif" if depth == 0 => {
                    let taken = self.conds.last().is_none_or(|c| c.taken);
                    let cond = self.condition(&t);
                    let take_now = !taken && cond;
                    self.out.conditionals.push(CondEvent { origin: t.origin, kind: CondKind::Elsif, taken: take_now });
                    if take_now {
                        if let Some(c) = self.conds.last_mut() {
                            c.taken = true;
                        }
                        return;
                    }
                    from = t.origin;
                }
                "else" if depth == 0 => {
                    let taken = self.conds.last().is_none_or(|c| c.taken);
                    let take_now = !taken;
                    self.out.conditionals.push(CondEvent { origin: t.origin, kind: CondKind::Else, taken: take_now });
                    if take_now {
                        if let Some(c) = self.conds.last_mut() {
                            c.taken = true;
                        }
                        return;
                    }
                    from = t.origin;
                }
                _ => {}
            }
        }
        // Reached EOF without a closing `endif: record the trailing skipped region.
        if let Some(src) = self.sources.get(from.file as usize) {
            let eof = src.len() as u32;
            if eof > from.offset {
                self.out.skipped.push((from.file, from.offset, eof));
            }
        }
    }

    fn skip_to_endif(&mut self, from: Origin) {
        if let Some(c) = self.conds.last_mut() {
            c.taken = true;
        }
        self.skip_branch(from);
    }

    /// Next token of the current frame only (conditionals do not cross files).
    fn frame_next(&mut self) -> Option<T> {
        let f = self.frames.last_mut()?;
        let t = f.toks.get(f.idx)?.clone();
        f.idx += 1;
        Some(t)
    }

    // ---- `include ---------------------------------------------------------

    fn directive_include(&mut self, d: &T) {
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
                    if f.idx == f.toks.len() {
                        self.frames.pop();
                        continue;
                    }
                    f.idx += 1;
                    let t = &f.toks[f.idx - 1];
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

    // ---- macro expansion --------------------------------------------------

    /// A directive written in the source text itself: not from a macro
    /// body, nor in the arguments of a macro being expanded.
    fn top_level(&self, t: &T) -> bool {
        !t.from_macro && self.expanding == 0 && self.frames.last().is_some_and(|f| f.file.is_some())
    }

    fn expand(&mut self, use_tok: &T, name: &str, m: &Macro, capture_use: bool) -> (Option<Origin>, Vec<MacroArg>) {
        self.expanding += 1;
        let res = self.expand_inner(use_tok, name, m, capture_use);
        self.expanding -= 1;
        res
    }

    fn expand_inner(
        &mut self,
        use_tok: &T,
        name: &str,
        m: &Macro,
        capture_use: bool,
    ) -> (Option<Origin>, Vec<MacroArg>) {
        if self.frames.iter().any(|f| f.macro_name.as_deref() == Some(name)) {
            self.diag(use_tok.origin, format!("recursive use of macro `{name}"));
            return (None, Vec::new());
        }
        let (call_end_origin, recorded_args, args) = match &m.params {
            None => {
                let end = capture_use.then_some(Origin {
                    file: use_tok.origin.file,
                    offset: use_tok.origin.offset + use_tok.text.len() as u32,
                });
                (end, Vec::new(), Vec::new())
            }
            Some(params) => {
                let Some(parsed) = self.actual_args(use_tok, name) else { return (None, Vec::new()) };
                let recorded = if capture_use { self.build_macro_args(&parsed) } else { Vec::new() };
                let end = Some(parsed.end_origin);
                let actuals = parsed.tokens;
                let mut out = Vec::with_capacity(params.len());
                for (k, (_, default)) in params.iter().enumerate() {
                    match actuals.get(k) {
                        Some(a) if !a.is_empty() => out.push(a.clone()),
                        _ => match default {
                            Some(d) => out.push(d.clone()),
                            None if actuals.get(k).is_some() => out.push(Vec::new()),
                            None => {
                                self.diag(use_tok.origin, format!("too few arguments to macro `{name}"));
                                out.push(Vec::new());
                            }
                        },
                    }
                }
                if actuals.len() > params.len() && !(params.is_empty() && actuals.len() == 1 && actuals[0].is_empty()) {
                    self.diag(use_tok.origin, format!("too many arguments to macro `{name}"));
                }
                (end, recorded, out)
            }
        };
        // Macros used inside an argument are expanded before substitution.
        let args: Vec<Vec<T>> = args
            .into_iter()
            .map(|a| if a.iter().any(|t| t.kind == Kind::Directive) { self.expand_list(a) } else { a })
            .collect();
        let names: Vec<&str> =
            m.params.as_ref().map(|p| p.iter().map(|(n, _)| n.as_str()).collect()).unwrap_or_default();
        let mut toks = self.substitute(use_tok, &m.body, &names, &args);
        // The expansion's first token takes the use's spacing when the use is
        // itself inside an expansion, none at the top level.
        let nested = use_tok.from_macro;
        if let Some(first) = toks.first_mut() {
            first.ws = if nested { use_tok.ws.clone() } else { empty() };
            first.space_before = nested && use_tok.space_before;
        }
        self.frames.push(Frame { toks, idx: 0, macro_name: Some(Arc::from(name)), file: None, line_override: None });
        (call_end_origin, recorded_args)
    }

    fn build_macro_args(&self, parsed: &ParsedArgs) -> Vec<MacroArg> {
        if parsed.tokens.len() == 1 && parsed.tokens[0].is_empty() {
            return Vec::new();
        }
        let mut out = Vec::with_capacity(parsed.tokens.len());
        for (toks, &delim) in parsed.tokens.iter().zip(&parsed.arg_delims) {
            let Some(first) = toks.first() else {
                out.push(MacroArg { text: empty(), origin: delim, end: delim.offset });
                continue;
            };
            let last = toks.last().expect("non-empty");
            let end = last.origin.offset + last.text.len() as u32;
            let text: Arc<str> = if !first.from_macro
                && !last.from_macro
                && first.origin.file == last.origin.file
                && (first.origin.file as usize) < self.sources.len()
            {
                let src = &self.sources[first.origin.file as usize];
                let start = first.origin.offset as usize;
                let stop = end as usize;
                if start <= stop && stop <= src.len() && src.is_char_boundary(start) && src.is_char_boundary(stop) {
                    Arc::from(&src[start..stop])
                } else {
                    Arc::from(join_arg_tokens(toks))
                }
            } else {
                Arc::from(join_arg_tokens(toks))
            };
            out.push(MacroArg { text, origin: first.origin, end });
        }
        out
    }

    /// Fully expands a token list on its own (a macro argument), keeping
    /// the recursion guard of the expansions in progress. The macro whose
    /// argument this is is not one of them: an argument is text of the place
    /// that uses the macro, so `` `MAX(a, `MAX(b, c)) `` is not recursion.
    fn expand_list(&mut self, toks: Vec<T>) -> Vec<T> {
        let saved = std::mem::take(&mut self.frames);
        for f in saved.iter().filter(|f| f.macro_name.is_some()) {
            self.frames.push(Frame {
                toks: Vec::new(),
                idx: 0,
                macro_name: f.macro_name.clone(),
                file: None,
                line_override: None,
            });
        }
        let file = saved.iter().rev().find_map(|f| f.file);
        self.frames.push(Frame { toks, idx: 0, macro_name: None, file, line_override: None });
        let mut out = Vec::new();
        while let Some(t) = self.next() {
            out.push(t);
        }
        self.frames = saved;
        out
    }

    /// Reads `( a, b, ... )` after a macro use: arguments split at top-level commas.
    fn actual_args(&mut self, use_tok: &T, name: &str) -> Option<ParsedArgs> {
        if !self.raw_peek().is_some_and(|t| &*t.text == "(") {
            self.diag(use_tok.origin, format!("macro `{name} needs arguments"));
            return None;
        }
        self.raw_next();
        let mut args = vec![Vec::new()];
        let mut arg_delims = Vec::new();
        let mut depth = 0i32;
        let rparen_origin;
        loop {
            let Some(t) = self.raw_next() else {
                self.diag(use_tok.origin, format!("unterminated arguments to macro `{name}"));
                return None;
            };
            match &*t.text {
                ")" if depth == 0 => {
                    arg_delims.push(t.origin);
                    rparen_origin = t.origin;
                    break;
                }
                "," if depth == 0 => {
                    arg_delims.push(t.origin);
                    args.push(Vec::new());
                    continue;
                }
                "(" | "[" | "{" | "'{" => depth += 1,
                ")" | "]" | "}" => depth -= 1,
                _ => {}
            }
            args.last_mut().unwrap().push(t);
        }
        let end_origin = Origin { file: rparen_origin.file, offset: rparen_origin.offset + 1 };
        Some(ParsedArgs { tokens: args, end_origin, arg_delims })
    }

    /// The text an object-like macro expands to, with the macros it uses
    /// expanded and pastes removed (for a use inside `" ... `").
    fn object_text(&self, name: &str, depth: u32) -> Option<String> {
        let m = self.macros.get(name)?;
        if m.params.is_some() || depth > 16 {
            return None;
        }
        let mut s = String::new();
        for (i, t) in m.body.iter().enumerate() {
            if i > 0 {
                s.push_str(&t.ws);
            }
            match t.kind {
                Kind::MacroPaste => {}
                Kind::Directive => s.push_str(&self.object_text(&t.text[1..], depth + 1)?),
                _ => s.push_str(&t.text),
            }
        }
        Some(s)
    }

    fn substitute(&self, use_tok: &T, body: &[T], names: &[&str], args: &[Vec<T>]) -> Vec<T> {
        let origin = use_tok.origin;
        let mark = |t: &T, space: bool| T {
            origin,
            from_macro: true,
            space_before: space,
            newline_before: false,
            from_arg: false,
            protected_region: use_tok.protected_region.or(t.protected_region),
            ..t.clone()
        };
        let param = |s: &str| names.iter().position(|n| *n == s);
        let mut out: Vec<T> = Vec::new();
        let mut i = 0;
        let mut carry: Option<(bool, Arc<str>)> = None;
        // `/``* ... *``/`: a comment made by pasting, from where it starts.
        let mut comment_at: Option<usize> = None;
        while i < body.len() {
            let t = &body[i];
            let before = out.len();
            let mut pending: Option<(bool, Arc<str>)> = None;
            match t.kind {
                Kind::MacroQuote => {
                    // `" ... `": one string literal, arguments substituted.
                    // Like Slang, each token brings its own raw whitespace,
                    // and a substituted argument's first token takes the
                    // formal parameter's whitespace.
                    let mut s = String::from("\"");
                    let push = |s: &mut String, ws: &str, a: &T| {
                        s.push_str(ws);
                        match a.kind {
                            Kind::MacroEscapedQuote => s.push_str("\\\""),
                            Kind::StringLiteral if a.text.starts_with("\"\"\"") && a.text.len() >= 6 => {
                                s.push_str("\\\"\\\"\\\"");
                                s.push_str(&a.text[3..a.text.len() - 3]);
                                s.push_str("\\\"\\\"\\\"");
                            }
                            Kind::StringLiteral if a.text.len() >= 2 => {
                                s.push_str("\\\"");
                                s.push_str(&a.text[1..a.text.len() - 1]);
                                s.push_str("\\\"");
                            }
                            _ => s.push_str(&a.text),
                        }
                    };
                    s.push_str(&t.ws[..t.lc_len as usize]);
                    let mut j = i + 1;
                    while j < body.len() && body[j].kind != Kind::MacroQuote {
                        let b = &body[j];
                        match param(&b.text) {
                            Some(k) if b.kind == Kind::Identifier || b.kind == Kind::Keyword => {
                                if args[k].is_empty() {
                                    s.push_str(&b.ws);
                                }
                                for (n, a) in args[k].iter().enumerate() {
                                    push(&mut s, if n == 0 { &b.ws } else { &a.ws }, a);
                                }
                            }
                            _ if b.kind == Kind::MacroPaste => {}
                            // A macro used inside the string expands there.
                            _ if b.kind == Kind::Directive && self.object_text(&b.text[1..], 0).is_some() => {
                                s.push_str(&b.ws);
                                s.push_str(&self.object_text(&b.text[1..], 0).unwrap_or_default());
                            }
                            _ => push(&mut s, &b.ws, b),
                        }
                        j += 1;
                    }
                    s.push('"');
                    out.push(T {
                        kind: Kind::StringLiteral,
                        text: Arc::from(s),
                        space_before: t.space_before,
                        ws: t.ws.clone(),
                        lc_len: t.lc_len,
                        newline_before: false,
                        origin,
                        from_macro: true,
                        written: None,
                        from_arg: false,
                        protected_region: use_tok.protected_region,
                    });
                    i = j + 1;
                    continue;
                }
                Kind::MacroPaste => {
                    // a``b: glue the last token out with the next one in. A paste
                    // that borders whitespace, or ends the body, is dropped.
                    // If `carry` is set, the token immediately preceding `` was an
                    // empty formal argument; do not glue to an unrelated earlier token.
                    if carry.is_some() {
                        i += 1;
                        continue;
                    }
                    if t.space_before || body.get(i + 1).is_none_or(|b| b.space_before) || out.is_empty() {
                        i += 1;
                        continue;
                    }
                    let mut next: Vec<T> = Vec::new();
                    if let Some(b) = body.get(i + 1) {
                        match param(&b.text) {
                            Some(k) => next.extend(args[k].iter().cloned()),
                            None => next.push(b.clone()),
                        }
                    }
                    let left = out.pop();
                    let mut glued = left.as_ref().map(|l| l.text.to_string()).unwrap_or_default();
                    let space = left.as_ref().is_some_and(|l| l.space_before);
                    if let Some(first) = next.first() {
                        glued.push_str(&first.text);
                    }
                    if glued == "/*" && comment_at.is_none() {
                        comment_at = Some(out.len());
                        i += 2;
                        continue;
                    }
                    if glued == "*/" {
                        if let Some(at) = comment_at.take() {
                            out.truncate(at);
                            i += 2;
                            continue;
                        }
                    }
                    let mut re = lex_to_t(&glued, origin.file, true, Some(origin), self.lex_opts());
                    // Placed where the left half was written, as slang does.
                    let written =
                        left.as_ref().and_then(|l| l.written).or_else(|| next.first().and_then(|n| n.written));
                    for (n, r) in re.iter_mut().enumerate() {
                        r.written = written;
                        if n == 0 {
                            r.space_before = space;
                        }
                        r.newline_before = false;
                    }
                    out.extend(re);
                    out.extend(next.iter().skip(1).map(|a| mark(a, a.space_before)));
                    i += 2;
                    continue;
                }
                Kind::MacroEscapedQuote => {
                    out.push(T { kind: Kind::Punct, text: Arc::from("\""), ..mark(t, t.space_before) })
                }
                _ => match param(&t.text) {
                    Some(k) if t.kind == Kind::Identifier || t.kind == Kind::Keyword => {
                        if args[k].is_empty() {
                            // An empty argument hands its whitespace on.
                            pending = Some((t.space_before, t.ws.clone()));
                        }
                        for (n, a) in args[k].iter().enumerate() {
                            let mut m = mark(a, if n == 0 { t.space_before } else { a.space_before });
                            m.from_arg = true;
                            if n == 0 {
                                m.ws = t.ws.clone();
                            }
                            out.push(m);
                        }
                    }
                    _ => out.push(mark(t, t.space_before)),
                },
            }
            if out.len() > before {
                if let Some((sp, ws)) = carry.take() {
                    out[before].space_before = sp;
                    out[before].ws = ws;
                }
            }
            if pending.is_some() {
                carry = pending.take();
            }
            i += 1;
        }
        out
    }
}

fn join_arg_tokens(toks: &[T]) -> String {
    let mut s = String::new();
    for (i, t) in toks.iter().enumerate() {
        if i > 0 {
            if !t.ws.is_empty() {
                s.push_str(&t.ws);
            } else if t.space_before {
                s.push(' ');
            }
        }
        s.push_str(&t.text);
    }
    s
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

/// Checks `1ns / 1ps`: magnitudes 1, 10 or 100, precision no coarser than
/// the unit.
/// 1ns, as a power of ten femtoseconds.
pub const DEFAULT_TIME_UNIT: i32 = 6;

/// The `(unit, precision)` of a `` `timescale `` spec as powers of ten
/// femtoseconds (`1fs = 0`, `1ps = 3`, `1ns = 6`, `1us = 9`, `1ms = 12`, `1s = 15`),
/// or why the spec is invalid.
pub fn timescale_spec(spec: &str) -> Result<(i32, i32), String> {
    const UNITS: &[&str] = &["fs", "ps", "ns", "us", "ms", "s"];
    let value = |s: &str| -> Option<i32> {
        let s = s.trim();
        let digits = s.find(|c: char| !c.is_ascii_digit())?;
        let mag = match &s[..digits] {
            "1" => 0,
            "10" => 1,
            "100" => 2,
            _ => return None,
        };
        let unit = UNITS.iter().position(|u| *u == s[digits..].trim())? as i32;
        Some(unit * 3 + mag)
    };
    let Some((unit, prec)) = spec.split_once('/') else {
        return Err("`timescale needs unit / precision".into());
    };
    match (value(unit), value(prec)) {
        (Some(u), Some(p)) if p > u => Err("`timescale precision is coarser than its unit".into()),
        (Some(u), Some(p)) => Ok((u, p)),
        _ => Err(format!("invalid `timescale {spec}")),
    }
}

/// Parses a single time unit/precision literal (`1ns`, `10ps`, `100fs`, ...) into
/// a power of ten femtoseconds (`1fs = 0`, `1ps = 3`, `1ns = 6`, `1s = 15`).
pub fn parse_time_unit_exp(spec: &str) -> Option<i32> {
    const UNITS: &[&str] = &["fs", "ps", "ns", "us", "ms", "s"];
    let s = spec.trim();
    let digits = s.find(|c: char| !c.is_ascii_digit())?;
    let mag = match &s[..digits] {
        "1" => 0,
        "10" => 1,
        "100" => 2,
        _ => return None,
    };
    let unit = UNITS.iter().position(|u| *u == s[digits..].trim())? as i32;
    Some(unit * 3 + mag)
}

fn is_directive_name(s: &str) -> bool {
    matches!(
        s,
        "define"
            | "undef"
            | "undefineall"
            | "ifdef"
            | "ifndef"
            | "elsif"
            | "else"
            | "endif"
            | "include"
            | "begin_keywords"
            | "end_keywords"
            | "__FILE__"
            | "__LINE__"
    ) || LINE_DIRECTIVES.contains(&s)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn pp(src: &str) -> Vec<String> {
        let mut p = Preprocessor::new(Options::default());
        let out = p.run_source(src, "t.sv");
        assert!(out.diagnostics.is_empty(), "{:?}", out.diagnostics);
        out.tokens.iter().map(|t| t.text.to_string()).collect()
    }

    #[test]
    fn include_named_by_a_macro_keeps_what_follows() {
        // The file name comes from a macro, with and without arguments, and the include is
        // found beside the including file; the token after the directive is not lost, and
        // neither is an include on the last line.
        let dir = std::env::temp_dir().join(format!("sv-pp-include-macro-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        std::fs::write(dir.join("inc.svh"), "x").unwrap();
        let run = |name: &str, src: &str| {
            let top = dir.join(name);
            std::fs::write(&top, src).unwrap();
            let out = Preprocessor::new(Options::default()).run_file(&top);
            assert!(out.diagnostics.is_empty(), "{:?}", out.diagnostics);
            out.tokens.iter().map(|t| t.text.to_string()).collect::<Vec<_>>()
        };
        assert_eq!(run("a.sv", "`define F \"inc.svh\"\n`include `F\ny z"), ["x", "y", "z"]);
        assert_eq!(run("b.sv", "`define F(f) `\"f`\"\n`include `F(inc.svh)\ny"), ["x", "y"]);
        assert_eq!(run("c.sv", "`define F(f) `\"f`\"\ny\n`include `F(inc.svh)\n"), ["y", "x"]);
    }

    #[test]
    fn macro_text_cannot_split_a_string() {
        let mut p = Preprocessor::new(Options::default());
        let out =
            p.run_source("`define HALF \"start of\nmodule m; initial $display(`HALF string\"); endmodule", "t.sv");
        assert!(
            out.diagnostics
                .iter()
                .any(|d| d.message.contains("unterminated string literal in the text of macro `HALF")),
            "{:?}",
            out.diagnostics
        );
        // A whole string, and the macro quotes that build one, are fine.
        pp("`define WHOLE \"a string\"\n`define Q(x) `\"x`\"\n`WHOLE `Q(y)");
    }

    #[test]
    fn object_and_function_macros() {
        assert_eq!(
            pp("`define A 1\n`define F(x, y=2) (x+y)\na=`A; b=`F(3); c=`F(4,5);"),
            ["a", "=", "1", ";", "b", "=", "(", "3", "+", "2", ")", ";", "c", "=", "(", "4", "+", "5", ")", ";"]
        );
    }

    #[test]
    fn stringify_paste_and_nesting() {
        let src = "`define S(x) `\"x is `\\`\"q`\\`\"`\"\n`define CAT(a,b) a``_``b\n`define N `CAT(m, n)\n`S(foo) `N";
        assert_eq!(pp(src), ["\"foo is \\\"q\\\"\"", "m_n"]);
    }

    #[test]
    fn stringify_spacing_matches_slang() {
        // Whitespace before a line continuation lands inside the string;
        // a nested string literal is escaped; an argument takes the
        // formal parameter's spacing.
        let src = "`define N(T) h(a, \\\n     `\"T``(s)`\");\n`N(q)\n`define S(x) `\"x  \"y\"`\"\n`S( z)";
        assert_eq!(pp(src), ["h", "(", "a", ",", "\" q(s)\"", ")", ";", "\"z  \\\"y\\\"\""]);
    }

    #[test]
    fn pasted_comment_is_dropped() {
        // `/``* ... *``/` makes a comment, as in PULP's registers.svh.
        let src = "`define F(q) /``* keep `\"q`\" *``/ q <= 1;\n`F(x)";
        assert_eq!(pp(src), ["x", "<=", "1", ";"]);
    }

    #[test]
    fn conditionals() {
        let src = "`define A\n`ifdef A a `elsif B b `else c `endif\n`ifndef A d `elsif A e `endif\n`ifdef (A && !B) f `endif\n`ifdef B `ifdef A g `endif `else h `endif";
        assert_eq!(pp(src), ["a", "e", "f", "h"]);
    }

    #[test]
    fn multi_line_define_and_undef() {
        assert_eq!(
            pp("`define M(a) \\\n  begin \\\n    a; \\\n  end\n`M(x)\n`undef M\n`ifdef M y `endif"),
            ["begin", "x", ";", "end"]
        );
    }

    #[test]
    fn utf8_bom_at_start_of_source_is_clean() {
        let src = "\u{FEFF}`define W 8\nlogic [`W-1:0] x;\n";
        let mut p = Preprocessor::new(Options::default());
        let out = p.run_source(src, "bom.sv");
        assert!(out.diagnostics.is_empty(), "{:?}", out.diagnostics);
        let texts: Vec<_> = out.tokens.iter().map(|t| &*t.text).collect();
        assert_eq!(texts, ["logic", "[", "8", "-", "1", ":", "0", "]", "x", ";"]);
        // Byte offset of `logic` accounts for the 3-byte BOM.
        assert_eq!(out.tokens[0].origin.offset as usize, src.find("logic").unwrap());

        // Token immediately after BOM keeps exact offset 3 and no synthetic space_before.
        let direct = Preprocessor::new(Options::default()).run_source("\u{FEFF}logic x;\n", "bom2.sv");
        assert!(direct.diagnostics.is_empty(), "{:?}", direct.diagnostics);
        assert_eq!(direct.tokens[0].origin.offset, 3);
        assert!(!direct.tokens[0].space_before);
    }

    #[test]
    fn include_dir_cache_handles_subdirs_missing_dirs_and_overlays() {
        let root = std::env::temp_dir().join(format!("sv-pp-dircache-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&root);
        let inc1 = root.join("inc1");
        let inc2 = root.join("inc2");
        let sub = inc2.join("sub");
        let missing = root.join("does_not_exist");
        std::fs::create_dir_all(&inc1).unwrap();
        std::fs::create_dir_all(&sub).unwrap();
        std::fs::write(inc1.join("a.svh"), "int a;\n").unwrap();
        std::fs::write(sub.join("b.svh"), "int b;\n").unwrap();
        let top = root.join("top.sv");
        let overlay_path = inc1.join("virtual_only.svh");

        let src =
            "`include \"a.svh\"\n`include \"sub/b.svh\"\n`include \"./sub/b.svh\"\n`include \"virtual_only.svh\"\n";
        std::fs::write(&top, src).unwrap();

        let opts = Options { include_dirs: vec![missing.clone(), inc1.clone(), inc2.clone()], ..Default::default() };
        let mut p = Preprocessor::new(opts);
        // Prime dir_cache with an initial lookup before adding the overlay.
        let pre = p.run_source("`include \"a.svh\"\n", "prime.sv");
        assert!(pre.diagnostics.is_empty(), "{:?}", pre.diagnostics);
        assert!(p.dir_cache.contains_key(&inc1));
        assert!(matches!(p.dir_cache.get(&missing), Some(DirEntries::Missing)));

        // Overlay must win even when `inc1` is already cached without `virtual_only.svh`.
        overlay::set(&overlay_path, "int v;\n");
        let out = p.run_file(&top);
        overlay::clear(&overlay_path);

        assert!(out.diagnostics.is_empty(), "{:?}", out.diagnostics);
        let texts: Vec<_> = out.tokens.iter().map(|t| &*t.text).collect();
        assert_eq!(texts, ["int", "a", ";", "int", "b", ";", "int", "b", ";", "int", "v", ";"]);
        let _ = std::fs::remove_dir_all(&root);
    }

    #[test]
    fn vcs_compat_option_controls_wildcard_ops() {
        let src = "a =?= b && c !?= d";
        let strict = Preprocessor::new(Options::default()).run_source(src, "s.sv");
        let strict_t: Vec<_> = strict.tokens.iter().map(|t| &*t.text).collect();
        assert_eq!(strict_t, ["a", "=", "?", "=", "b", "&&", "c", "!", "?", "=", "d"]);

        let vcs = Preprocessor::new(Options { vcs_compat: true, ..Default::default() }).run_source(src, "v.sv");
        let vcs_t: Vec<_> = vcs.tokens.iter().map(|t| &*t.text).collect();
        assert_eq!(vcs_t, ["a", "=?=", "b", "&&", "c", "!?=", "d"]);
    }

    #[test]
    fn macro_use_captures_call_end_and_structured_args() {
        let src = concat!(
            "`define OBJ 42\n",
            "`define ZERO() 0\n",
            "`define uvm_field_int(ARG, FLAG) /* stub */\n",
            "`define NEST(a, b, c) a + b + c\n",
            "int x = `OBJ + `ZERO();\n",
            "`uvm_field_int(my_addr, UVM_ALL_ON | UVM_HEX)\n",
            "`NEST(foo(1, 2), , {a, b})\n",
        );
        let out = Preprocessor::new(Options::default()).run_source(src, "m.sv");
        assert!(out.diagnostics.is_empty(), "{:?}", out.diagnostics);
        assert_eq!(out.macro_uses.len(), 4);

        let obj = &out.macro_uses[0];
        assert_eq!(&*obj.name, "OBJ");
        assert!(!obj.function_like);
        assert!(obj.defined);
        assert!(obj.args.is_empty());
        assert_eq!(&src[obj.origin.offset as usize..obj.call_end_origin.unwrap().offset as usize], "`OBJ");

        let zero = &out.macro_uses[1];
        assert_eq!(&*zero.name, "ZERO");
        assert!(zero.function_like);
        assert!(zero.args.is_empty());
        assert_eq!(&src[zero.origin.offset as usize..zero.call_end_origin.unwrap().offset as usize], "`ZERO()");

        let field = &out.macro_uses[2];
        assert_eq!(&*field.name, "uvm_field_int");
        assert!(field.function_like);
        assert!(field.defined);
        assert_eq!(
            &src[field.origin.offset as usize..field.call_end_origin.unwrap().offset as usize],
            "`uvm_field_int(my_addr, UVM_ALL_ON | UVM_HEX)"
        );
        assert_eq!(field.args.len(), 2);
        assert_eq!(&*field.args[0].text, "my_addr");
        assert_eq!(&src[field.args[0].origin.offset as usize..field.args[0].end as usize], "my_addr");
        assert_eq!(&*field.args[1].text, "UVM_ALL_ON | UVM_HEX");
        assert_eq!(&src[field.args[1].origin.offset as usize..field.args[1].end as usize], "UVM_ALL_ON | UVM_HEX");

        let nest = &out.macro_uses[3];
        assert_eq!(nest.args.len(), 3);
        assert_eq!(&*nest.args[0].text, "foo(1, 2)");
        assert_eq!(&*nest.args[1].text, "");
        assert_eq!(&*nest.args[2].text, "{a, b}");
    }

    #[test]
    fn unknown_macro_uses_opt_in_records_uvm_fields() {
        let src = "class c;\n  `uvm_field_int(addr, UVM_ALL_ON)\n  `UNDEF_OBJ\nendclass\n";

        // Default: unknown macros are not added to macro_uses.
        let default_out = Preprocessor::new(Options::default()).run_source(src, "u.sv");
        assert!(default_out.macro_uses.is_empty());
        assert_eq!(default_out.diagnostics.len(), 2);

        // Opt-in: unknown macros are recorded with args and defined = false.
        let opts = Options { record_unknown_macro_uses: true, ..Default::default() };
        let out = Preprocessor::new(opts).run_source(src, "u.sv");
        assert_eq!(out.macro_uses.len(), 2);
        let u0 = &out.macro_uses[0];
        assert_eq!(&*u0.name, "uvm_field_int");
        assert!(u0.function_like);
        assert!(!u0.defined);
        assert_eq!(
            &src[u0.origin.offset as usize..u0.call_end_origin.unwrap().offset as usize],
            "`uvm_field_int(addr, UVM_ALL_ON)"
        );
        assert_eq!(u0.args.len(), 2);
        assert_eq!(&*u0.args[0].text, "addr");
        assert_eq!(&*u0.args[1].text, "UVM_ALL_ON");

        let u1 = &out.macro_uses[1];
        assert_eq!(&*u1.name, "UNDEF_OBJ");
        assert!(!u1.function_like);
        assert!(!u1.defined);
        assert!(u1.args.is_empty());
        assert_eq!(&src[u1.origin.offset as usize..u1.call_end_origin.unwrap().offset as usize], "`UNDEF_OBJ");
    }

    #[test]
    fn skipped_ranges_handle_elsif_chains_nested_ifdef_and_eof() {
        let src = "`ifdef A\n  dead1;\n`elsif B\n  dead2;\n`else\n  live;\n`endif\n";
        let out = Preprocessor::new(Options::default()).run_source(src, "s.sv");
        assert!(out.diagnostics.is_empty(), "{:?}", out.diagnostics);
        let slices: Vec<&str> = out
            .skipped
            .iter()
            .map(|&(f, a, b)| {
                assert_eq!(f, 0);
                &src[a as usize..b as usize]
            })
            .collect();
        assert_eq!(slices, ["`ifdef A\n  dead1;\n", "`elsif B\n  dead2;\n"]);

        // Trailing EOF without `endif still records the skipped branch up to EOF.
        let eof_src = "`ifdef MISSING\n  int dead;\n`elsif ALSO_MISSING\n  int dead2;\n";
        let eof_out = Preprocessor::new(Options::default()).run_source(eof_src, "eof.sv");
        assert!(eof_out.diagnostics.iter().any(|d| d.message.contains("missing `endif")));
        let eof_slices: Vec<&str> = eof_out.skipped.iter().map(|&(_, a, b)| &eof_src[a as usize..b as usize]).collect();
        assert_eq!(eof_slices, ["`ifdef MISSING\n  int dead;\n", "`elsif ALSO_MISSING\n  int dead2;\n"]);
    }

    #[test]
    fn edition_policy_controls_begin_keywords_and_default_edition() {
        let src_2005 = "`begin_keywords \"1800-2005\"\nmodule m; logic checker; endmodule\n`end_keywords\n";
        let out_disabled = Preprocessor::new(Options {
            edition_policy: EditionPolicy::min_edition(KeywordVersion::V1800_2012),
            ..Default::default()
        })
        .run_source(src_2005, "d.sv");
        assert!(
            out_disabled
                .diagnostics
                .iter()
                .any(|d| d.message.contains("1800-2005 is disabled by the active EditionPolicy")),
            "expected disabled edition diagnostic, got {:?}",
            out_disabled.diagnostics
        );

        let src_2023 = "`begin_keywords \"1800-2023\"\nmodule m; logic x; endmodule\n`end_keywords\n";
        let out_2023 =
            Preprocessor::new(Options { edition_policy: EditionPolicy::sv2023_only(), ..Default::default() })
                .run_source(src_2023, "k.sv");
        assert!(out_2023.diagnostics.is_empty(), "{:?}", out_2023.diagnostics);

        if cfg!(feature = "edition-2005") {
            let out_default_2005 = Preprocessor::new(Options {
                edition_policy: EditionPolicy::only(KeywordVersion::V1800_2005),
                ..Default::default()
            })
            .run_source("module m; logic checker, nettype; endmodule\n", "def2005.sv");
            assert!(out_default_2005.diagnostics.is_empty(), "{:?}", out_default_2005.diagnostics);
            let checker_tok = out_default_2005.tokens.iter().find(|t| &*t.text == "checker").unwrap();
            let nettype_tok = out_default_2005.tokens.iter().find(|t| &*t.text == "nettype").unwrap();
            assert_eq!(checker_tok.kind, Kind::Identifier);
            assert_eq!(nettype_tok.kind, Kind::Identifier);
        }
    }
}
