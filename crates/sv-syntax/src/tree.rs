//! The tree: a flat token array and a node arena. Every token produced by
//! the preprocessor is a leaf exactly once, in order. A token read from a
//! file carries the source text between it and the previous token of that
//! file (whitespace, comments, directives, macro uses) as leading trivia,
//! so each file is given back byte for byte; tokens a macro produced have
//! no trivia of their own.

use std::path::PathBuf;
use std::sync::Arc;

use sv_lexer::Kind;
use sv_preprocessor::Origin;

use crate::SyntaxKind;

/// A leaf of the tree: one preprocessed token with where it came from.
#[derive(Clone, Debug)]
pub struct Token {
    /// Lexer kind.
    pub kind: Kind,
    /// The token's text.
    pub text: Arc<str>,
    /// Where it is (see `sv_preprocessor::PpToken::origin`).
    pub origin: Origin,
    /// Made by a macro expansion (or `__FILE__`/`__LINE__`).
    pub from_macro: bool,
    /// Start of the leading trivia in the token's file; the trivia ends at
    /// `origin.offset`. Equal to it when there is none.
    pub trivia_start: u32,
    /// Where the text was written (in a `define body or macro argument for
    /// expanded tokens); see `sv_preprocessor::PpToken::written`.
    pub written: sv_preprocessor::Origin,
    /// Trivia came before it, also inside a macro expansion.
    pub space_before: bool,
    /// Put here as a macro argument (see `sv_preprocessor::PpToken::from_arg`).
    pub from_arg: bool,
}

/// Index of a node in [`Tree::nodes`].
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub struct NodeId(pub u32);

/// A child of a node: a sub-node or a token (index into [`Tree::tokens`]).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Child {
    /// A sub-node.
    Node(NodeId),
    /// A token, by index into [`Tree::tokens`].
    Token(u32),
}

/// An interior node: a kind and its children in source order.
#[derive(Clone, Debug)]
pub struct Node {
    /// What the node is.
    pub kind: SyntaxKind,
    /// Tokens and sub-nodes, in source order.
    pub children: Vec<Child>,
}

/// A parse error. The parser recovers and keeps going, so a tree with errors
/// is still complete (unplaced tokens go into [`SyntaxKind::Error`] nodes).
#[derive(Clone, Debug)]
pub struct SyntaxError {
    /// Index of the token where the error was found (may equal the token
    /// count for the end of input).
    pub token: u32,
    /// What was expected or found.
    pub message: String,
}

