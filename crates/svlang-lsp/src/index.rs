//! Per-file index: the declarations a file holds (with their scopes, types
//! and doc comments) and every identifier it uses, built from the sv-syntax
//! tree. Includes are not followed: each file is indexed on its own, so an
//! included class file holds its own symbols and positions stay in it.

use std::collections::HashMap;
use std::path::{Path, PathBuf};

use svlang::syntax::{Child, NodeId, SyntaxKind as K, TokenKind, Tree};

use crate::text::LineIndex;

/// Classification of an indexed SystemVerilog/UVM symbol.
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum SymKind {
    Module,
    Interface,
    Program,
    Package,
    Checker,
    Class,
    Function,
    Task,
    Typedef,
    EnumMember,
    Constraint,
    Covergroup,
    Property,
    Sequence,
    Clocking,
    Parameter,
    Variable,
    Port,
    Instance,
    Modport,
    Genvar,
    Macro,
}

impl SymKind {
    /// Holds members other files can reach by name (`pkg::x`, `obj.x`).
    pub fn is_scope(self) -> bool {
        matches!(
            self,
            SymKind::Module
                | SymKind::Interface
                | SymKind::Program
                | SymKind::Package
                | SymKind::Checker
                | SymKind::Class
        )
    }

    /// Returns `true` when this symbol kind denotes a type declaration.
    pub fn is_type(self) -> bool {
        matches!(
            self,
            SymKind::Module
                | SymKind::Interface
                | SymKind::Program
                | SymKind::Package
                | SymKind::Class
                | SymKind::Typedef
                | SymKind::Checker
        )
    }

    /// Human-readable lowercase keyword label for hover and diagnostics.
    pub fn label(self) -> &'static str {
        match self {
            SymKind::Module => "module",
            SymKind::Interface => "interface",
            SymKind::Program => "program",
            SymKind::Package => "package",
            SymKind::Checker => "checker",
            SymKind::Class => "class",
            SymKind::Function => "function",
            SymKind::Task => "task",
            SymKind::Typedef => "typedef",
            SymKind::EnumMember => "enum value",
            SymKind::Constraint => "constraint",
            SymKind::Covergroup => "covergroup",
            SymKind::Property => "property",
            SymKind::Sequence => "sequence",
            SymKind::Clocking => "clocking",
            SymKind::Parameter => "parameter",
            SymKind::Variable => "variable",
            SymKind::Port => "port",
            SymKind::Instance => "instance",
            SymKind::Modport => "modport",
            SymKind::Genvar => "genvar",
            SymKind::Macro => "macro",
        }
    }
}

/// One declaration indexed inside a [`FileIndex`].
#[derive(Clone, Debug)]
pub struct Symbol {
    pub name: String,
    pub kind: SymKind,
    /// Byte range of the whole declaration.
    pub start: u32,
    pub end: u32,
    /// Byte range of the name.
    pub sel_start: u32,
    pub sel_end: u32,
    pub parent: Option<u32>,
    /// The declaration's first line(s), whitespace collapsed.
    pub detail: String,
    /// Variables, ports, parameters, instances: the declared type's name;
    /// classes: the base class; functions: the return type.
    pub type_name: Option<String>,
    /// Optional `pkg::` / `Scope::` qualifier preceding `type_name`.
    pub type_scope: Option<String>,
    /// True when `kind == SymKind::Class` and declared as `interface class`.
    pub is_interface_class: bool,
    /// Additional `extends` bases for `interface class` multi-inheritance.
    pub extra_bases: Vec<String>,
    /// Interface classes listed in a `class ... implements ...` clause.
    pub implements: Vec<String>,
    /// `function void C::f()` written outside its class: `C`.
    pub scope_class: Option<String>,
    /// Inside a function, task or block body (or a method's port list).
    pub local: bool,
    /// The comment right above the declaration, or after it on its line.
    pub doc: String,
}

/// Recorded macro call site and its preprocessed expansion text.
#[derive(Clone, Debug)]
pub struct MacroExpansion {
    pub name: String,
    pub start: u32,
    pub end: u32,
    pub call_text: String,
    pub expanded: String,
}

/// Recorded SystemVerilog `bind` directive targeting a module or hierarchical instance.
#[derive(Clone, Debug)]
pub struct BindInfo {
    /// Target module or hierarchical instance path segments (`["axi_fifo"]` or `["tb_top", "u_dut", "u_fifo"]`).
    pub target_chain: Vec<String>,
    pub bound_type: String,
    pub bound_scope: Option<String>,
    pub inst_name: String,
    pub start: u32,
    pub end: u32,
}

/// Per-file CST symbol, import, include, macro-expansion, and `bind` index.
#[derive(Debug, Default)]
pub struct FileIndex {
    pub path: PathBuf,
    pub text: String,
    pub lines: LineIndex,
    pub symbols: Vec<Symbol>,
    /// Identifier -> byte offsets of its uses (macros as `` `name``).
    pub idents: HashMap<String, Vec<u32>>,
    /// Names of packages imported with `import p::*` or `import p::x` outside classes.
    pub imports: Vec<String>,
    /// Scoped imports `(enclosing_symbol, pkg_name, optional_item_name)`.
    pub scoped_imports: Vec<(Option<u32>, String, Option<String>)>,
    /// `` `include "file.svh" `` directives with innermost enclosing scope index.
    pub includes: Vec<(Option<u32>, String)>,
    /// Compiler-backed preprocessor macro expansions for hover preview.
    pub macro_expansions: Vec<MacroExpansion>,
    /// `bind <target> <checker/module> <inst>(...)` directives in this file.
    pub binds: Vec<BindInfo>,
}

impl FileIndex {
    /// Indexes `text` for `path` in fast standalone mode (`max_include_depth: 1`,
    /// no external `` `include `` files followed).
    #[cfg(test)]
    pub fn build(path: &Path, text: String) -> FileIndex {
        // max_include_depth 1: the file alone, no `include followed.
        let opts = svlang::syntax::Options { max_include_depth: 1, ..Default::default() };
        Self::build_with_options(path, text, opts)
    }

