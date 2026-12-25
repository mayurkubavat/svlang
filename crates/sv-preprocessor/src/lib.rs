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

#![warn(missing_docs)]

pub mod overlay;
pub mod protect;

use std::collections::{HashMap, HashSet, VecDeque};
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

/// Default maximum number of tokens produced by macro expansion in a single preprocessed source
/// before aborting with a diagnostic (prevents exponential macro-DAG OOM DoS).
pub const DEFAULT_MAX_EXPANDED_TOKENS: usize = 1_000_000;

/// How to preprocess: what `+incdir+` and `+define+` would give.
#[derive(Clone, Debug, Default)]
pub struct Options {
    /// Searched, in order, for `include files after the including file's directory.
    pub include_dirs: Vec<PathBuf>,
    /// `NAME` or `NAME=VALUE`, as +define+ gives them.
    pub defines: Vec<String>,
    /// Deepest `include nesting before an error.
    pub max_include_depth: usize,
    /// Maximum total tokens produced by macro expansion before aborting with a diagnostic.
    /// A value of `0` uses [`DEFAULT_MAX_EXPANDED_TOKENS`] (`1_000_000`).
    pub max_expanded_tokens: usize,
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

impl Output {
    /// Appends another preprocessing [`Output`] from the same [`Preprocessor`]
    /// run onto `self`, rebasing all token-indexed side tables (`timescales`,
    /// `timescale_specs`, `default_nettypes`, `line_directives`, `celldefines`,
    /// and `protected_regions`) by the prior token count.
    pub fn append(&mut self, mut other: Output) {
        let base = self.tokens.len() as u32;
        self.tokens.append(&mut other.tokens);
        self.diagnostics.append(&mut other.diagnostics);
        self.macro_uses.append(&mut other.macro_uses);
        self.macro_defs.append(&mut other.macro_defs);
        self.includes.append(&mut other.includes);
        self.conditionals.append(&mut other.conditionals);
        self.skipped.append(&mut other.skipped);
        self.mains.append(&mut other.mains);
        self.timescales.extend(other.timescales.into_iter().map(|(t, u)| (t + base, u)));
        self.timescale_specs.extend(other.timescale_specs.into_iter().map(|(t, s)| (t + base, s)));
        self.default_nettypes.extend(other.default_nettypes.into_iter().map(|(t, d)| (t + base, d)));
        self.line_directives.extend(other.line_directives.into_iter().map(|(t, l, f, lv)| (t + base, l, f, lv)));
        self.celldefines.extend(other.celldefines.into_iter().map(|(t, c)| (t + base, c)));
        self.protected_regions.extend(other.protected_regions.into_iter().map(|mut r| {
            if r.token_start != u32::MAX {
                r.token_start += base;
                r.token_end += base;
            }
            for (s, e) in &mut r.token_spans {
                *s += base;
                *e += base;
            }
            r
        }));
        self.files = other.files;
        self.sources = other.sources;
    }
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
    /// `` `ifdef `` directive.
    Ifdef,
    /// `` `ifndef `` directive.
    Ifndef,
    /// `` `elsif `` directive.
    Elsif,
    /// `` `else `` directive.
    Else,
    /// `` `endif `` directive.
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

/// Leading horizontal whitespace for an internal preprocessor token.
///
/// Kept allocation-free for the common cases (empty, single ASCII space, or a
/// contiguous slice of a source file in `Preprocessor::sources`) so normal
/// tokens outside macro stringification never allocate an `Arc<str>`.
#[derive(Clone, Debug)]
enum TokenWs {
    Empty,
    Space,
    SourceSlice { file: u32, start: u32, end: u32 },
    Owned(Arc<str>),
}

impl TokenWs {
    #[inline]
    fn as_str<'a>(&'a self, sources: &'a [Arc<str>]) -> &'a str {
        match self {
            TokenWs::Empty => "",
            TokenWs::Space => " ",
            TokenWs::SourceSlice { file, start, end } => {
                sources.get(*file as usize).and_then(|s| s.get(*start as usize..*end as usize)).unwrap_or("")
            }
            TokenWs::Owned(s) => s,
        }
    }