/// A parsed input: one file with what it includes (`parse_file`,
/// `parse_files`) or several files as one unit (`parse_unit`). Holds the
/// tokens, nodes, the files they came from and the diagnostics found.
pub struct Tree {
    /// Every preprocessed token, in order; each is a leaf exactly once.
    pub tokens: Vec<Token>,
    /// Node arena, indexed by [`NodeId`].
    pub nodes: Vec<Node>,
    /// The [`SyntaxKind::SourceFile`] node.
    pub root: NodeId,
    /// Every file read, indexed by `Origin::file`.
    pub files: Vec<PathBuf>,
    /// The text of each file in `files`, as read.
    pub sources: Vec<Arc<str>>,
    /// Parse errors, in token order.
    pub errors: Vec<SyntaxError>,
    /// Preprocessor errors.
    pub pp_diagnostics: Vec<sv_preprocessor::Diagnostic>,
    /// Macros used in the source text, in order (see `sv_preprocessor::Output`).
    pub macro_uses: Vec<sv_preprocessor::MacroUse>,
    /// Macro definitions (`define) encountered in source text, in order.
    pub macro_defs: Vec<sv_preprocessor::MacroDef>,
    /// Resolved `include directive edges, in order.
    pub includes: Vec<sv_preprocessor::IncludeEdge>,
    /// Conditional compilation directive events (`ifdef, `ifndef, `elsif, `else, `endif).
    pub conditionals: Vec<sv_preprocessor::CondEvent>,
    /// Conditional branches not taken: (file, start, end) byte ranges.
    pub skipped: Vec<(u32, u32, u32)>,
    /// `timescale units by token index (see `sv_preprocessor::Output`).
    pub timescales: Vec<(u32, i32)>,
    /// Active `` `timescale `` `(unit, precision)` pairs by token index (`None` when unset or after `` `resetall ``).
    pub timescale_specs: Vec<(u32, Option<(i32, i32)>)>,
    /// Active `` `default_nettype `` value by token index.
    pub default_nettypes: Vec<(u32, Arc<str>)>,
    /// Recorded `` `line `` directives `(tok_idx, line_number, filename, level)`.
    pub line_directives: Vec<(u32, u32, Arc<str>, u8)>,
    /// `` `celldefine `` / `` `endcelldefine `` state transitions by token index.
    pub celldefines: Vec<(u32, bool)>,
    /// The files read as compilation inputs (not included), in order.
    pub mains: Vec<u32>,
    /// IEEE 1735-2014 protected envelopes encountered during preprocessing, with token spans and
    /// evaluated rights for zero-leak diagnostic redaction.
    pub protected_regions: Vec<sv_preprocessor::ProtectEnvelopeInfo>,
    /// When `true`, this tree was compiled as an isolated per-file compilation unit
    /// (`-sfcu` / `--separate-units`), so its `$unit` declarations are isolated from
    /// other trees in the compilation.
    pub isolated_unit: bool,
    /// Read from a library (`-v` file or `-y` directory) to resolve an
    /// instance, not given as a source: its modules are never tops and
    /// linters report nothing in it.
    pub library: bool,
    /// Optional IEEE 1800-2023 §33 logical library name (`None` means default `"work"`).
    pub library_name: Option<String>,
    /// Per node: its first token and token count when its tokens are one
    /// contiguous run (always, for trees the parser builds); `None` makes
    /// `token_range` walk the node instead.
    pub(crate) spans: Vec<Option<(u32, u32)>>,
    /// [`Tree::preorder`], computed on first use.
    pub(crate) preorder_cache: std::sync::OnceLock<Preorder>,
    /// [`Tree::parents`], computed on first use.
    pub(crate) parents_cache: std::sync::OnceLock<Vec<u32>>,
    /// [`Tree::line_starts`], computed on first use.
    pub(crate) line_starts_cache: std::sync::OnceLock<Vec<Vec<u32>>>,
}

impl Tree {
    /// Byte offset of each line start in `sources[file]` (the first is 0).
    /// Computed once per tree, so turning many positions into lines stays
    /// cheap however many locators ask.
    pub fn line_starts(&self, file: usize) -> &[u32] {
        let all = self.line_starts_cache.get_or_init(|| {
            self.sources
                .iter()
                .map(|src| {
                    std::iter::once(0)
                        .chain(src.bytes().enumerate().filter(|&(_, b)| b == b'\n').map(|(i, _)| i as u32 + 1))
                        .collect()
                })
                .collect()
        });
        all.get(file).map_or(&[0][..], Vec::as_slice)
    }

    /// Returns the [`sv_preprocessor::ProtectEnvelopeInfo`] enclosing `tok_idx`, if any.
    pub fn protected_region_for_token(&self, tok_idx: u32) -> Option<&sv_preprocessor::ProtectEnvelopeInfo> {
        self.protected_regions.iter().find(|r| r.contains_token(tok_idx))
    }

    /// Whether `node` begins inside an active `` `celldefine `` region (IEEE 1800-2023 §22.10).
    pub fn is_in_celldefine(&self, node: NodeId) -> bool {
        let Some((lo, _)) = self.token_bounds(node) else {
            return false;
        };
        let mut active = false;
        for &(tok_idx, state) in &self.celldefines {
            if tok_idx <= lo {
                active = state;
            } else {
                break;
            }
        }
        active
    }

    /// The node `id`.
    pub fn node(&self, id: NodeId) -> &Node {
        &self.nodes[id.0 as usize]
    }

    /// The kind of node `id`.
    pub fn kind(&self, id: NodeId) -> SyntaxKind {
        self.node(id).kind
    }