    /// Indexes `text` for `path` using the supplied preprocessor [`svlang::syntax::Options`].
    ///
    /// When `opts` enables include resolution (`max_include_depth != 1`), macros and
    /// conditional directives from `` `include ``d headers (including unsaved editor
    /// buffers via `sv_preprocessor::overlay`) take effect while declarations owned by
    /// included files (`origin.file != 0`) remain excluded from this file's own symbol table.
    pub fn build_with_options(path: &Path, text: String, opts: svlang::syntax::Options) -> FileIndex {
        let tree = svlang::syntax::parse_source(&text, &path.to_string_lossy(), opts);
        let mut b = Builder {
            tree: &tree,
            text: &text,
            syms: Vec::new(),
            imports: Vec::new(),
            scoped_imports: Vec::new(),
            binds: Vec::new(),
        };
        b.walk(tree.root, None, false);
        let mut idents: HashMap<String, Vec<u32>> = HashMap::new();
        let mut macro_toks_by_off: HashMap<u32, Vec<&svlang::syntax::Token>> = HashMap::new();
        for t in &tree.tokens {
            if t.origin.file != 0 {
                continue;
            }
            if t.from_macro {
                macro_toks_by_off.entry(t.origin.offset).or_default().push(t);
                continue;
            }
            if matches!(t.kind, TokenKind::Identifier | TokenKind::EscapedIdentifier) {
                idents.entry(t.text.to_string()).or_default().push(t.origin.offset);
            }
        }
        let mut macro_expansions = Vec::new();
        for m in &tree.macro_uses {
            if m.origin.file == 0 {
                idents.entry(format!("`{}", m.name)).or_default().push(m.origin.offset);
                let start = m.origin.offset;
                let end = m
                    .call_end_origin
                    .filter(|o| o.file == 0 && o.offset >= start)
                    .map(|o| o.offset)
                    .unwrap_or_else(|| start + 1 + m.name.len() as u32);
                let call_text = text
                    .get((start as usize).min(text.len())..(end as usize).min(text.len()))
                    .unwrap_or("")
                    .trim()
                    .to_string();
                let expanded =
                    macro_toks_by_off.get(&start).map(|toks| format_expanded_macro(toks)).unwrap_or_default();
                macro_expansions.push(MacroExpansion { name: m.name.to_string(), start, end, call_text, expanded });
            }
        }
        let Builder { mut syms, imports, scoped_imports, binds, .. } = b;
        let includes = include_directives(&text, &syms);
        macro_defs(&text, &mut syms, &mut idents);
        FileIndex {
            path: path.to_path_buf(),
            lines: LineIndex::new(&text),
            text,
            symbols: syms,
            idents,
            imports,
            scoped_imports,
            includes,
            macro_expansions,
            binds,
        }
    }

    /// Converts a byte offset in this file to a 0-based LSP `(line, UTF-16 character)` position.
    pub fn position(&self, offset: u32) -> (u32, u32) {
        self.lines.position(&self.text, offset)
    }

    /// Converts a 0-based LSP `(line, UTF-16 character)` position to a byte offset in this file.
    pub fn offset(&self, line: u32, col: u32) -> u32 {
        self.lines.offset(&self.text, line, col)
    }

    /// Iterates direct child symbols of `parent` (`None` for top-level declarations).
    pub fn children(&self, parent: Option<u32>) -> impl Iterator<Item = (u32, &Symbol)> {
        self.symbols.iter().enumerate().filter(move |(_, s)| s.parent == parent).map(|(i, s)| (i as u32, s))
    }

    /// Symbols whose declaration contains `offset`, outermost first.
    pub fn enclosing(&self, offset: u32) -> Vec<u32> {
        let mut out: Vec<u32> = (0..self.symbols.len() as u32)
            .filter(|&i| {
                let s = &self.symbols[i as usize];
                s.start <= offset
                    && offset <= s.end
                    && (s.kind.is_scope()
                        || matches!(
                            s.kind,
                            SymKind::Function | SymKind::Task | SymKind::Covergroup | SymKind::Clocking
                        ))
            })
            .collect();
        out.sort_by_key(|&i| (self.symbols[i as usize].start, std::cmp::Reverse(self.symbols[i as usize].end)));
        out
    }
}

struct Builder<'a> {
    tree: &'a Tree,
    text: &'a str,
    syms: Vec<Symbol>,
    imports: Vec<String>,
    scoped_imports: Vec<(Option<u32>, String, Option<String>)>,
    binds: Vec<BindInfo>,
}

