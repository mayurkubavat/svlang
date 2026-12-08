//! Source spans and preprocessor metadata wrappers for `pysvlang`.

use pyo3::prelude::*;
use svlang::syntax::Origin;
use svlang::{Loc, Locator, NodeId, SourceSpan as SvSourceSpan, Tree};

use crate::Location;

/// Half-open byte and 1-based line/column span covering a syntax node or declaration.
#[pyclass(frozen, get_all, module = "pysvlang")]
#[derive(Clone)]
pub struct SourceSpan {
    pub file: String,
    pub start_line: u32,
    pub start_column: u32,
    pub end_line: u32,
    pub end_column: u32,
    pub start_offset: u32,
    pub end_offset: u32,
    pub expansion_file: Option<String>,
    pub expansion_line: Option<u32>,
}

#[pymethods]
impl SourceSpan {
    /// Byte length of the span (`0` when empty or unknown).
    #[getter]
    fn byte_len(&self) -> u32 {
        self.end_offset.saturating_sub(self.start_offset)
    }

    fn __str__(&self) -> String {
        format!("{}:{}:{}-{}:{}", self.file, self.start_line, self.start_column, self.end_line, self.end_column)
    }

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

/// Computes the resolved [`SourceSpan`] covering syntax node `id`, or `None` if empty.
pub fn node_span(tree_ix: usize, tree: &Tree, id: NodeId) -> Option<SourceSpan> {
    let mut loc = Locator::default();
    let span = loc.node_span(tree_ix, tree, id);
    span.is_known().then(|| span_from_ir(loc.files(), &span))
}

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
    pub name: String,
    pub file: String,
    pub line: u32,
    pub column: u32,
    pub params: Option<Vec<String>>,
    pub body: String,
}

#[pymethods]
impl MacroDef {
    fn __repr__(&self) -> String {
        format!("MacroDef({:?}, {}:{}:{})", self.name, self.file, self.line, self.column)
    }
}

/// A macro invocation (or `` `undef ``) recorded in source text.
#[pyclass(frozen, get_all, module = "pysvlang")]
#[derive(Clone)]
pub struct MacroUse {
    pub name: String,
    pub file: String,
    pub line: u32,
    pub column: u32,
    pub end_line: Option<u32>,
    pub end_column: Option<u32>,
    pub function_like: bool,
    pub defined: bool,
    pub args: Vec<String>,
}

#[pymethods]
impl MacroUse {
    fn __repr__(&self) -> String {
        format!("MacroUse({:?}, {}:{}:{}, defined={})", self.name, self.file, self.line, self.column, self.defined)
    }
}

/// An inactive conditional compilation branch (`` `ifdef `` / `` `else ``) skipped by the preprocessor.
#[pyclass(frozen, get_all, module = "pysvlang")]
#[derive(Clone)]
pub struct SkippedRange {
    pub file: String,
    pub start_line: u32,
    pub start_column: u32,
    pub end_line: u32,
    pub end_column: u32,
    pub start_offset: u32,
    pub end_offset: u32,
}

#[pymethods]
impl SkippedRange {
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
    pub file: String,
    pub line: u32,
    pub column: u32,
    pub raw_name: String,
    pub target_file: String,
}

#[pymethods]
impl IncludeEdge {
    fn __repr__(&self) -> String {
        format!("IncludeEdge({}:{}:{} -> {:?})", self.file, self.line, self.column, self.raw_name)
    }
}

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
