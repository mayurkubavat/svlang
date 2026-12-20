//! Diagnostics and source location types for `pysvlang`.
//!
//! Exposes [`Diagnostic`] (compiler diagnostics across filelist, preprocessor,
//! parser, and semantic stages) and [`Location`] (1-based line and byte-column
//! source coordinates with macro expansion provenance), along with the
//! [`locate_with`] helper that resolves token indices through a cached
//! [`svlang::Locator`].

use pyo3::prelude::*;
use svlang::{DiagnosticStage, Locator, Severity, Tree};

/// A compiler diagnostic with 1-based source coordinates.
#[pyclass(frozen, get_all, module = "pysvlang")]
#[derive(Clone)]
pub struct Diagnostic {
    /// File path, or the name given to an in-memory source.
    pub file: String,
    /// 1-based line number (`0` when unknown).
    pub line: u32,
    /// 1-based byte column (`0` when reported at a macro expansion).
    pub column: u32,
    /// Pipeline stage: `"filelist"`, `"preprocessor"`, `"parser"`, or `"semantic"`.
    pub stage: &'static str,
    /// Diagnostic severity: `"error"` or `"warning"`.
    pub severity: &'static str,
    /// Human-readable diagnostic message text.
    pub message: String,
}

/// Converts a [`Severity`] into its Python string label.
fn severity_name(s: Severity) -> &'static str {
    match s {
        Severity::Error => "error",
        Severity::Warning => "warning",
    }
}

impl From<svlang::Diagnostic> for Diagnostic {
    fn from(d: svlang::Diagnostic) -> Self {
        let stage = match d.stage {
            DiagnosticStage::FileList => "filelist",
            DiagnosticStage::Preprocessor => "preprocessor",
            DiagnosticStage::Parser => "parser",
            DiagnosticStage::Semantic => "semantic",
        };
        Self {
            file: d.file,
            line: d.line,
            column: d.column,
            stage,
            severity: severity_name(d.severity),
            message: d.message,
        }
    }
}

#[pymethods]
impl Diagnostic {
    /// Formats the diagnostic as `file:line:column: severity: message`.
    fn __str__(&self) -> String {
        format!("{}:{}:{}: {}: {}", self.file, self.line, self.column, self.severity, self.message)
    }

    /// Returns a debugging representation of the diagnostic.
    fn __repr__(&self) -> String {
        format!("Diagnostic({:?})", self.__str__())
    }
}

/// A source position with 1-based line and byte-column coordinates.
///
/// For code produced by a macro expansion, `file`/`line`/`column` point to
/// where the text was written and `expansion_file`/`expansion_line` point to
/// the outermost macro invocation site.
#[pyclass(frozen, get_all, module = "pysvlang")]
#[derive(Clone)]
pub struct Location {
    /// File path where the token or construct was written.
    pub file: String,
    /// 1-based line number within `file` (`0` when unknown).
    pub line: u32,
    /// 1-based byte column within `line` (`0` when unknown).
    pub column: u32,
    /// File path of the outermost macro expansion site, or `None` if not from a macro.
    pub expansion_file: Option<String>,
    /// 1-based line number of the outermost macro expansion site, or `None`.
    pub expansion_line: Option<u32>,
}

#[pymethods]
impl Location {
    /// Formats the location as `file:line:column`.
    pub(crate) fn __str__(&self) -> String {
        format!("{}:{}:{}", self.file, self.line, self.column)
    }

    /// Returns a debugging representation of the location.
    fn __repr__(&self) -> String {
        format!("Location({:?})", self.__str__())
    }
}

/// Resolves token index `tok` in `tree` into a [`Location`] using a cached `locator`.
///
/// Returns `None` when `tok` is out of bounds for `tree.tokens`.
pub fn locate_with(loc: &mut Locator, tree_ix: usize, tree: &Tree, tok: u32) -> Option<Location> {
    if tok as usize >= tree.tokens.len() {
        return None;
    }
    let l = loc.loc(tree_ix, tree, tok);
    let name = |f: u32| loc.files().get(f as usize).cloned().unwrap_or_default();
    Some(Location {
        file: name(l.file),
        line: l.line,
        column: l.column,
        expansion_file: l.expansion.map(|(f, _)| name(f)),
        expansion_line: l.expansion.map(|(_, line)| line),
    })
}