impl Builder<'_> {
    /// Byte range of a node in this file, if both ends are written here.
    fn range(&self, n: NodeId) -> Option<(u32, u32)> {
        let (f, l) = self.tree.token_bounds(n)?;
        let ok = |t: u32| {
            let tok = &self.tree.tokens[t as usize];
            !tok.from_macro && tok.origin.file == 0
        };
        // Shrink to tokens written here (a macro may end a declaration).
        let toks = self.tree.token_range(n);
        let first = if ok(f) { f } else { *toks.iter().find(|&&t| ok(t))? };
        let last = if ok(l) { l } else { *toks.iter().rev().find(|&&t| ok(t))? };
        let a = &self.tree.tokens[first as usize];
        let b = &self.tree.tokens[last as usize];
        Some((a.origin.offset, b.origin.offset + b.text.len() as u32))
    }

    /// The last identifier of a Name node and what came before `::`.
    fn name_of(&self, name: NodeId) -> Option<(String, Option<String>, u32, u32)> {
        let toks = self.tree.token_range(name);
        let idx = *toks.iter().rev().find(|&&t| {
            let k = self.tree.tokens[t as usize].kind;
            matches!(k, TokenKind::Identifier | TokenKind::EscapedIdentifier | TokenKind::SystemIdentifier)
                || self.tree.tokens[t as usize].text.as_ref() == "new"
        })?;
        let tok = &self.tree.tokens[idx as usize];
        if tok.from_macro || tok.origin.file != 0 {
            return None;
        }
        let mut scope = None;
        let pos = toks.iter().position(|&t| t == idx).unwrap_or(0);
        if pos >= 2 && self.tree.tokens[toks[pos - 1] as usize].text.as_ref() == "::" {
            scope = Some(self.tree.tokens[toks[pos - 2] as usize].text.to_string());
        }
        Some((tok.text.to_string(), scope, tok.origin.offset, tok.origin.offset + tok.text.len() as u32))
    }

    /// The declaration text up to its first `;` (or the whole node),
    /// whitespace collapsed and comments dropped.
    fn detail(&self, n: NodeId, stop_at_semicolon: bool) -> String {
        let toks = self.tree.token_range(n);
        join_tokens(
            toks.iter().map(|&t| &self.tree.tokens[t as usize]).filter(|t| !t.from_macro).map(|t| t.text.as_ref()),
            stop_at_semicolon,
        )
    }

    /// `(scope_prefix, bare_type_name)` of a DataType node:
    /// `pkg::cls#(int)` -> `(Some("pkg"), Some("cls"))`,
    /// `uvm_driver #(pkt)` -> `(None, Some("uvm_driver"))`,
    /// `virtual my_if` -> `(None, Some("my_if"))`.
    fn type_name_with_scope(&self, dt: NodeId) -> (Option<String>, Option<String>) {
        let tree = self.tree;
        let mut parts: Vec<String> = Vec::new();
        for c in &tree.node(dt).children {
            match *c {
                Child::Token(t) => {
                    let tok = &tree.tokens[t as usize];
                    match tok.kind {
                        TokenKind::Identifier | TokenKind::EscapedIdentifier => {
                            parts.push(tok.text.to_string());
                        }
                        TokenKind::Keyword
                            if parts.is_empty()
                                && !matches!(
                                    tok.text.as_ref(),
                                    "virtual"
                                        | "interface"
                                        | "signed"
                                        | "unsigned"
                                        | "const"
                                        | "var"
                                        | "static"
                                        | "automatic"
                                ) =>
                        {
                            return (None, Some(tok.text.to_string()));
                        }
                        _ => {
                            if !parts.is_empty() && tok.text.as_ref() != "::" {
                                break;
                            }
                        }
                    }
                }
                Child::Node(k) => {
                    if tree.kind(k) == K::ParamList {
                        continue;
                    }
                    if tree.kind(k) == K::Name {
                        let nm = tree.bare_text(k).trim().to_string();
                        if !nm.is_empty() {
                            parts.push(nm);
                        }
                        continue;
                    }
                    if !parts.is_empty() {
                        break;
                    }
                    if tree.kind(k) == K::NameExpr || tree.kind(k) == K::ScopedExpr {
                        let txt = tree.bare_text(k);
                        let clean = txt.split('#').next().unwrap_or(&txt).trim();
                        let segs: Vec<String> =
                            clean.split("::").map(str::trim).filter(|s| !s.is_empty()).map(String::from).collect();
                        if segs.is_empty() {
                            return (None, None);
                        }
                        let last = segs.last().cloned();
                        let scope = if segs.len() > 1 { Some(segs[..segs.len() - 1].join("::")) } else { None };
                        return (scope, last);
                    }
                }
            }
        }
        if parts.is_empty() {
            (None, None)
        } else {
            let last = parts.pop();
            let scope = if parts.is_empty() { None } else { Some(parts.join("::")) };
            (scope, last)
        }
    }

    fn qualified_type_ref(&self, dt: NodeId) -> Option<String> {
        let (scope, name) = self.type_name_with_scope(dt);
        match (scope, name) {
            (Some(s), Some(n)) => Some(format!("{s}::{n}")),
            (None, Some(n)) => Some(n),
            _ => None,
        }
    }

    /// Comment right above the declaration's first token, or after its
    /// last on the same line.
    fn doc(&self, start: u32, end: u32) -> String {
        let before = &self.text[..start as usize];
        // Lines above, stopping at a blank or code line.
        let mut lines: Vec<&str> = Vec::new();
        let mut rest = before;
        // Drop the indentation on the declaration's own line.
        if let Some(nl) = rest.rfind('\n') {
            if rest[nl + 1..].trim().is_empty() {
                rest = &rest[..nl];
            } else {
                rest = "";
            }
        } else if !rest.trim().is_empty() {
            rest = "";
        }
        let mut in_block = false;
        while !rest.is_empty() || in_block {
            let (head, line) = match rest.rfind('\n') {
                Some(nl) => (&rest[..nl], &rest[nl + 1..]),
                None => ("", rest),
            };
            let t = line.trim();
            if in_block {
                lines.push(t);
                if t.starts_with("/*") {
                    in_block = false;
                }
            } else if t.starts_with("//") {
                lines.push(t);
            } else if t.ends_with("*/") {
                lines.push(t);
                in_block = !t.starts_with("/*");
            } else {
                break;
            }
            if head.is_empty() && rest.rfind('\n').is_none() {
                break;
            }
            rest = head;
        }
        lines.reverse();
        let mut doc: Vec<String> = lines
            .iter()
            .map(|l| clean_comment(l))
            .filter(|l| !l.chars().all(|c| matches!(c, '-' | '=' | '*' | '/' | ' ')))
            .collect();
        if doc.is_empty() {
            // `int count; // number of items`
            let after = &self.text[end as usize..];
            let line = after.split('\n').next().unwrap_or("");
            if let Some(i) = line.find("//") {
                if line[..i].trim().trim_start_matches(';').trim().is_empty()
                    || line[..i].trim().chars().all(|c| matches!(c, ';' | ',' | ')'))
                {
                    doc.push(clean_comment(&line[i..]));
                }
            }
        }
        doc.join("\n").trim().to_string()
    }

    fn push(&mut self, s: Symbol) -> u32 {
        self.syms.push(s);
        self.syms.len() as u32 - 1
    }

    fn decl(
        &mut self,
        n: NodeId,
        kind: SymKind,
        parent: Option<u32>,
        local: bool,
        name_node: Option<NodeId>,
    ) -> Option<u32> {
        let name_node = name_node.or_else(|| self.tree.child(n, K::Name))?;
        let (name, scope_class, ss, se) = self.name_of(name_node)?;
        let (start, end) = self.range(n).unwrap_or((ss, se));
        let stop = !matches!(kind, SymKind::Typedef);
        let mut detail = self.detail(n, stop);
        if kind.is_scope()
            || matches!(
                kind,
                SymKind::Function
                    | SymKind::Task
                    | SymKind::Covergroup
                    | SymKind::Clocking
                    | SymKind::Property
                    | SymKind::Sequence
                    | SymKind::Constraint
            )
        {
            detail = self.header(n);
        }
        let mut is_interface_class = false;
        let mut extra_bases = Vec::new();
        let mut implements = Vec::new();
        let (type_scope, type_name) = match kind {
            SymKind::Class => {
                is_interface_class = self
                    .tree
                    .node(n)
                    .children
                    .iter()
                    .filter_map(|c| match *c {
                        Child::Token(t) => Some(self.tree.tokens[t as usize].text.as_ref()),
                        Child::Node(_) => None,
                    })
                    .take_while(|&t| t != "class")
                    .any(|t| t == "interface");
                let mut base_scope = None;
                let mut base_name = None;
                let header = self.tree.child(n, K::Header);
                let clauses: Vec<NodeId> = header
                    .into_iter()
                    .flat_map(|h| self.tree.children(h))
                    .chain(self.tree.children(n))
                    .filter(|&c| self.tree.kind(c) == K::Extends)
                    .collect();
                for cl in clauses {
                    let kw = self.tree.node(cl).children.iter().find_map(|c| match *c {
                        Child::Token(t) => Some(self.tree.tokens[t as usize].text.as_ref()),
                        Child::Node(_) => None,
                    });
                    let dts: Vec<NodeId> =
                        self.tree.children(cl).filter(|&d| self.tree.kind(d) == K::DataType).collect();
                    match kw {
                        Some("extends") => {
                            if let Some((&first, rest)) = dts.split_first() {
                                if base_name.is_none() {
                                    let (sc, nm) = self.type_name_with_scope(first);
                                    base_scope = sc;
                                    base_name = nm;
                                    for &d in rest {
                                        if let Some(q) = self.qualified_type_ref(d) {
                                            extra_bases.push(q);
                                        }
                                    }
                                } else {
                                    for &d in &dts {
                                        if let Some(q) = self.qualified_type_ref(d) {
                                            extra_bases.push(q);
                                        }
                                    }
                                }
                            }
                        }
                        Some("implements") => {
                            for &d in &dts {
                                if let Some(q) = self.qualified_type_ref(d) {
                                    implements.push(q);
                                }
                            }
                        }
                        _ => {}
                    }
                }
                (base_scope, base_name)
            }
            SymKind::Function | SymKind::Task => self
                .tree
                .child(n, K::ReturnType)
                .and_then(|r| self.tree.child(r, K::DataType))
                .map(|d| self.type_name_with_scope(d))
                .unwrap_or((None, None)),
            _ => (None, None),
        };
        let doc = self.doc(start, end);
        Some(self.push(Symbol {
            name,
            kind,
            start,
            end,
            sel_start: ss,
            sel_end: se,
            parent,
            detail,
            type_name,
            type_scope,
            is_interface_class,
            extra_bases,
            implements,
            scope_class,
            local,
            doc,
        }))
    }

    /// A scope's header: up to the end of its Header/PortList, else up to
    /// the first `;`.
    fn header(&self, n: NodeId) -> String {
        let tree = self.tree;
        let mut toks: Vec<u32> = Vec::new();
        for c in &tree.node(n).children {
            match *c {
                Child::Token(t) => toks.push(t),
                Child::Node(k) => {
                    if matches!(
                        tree.kind(k),
                        K::Body
                            | K::DataDecl
                            | K::FunctionDecl
                            | K::TaskDecl
                            | K::ClassDecl
                            | K::ConstraintBlock
                            | K::Coverpoint
                            | K::Cross
                    ) {
                        break;
                    }
                    toks.extend(tree.token_range(k));
                }
            }
        }
        join_tokens(
            toks.iter().map(|&t| &tree.tokens[t as usize]).filter(|t| !t.from_macro).map(|t| t.text.as_ref()),
            true,
        )
    }

    fn declarators(
        &mut self,
        n: NodeId,
        kind: SymKind,
        parent: Option<u32>,
        local: bool,
        ty: (Option<String>, Option<String>),
    ) {
        let decls: Vec<NodeId> = self.tree.children(n).filter(|&c| self.tree.kind(c) == K::Declarator).collect();
        let detail = self.detail(n, true);
        if decls.is_empty() && kind == SymKind::Parameter {
            // `#(type B = base_c)` in a parameter port list has Name & DataType directly under ParamDecl.
            if let Some(i) = self.decl(n, kind, parent, local, None) {
                let s = &mut self.syms[i as usize];
                s.type_scope = ty.0;
                s.type_name = ty.1;
                s.detail = detail;
            }
            return;
        }
        for d in decls {
            if let Some(i) = self.decl(d, kind, parent, local, None) {
                let (item_sc, item_ty) = if ty.1.is_some() {
                    ty.clone()
                } else {
                    self.tree.child(d, K::DataType).map(|dt| self.type_name_with_scope(dt)).unwrap_or((None, None))
                };
                let s = &mut self.syms[i as usize];
                s.type_scope = item_sc;
                s.type_name = item_ty;
                s.detail = detail.clone();
                // The doc sits above the whole declaration.
                if let Some((a, b)) = self.range(n) {
                    let doc = self.doc(a, b);
                    let s = &mut self.syms[i as usize];
                    s.doc = doc;
                    s.start = a;
                    s.end = b;
                }
            }
        }
    }

    fn walk(&mut self, n: NodeId, parent: Option<u32>, local: bool) {
        let tree = self.tree;
        let kind = tree.kind(n);
        let scope = |k| match k {
            K::ModuleDecl => Some(SymKind::Module),
            K::InterfaceDecl => Some(SymKind::Interface),
            K::ProgramDecl => Some(SymKind::Program),
            K::PackageDecl => Some(SymKind::Package),
            K::CheckerDecl => Some(SymKind::Checker),
            K::ClassDecl => Some(SymKind::Class),
            K::CovergroupDecl => Some(SymKind::Covergroup),
            K::PropertyDecl => Some(SymKind::Property),
            K::SequenceDecl => Some(SymKind::Sequence),
            K::ClockingDecl => Some(SymKind::Clocking),
            K::ConstraintDecl | K::ConstraintPrototype => Some(SymKind::Constraint),
            K::TaskDecl => Some(SymKind::Task),
            K::FunctionDecl => Some(SymKind::Function),
            _ => None,
        };
        if let Some(sk) = scope(kind) {
            let me = self.decl(n, sk, parent, local, None);
            let inner_local = local || matches!(sk, SymKind::Function | SymKind::Task);
            for c in tree.children(n).collect::<Vec<_>>() {
                self.walk(c, me.or(parent), inner_local);
            }
            return;
        }
        match kind {
            K::MethodPrototype => {
                let is_task = tree.token_range(n).iter().any(|&t| tree.tokens[t as usize].text.as_ref() == "task");
                let me = self.decl(n, if is_task { SymKind::Task } else { SymKind::Function }, parent, local, None);
                if let Some(i) = me {
                    self.syms[i as usize].detail = self.detail(n, true);
                }
                // Prototype ports are not in any scope.
            }
            K::TypedefDecl => {
                // The name is the typedef's own Name child (the last one).
                let name = tree.children(n).filter(|&c| tree.kind(c) == K::Name).last();
                let me = self.decl(n, SymKind::Typedef, parent, local, name);
                if let Some(i) = me {
                    let dt = tree.child(n, K::DataType);
                    let (ts, ty) = dt.map(|d| self.type_name_with_scope(d)).unwrap_or((None, None));
                    self.syms[i as usize].type_scope = ts;
                    self.syms[i as usize].type_name = ty;
                    if let Some(d) = dt {
                        self.enum_members(d, parent, local, Some(i));
                    }
                }
            }
            K::ForwardTypedef => {}
            K::DataDecl | K::ParamDecl | K::Port | K::GenvarDecl => {
                let sk = match kind {
                    K::ParamDecl => SymKind::Parameter,
                    K::Port => SymKind::Port,
                    K::GenvarDecl => SymKind::Genvar,
                    _ => SymKind::Variable,
                };
                let dt = tree.child(n, K::DataType);
                let ty = dt.map(|d| self.type_name_with_scope(d)).unwrap_or((None, None));
                self.declarators(n, sk, parent, local, ty);
                if let Some(d) = dt {
                    self.enum_members(d, parent, local, None);
                }
                // Initializers may hold nothing we index; struct members are
                // DataDecls under the DataType.
                if let Some(d) = dt {
                    for c in tree.children(d).collect::<Vec<_>>() {
                        if tree.kind(c) == K::DataDecl {
                            self.walk(c, parent, true);
                        }
                    }
                }
            }
            K::Instantiation => {
                let (ts, ty) = tree.child(n, K::DataType).map(|d| self.type_name_with_scope(d)).unwrap_or((None, None));
                for inst in tree.children(n).filter(|&c| tree.kind(c) == K::Instance).collect::<Vec<_>>() {
                    if let Some(i) = self.decl(inst, SymKind::Instance, parent, local, None) {
                        self.syms[i as usize].type_scope = ts.clone();
                        self.syms[i as usize].type_name = ty.clone();
                        let d = self.detail(n, true);
                        self.syms[i as usize].detail = d;
                    }
                }
            }
            K::BindDirective => {
                let dt_node = tree.child(n, K::DataType);
                let (ts, ty) = dt_node.map(|d| self.type_name_with_scope(d)).unwrap_or((None, None));
                // Extract `bind <target_chain> [: <inst_list>]` identifiers preceding `DataType`.
                let dt_first_tok = dt_node.and_then(|d| tree.token_bounds(d).map(|(f, _)| f));
                let mut target_chain = Vec::new();
                for &ti in &tree.token_range(n) {
                    if dt_first_tok.is_some_and(|df| ti >= df) {
                        break;
                    }
                    let tok = &tree.tokens[ti as usize];
                    let txt = tok.text.as_ref();
                    if txt == ":" {
                        break;
                    }
                    if txt != "bind"
                        && txt != "$root"
                        && matches!(tok.kind, TokenKind::Identifier | TokenKind::EscapedIdentifier)
                    {
                        target_chain.push(txt.to_string());
                    }
                }
                let (b_start, b_end) = self.range(n).unwrap_or((0, 0));
                let bind_detail = self.detail(n, true);
                let bind_doc = self.doc(b_start, b_end);
                for inst in tree.children(n).filter(|&c| tree.kind(c) == K::Instance).collect::<Vec<_>>() {
                    let sym_idx = if let Some(i) = self.decl(inst, SymKind::Instance, parent, local, None) {
                        Some(i)
                    } else {
                        // `assertions::bind` emits the instance identifier token directly under `K::Instance`.
                        let inst_tok = tree.node(inst).children.iter().find_map(|c| match *c {
                            Child::Token(t) => {
                                let tok = &tree.tokens[t as usize];
                                (!tok.from_macro
                                    && tok.origin.file == 0
                                    && matches!(tok.kind, TokenKind::Identifier | TokenKind::EscapedIdentifier))
                                .then_some(tok)
                            }
                            Child::Node(_) => None,
                        });
                        inst_tok.map(|tok| {
                            let ss = tok.origin.offset;
                            let se = ss + tok.text.len() as u32;
                            let (istart, iend) = self.range(inst).unwrap_or((ss, se));
                            self.push(Symbol {
                                name: tok.text.to_string(),
                                kind: SymKind::Instance,
                                start: istart,
                                end: iend,
                                sel_start: ss,
                                sel_end: se,
                                parent,
                                detail: bind_detail.clone(),
                                type_name: None,
                                type_scope: None,
                                is_interface_class: false,
                                extra_bases: Vec::new(),
                                implements: Vec::new(),
                                scope_class: None,
                                local,
                                doc: bind_doc.clone(),
                            })
                        })
                    };
                    if let Some(i) = sym_idx {
                        let inst_name = self.syms[i as usize].name.clone();
                        self.syms[i as usize].type_scope = ts.clone();
                        self.syms[i as usize].type_name = ty.clone();
                        self.syms[i as usize].detail = bind_detail.clone();
                        if let Some(bound_ty) = &ty {
                            self.binds.push(BindInfo {
                                target_chain: target_chain.clone(),
                                bound_type: bound_ty.clone(),
                                bound_scope: ts.clone(),
                                inst_name,
                                start: b_start,
                                end: b_end,
                            });
                        }
                    }
                }
            }
            K::ModportDecl => {
                for c in tree.preorder_of(n) {
                    if tree.kind(c) == K::Name {
                        self.decl(c, SymKind::Modport, parent, local, Some(c));
                    }
                }
            }
            K::ImportDecl => {
                let txt = tree.bare_text(n);
                let in_class = parent.is_some_and(|p| self.syms[p as usize].kind == SymKind::Class);
                for part in txt.trim_start_matches("import").trim_end_matches(';').split(',') {
                    if let Some((pkg, item)) = part.split_once("::") {
                        let p = pkg.trim().to_string();
                        let item_str = item.trim();
                        let opt_item = (item_str != "*" && !item_str.is_empty()).then(|| item_str.to_string());
                        self.scoped_imports.push((parent, p.clone(), opt_item));
                        if !in_class && !self.imports.contains(&p) {
                            self.imports.push(p);
                        }
                    }
                }
            }
            K::Body | K::SeqBlock | K::ParBlock => {
                for c in tree.children(n).collect::<Vec<_>>() {
                    self.walk(c, parent, true);
                }
            }
            _ => {
                for c in tree.children(n).collect::<Vec<_>>() {
                    self.walk(c, parent, local);
                }
            }
        }
    }

    /// `enum {A, B}` members: Declarators directly under a DataType.
    fn enum_members(&mut self, dt: NodeId, parent: Option<u32>, local: bool, typedef: Option<u32>) {
        let tree = self.tree;
        let decls: Vec<NodeId> = tree.children(dt).filter(|&c| tree.kind(c) == K::Declarator).collect();
        for d in decls {
            if let Some(i) = self.decl(d, SymKind::EnumMember, typedef.or(parent), local, None) {
                if let Some(t) = typedef {
                    self.syms[i as usize].type_name = Some(self.syms[t as usize].name.clone());
                }
            }
        }
    }
}

