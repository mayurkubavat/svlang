//! Concrete syntax tree handles for `pysvlang`.
//!
//! Wraps [`SyntaxTree`], [`SyntaxNode`], [`Token`], and [`SyntaxError`] as
//! lightweight handles sharing an `Arc<SharedCompilation>` and a cached
//! [`svlang::Locator`]. Walking a tree copies no source text, and every handle
//! remains valid for as long as Python references it.

use std::sync::Arc;

use pyo3::exceptions::PyValueError;
use pyo3::prelude::*;
use svlang::syntax::Child;
use svlang::{NodeId, Tree};

use crate::compilation::SharedCompilation;
use crate::diagnostics::Location;
use crate::kinds;
use crate::prep;

/// Rejects a syntax kind name that does not exist, so a typo raises instead of
/// silently matching nothing.
fn check_kind(kind: &str) -> PyResult<()> {
    if kinds::SYNTAX_KINDS.contains(&kind) {
        Ok(())
    } else {
        Err(PyValueError::new_err(format!("unknown syntax kind {kind:?} (see pysvlang.SYNTAX_KINDS)")))
    }
}

/// Folds runs of whitespace in `text` to one space and truncates to about `max` characters.
fn short(text: &str, max: usize) -> String {
    let flat = text.split_whitespace().collect::<Vec<_>>().join(" ");
    if flat.chars().count() > max {
        flat.chars().take(max - 3).collect::<String>() + "..."
    } else {
        flat
    }
}

/// A parse error recorded inside a [`SyntaxTree`].
#[pyclass(frozen, get_all, module = "pysvlang")]
pub struct SyntaxError {
    /// Human-readable parse error message.
    pub message: String,
    /// Source location of the offending token, or `None` if unavailable.
    pub location: Option<Location>,
}

#[pymethods]
impl SyntaxError {
    /// Returns a debugging representation of the parse error.
    fn __repr__(&self) -> String {
        match &self.location {
            Some(l) => format!("SyntaxError({:?})", format!("{}: {}", l.__str__(), self.message)),
            None => format!("SyntaxError({:?})", self.message),
        }
    }
}

/// The lossless concrete syntax tree of one compilation unit.
#[pyclass(frozen, module = "pysvlang")]
pub struct SyntaxTree {
    /// Shared compilation state and cached locator.
    pub(crate) shared: Arc<SharedCompilation>,
    /// Index of this tree within `shared.comp.trees()`.
    pub(crate) ix: usize,
}

impl SyntaxTree {
    /// Returns a reference to the underlying [`Tree`].
    fn tree(&self) -> &Tree {
        &self.shared.comp.trees()[self.ix]
    }
}

#[pymethods]
impl SyntaxTree {
    /// The ``SourceFile`` root node.
    #[getter]
    fn root(&self) -> SyntaxNode {
        SyntaxNode { shared: self.shared.clone(), ix: self.ix, id: self.tree().root }
    }

    /// Every file the preprocessor read for this unit, includes too.
    #[getter]
    fn files(&self) -> Vec<String> {
        self.tree().files.iter().map(|p| p.display().to_string()).collect()
    }

    /// Parse errors, in token order.
    #[getter]
    fn errors(&self) -> Vec<SyntaxError> {
        let t = self.tree();
        let locs = self.shared.locate_many(self.ix, t.errors.iter().map(|e| e.token));
        t.errors.iter().zip(locs).map(|(e, location)| SyntaxError { message: e.message.clone(), location }).collect()
    }

    /// True for a tree pulled in from a ``-v``/``-y`` library.
    #[getter]
    fn is_library(&self) -> bool {
        self.tree().library
    }

    /// `` `define `` macro definitions encountered while preprocessing this unit.
    #[getter]
    fn macro_defs(&self) -> Vec<prep::MacroDef> {
        prep::macro_defs_of(self.tree())
    }

    /// Macro invocations (and `` `undef ``) encountered in source text.
    #[getter]
    fn macro_uses(&self) -> Vec<prep::MacroUse> {
        prep::macro_uses_of(self.tree())
    }

    /// Inactive conditional compilation branches (`` `ifdef `` / `` `else ``) skipped.
    #[getter]
    fn skipped_ranges(&self) -> Vec<prep::SkippedRange> {
        prep::skipped_ranges_of(self.tree())
    }

    /// Resolved `` `include `` edges encountered while preprocessing this unit.
    #[getter]
    fn includes(&self) -> Vec<prep::IncludeEdge> {
        prep::includes_of(self.tree())
    }