    #[inline]
    fn is_empty(&self) -> bool {
        matches!(self, TokenWs::Empty)
    }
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
    ws: TokenWs,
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
    toks: VecDeque<T>,
    /// The macro this frame expands, to stop recursion; None for a file.
    macro_name: Option<Arc<str>>,
    /// The file this frame reads, for `include lookup and `__FILE__.
    file: Option<u32>,
    /// Active `` `line `` directive override in this file frame:
    /// `(physical_line_of_directive, logical_filename, next_logical_line)`.
    line_override: Option<(usize, Arc<str>, usize)>,
    /// Protected region index of this frame (captured from the first token on entry).
    protected_region: Option<u32>,
}

impl Frame {
    fn new(toks: Vec<T>, macro_name: Option<Arc<str>>, file: Option<u32>) -> Self {
        let protected_region = toks.first().and_then(|t| t.protected_region);
        Self { toks: VecDeque::from(toks), macro_name, file, line_override: None, protected_region }
    }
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

/// Compact 1-byte tracker for the immediately preceding emitted token when it
/// affects design-element nesting (`extern module`, `virtual interface`,
/// `type interface`, `interface class`, `typedef interface class`).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
#[repr(u8)]
enum PrevKeyword {
    /// Any token other than the keywords below.
    #[default]
    None,
    /// `extern`, `virtual`, or `type` — prevents the immediately following
    /// `module`/`macromodule`/`program`/`package`/`interface` from opening a body.
    DesignElementModifier,
    /// `interface` that just incremented `design_element_depth` — if the very next
    /// keyword token is `class`, this is an `interface class` declaration rather
    /// than a design-element `interface` body, so the depth increment is undone.
    OpenedInterface,
}

/// Returns `true` when the tokens after `` `pragma protect `` contain an
/// IEEE 1735 attribute directive tracked in [`protect::ActiveProtectEnvelope`].
fn is_protect_attr_directive(tokens: &[T]) -> bool {
    tokens.iter().any(|t| {
        matches!(
            &*t.text,
            "key_keyowner"
                | "key_keyname"
                | "key_method"
                | "data_method"
                | "encoding"
                | "error_handling"
                | "debug"
                | "decrypt_license"
                | "viewport"
        )
    })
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
    /// Compact state of the immediately preceding token for `extern module`,
    /// `virtual interface`, `type interface`, and `interface class`.
    prev_keyword: PrevKeyword,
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
    protect_state: protect::ProtectState,
    /// Persistent registry of all IEEE 1735 envelopes seen across `run_source` calls on this
    /// [`Preprocessor`] instance, indexed by global region ID (`T::protected_region`) so macros
    /// defined inside a protected envelope in one file preserve their exact [`ProtectRights`]
    /// when expanded in later files without aliasing.
    all_protected_regions: Vec<ProtectEnvelopeInfo>,
    /// Maps global region ID (`all_protected_regions` index) to the local index in
    /// `self.out.protected_regions` for the current `run_source` call.
    out_region_map: HashMap<u32, usize>,
    /// Cumulative tokens produced by macro expansions in the current `run_source` call.
    expanded_tokens: usize,
    /// Set once `expanded_tokens` exceeds `opts.max_expanded_tokens` so expansion aborts cleanly.
    expansion_budget_exceeded: bool,
}

enum ObjectTextErr {
    NotObject,
    BudgetExceeded,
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

fn lex_to_t_with_offset(
    src: &str,
    base_offset: u32,
    file: u32,
    from_macro: bool,
    origin_override: Option<Origin>,
    lex_opts: LexOptions,
) -> Vec<T> {
    let raw_toks = sv_lexer::lex_with_options(src, lex_opts);
    let mut out = Vec::with_capacity(raw_toks.len() / 2);
    let (mut space, mut newline) = (false, true);
    let mut continuation = false;
    let mut ws_single: Option<(u32, u32)> = None;
    let mut ws_buf = String::new();
    let mut ws_len = 0usize;
    let mut lc_len = 0usize;
    let source_backed = !from_macro && origin_override.is_none();
    for tok in raw_toks {
        match tok.kind {
            Kind::Whitespace => {
                let text = tok.text(src);
                // Leading UTF-8 BOM is transparent trivia; don't inject it into
                // token whitespace or mark token 0 as preceded by a space.
                if base_offset == 0 && tok.start == 0 && text == "\u{FEFF}" {
                    continue;
                }
                if ws_len == 0 {
                    ws_single = Some((tok.start, tok.start + tok.len));
                } else {
                    if let Some((s, e)) = ws_single.take() {
                        ws_buf.push_str(&src[s as usize..e as usize]);
                    }
                    ws_buf.push_str(text);
                }
                ws_len += text.len();
                space = true;
            }
            Kind::BlockComment => space = true,
            // `// note \` inside a `define still continues the macro.
            Kind::LineComment => {
                continuation = tok.text(src).ends_with('\\');
                space = true;
            }
            Kind::LineContinuation => {
                lc_len = ws_len;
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
                let ws = if ws_len == 0 {
                    TokenWs::Empty
                } else if let Some((s, e)) = ws_single.take() {
                    let slice = &src[s as usize..e as usize];
                    if slice == " " {
                        TokenWs::Space
                    } else if source_backed {
                        TokenWs::SourceSlice {
                            file,
                            start: s.saturating_add(base_offset),
                            end: e.saturating_add(base_offset),
                        }
                    } else {
                        TokenWs::Owned(Arc::from(slice))
                    }
                } else {
                    let res = if ws_buf == " " { TokenWs::Space } else { TokenWs::Owned(Arc::from(ws_buf.as_str())) };
                    ws_buf.clear();
                    res
                };
                ws_len = 0;
                let off = tok.start.saturating_add(base_offset);
                out.push(T {
                    kind: tok.kind,
                    text: Arc::from(tok.text(src)),
                    space_before: space,
                    lc_len: std::mem::take(&mut lc_len) as u32,
                    ws,
                    newline_before: newline,
                    origin: origin_override.unwrap_or(Origin { file, offset: off }),
                    from_macro,
                    written: (!from_macro).then_some(Origin { file, offset: off }),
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

fn lex_to_t(src: &str, file: u32, from_macro: bool, origin_override: Option<Origin>, lex_opts: LexOptions) -> Vec<T> {
    lex_to_t_with_offset(src, 0, file, from_macro, origin_override, lex_opts)
}

fn lex_to_t_from_offset(
    src: &str,
    base_offset: u32,
    file: u32,
    from_macro: bool,
    origin_override: Option<Origin>,
    lex_opts: LexOptions,
) -> Vec<T> {
    let tail = src.get(base_offset as usize..).unwrap_or("");
    lex_to_t_with_offset(tail, base_offset, file, from_macro, origin_override, lex_opts)
}

/// Scans `src[start..]` line-by-line for a directive line starting with `` `<stop_directive> ``
/// (and when `stop_directive == "pragma"`, followed by `protect`), returning the byte offset
/// of the beginning of that directive line (or `src.len()` if EOF is reached).
fn find_raw_stop_directive_line(src: &str, start: usize, stop_directive: &str) -> usize {
    let bytes = src.as_bytes();
    let needle = format!("`{stop_directive}");
    let nbytes = needle.as_bytes();
    let mut line_start = start;
    while line_start < bytes.len() {
        let mut p = line_start;
        while p < bytes.len() && matches!(bytes[p], b' ' | b'\t') {
            p += 1;
        }
        if bytes[p..].starts_with(nbytes) {
            let after = p + nbytes.len();
            let boundary_ok = after == bytes.len() || !(bytes[after].is_ascii_alphanumeric() || bytes[after] == b'_');
            if boundary_ok {
                if stop_directive != "pragma" {
                    return line_start;
                }
                let mut q = after;
                while q < bytes.len() && matches!(bytes[q], b' ' | b'\t') {
                    q += 1;
                }
                if bytes[q..].starts_with(b"protect") {
                    let after_p = q + b"protect".len();
                    let p_ok =
                        after_p == bytes.len() || !(bytes[after_p].is_ascii_alphanumeric() || bytes[after_p] == b'_');
                    if p_ok {
                        return line_start;
                    }
                }
            }
        }
        while line_start < bytes.len() && bytes[line_start] != b'\n' {
            line_start += 1;
        }
        if line_start < bytes.len() && bytes[line_start] == b'\n' {
            line_start += 1;
        }
    }
    bytes.len()
}

impl Preprocessor {
    /// A preprocessor with the standard macros and `opts.defines` defined.
    /// A `max_include_depth` of 0 means 1024; a `max_expanded_tokens` of 0 means
    /// [`DEFAULT_MAX_EXPANDED_TOKENS`].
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
            prev_keyword: PrevKeyword::None,
            line_starts: HashMap::new(),
            expanding: 0,
            time_unit: DEFAULT_TIME_UNIT,
            time_spec: None,
            default_nettype: Arc::from("wire"),
            in_celldefine: false,
            dir_cache: HashMap::new(),
            protect_state: protect::ProtectState::Outside,
            all_protected_regions: Vec::new(),
            out_region_map: HashMap::new(),
            expanded_tokens: 0,
            expansion_budget_exceeded: false,
        };
        if pp.opts.max_include_depth == 0 {
            pp.opts.max_include_depth = 1024;
        }
        if pp.opts.max_expanded_tokens == 0 {
            pp.opts.max_expanded_tokens = DEFAULT_MAX_EXPANDED_TOKENS;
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
        self.run_file_into_out(path);
        self.take_output()
    }

    /// Preprocesses `src` as if read from a file called `name`. Macros
    /// defined so far stay defined, as in a single compilation unit.
    pub fn run_source(&mut self, src: &str, name: &str) -> Output {
        self.run_source_into_out(src, name);
        self.take_output()
    }

    fn take_output(&mut self) -> Output {
        let mut out = std::mem::take(&mut self.out);
        out.files = self.paths.clone();
        out.sources = self.sources.clone();
        out
    }

    fn run_file_into_out(&mut self, path: &Path) {
        match overlay::read(path) {
            Ok(src) => self.run_source_into_out(&src, &path.to_string_lossy()),
            Err(e) => {
                // The file goes in the file table, empty, so the
                // diagnostic has a place to point at.
                let id = self.add_file(path.to_path_buf(), "");
                self.diag(Origin { file: id, offset: 0 }, format!("cannot read {}: {e}", path.display()));
            }
        }
    }

    fn run_source_into_out(&mut self, src: &str, name: &str) {
        self.expanded_tokens = 0;
        self.expansion_budget_exceeded = false;
        self.out_region_map.clear();
        self.protect_state = protect::ProtectState::Outside;
        self.design_element_depth = 0;
        self.prev_keyword = PrevKeyword::None;
        let id = self.add_file(PathBuf::from(name), src);
        self.out.mains.push(id);
        self.push_file(id);
        if let Some(f) = self.frames.last() {
            self.out.tokens.reserve(f.toks.len());
        }
        let base = self.out.tokens.len() as u32;
        self.out.timescales.push((base, self.time_unit));
        self.out.timescale_specs.push((base, self.time_spec));
        self.out.default_nettypes.push((base, self.default_nettype.clone()));
        self.out.celldefines.push((base, self.in_celldefine));
        while let Some(t) = self.next() {
            let tok_idx = self.out.tokens.len() as u32;
            if let Some(reg_id) = t.protected_region {
                self.record_output_protected_token(reg_id, tok_idx);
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
        self.close_protect_state_at_boundary();
        self.design_element_depth = 0;
        self.prev_keyword = PrevKeyword::None;
        self.out_region_map.clear();
    }

    fn close_protect_state_at_boundary(&mut self) {
        if let Some(env) = self.protect_state.take_unclosed_envelope() {
            self.diag(
                Origin { file: env.file, offset: env.start_offset },
                "unclosed `pragma protect envelope (missing `pragma protect end_protected)".into(),
            );
        }
    }

    fn close_unclosed_protect_for_file(&mut self, fid: u32) {
        if self.protect_state.file() == Some(fid) {
            self.close_protect_state_at_boundary();
        }
    }

    fn in_protected_frame(&self) -> bool {
        self.frames.iter().any(|f| f.protected_region.is_some())
    }

    fn register_protected_envelope(&mut self, info: ProtectEnvelopeInfo) -> u32 {
        let gid = self.all_protected_regions.len() as u32;
        self.all_protected_regions.push(info.clone());
        let local_idx = self.out.protected_regions.len();
        self.out.protected_regions.push(info);
        self.out_region_map.insert(gid, local_idx);
        if let Some(env) = self.protect_state.as_mut() {
            env.active_envelope_ids = Some((gid, local_idx));
        }
        gid
    }

    fn record_output_protected_token(&mut self, reg_id: u32, tok_idx: u32) {
        let local_idx = if let Some(&idx) = self.out_region_map.get(&reg_id) {
            idx
        } else if let Some(template) = self.all_protected_regions.get(reg_id as usize) {
            let mut copy = template.clone();
            copy.token_start = u32::MAX;
            copy.token_end = u32::MAX;
            copy.token_spans.clear();
            let idx = self.out.protected_regions.len();
            self.out.protected_regions.push(copy);
            self.out_region_map.insert(reg_id, idx);
            idx
        } else {
            return;
        };
        if let Some(reg) = self.out.protected_regions.get_mut(local_idx) {
            reg.record_token(tok_idx);
        }
    }

    /// Merges two optional protected region IDs, always preferring a stricter (non-disclosing)
    /// region over a permissive (`disclose_source() == true`) region.
    fn merge_protected_region(&self, a: Option<u32>, b: Option<u32>) -> Option<u32> {
        match (a, b) {
            (Some(ra), Some(rb)) => {
                let a_disclose =
                    self.all_protected_regions.get(ra as usize).is_some_and(|r| r.rights.disclose_source());
                let b_disclose =
                    self.all_protected_regions.get(rb as usize).is_some_and(|r| r.rights.disclose_source());
                if a_disclose && !b_disclose {
                    Some(rb)
                } else {
                    Some(ra)
                }
            }
            (Some(r), None) | (None, Some(r)) => Some(r),
            (None, None) => None,
        }
    }

    /// Preprocesses files in order into one token stream: one compilation
    /// unit (`-mfcu` / `--single-unit`).
    pub fn run_files(&mut self, paths: &[impl AsRef<Path>]) -> Output {
        for p in paths {
            self.run_file_into_out(p.as_ref());
        }
        self.take_output()
    }

    /// Preprocesses in-memory `(name, text)` sources in order as a single
    /// multi-file compilation unit (`-mfcu` / `--single-unit`).
    pub fn run_sources(&mut self, inputs: &[(&str, &str)]) -> Output {
        for &(name, text) in inputs {
            self.run_source_into_out(text, name);
        }
        self.take_output()
    }

    fn add_file(&mut self, path: PathBuf, src: &str) -> u32 {
        self.paths.push(path);
        self.sources.push(Arc::from(src));
        (self.paths.len() - 1) as u32
    }

    fn push_file(&mut self, id: u32) {
        let src = self.sources[id as usize].clone();
        let toks = lex_to_t(&src, id, false, None, self.lex_opts());
        self.frames.push(Frame::new(toks, None, Some(id)));
    }

    fn diag(&mut self, origin: Origin, message: String) {
        let active_protect_rights = self
            .frames
            .iter()
            .rev()
            .find_map(|f| f.protected_region)
            .and_then(|idx| self.all_protected_regions.get(idx as usize))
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
            if let Some(tok) = f.toks.pop_front() {
                return Some(tok);
            }
            if let Some(popped) = self.frames.pop() {
                if let Some(fid) = popped.file {
                    self.close_unclosed_protect_for_file(fid);
                }
            }
        }
    }

    fn raw_peek(&self) -> Option<&T> {
        self.frames.iter().rev().find_map(|f| f.toks.front())
    }

    /// The next token if it is on the same line in the same frame.
    fn line_next(&mut self) -> Option<T> {
        let f = self.frames.last_mut()?;
        if f.toks.front()?.newline_before {
            return None;
        }
        f.toks.pop_front()
    }

    fn line_peek(&self) -> Option<&T> {
        let f = self.frames.last()?;
        f.toks.front().filter(|t| !t.newline_before)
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
                }
                if t.kind == Kind::Keyword {
                    self.track_design_element(&t);
                } else {
                    self.prev_keyword = PrevKeyword::None;
                }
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
                    self.prev_keyword = PrevKeyword::None;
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
                    self.prev_keyword = PrevKeyword::None;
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
    ///
    /// Called strictly after `begin_keywords` demotion and only when
    /// `t.kind == Kind::Keyword`.
    fn track_design_element(&mut self, t: &T) {
        let prev = std::mem::take(&mut self.prev_keyword);
        match &*t.text {
            "extern" | "virtual" | "type" => {
                self.prev_keyword = PrevKeyword::DesignElementModifier;
            }
            "module" | "macromodule" | "program" | "package" if prev != PrevKeyword::DesignElementModifier => {
                self.design_element_depth += 1;
            }
            "interface" if prev != PrevKeyword::DesignElementModifier => {
                self.design_element_depth += 1;
                self.prev_keyword = PrevKeyword::OpenedInterface;
            }
            "class" if prev == PrevKeyword::OpenedInterface => {
                self.design_element_depth = self.design_element_depth.saturating_sub(1);
            }
            "endmodule" | "endprogram" | "endpackage" | "endinterface" => {
                self.design_element_depth = self.design_element_depth.saturating_sub(1);
            }
            _ => {}
        }
    }

    fn extract_protected_payload_raw(
        &mut self,
        d_origin: Origin,
        stop_directive: &str,
        encoding: ProtectEncoding,
        byte_count: Option<usize>,
    ) -> (String, bool) {
        let src = self.sources.get(d_origin.file as usize).cloned().unwrap_or_default();
        let start = {
            let mut p = (d_origin.offset as usize).min(src.len());
            while p < src.len() && src.as_bytes()[p] != b'\n' {
                p += 1;
            }
            if p < src.len() && src.as_bytes()[p] == b'\n' {
                p += 1;
            }
            p
        };

        // For `ProtectEncoding::Raw`, bypass the pre-lexed SV token stream because arbitrary raw
        // payload bytes may contain `/*`, `"`, or `//\` that would otherwise swallow the closing
        // `` `pragma protect `` directive. Re-lex the outer source cleanly after the payload end.
        if encoding == ProtectEncoding::Raw {
            let (end, resume, exact_bytes) = if let Some(n) = byte_count {
                let mut e = start.saturating_add(n).min(src.len());
                while e > start && !src.is_char_boundary(e) {
                    e -= 1;
                }
                let mut r = e;
                if src.as_bytes()[r..].starts_with(b"\r\n") {
                    r += 2;
                } else if src.as_bytes()[r..].starts_with(b"\n") {
                    r += 1;
                }
                (e, r, true)
            } else {
                let e = find_raw_stop_directive_line(&src, start, stop_directive);
                (e, e, false)
            };
            let lex_opts = self.lex_opts();
            if let Some(frame) = self.frames.last_mut().filter(|f| f.file == Some(d_origin.file)) {
                frame.toks =
                    VecDeque::from(lex_to_t_from_offset(&src, resume as u32, d_origin.file, false, None, lex_opts));
            }
            let payload = if start <= end && end <= src.len() { src[start..end].to_string() } else { String::new() };
            return (payload, exact_bytes);
        }

        let needle = format!("`{stop_directive}");
        let mut end = src.len();
        while let Some(tok) = self.raw_peek() {
            if tok.origin.file != d_origin.file {
                break;
            }
            if tok.kind == Kind::Directive && *tok.text == *needle {
                end = tok.origin.offset as usize;
                break;
            }
            self.raw_next();
        }
        let payload = if start <= end && end <= src.len() { src[start..end].to_string() } else { String::new() };
        (payload, false)
    }

    fn handle_pragma_protect(&mut self, d: &T, rest: &[T], key_store: Option<Arc<dyn ProtectKeyStore>>) {
        // Reject `` `pragma protect `` originating from a macro expansion or decrypted protected
        // frame (including files included from a decrypted payload) so a decrypted payload can
        // never re-trigger decryption or slice outer sources.
        if d.protected_region.is_some()
            || d.from_macro
            || self.frames.last().is_none_or(|f| f.file.is_none())
            || self.in_protected_frame()
        {
            self.diag(
                d.origin,
                "`pragma protect is not permitted inside a macro expansion or decrypted protected region".into(),
            );
            return;
        }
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

        // Explicit `reset` clears any active protect state (both source-encryptor attributes
        // and open envelopes) cleanly without diagnostics.
        if has_kw("reset") {
            self.protect_state.take();
            return;
        }

        // `end_protected` closes an active envelope and updates its recorded `end_offset`.
        if has_kw("end_protected") {
            let end_off = d.origin.offset + raw_line.len() as u32;
            if let Some(env) = self.protect_state.take() {
                if let Some((gid, local_idx)) = env.active_envelope_ids {
                    if let Some(reg) = self.all_protected_regions.get_mut(gid as usize) {
                        if reg.file == d.origin.file {
                            reg.end_offset = end_off;
                        }
                    }
                    if let Some(reg) = self.out.protected_regions.get_mut(local_idx) {
                        if reg.file == d.origin.file {
                            reg.end_offset = end_off;
                        }
                    }
                }
            }
            return;
        }

        // Bare `end` closes standalone source-encryptor attributes (`begin`..`end`) back to
        // `Outside`, without closing an opened encrypted envelope (`InEnvelope`).
        if has_kw("end") {
            self.protect_state.end_source_attrs();
            return;
        }

        let is_block_kw = rest[1..].iter().any(|t| matches!(&*t.text, "key_block" | "data_block" | "digest_block"));

        if has_kw("begin_protected") {
            if let Some(prev) = self.protect_state.take_unclosed_envelope() {
                self.diag(
                    Origin { file: prev.file, offset: prev.start_offset },
                    "unclosed `pragma protect envelope (missing `pragma protect end_protected)".into(),
                );
            }
            self.protect_state.enter_envelope(d.origin.file, d.origin.offset);
        } else if is_block_kw {
            self.protect_state.promote_or_enter_envelope(d.origin.file, d.origin.offset);
        } else if self.protect_state.is_outside() && is_protect_attr_directive(&rest[1..]) {
            self.protect_state.enter_source_attrs(d.origin.file, d.origin.offset);
        }

        if let Some(env) = self.protect_state.as_mut() {
            env.apply_pragma_line(after_protect);
        }

        if !is_block_kw {
            return;
        }

        let Some(key_store) = key_store else {
            let (encoding, byte_count) = self
                .protect_state
                .as_mut()
                .map(|env| (env.encoding, env.encoding_bytes.take()))
                .unwrap_or((ProtectEncoding::Base64, None));
            if encoding == ProtectEncoding::Raw {
                let _ = self.extract_protected_payload_raw(d.origin, "pragma", ProtectEncoding::Raw, byte_count);
            } else {
                // IEEE 1800-2023 Clause 34: skip encoded payload lines until the next `pragma.
                self.skip_protected_payload("pragma", false, Some(d.origin.file));
            }
            return;
        };

        if has_kw("key_block") {
            let Some((encoding, byte_count)) =
                self.protect_state.as_mut().map(|env| (env.encoding, env.encoding_bytes.take()))
            else {
                return;
            };
            let (raw_kb, exact_bytes) = self.extract_protected_payload_raw(d.origin, "pragma", encoding, byte_count);
            let decoded =
                if exact_bytes { Ok(raw_kb.into_bytes()) } else { protect::decode_block_payload(encoding, &raw_kb) };
            if let Ok(decoded) = decoded {
                if let Some(env) = self.protect_state.as_mut() {
                    env.encrypted_key_block = Some(decoded);
                }
            }
            return;
        }
        if has_kw("digest_block") {
            let Some((encoding, byte_count)) =
                self.protect_state.as_mut().map(|env| (env.encoding, env.encoding_bytes.take()))
            else {
                return;
            };
            if encoding == ProtectEncoding::Raw {
                let _ = self.extract_protected_payload_raw(d.origin, "pragma", ProtectEncoding::Raw, byte_count);
            } else {
                self.skip_protected_payload("pragma", false, Some(d.origin.file));
            }
            return;
        }
        if has_kw("data_block") {
            let Some((encoding, byte_count, start_offset, rights)) = self
                .protect_state
                .as_mut()
                .map(|env| (env.encoding, env.encoding_bytes.take(), env.start_offset, env.rights.clone()))
            else {
                return;
            };
            let (raw_payload, exact_bytes) =
                self.extract_protected_payload_raw(d.origin, "pragma", encoding, byte_count);
            let envelope_origin = Origin { file: d.origin.file, offset: start_offset };

            // Enforce `decrypt_license` before attempting key resolution or decryption.
            if let Some(ref lic) = rights.decrypt_license {
                if !key_store.has_license(lic) {
                    let Some(info) = self
                        .protect_state
                        .as_ref()
                        .map(|env| env.to_envelope_info(d.origin.file, d.origin.offset, false))
                    else {
                        return;
                    };
                    self.register_protected_envelope(info);
                    let raw_msg = format!("missing decrypt_license '{lic}' for protected envelope");
                    self.out.diagnostics.push(Diagnostic {
                        origin: envelope_origin,
                        message: protect::redact_protected_message(&rights, &raw_msg),
                    });
                    return;
                }
            }

            let resolved_key = self.protect_state.as_ref().and_then(|env| {
                let req = ProtectKeyRequest {
                    key_owner: env.key_owner.as_deref(),
                    key_name: env.key_name.as_deref(),
                    key_method: env.key_method.as_deref(),
                    data_method: env.data_method.as_deref(),
                    encrypted_key_block: env.encrypted_key_block.as_deref(),
                };
                key_store.resolve_key(&req)
            });
            let Some(mut key) = resolved_key else {
                let Some(info) =
                    self.protect_state.as_ref().map(|env| env.to_envelope_info(d.origin.file, d.origin.offset, false))
                else {
                    return;
                };
                self.register_protected_envelope(info);
                let raw_msg = "failed to resolve decryption key for IEEE 1735 protected envelope";
                self.out.diagnostics.push(Diagnostic {
                    origin: envelope_origin,
                    message: protect::redact_protected_message(&rights, raw_msg),
                });
                return;
            };

            let method = self.protect_state.as_ref().and_then(|env| env.data_method.as_deref()).unwrap_or("xor-cbc");
            let decoded = if exact_bytes {
                Ok(raw_payload.into_bytes())
            } else {
                protect::decode_block_payload(encoding, &raw_payload)
            };
            let decrypted = decoded.and_then(|ct| protect::decrypt_payload(method, &key, &ct));
            protect::wipe_bytes(&mut key);

            match decrypted {
                Ok(mut plain_bytes) => {
                    let plain_str = String::from_utf8_lossy(&plain_bytes).into_owned();
                    protect::wipe_bytes(&mut plain_bytes);
                    let Some(info) = self
                        .protect_state
                        .as_ref()
                        .map(|env| env.to_envelope_info(d.origin.file, d.origin.offset, true))
                    else {
                        return;
                    };
                    let reg_idx = self.register_protected_envelope(info);
                    // Lex strictly in memory; anchor all tokens to the outer envelope origin so
                    // decrypted plaintext is never added to `Output::sources`.
                    let mut toks = lex_to_t(&plain_str, d.origin.file, true, Some(envelope_origin), self.lex_opts());
                    let mut wipe_str = plain_str.into_bytes();
                    protect::wipe_bytes(&mut wipe_str);
                    for tok in &mut toks {
                        tok.protected_region = Some(reg_idx);
                    }
                    self.frames.push(Frame::new(toks, None, None));
                }
                Err(err) => {
                    let Some(info) = self
                        .protect_state
                        .as_ref()
                        .map(|env| env.to_envelope_info(d.origin.file, d.origin.offset, false))
                    else {
                        return;
                    };
                    self.register_protected_envelope(info);
                    self.out.diagnostics.push(Diagnostic {
                        origin: envelope_origin,
                        message: protect::redact_protected_message(&rights, &err),
                    });
                }
            }
        }
    }

    fn skip_protected_payload(&mut self, stop_directive: &str, consume_stop: bool, limit_file: Option<u32>) {
        let needle = format!("`{stop_directive}");
        while let Some(tok) = self.raw_peek() {
            if limit_file.is_some_and(|fid| tok.origin.file != fid) {
                return;
            }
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
                self.skip_protected_payload("endprotect", true, None);
            }
            "protected" => {
                self.rest_of_line();
                self.skip_protected_payload("endprotected", true, None);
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
                    let ks = self.opts.protect_key_store.clone();
                    self.handle_pragma_protect(d, &rest, ks);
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

    /// Evaluates IEEE 1800-2023 §22.6 conditional directive implication/equivalence
    /// (`->`, `<->`), which have lower precedence than `||` and are right-associative.
    fn cond_expr(&mut self, t: &[T], i: &mut usize, fallback: Origin, ok: &mut bool) -> bool {
        let lhs = self.cond_or(t, i, fallback, ok);
        if *ok && *i < t.len() && matches!(&*t[*i].text, "->" | "<->") {
            let op = t[*i].text.clone();
            let op_origin = t[*i].origin;
            *i += 1;
            let rhs = self.cond_expr(t, i, op_origin, ok);
            return match &*op {
                "->" => !lhs || rhs,
                _ => lhs == rhs,
            };
        }
        lhs
    }

    /// Evaluates left-associative `||` in conditional directive expressions.
    fn cond_or(&mut self, t: &[T], i: &mut usize, fallback: Origin, ok: &mut bool) -> bool {
        let mut v = self.cond_and(t, i, fallback, ok);
        while *ok && *i < t.len() && &*t[*i].text == "||" {
            let op_origin = t[*i].origin;
            *i += 1;
            let r = self.cond_and(t, i, op_origin, ok);
            v = v || r;
        }
        v
    }

    /// Evaluates left-associative `&&` in conditional directive expressions.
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
        f.toks.pop_front()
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
        if self.expansion_budget_exceeded {
            return (None, Vec::new());
        }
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
        let mut expanded_args = Vec::with_capacity(args.len());
        for a in args {
            if self.expansion_budget_exceeded {
                return (call_end_origin, recorded_args);
            }
            if a.iter().any(|t| t.kind == Kind::Directive) {
                expanded_args.push(self.expand_list(a));
            } else {
                expanded_args.push(a);
            }
        }
        if self.expansion_budget_exceeded {
            return (call_end_origin, recorded_args);
        }
        let names: Vec<&str> =
            m.params.as_ref().map(|p| p.iter().map(|(n, _)| n.as_str()).collect()).unwrap_or_default();
        let remaining = self.opts.max_expanded_tokens.saturating_sub(self.expanded_tokens);
        let Some((mut toks, quote_steps_used)) = self.substitute(use_tok, &m.body, &names, &expanded_args, remaining)
        else {
            self.trip_expansion_budget(use_tok.origin);
            return (call_end_origin, recorded_args);
        };
        let cost = toks.len().max(1).saturating_add(quote_steps_used);
        if self.expanded_tokens.saturating_add(cost) > self.opts.max_expanded_tokens {
            self.trip_expansion_budget(use_tok.origin);
            return (call_end_origin, recorded_args);
        }
        self.expanded_tokens += cost;
        // The expansion's first token takes the use's spacing when the use is
        // itself inside an expansion, none at the top level.
        let nested = use_tok.from_macro;
        if let Some(first) = toks.first_mut() {
            first.ws = if nested { use_tok.ws.clone() } else { TokenWs::Empty };
            first.space_before = nested && use_tok.space_before;
        }
        self.frames.push(Frame::new(toks, Some(Arc::from(name)), None));
        (call_end_origin, recorded_args)
    }

    fn trip_expansion_budget(&mut self, origin: Origin) {
        if !self.expansion_budget_exceeded {
            self.expansion_budget_exceeded = true;
            self.diag(
                origin,
                format!("macro expansion token budget exceeded (limit {})", self.opts.max_expanded_tokens),
            );
        }
        while self.frames.last().is_some_and(|f| f.macro_name.is_some()) {
            self.frames.pop();
        }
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
                    Arc::from(join_arg_tokens(&self.sources, toks))
                }
            } else {
                Arc::from(join_arg_tokens(&self.sources, toks))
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
                toks: VecDeque::new(),
                macro_name: f.macro_name.clone(),
                file: None,
                line_override: None,
                protected_region: f.protected_region,
            });
        }
        let file = saved.iter().rev().find_map(|f| f.file);
        self.frames.push(Frame::new(toks, None, file));
        let mut out = Vec::new();
        while !self.expansion_budget_exceeded {
            let Some(t) = self.next() else { break };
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
    /// expanded and pastes removed (for a use inside `" ... `"), along with any
    /// originating protected region index. Enforces `step_budget` and `byte_budget`
    /// so exponential object-macro DAGs cannot cause OOM/hang inside stringification.
    fn object_text(
        &self,
        name: &str,
        depth: u32,
        step_budget: &mut usize,
        byte_budget: &mut usize,
    ) -> Result<(String, Option<u32>), ObjectTextErr> {
        let m = self.macros.get(name).ok_or(ObjectTextErr::NotObject)?;
        if m.params.is_some() || depth > 16 {
            return Err(ObjectTextErr::NotObject);
        }
        let mut s = String::new();
        let mut prot = None;
        for (i, t) in m.body.iter().enumerate() {
            if *step_budget == 0 {
                return Err(ObjectTextErr::BudgetExceeded);
            }
            *step_budget -= 1;
            prot = self.merge_protected_region(prot, t.protected_region);
            if i > 0 {
                let ws = t.ws.as_str(&self.sources);
                if *byte_budget < ws.len() {
                    return Err(ObjectTextErr::BudgetExceeded);
                }
                *byte_budget -= ws.len();
                s.push_str(ws);
            }
            match t.kind {
                Kind::MacroPaste => {}
                Kind::Directive => {
                    let (sub, sub_prot) = self.object_text(&t.text[1..], depth + 1, step_budget, byte_budget)?;
                    prot = self.merge_protected_region(prot, sub_prot);
                    s.push_str(&sub);
                }
                _ => {
                    if *byte_budget < t.text.len() {
                        return Err(ObjectTextErr::BudgetExceeded);
                    }
                    *byte_budget -= t.text.len();
                    s.push_str(&t.text);
                }
            }
        }
        Ok((s, prot))
    }

    fn substitute(
        &self,
        use_tok: &T,
        body: &[T],
        names: &[&str],
        args: &[Vec<T>],
        max_tokens: usize,
    ) -> Option<(Vec<T>, usize)> {
        let origin = use_tok.origin;
        let mark = |t: &T, space: bool| T {
            origin,
            from_macro: true,
            space_before: space,
            newline_before: false,
            from_arg: false,
            protected_region: self.merge_protected_region(use_tok.protected_region, t.protected_region),
            ..t.clone()
        };
        let param = |s: &str| names.iter().position(|n| *n == s);
        let mut out: Vec<T> = Vec::new();
        let mut i = 0;
        let mut carry: Option<(bool, TokenWs)> = None;
        // `/``* ... *``/`: a comment made by pasting, from where it starts.
        let mut comment_at: Option<usize> = None;
        let mut quote_steps = max_tokens;
        let mut quote_bytes = max_tokens.saturating_mul(64).max(4096);
        while i < body.len() {
            if out.len() > max_tokens {
                return None;
            }
            let t = &body[i];
            let before = out.len();
            let mut pending: Option<(bool, TokenWs)> = None;
            match t.kind {
                Kind::MacroQuote => {
                    // `" ... `": one string literal, arguments substituted.
                    // Like Slang, each token brings its own raw whitespace,
                    // and a substituted argument's first token takes the
                    // formal parameter's whitespace.
                    if max_tokens == 0 {
                        return None;
                    }
                    let mut s = String::from("\"");
                    let mut quote_prot = self.merge_protected_region(use_tok.protected_region, t.protected_region);
                    let push = |s: &mut String, ws: &str, a: &T, steps: &mut usize, bytes: &mut usize| -> bool {
                        if *steps == 0 {
                            return false;
                        }
                        *steps -= 1;
                        let extra = ws.len() + a.text.len() + 6;
                        if *bytes < extra {
                            return false;
                        }
                        *bytes -= extra;
                        s.push_str(ws);
                        match a.kind {
                            Kind::MacroEscapedQuote => s.push_str("\\\""),
                            Kind::TripleQuotedString if a.text.len() >= 6 => {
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
                        true
                    };
                    let t_ws = t.ws.as_str(&self.sources);
                    s.push_str(&t_ws[..t.lc_len as usize]);
                    let mut j = i + 1;
                    while j < body.len() && body[j].kind != Kind::MacroQuote {
                        let b = &body[j];
                        let b_ws = b.ws.as_str(&self.sources);
                        quote_prot = self.merge_protected_region(quote_prot, b.protected_region);
                        match param(&b.text) {
                            Some(k) if b.kind == Kind::Identifier || b.kind == Kind::Keyword => {
                                if args[k].is_empty() {
                                    if quote_bytes < b_ws.len() {
                                        return None;
                                    }
                                    quote_bytes -= b_ws.len();
                                    s.push_str(b_ws);
                                }
                                for (n, a) in args[k].iter().enumerate() {
                                    quote_prot = self.merge_protected_region(quote_prot, a.protected_region);
                                    let ws_str = if n == 0 { b_ws } else { a.ws.as_str(&self.sources) };
                                    if !push(&mut s, ws_str, a, &mut quote_steps, &mut quote_bytes) {
                                        return None;
                                    }
                                }
                            }
                            _ if b.kind == Kind::MacroPaste => {}
                            // A macro used inside the string expands there.
                            _ if b.kind == Kind::Directive => {
                                match self.object_text(&b.text[1..], 0, &mut quote_steps, &mut quote_bytes) {
                                    Ok((obj, obj_prot)) => {
                                        quote_prot = self.merge_protected_region(quote_prot, obj_prot);
                                        if quote_bytes < b_ws.len() {
                                            return None;
                                        }
                                        quote_bytes -= b_ws.len();
                                        s.push_str(b_ws);
                                        s.push_str(&obj);
                                    }
                                    Err(ObjectTextErr::BudgetExceeded) => return None,
                                    Err(ObjectTextErr::NotObject) => {
                                        if !push(&mut s, b_ws, b, &mut quote_steps, &mut quote_bytes) {
                                            return None;
                                        }
                                    }
                                }
                            }
                            _ => {
                                if !push(&mut s, b_ws, b, &mut quote_steps, &mut quote_bytes) {
                                    return None;
                                }
                            }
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
                        protected_region: quote_prot,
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
                    let left_len = left.as_ref().map_or(0, |l| l.text.len());
                    let right_len = next.first().map_or(0, |n| n.text.len());
                    let pasted_len = left_len.saturating_add(right_len);
                    if pasted_len > quote_bytes {
                        return None;
                    }
                    quote_bytes -= pasted_len;
                    let mut glued = String::with_capacity(pasted_len);
                    if let Some(l) = &left {
                        glued.push_str(&l.text);
                    }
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
                    let paste_prot = self.merge_protected_region(
                        self.merge_protected_region(use_tok.protected_region, t.protected_region),
                        self.merge_protected_region(
                            left.as_ref().and_then(|l| l.protected_region),
                            next.first().and_then(|n| n.protected_region),
                        ),
                    );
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
                        r.protected_region = paste_prot;
                    }
                    if out.len().saturating_add(re.len()).saturating_add(next.len().saturating_sub(1)) > max_tokens {
                        return None;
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
                        if out.len().saturating_add(args[k].len()) > max_tokens {
                            return None;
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
        let quote_steps_used = max_tokens.saturating_sub(quote_steps);
        Some((out, quote_steps_used))
    }
}

fn join_arg_tokens(sources: &[Arc<str>], toks: &[T]) -> String {
    let mut s = String::new();
    for (i, t) in toks.iter().enumerate() {
        if i > 0 {
            if !t.ws.is_empty() {
                s.push_str(t.ws.as_str(sources));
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

/// Default simulation time unit (`1ns`), expressed as a power of ten femtoseconds.
pub const DEFAULT_TIME_UNIT: i32 = 6;

/// Parses and validates a `` `timescale `` spec (`<unit> / <precision>`), returning
/// `(unit, precision)` as powers of ten femtoseconds (`1fs = 0`, `1ps = 3`, `1ns = 6`,
/// `1us = 9`, `1ms = 12`, `1s = 15`). Magnitudes must be `1`, `10`, or `100` and the
/// precision must not be coarser than the unit.
pub fn timescale_spec(spec: &str) -> Result<(i32, i32), String> {
    let Some((unit, prec)) = spec.split_once('/') else {
        return Err("`timescale needs unit / precision".into());
    };
    match (parse_time_unit_exp(unit), parse_time_unit_exp(prec)) {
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

    #[test]
    fn ifdef_2023_precedence_and_right_associative_implication() {
        // IEEE 1800-2023 §22.6: `||` binds tighter than `->`/`<->`, and `->` is right-associative.
        let src = "\
`define T 1
`ifdef (F -> F -> F)
  r_assoc_ok
`endif
`ifdef (F <-> F || T)
  bad_or_equiv
`else
  or_tighter_than_equiv
`endif
`ifdef (T || F -> F)
  bad_or_impl
`else
  or_tighter_than_impl
`endif
";
        assert_eq!(pp(src), ["r_assoc_ok", "or_tighter_than_equiv", "or_tighter_than_impl"]);
    }

    #[test]
    fn macro_stringification_escapes_triple_quoted_strings() {
        let src = "`define STR(x) `\"x`\"\n`STR(\"\"\"hi\"\"\")\n";
        assert_eq!(pp(src), ["\"\\\"\\\"\\\"hi\\\"\\\"\\\"\""]);
    }

    #[test]
    fn protect_extract_attr_skips_quoted_strings_and_raw_preserves_whitespace() {
        let mut st = protect::ActiveProtectEnvelope::new(0, 0);
        st.apply_pragma_line("key_keyowner = \"debug = true, error_handling = plain\"");
        assert!(!st.rights.debug_allowed);
        assert_eq!(st.rights.error_handling, ProtectErrorHandling::Redacted);
        assert_eq!(st.key_owner.as_deref(), Some("debug = true, error_handling = plain"));

        let decoded = protect::decode_block_payload(ProtectEncoding::Raw, "  raw payload  \n").unwrap();
        assert_eq!(decoded, b"  raw payload  ");
    }

    #[test]
    fn protect_nested_pragma_in_decrypted_payload_errors_without_loop() {
        let key = b"0123456789abcdef".to_vec();
        let iv = *b"fedcba9876543210";
        let rights = ProtectRights {
            error_handling: ProtectErrorHandling::Plain,
            debug_allowed: true,
            viewports: Vec::new(),
            decrypt_license: None,
        };
        let env = encrypt_protect_envelope(
            "acme",
            "k1",
            "aes128-cbc",
            ProtectEncoding::Base64,
            &key,
            &iv,
            &rights,
            "`pragma protect data_block\nmodule inner; endmodule\n",
        )
        .expect("encrypt nested pragma payload");
        let ks = Arc::new(StaticKeyStore::new().with_key("acme", "k1", key));
        let out = Preprocessor::new(Options { protect_key_store: Some(ks.clone()), ..Default::default() })
            .run_source(&env, "dos.sv");
        assert!(
            out.diagnostics.iter().any(|d| d.message.contains("`pragma protect is not permitted")),
            "expected rejection of nested `pragma protect in decrypted payload, got {:?}",
            out.diagnostics
        );
        // Also verify macro-expanded `pragma protect is rejected without slicing outer source.
        let macro_src = "`define RETRIG `pragma protect data_block\n`RETRIG\nmodule after; endmodule\n";
        let out_m = Preprocessor::new(Options { protect_key_store: Some(ks), ..Default::default() })
            .run_source(macro_src, "m.sv");
        assert!(
            out_m.diagnostics.iter().any(|d| d.message.contains("`pragma protect is not permitted")),
            "expected rejection of macro-expanded `pragma protect, got {:?}",
            out_m.diagnostics
        );
    }

    #[test]
    fn protect_propagates_region_through_macro_paste_and_macro_quote() {
        let key = b"0123456789abcdef".to_vec();
        let iv = *b"1122334455667788";
        let rights = ProtectRights::default();
        let secret = concat!(
            "`define MK_PASTE(a, b) a``_``b\n",
            "`define MK_STR(x) `\"secret_``x`\"\n",
            "module m; logic `MK_PASTE(sec, sig); localparam string S = `MK_STR(key); endmodule\n",
        );
        let env = encrypt_protect_envelope(
            "acme",
            "k_mac",
            "aes128-cbc",
            ProtectEncoding::Base64,
            &key,
            &iv,
            &rights,
            secret,
        )
        .expect("encrypt macro paste/quote payload");
        let ks = Arc::new(StaticKeyStore::new().with_key("acme", "k_mac", key));
        let out =
            Preprocessor::new(Options { protect_key_store: Some(ks), ..Default::default() }).run_source(&env, "p.sv");
        assert!(out.diagnostics.is_empty(), "{:?}", out.diagnostics);
        assert_eq!(out.protected_regions.len(), 1);
        let reg = &out.protected_regions[0];
        let pasted_idx = out.tokens.iter().position(|t| &*t.text == "sec_sig").expect("pasted token") as u32;
        let quoted_idx = out.tokens.iter().position(|t| &*t.text == "\"secret_key\"").expect("quoted token") as u32;
        assert!(reg.contains_token(pasted_idx), "MacroPaste token must stay inside protected region");
        assert!(reg.contains_token(quoted_idx), "MacroQuote token must stay inside protected region");

        // Also test macro defined inside protected region and expanded OUTSIDE it via MacroQuote & MacroPaste.
        let cross = format!(
            "{}\nlogic `MK_PASTE(out, sig);\nlocalparam string T = `MK_STR(val);\n",
            encrypt_protect_envelope(
                "acme",
                "k_mac",
                "aes128-cbc",
                ProtectEncoding::Base64,
                b"0123456789abcdef",
                &iv,
                &rights,
                "`define MK_PASTE(a, b) a``_``b\n`define MK_STR(x) `\"secret_``x`\"\n",
            )
            .unwrap()
        );
        let ks2 = Arc::new(StaticKeyStore::new().with_key("acme", "k_mac", b"0123456789abcdef".to_vec()));
        let out2 = Preprocessor::new(Options { protect_key_store: Some(ks2), ..Default::default() })
            .run_source(&cross, "cross.sv");
        assert!(out2.diagnostics.is_empty(), "{:?}", out2.diagnostics);
        let reg2 = &out2.protected_regions[0];
        let p2 = out2.tokens.iter().position(|t| &*t.text == "out_sig").expect("pasted token") as u32;
        let q2 = out2.tokens.iter().position(|t| &*t.text == "\"secret_val\"").expect("quoted token") as u32;
        assert!(reg2.contains_token(p2), "MacroPaste from protected macro must propagate protected_region");
        assert!(reg2.contains_token(q2), "MacroQuote from protected macro must propagate protected_region");
    }

    #[test]
    fn encrypt_protect_envelope_rejects_pragma_injection_chars() {
        let key = b"0123456789abcdef";
        let iv = *b"0011223344556677";
        let plain = "module m; endmodule\n";
        let base_rights = ProtectRights::default();

        assert!(encrypt_protect_envelope(
            "acme\"\n`pragma protect debug = true\n\"",
            "k1",
            "aes128-cbc",
            ProtectEncoding::Base64,
            key,
            &iv,
            &base_rights,
            plain,
        )
        .is_err());
        assert!(encrypt_protect_envelope(
            "acme",
            "k1\r\n`pragma protect debug = true",
            "aes128-cbc",
            ProtectEncoding::Base64,
            key,
            &iv,
            &base_rights,
            plain,
        )
        .is_err());
        let bad_lic = ProtectRights { decrypt_license: Some("feat\"\n`pragma".into()), ..Default::default() };
        assert!(encrypt_protect_envelope(
            "acme",
            "k1",
            "aes128-cbc",
            ProtectEncoding::Base64,
            key,
            &iv,
            &bad_lic,
            plain,
        )
        .is_err());
        let bad_vp = ProtectRights { viewports: vec![("sig".into(), "read\")\n`pragma".into())], ..Default::default() };
        assert!(encrypt_protect_envelope(
            "acme",
            "k1",
            "aes128-cbc",
            ProtectEncoding::Base64,
            key,
            &iv,
            &bad_vp,
            plain,
        )
        .is_err());
    }

    #[test]
    fn macro_expansion_budget_stops_exponential_dag_dos() {
        // 25-line exponential object-like macro DAG (2^25 tokens if unchecked).
        let mut dag = String::from("`define M0 a b\n");
        for i in 1..=25 {
            dag.push_str(&format!("`define M{i} `M{} `M{}\n", i - 1, i - 1));
        }
        dag.push_str("`M25\n");
        let out =
            Preprocessor::new(Options { max_expanded_tokens: 4096, ..Default::default() }).run_source(&dag, "bomb.sv");
        assert!(
            out.diagnostics.iter().any(|d| d.message.contains("macro expansion token budget exceeded")),
            "expected budget diagnostic on exponential macro DAG, got {:?}",
            out.diagnostics
        );
        assert!(out.tokens.len() <= 4096);

        // Exponential function-like argument doubling bomb.
        let mut fn_bomb = String::from("`define D(x) x x\n");
        for _ in 0..22 {
            fn_bomb.push_str("`D(");
        }
        fn_bomb.push('a');
        for _ in 0..22 {
            fn_bomb.push(')');
        }
        fn_bomb.push('\n');
        let out_fn = Preprocessor::new(Options { max_expanded_tokens: 4096, ..Default::default() })
            .run_source(&fn_bomb, "fn_bomb.sv");
        assert!(
            out_fn.diagnostics.iter().any(|d| d.message.contains("macro expansion token budget exceeded")),
            "expected budget diagnostic on function-like macro bomb, got {:?}",
            out_fn.diagnostics
        );
    }

    #[test]
    fn protect_raw_payload_boundary_survives_comment_quote_and_bytes_attr() {
        // Build a synthetic key/IV whose xor-cbc ciphertext happens to be valid ASCII starting with
        // `/* "` (an unclosed block comment + unclosed string literal!) by searching for an IV or
        // crafting a `bytes=N` payload directly.
        // First, test raw-line boundary when a raw UTF-8 ciphertext contains `/*` and `"`!
        let key = b"raw_key_test_123".to_vec();
        // Construct a valid UTF-8 raw payload containing `/*` and `"` via xor-cbc decryption inversion:
        // Wait: `encrypt_payload` prepends the 16-byte IV verbatim as the first 16 bytes of ciphertext!
        // So putting `/* "comment` right in the 16-byte IV guarantees the raw payload starts with `/* "`!
        let iv = *b"/* \"raw_comment!";
        let plaintext = "module secret_raw; endmodule\n";
        let ct = protect::encrypt_payload("xor-cbc", &key, &iv, plaintext.as_bytes()).unwrap();
        // Note: ct[..16] is `/* "raw_comment!`. Encode as raw ASCII when UTF-8, or construct a
        // custom XOR payload where the body is ASCII too, or test BOTH:
        // (1) Unclosed `/* "` in a raw payload with invalid/valid ciphertext does not swallow trailing SV code!
        let raw_with_comment = concat!(
            "`pragma protect begin_protected\n",
            "`pragma protect key_keyowner = \"acme\"\n",
            "`pragma protect key_keyname = \"k_raw\"\n",
            "`pragma protect data_method = \"xor-cbc\"\n",
            "`pragma protect encoding = (enctype = \"raw\")\n",
            "`pragma protect data_block\n",
            "/* unclosed comment and \"unclosed quote in raw payload\n",
            "`pragma protect end_protected\n",
            "module trailing_ok; endmodule\n",
        );
        let ks = Arc::new(StaticKeyStore::new().with_key("acme", "k_raw", key.clone()));
        let out_c = Preprocessor::new(Options { protect_key_store: Some(ks.clone()), ..Default::default() })
            .run_source(raw_with_comment, "raw_comment.sv");
        let texts_c: Vec<&str> = out_c.tokens.iter().map(|t| &*t.text).collect();
        assert_eq!(
            texts_c,
            ["module", "trailing_ok", ";", "endmodule"],
            "raw payload containing `/*` and `\"` must not swallow closing `pragma or trailing code"
        );

        // (2) `encoding = (enctype = "raw", bytes = N)` with exact UTF-8 ciphertext containing `/*`,
        // `"`, AND embedded `\n`pragma` decrypts cleanly without prematurely terminating!
        let mut exact_iv = [0u8; 16];
        let mut utf8_ct: Option<Vec<u8>> = None;
        for nonce in 0u32..500_000 {
            let tag = format!("/*\"{nonce:05x}\n`pragma");
            exact_iv.copy_from_slice(&tag.as_bytes()[..16]);
            let cand = protect::encrypt_payload("aes128-cbc", &key, &exact_iv, b"wire ok_raw;").unwrap();
            if std::str::from_utf8(&cand).is_ok() {
                utf8_ct = Some(cand);
                break;
            }
        }
        let cand = utf8_ct.expect("must find UTF-8 raw ciphertext containing `/*` and `\\n`pragma`");
        let ct_str = std::str::from_utf8(&cand).unwrap();
        let env_bytes = format!(
            "`pragma protect begin_protected\n\
             `pragma protect key_keyowner = \"acme\"\n\
             `pragma protect key_keyname = \"k_raw\"\n\
             `pragma protect data_method = \"aes128-cbc\"\n\
             `pragma protect encoding = (enctype = \"raw\", bytes = {})\n\
             `pragma protect data_block\n\
             {ct_str}\n\
             `pragma protect end_protected\n\
             wire after_raw;\n",
            cand.len()
        );
        let out_b = Preprocessor::new(Options { protect_key_store: Some(ks), ..Default::default() })
            .run_source(&env_bytes, "raw_bytes.sv");
        assert!(out_b.diagnostics.is_empty(), "{:?}", out_b.diagnostics);
        let texts_b: Vec<&str> = out_b.tokens.iter().map(|t| &*t.text).collect();
        assert_eq!(texts_b, ["wire", "ok_raw", ";", "wire", "after_raw", ";"]);

        // (3) Even with `protect_key_store: None`, skipping `ProtectEncoding::Raw` with `/*` and `"`
        // uses raw line scanning and preserves trailing SV code.
        let out_noks = Preprocessor::new(Options::default()).run_source(raw_with_comment, "raw_noks.sv");
        assert!(out_noks.diagnostics.is_empty(), "{:?}", out_noks.diagnostics);
        let texts_noks: Vec<&str> = out_noks.tokens.iter().map(|t| &*t.text).collect();
        assert_eq!(texts_noks, ["module", "trailing_ok", ";", "endmodule"]);
        let _ = ct;
    }

    #[test]
    fn macro_quote_object_text_respects_expansion_budget() {
        // (1) Exponential object-macro DAG expanded inside `` `" ... `" `` (4^15 tokens without budget).
        let mut src = String::from("`define M0 x x x x\n");
        for i in 1..=15 {
            src.push_str(&format!("`define M{i} `M{} `M{} `M{} `M{}\n", i - 1, i - 1, i - 1, i - 1));
        }
        src.push_str("`define STR(a) `\" `M15 `\"\n`STR(1)\n");
        let out = Preprocessor::new(Options { max_expanded_tokens: 4096, ..Default::default() })
            .run_source(&src, "quote_bomb.sv");
        assert!(
            out.diagnostics.iter().any(|d| d.message.contains("macro expansion token budget exceeded")),
            "expected budget diagnostic on exponential MacroQuote object_text bomb, got {:?}",
            out.diagnostics
        );

        // (2) Cumulative repeated sub-budget MacroQuote invocations must charge `quote_steps_used`
        // back to `expanded_tokens` so 10× ~340-step expansions cannot bypass `max_expanded_tokens: 1000`.
        let mut sub_defs = String::from("`define Q0 x x x x\n");
        for i in 1..=3 {
            sub_defs.push_str(&format!("`define Q{i} `Q{} `Q{} `Q{} `Q{}\n", i - 1, i - 1, i - 1, i - 1));
        }
        sub_defs.push_str("`define QSTR(a) `\" `Q3 `\"\n");
        let single = format!("{sub_defs}`QSTR(1)\n");
        let out_single = Preprocessor::new(Options { max_expanded_tokens: 1000, ..Default::default() })
            .run_source(&single, "quote_single.sv");
        assert!(
            out_single.diagnostics.is_empty(),
            "single sub-budget MacroQuote (~341 steps) should fit under 1000 budget, got {:?}",
            out_single.diagnostics
        );

        let mut repeated = sub_defs;
        for _ in 0..10 {
            repeated.push_str("`QSTR(1)\n");
        }
        let out_rep = Preprocessor::new(Options { max_expanded_tokens: 1000, ..Default::default() })
            .run_source(&repeated, "quote_cumulative.sv");
        assert!(
            out_rep.diagnostics.iter().any(|d| d.message.contains("macro expansion token budget exceeded")),
            "10x cumulative sub-budget MacroQuote calls must exceed 1000 token budget, got {:?}",
            out_rep.diagnostics
        );
    }

    #[test]
    fn protect_disjoint_macro_spans_and_cross_file_rights_persistence() {
        let key = b"0123456789abcdef".to_vec();
        let iv = *b"1234567890abcdef";
        let ks = Arc::new(StaticKeyStore::new().with_key("acme", "k1", key.clone()));
        let locked_rights = ProtectRights::default();
        let plain_rights = ProtectRights {
            error_handling: ProtectErrorHandling::Plain,
            debug_allowed: true,
            viewports: Vec::new(),
            decrypt_license: None,
        };

        // File 1: defines a macro inside a LOCKED protected envelope, followed by two expansions
        // separated by public tokens.
        let locked_env = encrypt_protect_envelope(
            "acme",
            "k1",
            "aes128-cbc",
            ProtectEncoding::Base64,
            &key,
            &iv,
            &locked_rights,
            "`define SEC_VAL secret_val_99\n",
        )
        .unwrap();
        let file1 = format!("{locked_env}\nwire a = `SEC_VAL;\nwire pub_between;\nwire b = `SEC_VAL;\n");

        // File 2: NO protected envelope, expands `SEC_VAL from file 1.
        let file2 = "wire f2_pub;\nwire f2_sec = `SEC_VAL;\n";

        // File 3: has its OWN `Plain` envelope at local index 0, and expands `SEC_VAL both outside
        // AND inside the `Plain` envelope. File 1's locked rights MUST NOT be bypassed!
        let plain_env = encrypt_protect_envelope(
            "acme",
            "k1",
            "aes128-cbc",
            ProtectEncoding::Base64,
            &key,
            &iv,
            &plain_rights,
            "wire plain_ok = 1'b1;\nwire plain_uses_sec = `SEC_VAL;\n",
        )
        .unwrap();
        let file3 = format!("{plain_env}\nwire f3_pub;\nwire f3_sec = `SEC_VAL;\n");

        let mut pp = Preprocessor::new(Options { protect_key_store: Some(ks), ..Default::default() });
        let out1 = pp.run_source(&file1, "f1.sv");
        assert!(out1.diagnostics.is_empty(), "{:?}", out1.diagnostics);
        let pub_idx = out1.tokens.iter().position(|t| &*t.text == "pub_between").unwrap() as u32;
        assert!(
            !out1.protected_regions.iter().any(|r| r.contains_token(pub_idx)),
            "intervening public token must NOT be swallowed by disjoint macro expansions: {:?}",
            out1.protected_regions
        );
        let sec_indices1: Vec<u32> = out1
            .tokens
            .iter()
            .enumerate()
            .filter(|(_, t)| &*t.text == "secret_val_99")
            .map(|(i, _)| i as u32)
            .collect();
        assert_eq!(sec_indices1.len(), 2);
        for idx in sec_indices1 {
            assert!(
                out1.protected_regions.iter().any(|r| r.contains_token(idx) && !r.rights.disclose_source()),
                "expanded protected macro token at {idx} must be marked locked"
            );
        }

        // File 2 (no local envelope): `SEC_VAL expansion must still carry locked ProtectRights!
        let out2 = pp.run_source(file2, "f2.sv");
        assert!(out2.diagnostics.is_empty(), "{:?}", out2.diagnostics);
        let f2_pub = out2.tokens.iter().position(|t| &*t.text == "f2_pub").unwrap() as u32;
        let f2_sec = out2.tokens.iter().position(|t| &*t.text == "secret_val_99").unwrap() as u32;
        assert!(!out2.protected_regions.iter().any(|r| r.contains_token(f2_pub)));
        assert!(
            out2.protected_regions.iter().any(|r| r.contains_token(f2_sec) && !r.rights.disclose_source()),
            "cross-file expansion in file without envelope must retain locked ProtectRights: {:?}",
            out2.protected_regions
        );

        // File 3 (has Plain envelope): `SEC_VAL expansions (inside AND outside Plain envelope)
        // must BOTH carry locked ProtectRights, while `plain_ok` stays Plain and `f3_pub` stays public!
        let out3 = pp.run_source(&file3, "f3.sv");
        assert!(out3.diagnostics.is_empty(), "{:?}", out3.diagnostics);
        let plain_ok = out3.tokens.iter().position(|t| &*t.text == "plain_ok").unwrap() as u32;
        let f3_pub = out3.tokens.iter().position(|t| &*t.text == "f3_pub").unwrap() as u32;
        assert!(out3.protected_regions.iter().any(|r| r.contains_token(plain_ok) && r.rights.disclose_source()));
        assert!(!out3.protected_regions.iter().any(|r| r.contains_token(plain_ok) && !r.rights.disclose_source()));
        assert!(!out3.protected_regions.iter().any(|r| r.contains_token(f3_pub)));
        let sec_indices3: Vec<u32> = out3
            .tokens
            .iter()
            .enumerate()
            .filter(|(_, t)| &*t.text == "secret_val_99")
            .map(|(i, _)| i as u32)
            .collect();
        assert_eq!(sec_indices3.len(), 2);
        for idx in sec_indices3 {
            assert!(
                out3.protected_regions.iter().any(|r| r.contains_token(idx) && !r.rights.disclose_source()),
                "locked macro from file 1 expanded in file 3 (index {idx}) must remain locked: {:?}",
                out3.protected_regions
            );
        }
    }

    #[test]
    fn ism4_unclosed_pragma_protect_does_not_bleed_across_files() {
        let key = b"0123456789abcdef".to_vec();
        let iv = *b"0123456789abcdef";
        let ks = Arc::new(StaticKeyStore::new().with_key("acme", "k1", key.clone()));

        // File 1 opens an envelope with permissive rights and raw encoding, then hits EOF unclosed.
        let file1_unclosed = concat!(
            "`pragma protect begin_protected\n",
            "`pragma protect key_keyowner = \"acme\"\n",
            "`pragma protect key_keyname = \"k1\"\n",
            "`pragma protect debug = true\n",
            "`pragma protect error_handling = \"plain\"\n",
            "`pragma protect encoding = (enctype = \"raw\")\n",
        );

        // File 2 has a valid envelope that omits `debug` and `error_handling` (must get defaults:
        // Redacted + debug_allowed == false) and omits explicit `encoding` (must default to Base64).
        let ct = protect::encrypt_payload("aes128-cbc", &key, &iv, b"wire f2_ok;\n").unwrap();
        let b64 = protect::base64_encode(&ct);
        let file2_default_rights = format!(
            "`pragma protect begin_protected\n\
             `pragma protect key_keyowner = \"acme\"\n\
             `pragma protect key_keyname = \"k1\"\n\
             `pragma protect data_method = \"aes128-cbc\"\n\
             `pragma protect data_block\n\
             {b64}\n\
             `pragma protect end_protected\n\
             wire f2_after;\n"
        );

        let mut pp = Preprocessor::new(Options { protect_key_store: Some(ks), ..Default::default() });
        let out1 = pp.run_source(file1_unclosed, "unclosed.sv");
        assert!(
            out1.diagnostics.iter().any(|d| d.message.contains("unclosed `pragma protect envelope")),
            "expected unclosed envelope diagnostic on file 1, got {:?}",
            out1.diagnostics
        );

        let out2 = pp.run_source(&file2_default_rights, "clean_next.sv");
        assert!(out2.diagnostics.is_empty(), "file 2 must parse cleanly, got {:?}", out2.diagnostics);
        let texts2: Vec<&str> = out2.tokens.iter().map(|t| &*t.text).collect();
        assert_eq!(texts2, ["wire", "f2_ok", ";", "wire", "f2_after", ";"]);
        assert_eq!(out2.protected_regions.len(), 1);
        let r2 = &out2.protected_regions[0];
        assert_eq!(r2.encoding, ProtectEncoding::Base64, "encoding must not bleed from file 1");
        assert!(!r2.rights.debug_allowed, "debug right must not bleed from file 1");
        assert_eq!(
            r2.rights.error_handling,
            ProtectErrorHandling::Redacted,
            "error_handling right must not bleed from file 1"
        );
        assert!(!r2.rights.disclose_source());

        // Also verify no-key-store mode: unclosed `encoding = (enctype = "raw")` in file 1 emits a
        // diagnostic and does not leak raw encoding into file 2's Base64 skipped envelope.
        let mut pp_noks = Preprocessor::new(Options::default());
        let noks1 = pp_noks.run_source(file1_unclosed, "noks_unclosed.sv");
        assert!(
            noks1.diagnostics.iter().any(|d| d.message.contains("unclosed `pragma protect envelope")),
            "expected unclosed envelope diagnostic without key store, got {:?}",
            noks1.diagnostics
        );
        let noks2 = pp_noks.run_source(&file2_default_rights, "noks_clean.sv");
        assert!(noks2.diagnostics.is_empty(), "{:?}", noks2.diagnostics);
        let noks2_texts: Vec<&str> = noks2.tokens.iter().map(|t| &*t.text).collect();
        assert_eq!(noks2_texts, ["wire", "f2_after", ";"]);
    }

    #[test]
    fn ism6_begin_keywords_demotion_and_cross_file_design_element_reset() {
        assert_eq!(std::mem::size_of::<PrevKeyword>(), 1);

        // Under 1364-2001, `interface`, `program`, and `package` are demoted to identifiers
        // and must NOT increment `design_element_depth` or reject `` `default_nettype ``.
        let legacy = concat!(
            "`begin_keywords \"1364-2001\"\n",
            "wire interface;\n",
            "reg program;\n",
            "wire package;\n",
            "`default_nettype none\n",
            "`end_keywords\n",
        );
        let out_legacy = Preprocessor::new(Options::default()).run_source(legacy, "legacy.sv");
        assert!(
            out_legacy.diagnostics.is_empty(),
            "demoted 1364-2001 keywords must not increment design_element_depth: {:?}",
            out_legacy.diagnostics
        );
        for name in ["interface", "program", "package"] {
            let tok = out_legacy.tokens.iter().find(|t| &*t.text == name).expect("demoted token");
            assert_eq!(tok.kind, Kind::Identifier, "{name} must be demoted to Identifier under 1364-2001");
        }

        // Unclosed `module` in file 1 must NOT bleed `design_element_depth` into file 2.
        let mut pp = Preprocessor::new(Options::default());
        let f1 = pp.run_source("module unclosed;\n  logic a;\n", "f1_unclosed.sv");
        assert!(f1.diagnostics.is_empty(), "{:?}", f1.diagnostics);
        let f2 = pp.run_source("`default_nettype none\nmodule ok; endmodule\n", "f2_clean.sv");
        assert!(
            f2.diagnostics.is_empty(),
            "unclosed module in file 1 must not bleed design_element_depth into file 2: {:?}",
            f2.diagnostics
        );

        // `` `include `` inside a module must NOT reset `design_element_depth`.
        let root = std::env::temp_dir().join(format!("sv-pp-ism6-inc-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&root);
        std::fs::create_dir_all(&root).unwrap();
        let inc_path = root.join("inner_dir.svh");
        std::fs::write(&inc_path, "`default_nettype none\n").unwrap();
        let opts = Options { include_dirs: vec![root.clone()], ..Default::default() };
        let inc_out =
            Preprocessor::new(opts).run_source("module m;\n`include \"inner_dir.svh\"\nendmodule\n", "inc_top.sv");
        let _ = std::fs::remove_dir_all(&root);
        assert!(
            inc_out.diagnostics.iter().any(|d| d.message.contains("`default_nettype inside a design element")),
            "`include inside a module must preserve design_element_depth, got {:?}",
            inc_out.diagnostics
        );
    }

    #[test]
    fn ism6_prev_keyword_tracks_extern_virtual_type_and_interface_class() {
        // Non-body forms must leave `design_element_depth == 0` so file-level directives stay legal.
        let legal = concat!(
            "extern module ext_m();\n",
            "`default_nettype none\n",
            "typedef interface class ic_fwd;\n",
            "`default_nettype wire\n",
            "interface class ic_def;\n",
            "  pure virtual function void f();\n",
            "endclass\n",
            "`resetall\n",
            "virtual interface bus_if vif;\n",
            "`default_nettype none\n",
        );
        let out_legal = Preprocessor::new(Options::default()).run_source(legal, "legal_kw.sv");
        assert!(out_legal.diagnostics.is_empty(), "{:?}", out_legal.diagnostics);

        // An actual `interface` body containing a `class` declaration must keep depth == 1
        // until `endinterface` because an identifier intervenes between `interface` and `class`.
        let iface_with_class = concat!(
            "interface real_if;\n",
            "  class inner_c; endclass\n",
            "  `default_nettype none\n",
            "endinterface\n",
            "`default_nettype wire\n",
        );
        let out_if = Preprocessor::new(Options::default()).run_source(iface_with_class, "iface_class.sv");
        assert_eq!(out_if.diagnostics.len(), 1, "{:?}", out_if.diagnostics);
        assert!(out_if.diagnostics[0].message.contains("`default_nettype inside a design element"));

        // Nested modules keep depth > 0 until the outermost `endmodule`.
        let nested = concat!(
            "module outer;\n",
            "  module inner; endmodule\n",
            "  `default_nettype none\n",
            "endmodule\n",
            "`default_nettype wire\n",
        );
        let out_nested = Preprocessor::new(Options::default()).run_source(nested, "nested.sv");
        assert_eq!(out_nested.diagnostics.len(), 1, "{:?}", out_nested.diagnostics);
        assert!(out_nested.diagnostics[0].message.contains("`default_nettype inside a design element"));
    }

    #[test]
    fn ism4_unclosed_envelope_in_include_and_reentered_begin_protected() {
        let key = b"0123456789abcdef".to_vec();
        let iv = *b"0123456789abcdef";
        let ks = Arc::new(StaticKeyStore::new().with_key("acme", "k1", key.clone()));
        let ct = protect::encrypt_payload("aes128-cbc", &key, &iv, b"wire outer_ok;\n").unwrap();
        let b64 = protect::base64_encode(&ct);

        let root = std::env::temp_dir().join(format!("sv-pp-ism4-inc-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&root);
        std::fs::create_dir_all(&root).unwrap();
        std::fs::write(
            root.join("unclosed_env.svh"),
            concat!(
                "`pragma protect begin_protected\n",
                "`pragma protect key_keyowner = \"acme\"\n",
                "`pragma protect key_keyname = \"k1\"\n",
                "`pragma protect debug = true\n",
                "`pragma protect error_handling = \"plain\"\n",
                "`pragma protect encoding = (enctype = \"raw\")\n",
            ),
        )
        .unwrap();

        let top_src = format!(
            "`include \"unclosed_env.svh\"\n\
             `pragma protect begin_protected\n\
             `pragma protect key_keyowner = \"acme\"\n\
             `pragma protect key_keyname = \"k1\"\n\
             `pragma protect data_method = \"aes128-cbc\"\n\
             `pragma protect data_block\n\
             {b64}\n\
             `pragma protect end_protected\n\
             wire outer_after;\n"
        );
        let opts =
            Options { include_dirs: vec![root.clone()], protect_key_store: Some(ks.clone()), ..Default::default() };
        let out = Preprocessor::new(opts).run_source(&top_src, "top.sv");
        let _ = std::fs::remove_dir_all(&root);

        assert_eq!(
            out.diagnostics.len(),
            1,
            "expected 1 unclosed-envelope diag from include, got {:?}",
            out.diagnostics
        );
        assert!(out.diagnostics[0].message.contains("unclosed `pragma protect envelope"));
        assert_ne!(out.diagnostics[0].origin.file, 0, "diagnostic must point to the included file");
        let texts: Vec<&str> = out.tokens.iter().map(|t| &*t.text).collect();
        assert_eq!(texts, ["wire", "outer_ok", ";", "wire", "outer_after", ";"]);
        assert_eq!(out.protected_regions.len(), 1);
        let reg = &out.protected_regions[0];
        assert_eq!(reg.encoding, ProtectEncoding::Base64, "raw encoding must not bleed out of include");
        assert!(!reg.rights.debug_allowed, "debug right must not bleed out of include");
        assert_eq!(reg.rights.error_handling, ProtectErrorHandling::Redacted);
        assert!(
            reg.end_offset > reg.start_offset,
            "end_protected must still update end_offset via ActiveProtectEnvelope"
        );

        // Re-entered `begin_protected` in the same file diagnoses the prior unclosed envelope
        // and does not bleed its rights or encoding into the second envelope.
        let reenter_src = format!(
            "`pragma protect begin_protected\n\
             `pragma protect debug = true\n\
             `pragma protect error_handling = \"plain\"\n\
             `pragma protect encoding = (enctype = \"raw\")\n\
             `pragma protect begin_protected\n\
             `pragma protect key_keyowner = \"acme\"\n\
             `pragma protect key_keyname = \"k1\"\n\
             `pragma protect data_method = \"aes128-cbc\"\n\
             `pragma protect data_block\n\
             {b64}\n\
             `pragma protect end_protected\n"
        );
        let out_re = Preprocessor::new(Options { protect_key_store: Some(ks), ..Default::default() })
            .run_source(&reenter_src, "reenter.sv");
        assert_eq!(out_re.diagnostics.len(), 1, "{:?}", out_re.diagnostics);
        assert!(out_re.diagnostics[0].message.contains("unclosed `pragma protect envelope"));
        assert_eq!(out_re.diagnostics[0].origin.offset, 0);
        let reg_re = &out_re.protected_regions[0];
        assert_eq!(reg_re.encoding, ProtectEncoding::Base64);
        assert!(!reg_re.rights.debug_allowed);
        assert_eq!(reg_re.rights.error_handling, ProtectErrorHandling::Redacted);
    }

    #[test]
    fn ism4_reset_source_encryptor_attrs_and_unclosed_blocks() {
        let key = b"0123456789abcdef".to_vec();
        let iv = *b"0123456789abcdef";
        let ks = Arc::new(StaticKeyStore::new().with_key("acme", "k1", key.clone()));
        let ct = protect::encrypt_payload("aes128-cbc", &key, &iv, b"wire mid_ok;\n").unwrap();
        let b64 = protect::base64_encode(&ct);

        // (a) `` `pragma protect reset `` resets permissive rights / raw encoding mid-file with zero diagnostics.
        let reset_src = format!(
            "`pragma protect begin_protected\n\
             `pragma protect debug = true\n\
             `pragma protect error_handling = \"plain\"\n\
             `pragma protect encoding = (enctype = \"raw\")\n\
             `pragma protect reset\n\
             `pragma protect begin_protected\n\
             `pragma protect key_keyowner = \"acme\"\n\
             `pragma protect key_keyname = \"k1\"\n\
             `pragma protect data_method = \"aes128-cbc\"\n\
             `pragma protect data_block\n\
             {b64}\n\
             `pragma protect end_protected\n\
             wire after_reset;\n"
        );
        let out_reset = Preprocessor::new(Options { protect_key_store: Some(ks.clone()), ..Default::default() })
            .run_source(&reset_src, "reset.sv");
        assert!(
            out_reset.diagnostics.is_empty(),
            "`pragma protect reset must emit zero diagnostics: {:?}",
            out_reset.diagnostics
        );
        let texts_reset: Vec<&str> = out_reset.tokens.iter().map(|t| &*t.text).collect();
        assert_eq!(texts_reset, ["wire", "mid_ok", ";", "wire", "after_reset", ";"]);
        assert_eq!(out_reset.protected_regions[0].encoding, ProtectEncoding::Base64);
        assert!(!out_reset.protected_regions[0].rights.debug_allowed);
        assert_eq!(out_reset.protected_regions[0].rights.error_handling, ProtectErrorHandling::Redacted);

        // Also verify `reset` without a key store.
        let out_reset_noks = Preprocessor::new(Options::default()).run_source(&reset_src, "reset_noks.sv");
        assert!(out_reset_noks.diagnostics.is_empty(), "{:?}", out_reset_noks.diagnostics);
        let texts_noks: Vec<&str> = out_reset_noks.tokens.iter().map(|t| &*t.text).collect();
        assert_eq!(texts_noks, ["wire", "after_reset", ";"]);

        // (b) Plaintext source-encryptor pragmas (`key_keyowner` + `begin` ... `end`) produce
        //     zero spurious EOF diagnostics and do not bleed rights into a subsequent envelope.
        let src_enc = format!(
            "`pragma protect key_keyowner = \"acme\"\n\
             `pragma protect debug = true\n\
             `pragma protect error_handling = \"plain\"\n\
             `pragma protect encoding = (enctype = \"raw\")\n\
             `pragma protect begin\n\
             wire plain_src;\n\
             `pragma protect end\n\
             `pragma protect key_keyowner = \"acme\"\n\
             `pragma protect key_keyname = \"k1\"\n\
             `pragma protect data_method = \"aes128-cbc\"\n\
             `pragma protect data_block\n\
             {b64}\n\
             `pragma protect end_protected\n"
        );
        let out_src_enc = Preprocessor::new(Options { protect_key_store: Some(ks.clone()), ..Default::default() })
            .run_source(&src_enc, "source_enc.sv");
        assert!(
            out_src_enc.diagnostics.is_empty(),
            "source-encryptor pragmas must not trigger EOF diag: {:?}",
            out_src_enc.diagnostics
        );
        let texts_se: Vec<&str> = out_src_enc.tokens.iter().map(|t| &*t.text).collect();
        assert_eq!(texts_se, ["wire", "plain_src", ";", "wire", "mid_ok", ";"]);
        assert_eq!(out_src_enc.protected_regions[0].encoding, ProtectEncoding::Base64);
        assert!(!out_src_enc.protected_regions[0].rights.debug_allowed);

        // (c) Unclosed `begin_protected` cannot be closed by bare `end`, and unframed `data_block`
        //     without `end_protected` still emits the unclosed-envelope diagnostic.
        let bare_end_src =
            concat!("`pragma protect begin_protected\n", "`pragma protect debug = true\n", "`pragma protect end\n",);
        let out_bare = Preprocessor::new(Options { protect_key_store: Some(ks.clone()), ..Default::default() })
            .run_source(bare_end_src, "bare_end.sv");
        assert_eq!(
            out_bare.diagnostics.len(),
            1,
            "bare `end` must not close `begin_protected`: {:?}",
            out_bare.diagnostics
        );
        assert!(out_bare.diagnostics[0].message.contains("unclosed `pragma protect envelope"));

        let unframed_data_src = format!(
            "`pragma protect key_keyowner = \"acme\"\n\
             `pragma protect key_keyname = \"k1\"\n\
             `pragma protect data_method = \"aes128-cbc\"\n\
             `pragma protect data_block\n\
             {b64}\n"
        );
        let out_unframed = Preprocessor::new(Options { protect_key_store: Some(ks), ..Default::default() })
            .run_source(&unframed_data_src, "unframed.sv");
        assert_eq!(
            out_unframed.diagnostics.len(),
            1,
            "unclosed `data_block` must diagnose at EOF: {:?}",
            out_unframed.diagnostics
        );
        assert!(out_unframed.diagnostics[0].message.contains("unclosed `pragma protect envelope"));
    }

    #[test]
    fn mfcu_run_sources_matches_append_and_preserves_stringify_ws() {
        let f0 = "`timescale 1ns/1ps\n\
                  `default_nettype none\n\
                  `define STR(x) `\"lead   x`\"\n\
                  `define MULTI(a, b) `\"a   \\\n    b`\"\n\
                  module m0; wire w0; endmodule\n";
        let f1 = "module m1;\n\
                  localparam string S0 = `STR(foo   /* c */   bar);\n\
                  localparam string S1 = `MULTI(alpha,    beta);\n\
                  endmodule\n";
        let f2 = "`resetall\nmodule m2; wire w2; endmodule\n";

        let mfcu = Preprocessor::new(Options::default()).run_sources(&[("f0.sv", f0), ("f1.sv", f1), ("f2.sv", f2)]);

        let mut pp_seq = Preprocessor::new(Options::default());
        let mut seq = Output::default();
        seq.append(pp_seq.run_source(f0, "f0.sv"));
        seq.append(pp_seq.run_source(f1, "f1.sv"));
        seq.append(pp_seq.run_source(f2, "f2.sv"));

        let mfcu_texts: Vec<&str> = mfcu.tokens.iter().map(|t| &*t.text).collect();
        let seq_texts: Vec<&str> = seq.tokens.iter().map(|t| &*t.text).collect();
        assert_eq!(mfcu_texts, seq_texts);
        assert_eq!(mfcu.files, seq.files);
        assert_eq!(mfcu.sources.len(), seq.sources.len());
        assert_eq!(mfcu.mains, seq.mains);
        assert_eq!(mfcu.timescales, seq.timescales);
        assert_eq!(mfcu.timescale_specs, seq.timescale_specs);
        assert_eq!(mfcu.default_nettypes, seq.default_nettypes);
        assert_eq!(mfcu.celldefines, seq.celldefines);
        assert!(mfcu_texts.contains(&"\"lead   foo      bar\""));
        assert!(mfcu_texts.contains(&"\"alpha       beta\""));
    }
}