trait Preorder {
    fn preorder_of(&self, n: NodeId) -> Vec<NodeId>;
}

impl Preorder for Tree {
    fn preorder_of(&self, n: NodeId) -> Vec<NodeId> {
        let mut out = Vec::new();
        let mut stack = vec![n];
        while let Some(x) = stack.pop() {
            out.push(x);
            let kids: Vec<NodeId> = self.children(x).collect();
            stack.extend(kids.into_iter().rev());
        }
        out
    }
}

/// Joins tokens with single spaces where code usually has them:
/// `function void f(int a, ref b q);`, `bit [7:0] x;`, `p::c`, `#(int)`.
fn join_tokens<'a>(toks: impl Iterator<Item = &'a str>, stop_at_semicolon: bool) -> String {
    let mut s = String::new();
    let mut depth = 0i32;
    let mut brackets = 0i32;
    let mut prev = "";
    for txt in toks {
        let word = |x: &str| {
            x.chars().next().is_some_and(|c| c.is_alphanumeric() || c == '_' || c == '$' || c == '`' || c == '\'')
        };
        let glue = s.is_empty()
            || matches!(txt, ")" | "]" | "," | ";" | "::" | "." | "'")
            || matches!(prev, "(" | "[" | "::" | "." | "#" | "'" | "$")
            || (txt == "(" && (word(prev) || prev == "#"))
            || (txt == "["
                && word(prev)
                && !svlang::syntax::is_builtin_type(prev)
                && !matches!(prev, "wire" | "reg" | "tri" | "signed" | "unsigned"))
            || (brackets > 0 && (txt == ":" || prev == ":"))
            || (word(txt) && prev.ends_with('\''));
        if !glue {
            s.push(' ');
        }
        s.push_str(txt);
        match txt {
            "(" | "{" => depth += 1,
            ")" | "}" => depth -= 1,
            "[" => brackets += 1,
            "]" => brackets -= 1,
            ";" if depth <= 0 && stop_at_semicolon => break,
            _ => {}
        }
        prev = txt;
        if s.len() > 300 {
            let mut cut = 300;
            while !s.is_char_boundary(cut) {
                cut -= 1;
            }
            s.truncate(cut);
            s.push_str(" ...");
            break;
        }
    }
    s
}

