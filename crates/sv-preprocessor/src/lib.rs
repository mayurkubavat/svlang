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

mod directives;
mod include;
mod macros;
#[cfg(test)]
mod tests;

use std::collections::{HashMap, VecDeque};
use std::path::{Path, PathBuf};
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
    dir_cache: HashMap<PathBuf, include::DirEntries>,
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
