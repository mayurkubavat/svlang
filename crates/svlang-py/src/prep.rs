//! Source spans and preprocessor metadata wrappers for `pysvlang`.
//!
//! Exposes [`SourceSpan`], [`MacroDef`], [`MacroUse`], [`SkippedRange`], and
//! [`IncludeEdge`], along with conversion helpers from `svlang` IR locations
//! and cached [`svlang::Locator`] span resolution.

use pyo3::prelude::*;
use svlang::syntax::Origin;
use svlang::{Loc, Locator, NodeId, SourceSpan as SvSourceSpan, Tree};

use crate::diagnostics::Location;

/// Half-open byte and 1-based line/column span covering a syntax node or declaration.
#[pyclass(frozen, get_all, module = "pysvlang")]
#[derive(Clone)]
pub struct SourceSpan {
    /// Source file path where the span was written.
    pub file: String,
    /// Inclusive 1-based start line number.
    pub start_line: u32,
    /// Inclusive 1-based start byte column.
    pub start_column: u32,
    /// Exclusive 1-based end line number.
    pub end_line: u32,
    /// Exclusive 1-based end byte column.
    pub end_column: u32,
    /// Inclusive UTF-8 byte offset within `file`.
    pub start_offset: u32,
    /// Exclusive UTF-8 byte offset within `file`.
    pub end_offset: u32,
    /// File path of the outermost macro expansion site, or `None` if not from a macro.
    pub expansion_file: Option<String>,
    /// 1-based line number of the outermost macro expansion site, or `None`.
    pub expansion_line: Option<u32>,
}

#[pymethods]
impl SourceSpan {
    /// Byte length of the span (`0` when empty or unknown).
    #[getter]
    fn byte_len(&self) -> u32 {
        self.end_offset.saturating_sub(self.start_offset)
    }

    /// Formats the span as `file:start_line:start_column-end_line:end_column`.
    fn __str__(&self) -> String {
        format!("{}:{}:{}-{}:{}", self.file, self.start_line, self.start_column, self.end_line, self.end_column)
    }

    /// Returns a debugging representation of the source span.
    fn __repr__(&self) -> String {
        format!("SourceSpan({:?})", self.__str__())
    }
}

/// Converts a semantic [`Loc`] with a file table into a Python [`Location`].
pub fn loc_from_ir(files: &[String], l: Loc) -> Location {
    let name = |f: u32| files.get(f as usize).cloned().unwrap_or_default();
    Location {
        file: name(l.file),
        line: l.line,
        column: l.column,
        expansion_file: l.expansion.map(|(f, _)| name(f)),
        expansion_line: l.expansion.map(|(_, line)| line),
    }
}

/// Converts a semantic [`SvSourceSpan`] with a file table into a Python [`SourceSpan`].
pub fn span_from_ir(files: &[String], s: &SvSourceSpan) -> SourceSpan {
    let name = |f: u32| files.get(f as usize).cloned().unwrap_or_default();
    SourceSpan {
        file: name(s.start.file),
        start_line: s.start.line,
        start_column: s.start.column,
        end_line: s.end.line,
        end_column: s.end.column,
        start_offset: s.start_offset,
        end_offset: s.end_offset,
        expansion_file: s.start.expansion.map(|(f, _)| name(f)),
        expansion_line: s.start.expansion.map(|(_, line)| line),
    }
}

/// Computes the resolved [`SourceSpan`] covering syntax node `id` using a cached `loc`,
/// or `None` if the node has no source tokens.
pub fn node_span_with(loc: &mut Locator, tree_ix: usize, tree: &Tree, id: NodeId) -> Option<SourceSpan> {
    let span = loc.node_span(tree_ix, tree, id);
    span.is_known().then(|| span_from_ir(loc.files(), &span))
}

/// Resolves a preprocessor [`Origin`] to `(file_path, line, column)` using `tree`'s line index.
fn origin_pos(tree: &Tree, origin: Origin) -> (String, u32, u32) {
    let file_ix = origin.file as usize;
    let file = tree.files.get(file_ix).map(|p| p.display().to_string()).unwrap_or_default();
    let Some(src) = tree.sources.get(file_ix) else {
        return (file, 0, 0);
    };
    let off = (origin.offset as usize).min(src.len()) as u32;
    let starts = tree.line_starts(file_ix);
    let line = starts.partition_point(|&s| s <= off);
    let col = off.saturating_sub(starts[line.saturating_sub(1)]) + 1;
    (file, line as u32, col)
}

/// A `` `define `` macro definition recorded by the preprocessor.
#[pyclass(frozen, get_all, module = "pysvlang")]
#[derive(Clone)]
pub struct MacroDef {
    /// Macro identifier without the leading backtick.
    pub name: String,
    /// Source file path containing the `` `define `` directive.
    pub file: String,
    /// 1-based line number of the definition.
    pub line: u32,
    /// 1-based byte column of the definition.
    pub column: u32,
    /// Formal parameter names for function-like macros, or `None` for object-like macros.
    pub params: Option<Vec<String>>,
    /// Whitespace-joined replacement token body.
    pub body: String,
}

#[pymethods]
impl MacroDef {
    /// Returns a debugging representation of the macro definition.
    fn __repr__(&self) -> String {
        format!("MacroDef({:?}, {}:{}:{})", self.name, self.file, self.line, self.column)
    }
}