/// Formats macro-expanded tokens into readable multi-line SystemVerilog for IDE Hover previews.
fn format_expanded_macro(toks: &[&svlang::syntax::Token]) -> String {
    format_expanded_macro_with_limit(toks, Some(55))
}

/// Formats macro-expanded tokens with an optional maximum line cap (`None` for full side-tab expansion).
fn format_expanded_macro_with_limit(toks: &[&svlang::syntax::Token], max_lines: Option<usize>) -> String {
    let mut out = String::new();
    let mut indent = 0usize;
    let mut at_line_start = true;
    let mut paren_depth = 0i32;
    let mut bracket_depth = 0i32;
    let mut prev = "";
    let mut line_count = 0usize;

    for tok in toks {
        let txt = tok.text.as_ref();
        if matches!(txt, "end" | "endclass" | "endfunction" | "endtask" | "endcase" | "join" | "join_any" | "join_none")
        {
            indent = indent.saturating_sub(1);
            if !at_line_start {
                out.push('\n');
                line_count += 1;
                at_line_start = true;
            }
        }
        if max_lines.is_some_and(|cap| line_count >= cap) {
            out.push_str("\n// ... (expansion truncated)");
            break;
        }
        if at_line_start {
            for _ in 0..indent {
                out.push_str("  ");
            }
            at_line_start = false;
        } else {
            let glue = matches!(txt, ")" | "]" | "," | ";" | "::" | ".")
                || matches!(prev, "(" | "[" | "::" | "." | "#" | "$")
                || (bracket_depth > 0 && (txt == ":" || prev == ":"))
                || (txt == "("
                    && (prev.chars().next().is_some_and(|c| c.is_alphanumeric() || c == '_') || prev == "#"));
            if !glue && (tok.space_before || !out.ends_with(' ')) {
                out.push(' ');
            }
        }
        out.push_str(txt);
        match txt {
            "(" => paren_depth += 1,
            ")" => paren_depth = (paren_depth - 1).max(0),
            "[" => bracket_depth += 1,
            "]" => bracket_depth = (bracket_depth - 1).max(0),
            "begin" | "class" | "function" | "task" | "case" | "fork" => {
                indent += 1;
                if txt == "begin" && paren_depth == 0 {
                    out.push('\n');
                    line_count += 1;
                    at_line_start = true;
                }
            }
            ";" if paren_depth == 0 => {
                out.push('\n');
                line_count += 1;
                at_line_start = true;
            }
            "end" | "endclass" | "endfunction" | "endtask" | "endcase" if paren_depth == 0 => {
                out.push('\n');
                line_count += 1;
                at_line_start = true;
            }
            _ => {}
        }
        prev = txt;
    }
    out.trim().to_string()
}