    /// The sub-nodes of `id` (tokens skipped), in order.
    pub fn children(&self, id: NodeId) -> impl Iterator<Item = NodeId> + '_ {
        self.node(id).children.iter().filter_map(|c| match c {
            Child::Node(n) => Some(*n),
            Child::Token(_) => None,
        })
    }

    /// The first sub-node of `id` of kind `kind`.
    pub fn child(&self, id: NodeId, kind: SyntaxKind) -> Option<NodeId> {
        self.children(id).find(|&c| self.kind(c) == kind)
    }

    /// Parent node index for every node in [`Self::nodes`], computed once on
    /// first use. The root (and any unreachable node) holds `u32::MAX`.
    pub fn parents(&self) -> &[u32] {
        self.parents_cache.get_or_init(|| {
            let mut parents = vec![u32::MAX; self.nodes.len()];
            for &n in &self.preorder_index().order {
                for c in self.children(n) {
                    if let Some(slot) = parents.get_mut(c.0 as usize) {
                        *slot = n.0;
                    }
                }
            }
            parents
        })
    }

    /// Direct parent of `id`, or `None` for the root (or an unreachable node).
    pub fn parent(&self, id: NodeId) -> Option<NodeId> {
        self.parents().get(id.0 as usize).copied().filter(|&p| p != u32::MAX).map(NodeId)
    }

    /// Direct token leaves owned immediately by `id` (sub-nodes skipped), in
    /// source order.
    pub fn own_tokens(&self, id: NodeId) -> impl Iterator<Item = &Token> + '_ {
        self.node(id).children.iter().filter_map(|c| match *c {
            Child::Token(t) => Some(&self.tokens[t as usize]),
            Child::Node(_) => None,
        })
    }

    /// Text slices of the direct token leaves owned immediately by `id`
    /// (sub-nodes skipped), in source order.
    pub fn own_token_texts(&self, id: NodeId) -> impl Iterator<Item = &str> + '_ {
        self.own_tokens(id).map(|t| &*t.text)
    }

    /// Declared name of `id` (the trivia-free text of its first [`SyntaxKind::Name`]
    /// child), if present.
    pub fn decl_name(&self, id: NodeId) -> Option<String> {
        self.child(id, SyntaxKind::Name).map(|c| self.bare_text(c))
    }

    /// Token indices under a node, in order.
    pub fn token_range(&self, id: NodeId) -> Vec<u32> {
        if let Some(&Some((first, len))) = self.spans.get(id.0 as usize) {
            return (first..first + len).collect();
        }
        let mut out = Vec::new();
        self.collect(id, &mut out);
        out
    }

    /// Whether the node's tokens are known to be one contiguous run.
    pub fn spans_known(&self, id: NodeId) -> bool {
        matches!(self.spans.get(id.0 as usize), Some(Some(_)))
    }

    /// The node's first and last token, without collecting the rest.
    pub fn token_bounds(&self, id: NodeId) -> Option<(u32, u32)> {
        if let Some(&Some((first, len))) = self.spans.get(id.0 as usize) {
            return (len > 0).then(|| (first, first + len - 1));
        }
        let r = self.token_range(id);
        Some((*r.first()?, *r.last()?))
    }

    /// Fills `spans`, children before parents.
    pub(crate) fn compute_spans(&mut self) {
        // (first, len) or None per node; unreached nodes stay None.
        let mut spans: Vec<Option<(u32, u32)>> = vec![None; self.nodes.len()];
        let mut done = vec![false; self.nodes.len()];
        let mut stack = vec![(self.root, false)];
        while let Some((n, expanded)) = stack.pop() {
            let i = n.0 as usize;
            if done[i] {
                continue;
            }
            if !expanded {
                stack.push((n, true));
                for c in &self.nodes[i].children {
                    if let Child::Node(k) = *c {
                        if !done[k.0 as usize] {
                            stack.push((k, false));
                        }
                    }
                }
                continue;
            }
            // All children are done: chain their runs.
            let mut run: Option<(u32, u32)> = None;
            let mut ok = true;
            for c in &self.nodes[i].children {
                let part = match *c {
                    Child::Token(t) => Some((t, 1)),
                    Child::Node(k) => match spans[k.0 as usize] {
                        Some(sp) => Some(sp),
                        None if self.empty(k) => None,
                        None => {
                            ok = false;
                            break;
                        }
                    },
                };
                let Some((f, l)) = part else { continue };
                if l == 0 {
                    continue;
                }
                run = match run {
                    None => Some((f, l)),
                    Some((rf, rl)) if rf + rl == f => Some((rf, rl + l)),
                    Some(_) => {
                        ok = false;
                        break;
                    }
                };
            }
            spans[i] = if ok { Some(run.unwrap_or((0, 0))) } else { None };
            done[i] = true;
        }
        self.spans = spans;
    }

    /// A node with no tokens at all.
    fn empty(&self, id: NodeId) -> bool {
        self.node(id).children.iter().all(|c| match *c {
            Child::Token(_) => false,
            Child::Node(k) => self.empty(k),
        })
    }

    fn collect(&self, id: NodeId, out: &mut Vec<u32>) {
        for c in &self.node(id).children {
            match *c {
                Child::Token(t) => out.push(t),
                Child::Node(n) => self.collect(n, out),
            }
        }
    }

    /// The node's tokens joined without trivia: `uvm_object::print`.
    pub fn bare_text(&self, id: NodeId) -> String {
        if let Some(&Some((first, len))) = self.spans.get(id.0 as usize) {
            let toks = &self.tokens[first as usize..(first + len) as usize];
            if let [t] = toks {
                return t.text.to_string();
            }
            let mut s = String::with_capacity(toks.iter().map(|t| t.text.len()).sum());
            for t in toks {
                s.push_str(&t.text);
            }
            return s;
        }
        self.token_range(id).iter().map(|&t| &*self.tokens[t as usize].text).collect()
    }

    /// The leading trivia of token `t` (whitespace, comments, directives and macro
    /// uses written before it); empty for tokens a macro produced.
    pub fn trivia(&self, t: u32) -> &str {
        let tok = &self.tokens[t as usize];
        &self.sources[tok.origin.file as usize][tok.trivia_start as usize..tok.origin.offset as usize]
    }

    /// The node's text as written, trivia included, for tokens of one file.
    pub fn text(&self, id: NodeId) -> String {
        let mut s = String::new();
        for t in self.token_range(id) {
            let tok = &self.tokens[t as usize];
            if !tok.from_macro {
                s.push_str(self.trivia(t));
                s.push_str(&tok.text);
            }
        }
        s
    }

    /// Rebuilds file `file` from the tree's leaves alone.
    pub fn file_text(&self, file: u32) -> String {
        let src = &self.sources[file as usize];
        let mut s = String::with_capacity(src.len());
        let mut end = 0usize;
        self.walk_tokens(self.root, &mut |t| {
            let tok = &self.tokens[t as usize];
            if tok.origin.file == file && !tok.from_macro {
                s.push_str(self.trivia(t));
                s.push_str(&tok.text);
                end = tok.origin.offset as usize + tok.text.len();
            }
        });
        s.push_str(&src[end..]);
        s
    }

    fn walk_tokens(&self, id: NodeId, f: &mut impl FnMut(u32)) {
        for c in &self.node(id).children {
            match *c {
                Child::Token(t) => f(t),
                Child::Node(n) => self.walk_tokens(n, f),
            }
        }
    }

    /// Pre-order walk of the nodes.
    pub fn preorder(&self) -> Vec<NodeId> {
        self.preorder_index().order.clone()
    }

    /// `n` and every node under it, in pre-order.
    pub fn subtree(&self, n: NodeId) -> Vec<NodeId> {
        self.subtree_slice(n).map_or_else(|| self.walk_preorder(n), <[NodeId]>::to_vec)
    }

    /// [`Self::subtree`] as a slice of the tree's pre-order (`None` for a
    /// node the root does not reach).
    pub fn subtree_slice(&self, n: NodeId) -> Option<&[NodeId]> {
        let p = self.preorder_index();
        let (&a, &e) = (p.pos.get(n.0 as usize)?, p.end.get(n.0 as usize)?);
        (a != u32::MAX).then(|| &p.order[a as usize..e as usize])
    }

    fn preorder_index(&self) -> &Preorder {
        self.preorder_cache.get_or_init(|| {
            let order = self.walk_preorder(self.root);
            let mut pos = vec![u32::MAX; self.nodes.len()];
            for (i, n) in order.iter().enumerate() {
                if let Some(p) = pos.get_mut(n.0 as usize) {
                    *p = i as u32;
                }
            }
            // A subtree is the run from its node to past its last descendant.
            let mut end = vec![0u32; self.nodes.len()];
            for (i, n) in order.iter().enumerate().rev() {
                let mut e = i as u32 + 1;
                for c in self.children(*n) {
                    if let Some(&ce) = end.get(c.0 as usize) {
                        e = e.max(ce);
                    }
                }
                if let Some(x) = end.get_mut(n.0 as usize) {
                    *x = e;
                }
            }
            Preorder { order, pos, end }
        })
    }

    fn walk_preorder(&self, from: NodeId) -> Vec<NodeId> {
        let mut out = Vec::new();
        let mut stack = vec![from];
        while let Some(n) = stack.pop() {
            out.push(n);
            stack.extend(self.node(n).children.iter().rev().filter_map(|c| match c {
                Child::Node(k) => Some(*k),
                Child::Token(_) => None,
            }));
        }
        out
    }

    /// An indented dump of the tree, for tests and debugging.
    pub fn debug_dump(&self) -> String {
        let mut s = String::new();
        self.dump(self.root, 0, &mut s);
        s
    }

    fn dump(&self, id: NodeId, depth: usize, s: &mut String) {
        use std::fmt::Write;
        let _ = writeln!(s, "{}{:?}", "  ".repeat(depth), self.kind(id));
        for c in &self.node(id).children {
            match *c {
                Child::Node(n) => self.dump(n, depth + 1, s),
                Child::Token(t) => {
                    let _ = writeln!(s, "{}{:?}", "  ".repeat(depth + 1), &*self.tokens[t as usize].text);
                }
            }
        }
    }
}

