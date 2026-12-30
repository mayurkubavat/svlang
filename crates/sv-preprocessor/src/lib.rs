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
mod dispatch;
mod include;
mod macros;
#[cfg(test)]
mod tests;
mod token;
mod types;

use std::collections::HashMap;
use std::path::{Path, PathBuf};
use std::rc::Rc;
use std::sync::Arc;
#[cfg(test)]
use sv_lexer::Kind;

pub use protect::{
    encrypt_protect_envelope, redact_protected_message, ProtectEncoding, ProtectEnvelopeInfo, ProtectErrorHandling,
    ProtectKeyRequest, ProtectKeyStore, ProtectRights, StaticKeyStore, REDACTED_PROTECTED_DIAG,
};
use sv_lexer::LexOptions;
pub use sv_lexer::{EditionDescriptor, EditionPolicy, KeywordVersion, LrmFeature};
pub use types::{
    parse_time_unit_exp, timescale_spec, CondEvent, CondKind, Diagnostic, IncludeEdge, MacroArg, MacroDef, MacroUse,
    Options, Origin, Output, PpToken, DEFAULT_MAX_EXPANDED_TOKENS, DEFAULT_TIME_UNIT,
};

pub(crate) use dispatch::{is_directive_name, STANDARD_MACROS};
pub(crate) use token::{empty, lex_to_t, lex_to_t_from_offset, Cond, Frame, Macro, PrevKeyword, TokenWs, T};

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
}