/// Computes the complete, untruncated formatted preprocessor expansion for the macro
/// invocation at `(line, col)` (or on `line` when invoked via Command Palette).
pub fn expand_macro_full(
    path: &Path,
    text: &str,
    opts: svlang::syntax::Options,
    line: u32,
    col: u32,
) -> Option<MacroExpansion> {
    let lines = LineIndex::new(text);
    let off = lines.offset(text, line, col);
    let tree = svlang::syntax::parse_source(text, &path.to_string_lossy(), opts);

    let mut chosen = None;
    for m in &tree.macro_uses {
        if m.origin.file != 0 {
            continue;
        }
        let start = m.origin.offset;
        let end = m
            .call_end_origin
            .filter(|o| o.file == 0 && o.offset >= start)
            .map(|o| o.offset)
            .unwrap_or_else(|| start + 1 + m.name.len() as u32);
        if start <= off && off <= end {
            chosen = Some((m, start, end));
            break;
        }
        let (ml, _) = lines.position(text, start);
        if ml == line && chosen.is_none() {
            chosen = Some((m, start, end));
        }
    }
    let (mu, start, end) = chosen?;
    let toks: Vec<&svlang::syntax::Token> =
        tree.tokens.iter().filter(|t| t.from_macro && t.origin.file == 0 && t.origin.offset == start).collect();
    let call_text =
        text.get((start as usize).min(text.len())..(end as usize).min(text.len())).unwrap_or("").trim().to_string();
    let expanded = format_expanded_macro_with_limit(&toks, None);
    Some(MacroExpansion { name: mu.name.to_string(), start, end, call_text, expanded })
}

