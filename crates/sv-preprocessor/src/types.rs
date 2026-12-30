//! Public preprocessor options, token/output types, and `` `timescale `` parsers.

use std::path::PathBuf;
use std::sync::Arc;

use sv_lexer::{EditionPolicy, Kind};

use crate::protect::{ProtectEnvelopeInfo, ProtectKeyStore};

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
    pub edition_policy: EditionPolicy,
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
    /// Appends another preprocessing [`Output`] from the same [`crate::Preprocessor`]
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