/// A macro invocation (or `` `undef ``) recorded in source text.
#[pyclass(frozen, get_all, module = "pysvlang")]
#[derive(Clone)]
pub struct MacroUse {
    /// Invoked macro identifier without the leading backtick.
    pub name: String,
    /// Source file path containing the macro use.
    pub file: String,
    /// 1-based start line number of the invocation.
    pub line: u32,
    /// 1-based start byte column of the invocation.
    pub column: u32,
    /// 1-based end line number of a function-like invocation's closing parenthesis, or `None`.
    pub end_line: Option<u32>,
    /// 1-based end byte column of a function-like invocation's closing parenthesis, or `None`.
    pub end_column: Option<u32>,
    /// True when invoked with a parenthesized argument list.
    pub function_like: bool,
    /// True when the macro was defined at the point of invocation.
    pub defined: bool,
    /// Raw argument text strings passed to a function-like invocation.
    pub args: Vec<String>,
}

#[pymethods]
impl MacroUse {
    /// Returns a debugging representation of the macro invocation.
    fn __repr__(&self) -> String {
        format!("MacroUse({:?}, {}:{}:{}, defined={})", self.name, self.file, self.line, self.column, self.defined)
    }
}

/// An inactive conditional compilation branch (`` `ifdef `` / `` `else ``) skipped by the preprocessor.
#[pyclass(frozen, get_all, module = "pysvlang")]
#[derive(Clone)]
pub struct SkippedRange {
    /// Source file path containing the skipped branch.
    pub file: String,
    /// Inclusive 1-based start line number.
    pub start_line: u32,
    /// Inclusive 1-based start byte column.
    pub start_column: u32,
    /// Exclusive 1-based end line number.
    pub end_line: u32,
    /// Exclusive 1-based end byte column.
    pub end_column: u32,
    /// Inclusive UTF-8 byte offset within `file`.
    pub start_offset: u32,
    /// Exclusive UTF-8 byte offset within `file`.
    pub end_offset: u32,
}

#[pymethods]
impl SkippedRange {
    /// Returns a debugging representation of the skipped conditional range.
    fn __repr__(&self) -> String {
        format!(
            "SkippedRange({}:{}:{}-{}:{})",
            self.file, self.start_line, self.start_column, self.end_line, self.end_column
        )
    }
}

/// A resolved `` `include `` directive edge encountered during preprocessing.
#[pyclass(frozen, get_all, module = "pysvlang")]
#[derive(Clone)]
pub struct IncludeEdge {
    /// Source file path containing the `` `include `` directive.
    pub file: String,
    /// 1-based line number of the directive.
    pub line: u32,
    /// 1-based byte column of the directive.
    pub column: u32,
    /// Unresolved include spelling as written in source (for example, `"defs.svh"`).
    pub raw_name: String,
    /// Resolved path of the included file.
    pub target_file: String,
}

#[pymethods]
impl IncludeEdge {
    /// Returns a debugging representation of the include edge.
    fn __repr__(&self) -> String {
        format!("IncludeEdge({}:{}:{} -> {:?})", self.file, self.line, self.column, self.raw_name)
    }
}

/// Extracts all [`MacroDef`] records from a parsed [`Tree`].
pub fn macro_defs_of(tree: &Tree) -> Vec<MacroDef> {
    tree.macro_defs
        .iter()
        .map(|d| {
            let (file, line, column) = origin_pos(tree, d.origin);
            let params = d.params.as_ref().map(|ps| ps.iter().map(|p| p.to_string()).collect());
            let body = d.body.iter().map(|(_, text, _)| text.as_ref()).collect::<Vec<_>>().join(" ");
            MacroDef { name: d.name.to_string(), file, line, column, params, body }
        })
        .collect()
}

/// Extracts all [`MacroUse`] records from a parsed [`Tree`].
pub fn macro_uses_of(tree: &Tree) -> Vec<MacroUse> {
    tree.macro_uses
        .iter()
        .map(|u| {
            let (file, line, column) = origin_pos(tree, u.origin);
            let (end_line, end_column) = match u.call_end_origin {
                Some(eo) => {
                    let (_, el, ec) = origin_pos(tree, eo);
                    (Some(el), Some(ec))
                }
                None => (None, None),
            };
            MacroUse {
                name: u.name.to_string(),
                file,
                line,
                column,
                end_line,
                end_column,
                function_like: u.function_like,
                defined: u.defined,
                args: u.args.iter().map(|a| a.text.to_string()).collect(),
            }
        })
        .collect()
}

/// Extracts all [`SkippedRange`] records from a parsed [`Tree`].
pub fn skipped_ranges_of(tree: &Tree) -> Vec<SkippedRange> {
    tree.skipped
        .iter()
        .map(|&(file_ix, start_offset, end_offset)| {
            let (file, start_line, start_column) = origin_pos(tree, Origin { file: file_ix, offset: start_offset });
            let (_, end_line, end_column) = origin_pos(tree, Origin { file: file_ix, offset: end_offset });
            SkippedRange { file, start_line, start_column, end_line, end_column, start_offset, end_offset }
        })
        .collect()
}

/// Extracts all resolved [`IncludeEdge`] records from a parsed [`Tree`].
pub fn includes_of(tree: &Tree) -> Vec<IncludeEdge> {
    tree.includes
        .iter()
        .map(|inc| {
            let (file, line, column) = origin_pos(tree, inc.origin);
            let target_file =
                tree.files.get(inc.target_file as usize).map(|p| p.display().to_string()).unwrap_or_default();
            IncludeEdge { file, line, column, raw_name: inc.raw_name.to_string(), target_file }
        })
        .collect()
}