fn clean_comment(l: &str) -> String {
    let l = l.trim();
    let l = l.trim_start_matches("///").trim_start_matches("//!").trim_start_matches("//");
    let l = l.trim_start_matches("/**").trim_start_matches("/*");
    let l = l.trim_end_matches("*/");
    let l = l.trim();
    let l = l.strip_prefix("* ").unwrap_or(if l == "*" { "" } else { l });
    l.to_string()
}

/// `` `include "file.svh" `` lines, paired with innermost enclosing scope index.
fn include_directives(text: &str, syms: &[Symbol]) -> Vec<(Option<u32>, String)> {
    let mut out = Vec::new();
    let mut off = 0usize;
    let mut in_block = false;
    for line in text.split_inclusive('\n') {
        let line_off = off as u32;
        off += line.len();
        let mut t = line.trim();
        if in_block {
            if let Some(end_idx) = t.find("*/") {
                in_block = false;
                t = t[end_idx + 2..].trim();
            } else {
                continue;
            }
        }
        if t.starts_with("/*") && !t.contains("*/") {
            in_block = true;
            continue;
        }
        if let Some(rest) = t.strip_prefix("`include") {
            let rest = rest.trim_start();
            let path = if let Some(r) = rest.strip_prefix('"') {
                r.split('"').next()
            } else if let Some(r) = rest.strip_prefix('<') {
                r.split('>').next()
            } else {
                None
            };
            if let Some(inc) = path.map(str::trim).filter(|s| !s.is_empty()) {
                let enc = syms
                    .iter()
                    .enumerate()
                    .filter(|(_, s)| s.kind.is_scope() && s.start <= line_off && line_off <= s.end)
                    .min_by_key(|(_, s)| s.end.saturating_sub(s.start))
                    .map(|(i, _)| i as u32);
                out.push((enc, inc.to_string()));
            }
        }
    }
    out
}