/// Converts preprocessor tokens, filling in leading trivia per file.
pub(crate) fn tokens_from(out: &sv_preprocessor::Output) -> Vec<Token> {
    let mut last_end = vec![0u32; out.sources.len()];
    out.tokens
        .iter()
        .map(|t| {
            let mut trivia_start = t.origin.offset;
            if !t.from_macro {
                let f = t.origin.file as usize;
                trivia_start = last_end[f].min(t.origin.offset);
                last_end[f] = t.origin.offset + t.text.len() as u32;
            }
            Token {
                kind: t.kind,
                text: t.text.clone(),
                origin: t.origin,
                from_macro: t.from_macro,
                trivia_start,
                written: t.written,
                space_before: t.space_before,
                from_arg: t.from_arg,
            }
        })
        .collect()
}

/// The tree's pre-order and where each node's subtree runs in it.
#[derive(Debug, Clone, Default)]
pub(crate) struct Preorder {
    order: Vec<NodeId>,
    pos: Vec<u32>,
    end: Vec<u32>,
}

#[cfg(test)]
mod tests {
    use crate::{parse_source, SyntaxKind};

    #[test]
    fn tree_cst_helpers_parents_own_tokens_and_decl_name() {
        let tree = parse_source("module top; logic a; endmodule\n", "t.sv", Default::default());
        assert!(tree.errors.is_empty());
        assert_eq!(tree.parent(tree.root), None);
        let module = tree.child(tree.root, SyntaxKind::ModuleDecl).expect("module node");
        assert_eq!(tree.parent(module), Some(tree.root));
        assert_eq!(tree.parents()[module.0 as usize], tree.root.0);
        assert_eq!(tree.decl_name(module).as_deref(), Some("top"));
        let own: Vec<&str> = tree.own_token_texts(module).collect();
        assert!(own.contains(&"module") && own.contains(&"endmodule"), "{own:?}");
        assert_eq!(tree.own_tokens(module).count(), own.len());
    }
}