    /// Every node in preorder.
    fn preorder(&self) -> Vec<SyntaxNode> {
        self.tree()
            .preorder()
            .into_iter()
            .map(|id| SyntaxNode { shared: self.shared.clone(), ix: self.ix, id })
            .collect()
    }

    /// Every token, in order (trivia is attached to the token after it).
    fn tokens(&self) -> Vec<Token> {
        (0..self.tree().tokens.len() as u32)
            .map(|t| Token { shared: self.shared.clone(), ix: self.ix, tok: t })
            .collect()
    }

    /// The text of file ``index`` (see ``files``) rebuilt from the tree's leaves.
    #[pyo3(signature = (index = 0))]
    fn file_text(&self, index: u32) -> PyResult<String> {
        if index as usize >= self.tree().sources.len() {
            return Err(PyValueError::new_err(format!("no file {index} in this tree")));
        }
        Ok(self.tree().file_text(index))
    }

    /// An indented dump of the tree, for debugging.
    fn dump(&self) -> String {
        self.tree().debug_dump()
    }

    /// Number of syntax nodes in this tree.
    fn __len__(&self) -> usize {
        self.tree().nodes.len()
    }

    /// Returns a debugging representation of the syntax tree.
    fn __repr__(&self) -> String {
        let t = self.tree();
        let file = t.files.first().map(|p| p.display().to_string()).unwrap_or_default();
        format!("SyntaxTree({file:?}, nodes={}, errors={})", t.nodes.len(), t.errors.len())
    }
}

/// A node of a syntax tree. ``kind`` names the IEEE 1800 construct, such as
/// ``"ModuleDecl"``; ``pysvlang.SYNTAX_KINDS`` lists them all.
#[pyclass(frozen, module = "pysvlang")]
pub struct SyntaxNode {
    /// Shared compilation state and cached locator.
    shared: Arc<SharedCompilation>,
    /// Index of the owning tree within `shared.comp.trees()`.
    ix: usize,
    /// Stable node identifier within the owning tree.
    id: NodeId,
}

impl SyntaxNode {
    /// Returns a reference to the owning [`Tree`].
    fn tree(&self) -> &Tree {
        &self.shared.comp.trees()[self.ix]
    }

    /// Constructs a sibling or descendant handle within the same tree.
    fn node(&self, id: NodeId) -> SyntaxNode {
        SyntaxNode { shared: self.shared.clone(), ix: self.ix, id }
    }

    /// Formats the `SyntaxKind` name of node `id`.
    fn kind_name(&self, id: NodeId) -> String {
        format!("{:?}", self.tree().kind(id))
    }
}

#[pymethods]
impl SyntaxNode {
    /// The syntax kind, such as ``"ModuleDecl"``.
    #[getter]
    fn kind(&self) -> String {
        self.kind_name(self.id)
    }

    /// The node's index in its tree (stable for the tree's lifetime).
    #[getter]
    fn id(&self) -> u32 {
        self.id.0
    }

    /// The tree this node belongs to.
    #[getter(tree)]
    fn get_tree(&self) -> SyntaxTree {
        SyntaxTree { shared: self.shared.clone(), ix: self.ix }
    }

    /// Sub-nodes and tokens, in source order.
    #[getter]
    fn children(&self, py: Python<'_>) -> PyResult<Vec<Py<PyAny>>> {
        let mut out = Vec::new();
        for c in &self.tree().node(self.id).children {
            out.push(match *c {
                Child::Node(n) => Py::new(py, self.node(n))?.into_any(),
                Child::Token(t) => Py::new(py, Token { shared: self.shared.clone(), ix: self.ix, tok: t })?.into_any(),
            });
        }
        Ok(out)
    }

    /// Sub-nodes only, in source order.
    #[getter]
    fn child_nodes(&self) -> Vec<SyntaxNode> {
        self.tree().children(self.id).map(|n| self.node(n)).collect()
    }

    /// Every token under this node, in order.
    #[getter]
    fn tokens(&self) -> Vec<Token> {
        self.tree()
            .token_range(self.id)
            .into_iter()
            .map(|t| Token { shared: self.shared.clone(), ix: self.ix, tok: t })
            .collect()
    }

    /// The node's text as written, comments and whitespace included.
    #[getter]
    fn text(&self) -> String {
        self.tree().text(self.id)
    }

    /// The node's tokens joined without trivia.
    #[getter]
    fn bare_text(&self) -> String {
        self.tree().bare_text(self.id)
    }