/// `` `define NAME `` lines: macro symbols (the preprocessor consumes them).
fn macro_defs(text: &str, syms: &mut Vec<Symbol>, idents: &mut HashMap<String, Vec<u32>>) {
    let mut off = 0usize;
    let mut doc_lines: Vec<String> = Vec::new();
    let lines: Vec<&str> = text.split_inclusive('\n').collect();
    let mut i = 0;
    while i < lines.len() {
        let line = lines[i];
        let t = line.trim_start();
        let line_off = off;
        off += line.len();
        i += 1;
        if t.starts_with("//") {
            doc_lines.push(clean_comment(t));
            continue;
        }
        if let Some(rest) = t.strip_prefix("`define") {
            let ws = rest.len() - rest.trim_start().len();
            let rest2 = rest.trim_start();
            let n = rest2.bytes().take_while(|&b| crate::text::is_ident_byte(b)).count();
            if n > 0 && ws > 0 {
                let name = &rest2[..n];
                let name_off = (line_off + (line.len() - t.len()) + "`define".len() + ws) as u32;
                // Body continues over lines ending in a backslash.
                let mut end = line_off + line.trim_end().len();
                let mut detail = line.trim().to_string();
                let mut j = i;
                let mut cont = line.trim_end().ends_with('\\');
                let mut extra = 0;
                while cont && j < lines.len() {
                    let l = lines[j];
                    end = off + l.trim_end().len();
                    off += l.len();
                    if extra < 6 {
                        detail.push('\n');
                        detail.push_str(l.trim_end());
                    }
                    extra += 1;
                    cont = l.trim_end().ends_with('\\');
                    j += 1;
                }
                if extra >= 6 {
                    detail.push_str("\n ...");
                }
                i = j;
                idents.entry(format!("`{}", name)).or_default().push(name_off);
                syms.push(Symbol {
                    name: name.to_string(),
                    kind: SymKind::Macro,
                    start: (line_off + (line.len() - t.len())) as u32,
                    end: end as u32,
                    sel_start: name_off,
                    sel_end: name_off + n as u32,
                    parent: None,
                    detail,
                    type_name: None,
                    type_scope: None,
                    is_interface_class: false,
                    extra_bases: Vec::new(),
                    implements: Vec::new(),
                    scope_class: None,
                    local: false,
                    doc: doc_lines.join("\n"),
                });
            }
        }
        doc_lines.clear();
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn idx(src: &str) -> FileIndex {
        FileIndex::build(Path::new("t.sv"), src.to_string())
    }

    #[test]
    fn class_members_and_types() {
        let f = idx("package p;\n// An item.\nclass c extends base #(int);\n  int x, y; // two ints\n  local my_item item;\n  extern function void f(int a);\n  task run(); int k; endtask\nendclass\nfunction void c::f(int a); endfunction\nendpackage\n");
        let names: Vec<(&str, SymKind, bool)> = f.symbols.iter().map(|s| (s.name.as_str(), s.kind, s.local)).collect();
        assert!(names.contains(&("c", SymKind::Class, false)));
        assert!(names.contains(&("item", SymKind::Variable, false)));
        assert!(names.contains(&("k", SymKind::Variable, true)));
        let c = f.symbols.iter().find(|s| s.name == "c").unwrap();
        assert_eq!(c.type_name.as_deref(), Some("base"));
        assert_eq!(c.doc, "An item.");
        let item = f.symbols.iter().find(|s| s.name == "item").unwrap();
        assert_eq!(item.type_name.as_deref(), Some("my_item"));
        let x = f.symbols.iter().find(|s| s.name == "x").unwrap();
        assert_eq!(x.doc, "two ints");
        let fs: Vec<&Symbol> = f.symbols.iter().filter(|s| s.name == "f").collect();
        assert_eq!(fs.len(), 2);
        assert_eq!(fs[1].scope_class.as_deref(), Some("c"));
        assert_eq!(&f.text[c.sel_start as usize..c.sel_end as usize], "c");
    }

    #[test]
    fn modules_enums_macros() {
        let f = idx("`define MAX(a,b) ((a)>(b)?(a):(b))\ntypedef enum {RED, GREEN} color_t;\nmodule m #(parameter W=8) (input logic clk);\n  sub u_sub(.a(clk));\n  int z = `MAX(1,2);\nendmodule\n");
        let get = |n: &str| f.symbols.iter().find(|s| s.name == n).unwrap_or_else(|| panic!("{n}"));
        assert_eq!(get("MAX").kind, SymKind::Macro);
        assert_eq!(get("RED").kind, SymKind::EnumMember);
        assert_eq!(get("color_t").kind, SymKind::Typedef);
        assert_eq!(get("W").kind, SymKind::Parameter);
        assert_eq!(get("clk").kind, SymKind::Port);
        assert_eq!(get("u_sub").type_name.as_deref(), Some("sub"));
        assert_eq!(f.idents["`MAX"].len(), 2);
    }

    #[test]
    fn type_params_and_package_includes() {
        let f = idx(
            "package env_pkg;\n  `include \"my_item.svh\"\n  class drv #(type BASE = uvm_driver, parameter type REQ = my_item) extends BASE;\n    parameter type LOCAL_T = int;\n  endclass\nendpackage\n",
        );
        let pkg_idx = f.symbols.iter().position(|s| s.name == "env_pkg").unwrap() as u32;
        assert_eq!(f.includes, vec![(Some(pkg_idx), "my_item.svh".to_string())]);
        let base_p = f.symbols.iter().find(|s| s.name == "BASE").expect("type param BASE");
        assert_eq!(base_p.kind, SymKind::Parameter);
        assert_eq!(base_p.type_name.as_deref(), Some("uvm_driver"));
        let req_p = f.symbols.iter().find(|s| s.name == "REQ").expect("parameter type REQ");
        assert_eq!(req_p.kind, SymKind::Parameter);
        assert_eq!(req_p.type_name.as_deref(), Some("my_item"));
        let local_t = f.symbols.iter().find(|s| s.name == "LOCAL_T").expect("body parameter type LOCAL_T");
        assert_eq!(local_t.kind, SymKind::Parameter);
        assert_eq!(local_t.type_name.as_deref(), Some("int"));
    }

    #[test]
    fn build_with_options_resolves_includes_and_overlays_without_leaking_header_syms() {
        let root = std::env::temp_dir().join(format!("svlang-lsp-idx-inc-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&root);
        let inc = root.join("inc");
        std::fs::create_dir_all(&inc).unwrap();
        let hdr = inc.join("cfg.svh");
        std::fs::write(&hdr, "logic header_only_sig;\n").unwrap();
        let top = root.join("top.sv");
        let src = "`include \"cfg.svh\"\nmodule top;\n`ifdef ENABLE_FAST\n  logic fast_sig;\n`else\n  logic slow_sig;\n`endif\nendmodule\n";

        // Overlay overrides disk header to define ENABLE_FAST without saving.
        svlang::syntax::overlay::set(&hdr, "`define ENABLE_FAST 1\nlogic header_only_sig;\n");
        let opts = svlang::syntax::Options { include_dirs: vec![inc.clone()], ..Default::default() };
        let f = FileIndex::build_with_options(&top, src.to_string(), opts);
        svlang::syntax::overlay::clear(&hdr);

        let names: Vec<&str> = f.symbols.iter().map(|s| s.name.as_str()).collect();
        assert!(names.contains(&"top"), "{names:?}");
        assert!(names.contains(&"fast_sig"), "{names:?}");
        assert!(!names.contains(&"slow_sig"), "{names:?}");
        assert!(!names.contains(&"header_only_sig"), "included header symbols must stay out of file 0: {names:?}");
        let _ = std::fs::remove_dir_all(&root);
    }
}