    /// Where the node's first token is, or ``None`` for an empty node.
    #[getter]
    fn location(&self) -> Option<Location> {
        let (first, _) = self.tree().token_bounds(self.id)?;
        self.shared.locate(self.ix, first)
    }

    /// Inclusive start and exclusive end span (lines, columns, byte offsets) covering this node.
    #[getter]
    fn span(&self) -> Option<prep::SourceSpan> {
        self.shared.node_span(self.ix, self.id)
    }

    /// The first direct sub-node of the given kind, or ``None``.
    fn child(&self, kind: &str) -> PyResult<Option<SyntaxNode>> {
        check_kind(kind)?;
        Ok(self.tree().children(self.id).find(|&n| self.kind_name(n) == kind).map(|n| self.node(n)))
    }

    /// This node and everything below it, in preorder.
    fn walk(&self) -> Vec<SyntaxNode> {
        self.tree().subtree(self.id).into_iter().map(|n| self.node(n)).collect()
    }

    /// Every node of the given kind in this subtree (this node included), in preorder.
    fn find_all(&self, kind: &str) -> PyResult<Vec<SyntaxNode>> {
        check_kind(kind)?;
        Ok(self
            .tree()
            .subtree(self.id)
            .into_iter()
            .filter(|&n| self.kind_name(n) == kind)
            .map(|n| self.node(n))
            .collect())
    }

    /// Structural handle identity comparison within the same compilation and tree.
    fn __eq__(&self, other: &Self) -> bool {
        Arc::ptr_eq(&self.shared, &other.shared) && self.ix == other.ix && self.id == other.id
    }

    /// Hash consistent with [`SyntaxNode::__eq__`].
    fn __hash__(&self) -> u64 {
        (Arc::as_ptr(&self.shared) as u64) ^ ((self.ix as u64) << 32) ^ self.id.0 as u64
    }

    /// Returns a debugging representation of the syntax node.
    fn __repr__(&self) -> String {
        format!("SyntaxNode({}, {:?})", self.kind(), short(&self.text(), 40))
    }
}

/// A token: the leaves of a syntax tree.
#[pyclass(frozen, module = "pysvlang")]
pub struct Token {
    /// Shared compilation state and cached locator.
    shared: Arc<SharedCompilation>,
    /// Index of the owning tree within `shared.comp.trees()`.
    ix: usize,
    /// Zero-based token index within the owning tree.
    tok: u32,
}

impl Token {
    /// Returns a reference to the owning [`Tree`].
    fn tree(&self) -> &Tree {
        &self.shared.comp.trees()[self.ix]
    }
}

#[pymethods]
impl Token {
    /// The lexer kind, such as ``"Identifier"`` or ``"Keyword"``; ``pysvlang.TOKEN_KINDS`` lists them all.
    #[getter]
    fn kind(&self) -> String {
        format!("{:?}", self.tree().tokens[self.tok as usize].kind)
    }

    /// The token text.
    #[getter]
    fn text(&self) -> String {
        self.tree().tokens[self.tok as usize].text.to_string()
    }

    /// Whitespace, comments and directives written just before the token.
    #[getter]
    fn leading_trivia(&self) -> String {
        self.tree().trivia(self.tok).to_owned()
    }

    /// True when a macro expansion produced the token.
    #[getter]
    #[allow(clippy::wrong_self_convention)]
    fn from_macro(&self) -> bool {
        self.tree().tokens[self.tok as usize].from_macro
    }

    /// The token's index in its tree.
    #[getter]
    fn index(&self) -> u32 {
        self.tok
    }

    /// Source position of this token, or ``None`` if unavailable.
    #[getter]
    fn location(&self) -> Option<Location> {
        self.shared.locate(self.ix, self.tok)
    }

    /// Structural handle identity comparison within the same compilation and tree.
    fn __eq__(&self, other: &Self) -> bool {
        Arc::ptr_eq(&self.shared, &other.shared) && self.ix == other.ix && self.tok == other.tok
    }

    /// Hash consistent with [`Token::__eq__`].
    fn __hash__(&self) -> u64 {
        (Arc::as_ptr(&self.shared) as u64) ^ ((self.ix as u64) << 32) ^ ((self.tok as u64) << 1) ^ 1
    }

    /// Returns a debugging representation of the token.
    fn __repr__(&self) -> String {
        format!("Token({}, {:?})", self.kind(), self.text())
    }
}
