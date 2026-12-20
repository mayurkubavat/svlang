//! Semantic model builder (`Builder`) and lexical/class scope resolution.
//!
//! # Architecture
//!
//! [`Builder`] constructs the semantic scope table over parsed [`sv_syntax::Tree`]s,
//! collects packages, `$unit`, classes, typedefs, parameters, and out-of-block
//! method bodies, resolves class specializations (`spec_sets` / `named_sets`),
//! and produces a [`Design`].
//!
//! Extension modules (`body`, `consteval`, `packed`, `types`, `oracle`, `elab`)
//! implement additional `impl Builder<'_>` methods on top of the core data
//! structures defined here.

use std::rc::Rc;

use sv_syntax::{NodeId, SyntaxKind, Tree};
use SyntaxKind::*;

use crate::fx::{self, FxMap as HashMap, FxSet as HashSet};
use crate::{
    elab, elab_ir, packed, types, Argument, Class, ClassId, Constraint, Design, Direction, Loc, Local, Locator,
    MacroUse, Method, Package, Property, SourceSpan, Timings, TypeShape, Typedef, Visibility,
};

// ---- symbol tables ----------------------------------------------------

#[derive(Clone, Copy, PartialEq, Eq, Hash, Debug)]
pub(crate) struct NodeRef {
    pub(crate) tree: usize,
    pub(crate) node: NodeId,
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub(crate) enum ScopeKind {
    Unit,
    Package,
    Class(usize),
    /// A module, interface or program (only with `Builder::designs`).
    Design,
}

pub(crate) struct Scope {
    pub(crate) kind: ScopeKind,
    pub(crate) name: String,
    pub(crate) parent: Option<usize>,
    pub(crate) classes: crate::fx::FxMap<String, usize>,
    pub(crate) typedefs: crate::fx::FxMap<String, NodeRef>,
    /// `import p::*` (None) and `import p::x` (Some).
    pub(crate) imports: Vec<(String, Option<String>)>,
    /// `export *::*` (None, None), `export p::*` (Some(p), None), `export p::x` (Some(p), Some(x)).
    pub(crate) exports: Vec<(Option<String>, Option<String>)>,
    /// Type parameters of a class, with their default type.
    pub(crate) type_params: crate::fx::FxMap<String, Option<NodeRef>>,
    /// Variables and subroutines of a package or the unit.
    pub(crate) values: crate::fx::FxMap<String, Member>,
    /// Parameters and localparams (value ones): data type and value.
    pub(crate) consts: crate::fx::FxMap<String, (Option<NodeRef>, Option<NodeRef>)>,
}

pub(crate) struct ClassDef {
    pub(crate) name: String,
    pub(crate) node: NodeRef,
    /// Scope the class is declared in.
    pub(crate) parent: usize,
    /// The class's own scope (members, nested classes, typedefs).
    pub(crate) scope: usize,
    pub(crate) generic: bool,
    pub(crate) extends: Option<NodeRef>,
    /// Additional `extends` clauses (e.g. `interface class I3 extends I1, I2`).
    pub(crate) extra_extends: Vec<NodeRef>,
    /// Implemented interface classes (`implements I1, I2`).
    pub(crate) implements: Vec<NodeRef>,
    /// Parameters in order: name, whether a type, default.
    pub(crate) params: Vec<(String, bool, Option<NodeRef>)>,
    /// Properties and methods by name.
    pub(crate) members: crate::fx::FxMap<String, Member>,
}

/// A named value or subroutine declared in a class or package.
#[derive(Clone, Copy)]
pub(crate) enum Member {
    /// A variable: its DataDecl and Declarator.
    Var { decl: NodeRef, item: NodeRef },
    /// A function or task: its declaration (or prototype).
    Sub { decl: NodeRef },
}

/// Actual type parameters of a specialization, by name.
pub(crate) type Env = std::rc::Rc<HashMap<String, Bound>>;

/// A class's methods by name: first declaration `virtual`, any `virtual`.
pub(crate) type MethodDecls<'t> = Rc<HashMap<&'t str, (bool, bool)>>;

/// A type argument, resolved where it was written.
#[derive(Clone)]
pub(crate) struct Bound {
    pub(crate) node: NodeRef,
    pub(crate) scope: usize,
    pub(crate) env: Env,
    /// Parameter values of the instance the type argument was written in. A type argument
    /// such as `.T(out_t)` names a typedef of the parent, whose widths depend on the
    /// parent's parameters, not the child's (IEEE 1800-2023 6.20.3, 23.10).
    pub(crate) vals: Option<elab::Vals>,
}

/// What a type name stands for.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub(crate) enum Resolved {
    Class(usize),
    Vif,
    Str,
    Enum,
    Event,
    /// A built-in class of package std: process, semaphore, mailbox.
    Std(&'static str),
    Other,
}

pub(crate) struct DeclTypeInfo {
    pub(crate) resolved: Resolved,
    pub(crate) shape: TypeShape,
    /// For a class: its type arguments.
    pub(crate) args: Env,
}

/// Each token's innermost scope region (the smallest region around it,
/// the first listed on a tie); `u32::MAX`: none.
pub(crate) struct ScopeMap {
    pub(crate) by_tok: Vec<u32>,
}

impl ScopeMap {
    pub(crate) fn new(regions: &[(u32, u32, usize)], ntok: usize) -> ScopeMap {
        let mut order: Vec<usize> = (0..regions.len()).collect();
        // Larger first, and on a tie the later first, so that the region
        // painted last is the one the old scan chose.
        order.sort_by(|&a, &b| {
            let (la, lb) = (regions[a].1 - regions[a].0, regions[b].1 - regions[b].0);
            lb.cmp(&la).then(b.cmp(&a))
        });
        let mut by_tok = vec![u32::MAX; ntok];
        for i in order {
            let (lo, hi, s) = regions[i];
            let hi = (hi as usize).min(ntok.saturating_sub(1));
            if (lo as usize) <= hi && hi < ntok {
                by_tok[lo as usize..=hi].fill(s as u32);
            }
        }
        ScopeMap { by_tok }
    }
}

/// Typedefs declared in blocks and routines, by name: tree, the block's
/// token bounds, the declaration's first token, the decl.
pub(crate) type BlockTypedefs = HashMap<String, Vec<(usize, u32, u32, u32, NodeRef)>>;

/// An enum type string's (tree, node, scope, alias).
pub(crate) type EnumStringKey = (usize, NodeId, usize, Option<String>);

pub(crate) type SpecSets = HashMap<usize, std::collections::BTreeMap<String, (String, Env)>>;

pub(crate) struct SpecUse {
    pub(crate) r: NodeRef,
    pub(crate) scope: usize,
    pub(crate) head: String,
    pub(crate) owner: Option<usize>,
    pub(crate) dependent: Option<usize>,
}

pub(crate) struct Builder<'t> {
    pub(crate) trees: &'t [Tree],
    pub(crate) scopes: Vec<Scope>,
    pub(crate) packages: crate::fx::FxMap<String, usize>,
    pub(crate) package_nodes: Vec<(usize, NodeRef)>,
    pub(crate) unit: usize,
    /// Per-tree `$unit` scope index (`self.unit` when shared; a dedicated isolated
    /// `ScopeKind::Unit` when `trees[i].isolated_unit` is true, IEEE §3.12.1 `-sfcu`).
    pub(crate) tree_units: Vec<usize>,
    pub(crate) classes: Vec<ClassDef>,
    /// Out-of-block bodies: (class name, method name) -> body.
    pub(crate) bodies: HashMap<(String, String), NodeRef>,
    /// Names used as types anywhere (generic classes with a use have members).
    pub(crate) used_names: crate::fx::FxSet<String>,
    /// Names declared as types and as subroutines anywhere: a use of
    /// anything else is an error to slang.
    pub(crate) type_names: crate::fx::FxSet<String>,
    pub(crate) sub_names: crate::fx::FxSet<String>,
    /// Interface declarations by name (virtual interface types).
    pub(crate) interfaces: crate::fx::FxMap<String, NodeRef>,
    /// The specialization slang reads a parameterized class's members
    /// from: the one that prints first, as its type arguments.
    pub(crate) rep_env: HashMap<usize, Env>,
    /// Set while [`Self::class_key`] prints: class types print canonically.
    pub(crate) keying: std::cell::Cell<bool>,
    /// The signals declared so far in each instance being elaborated (innermost
    /// last), by path within the instance, with the generate prefix elaboration is in.
    /// `$bits(signal)` in a parameter reads them.
    pub(crate) sig_scopes: std::cell::RefCell<Vec<SigScope>>,
    /// Above zero while an uninstantiated body is walked: no signal is in scope.
    pub(crate) sig_off: std::cell::Cell<u32>,
    /// Values of parameters outside class specializations, by scope.
    pub(crate) const_cache: std::cell::RefCell<fx::FxMap<(usize, String), Option<types::CVal>>>,
    /// Literal values by node.
    pub(crate) lit_cache: std::cell::RefCell<fx::FxMap<NodeRef, Option<types::CVal>>>,
    /// Scope -> the members of the enum typedefs declared in it, first wins.
    pub(crate) enum_cache: std::cell::RefCell<HashMap<usize, std::rc::Rc<HashMap<String, types::CVal>>>>,
    /// Scope -> member name -> the enum typedef declared in it that names it, first wins.
    pub(crate) enum_typedefs: std::cell::RefCell<HashMap<usize, std::rc::Rc<HashMap<String, NodeRef>>>>,
    /// Enum type strings outside any specialization, by (tree, node, scope, alias).
    pub(crate) enum_strings: std::cell::RefCell<HashMap<EnumStringKey, String>>,
    /// Typedefs declared in blocks and routines, by name.
    pub(crate) block_typedefs: BlockTypedefs,
    /// Specializations slang elaborates per generic class (default included).
    pub(crate) spec_counts: HashMap<usize, usize>,
    /// Those specializations' bindings, keyed by identity.
    pub(crate) spec_sets: SpecSets,
    /// Only the specializations the design names (slang suppresses
    /// diagnostics in default ones and in what they elaborate).
    pub(crate) named_sets: SpecSets,
    /// Scope of each class and package node.
    pub(crate) node_scope: crate::fx::FxMap<NodeRef, usize>,
    pub(crate) locator: Locator,
    /// `base_env` of each class with no bindings, as lookups ask it often.
    pub(crate) base_cache: std::cell::RefCell<HashMap<usize, Option<(usize, Env)>>>,
    pub(crate) chain_cache: std::cell::RefCell<HashMap<usize, Rc<Vec<usize>>>>,
    /// Per class, see [`Builder::method_decls`].
    pub(crate) decl_cache: std::cell::RefCell<HashMap<usize, MethodDecls<'t>>>,
    /// Also make scopes for modules, interfaces and programs (the builder's
    /// typing, phase N2); the class model leaves them out.
    pub(crate) designs: bool,
    /// Also take the localparams of generate blocks as their design's
    /// (the first of a name; for typing expressions in them).
    pub(crate) block_consts: bool,
    /// Locals of the constant functions being run (see `consteval`).
    pub(crate) frames: std::cell::RefCell<Vec<HashMap<String, types::CVal>>>,
    /// The declared types of those locals (with "" for the return value).
    pub(crate) ftypes: std::cell::RefCell<Vec<HashMap<String, packed::Ty>>>,
    /// Active dimension nodes being evaluated, breaking mutual dim/func cycles.
    pub(crate) dim_visiting: std::cell::RefCell<fx::FxSet<NodeRef>>,
    /// Set when an evaluation met an invalid constant (a zero replication
    /// or a cast to zero width): slang leaves such a value `<unset>`.
    pub(crate) invalid: std::cell::Cell<bool>,
    /// Parameters and genvars of the instance being elaborated (see `elab`).
    /// `None`: a parameter with no value here (its declaration's must not be used).
    pub(crate) inst: std::cell::RefCell<elab::Vals>,
}

impl<'t> Builder<'t> {
    pub(crate) fn new(trees: &'t [Tree]) -> Self {
        let unit = Scope {
            kind: ScopeKind::Unit,
            name: String::new(),
            parent: None,
            classes: Default::default(),
            typedefs: Default::default(),
            imports: Vec::new(),
            exports: Vec::new(),
            type_params: Default::default(),
            values: Default::default(),
            consts: Default::default(),
        };
        let mut b = Builder {
            trees,
            scopes: vec![unit],
            packages: Default::default(),
            package_nodes: Vec::new(),
            unit: 0,
            tree_units: Vec::with_capacity(trees.len()),
            classes: Vec::new(),
            bodies: HashMap::default(),
            used_names: Default::default(),
            type_names: Default::default(),
            sub_names: Default::default(),
            interfaces: Default::default(),
            rep_env: HashMap::default(),
            keying: Default::default(),
            sig_scopes: Default::default(),
            sig_off: Default::default(),
            const_cache: Default::default(),
            lit_cache: Default::default(),
            enum_cache: Default::default(),
            enum_typedefs: Default::default(),
            enum_strings: Default::default(),
            block_typedefs: HashMap::default(),
            spec_counts: HashMap::default(),
            spec_sets: HashMap::default(),
            named_sets: HashMap::default(),
            node_scope: Default::default(),
            locator: Locator::default(),
            base_cache: Default::default(),
            chain_cache: Default::default(),
            decl_cache: Default::default(),
            designs: false,
            block_consts: false,
            frames: Default::default(),
            ftypes: Default::default(),
            dim_visiting: Default::default(),
            invalid: Default::default(),
            inst: Default::default(),
        };
        for (i, t) in trees.iter().enumerate() {
            if t.isolated_unit {
                let s = b.new_scope(ScopeKind::Unit, &format!("$unit#{i}"), None);
                b.tree_units.push(s);
            } else {
                b.tree_units.push(0);
            }
        }
        b
    }

    pub(crate) fn unit_for(&self, tree: usize) -> usize {
        self.tree_units.get(tree).copied().unwrap_or(self.unit)
    }

    pub(crate) fn collect_names(&mut self) {
        use sv_syntax::SyntaxKind::*;
        for (ti, t) in self.trees.iter().enumerate() {
            for id in t.preorder() {
                let r = NodeRef { tree: ti, node: id };
                let k = t.kind(id);
                if k == InterfaceDecl {
                    if let Some(n) = t.child(id, Name) {
                        if let Some(&tok) = t.token_range(n).last() {
                            self.interfaces.entry(t.tokens[tok as usize].text.to_string()).or_insert(r);
                        }
                    }
                }
                let set = match k {
                    ClassDecl | TypedefDecl | ForwardTypedef | InterfaceDecl | ModuleDecl | ProgramDecl
                    | CovergroupDecl | PackageDecl | NetTypeDecl | CheckerDecl => &mut self.type_names,
                    FunctionDecl | TaskDecl | MethodPrototype | DpiImport => &mut self.sub_names,
                    _ => continue,
                };
                if let Some(n) = t.child(id, Name) {
                    if let Some(&tok) = t.token_range(n).last() {
                        set.insert(t.tokens[tok as usize].text.to_string());
                    }
                }
                let _ = r;
            }
            // `type T` parameters.
            for w in t.tokens.windows(2) {
                if &*w[0].text == "type" && w[1].kind == sv_syntax::TokenKind::Identifier {
                    self.type_names.insert(w[1].text.to_string());
                }
            }
        }
    }

    pub(crate) fn tree(&self, r: NodeRef) -> &'t Tree {
        &self.trees[r.tree]
    }

    pub(crate) fn kind(&self, r: NodeRef) -> SyntaxKind {
        self.tree(r).kind(r.node)
    }

    pub(crate) fn child(&self, r: NodeRef, k: SyntaxKind) -> Option<NodeRef> {
        self.tree(r).child(r.node, k).map(|node| NodeRef { tree: r.tree, node })
    }

    pub(crate) fn children(&self, r: NodeRef) -> Vec<NodeRef> {
        self.tree(r).children(r.node).map(|node| NodeRef { tree: r.tree, node }).collect()
    }

    /// The node's own tokens (not its children's), in order.
    pub(crate) fn own_tokens(&self, r: NodeRef) -> Vec<&'t str> {
        let t = self.tree(r);
        t.node(r.node)
            .children
            .iter()
            .filter_map(|c| match *c {
                sv_syntax::Child::Token(i) => Some(&*t.tokens[i as usize].text),
                _ => None,
            })
            .collect()
    }

    /// The node's first own token (see [`Self::own_tokens`]).
    pub(crate) fn first_own_tok(&self, r: NodeRef) -> Option<&'t str> {
        let t = self.tree(r);
        t.node(r.node).children.iter().find_map(|c| match *c {
            sv_syntax::Child::Token(i) => Some(&*t.tokens[i as usize].text),
            _ => None,
        })
    }

    pub(crate) fn tokens(&self, r: NodeRef) -> Vec<u32> {
        self.tree(r).token_range(r.node)
    }

    /// The node's only token, if it has exactly one.
    pub(crate) fn single_tok(&self, r: NodeRef) -> Option<&'t str> {
        match self.tree(r).token_bounds(r.node)? {
            (a, b) if a == b => Some(self.text(r.tree, a)),
            _ => None,
        }
    }

    pub(crate) fn text(&self, tree: usize, tok: u32) -> &'t str {
        &self.trees[tree].tokens[tok as usize].text
    }

    /// Last token of a Name node: the method of `C::f`, or the plain name.
    pub(crate) fn name_of(&self, r: NodeRef) -> Option<(String, u32)> {
        self.name_str(r).map(|(n, t)| (n.to_string(), t))
    }

    /// [`Self::name_of`] without copying the name.
    pub(crate) fn name_str(&self, r: NodeRef) -> Option<(&'t str, u32)> {
        let n = self.child(r, Name)?;
        let (_, t) = self.tree(n).token_bounds(n.node)?;
        Some((self.text(r.tree, t), t))
    }

    pub(crate) fn loc(&mut self, tree: usize, tok: u32) -> Loc {
        self.locator.loc(tree, &self.trees[tree], tok)
    }

    pub(crate) fn node_span(&mut self, r: NodeRef) -> SourceSpan {
        self.locator.node_span(r.tree, &self.trees[r.tree], r.node)
    }

    pub(crate) fn position(&mut self, tree: usize, o: sv_syntax::Origin) -> (u32, u32, u32) {
        self.locator.position(tree, &self.trees[tree], o)
    }

    pub(crate) fn new_scope(&mut self, kind: ScopeKind, name: &str, parent: Option<usize>) -> usize {
        self.scopes.push(Scope {
            kind,
            name: name.to_string(),
            parent,
            classes: Default::default(),
            typedefs: Default::default(),
            imports: Vec::new(),
            exports: Vec::new(),
            type_params: Default::default(),
            values: Default::default(),
            consts: Default::default(),
        });
        self.scopes.len() - 1
    }

    // ---- collection -----------------------------------------------------

    pub(crate) fn collect(&mut self) {
        for i in 0..self.trees.len() {
            let root = NodeRef { tree: i, node: self.trees[i].root };
            let u = self.unit_for(i);
            self.collect_scope(root, u);
        }
        self.specialized_generics();
        self.representatives();
    }

    pub(crate) fn collect_scope(&mut self, r: NodeRef, scope: usize) {
        for c in self.children(r) {
            match self.kind(c) {
                PackageDecl => {
                    let Some((name, _)) = self.name_of(c) else {
                        continue;
                    };
                    let s = match self.packages.get(&name) {
                        Some(&s) => s,
                        None => {
                            let s = self.new_scope(ScopeKind::Package, &name, Some(self.unit_for(c.tree)));
                            self.packages.insert(name.clone(), s);
                            s
                        }
                    };
                    if !self.package_nodes.iter().any(|&(ps, _)| ps == s) {
                        self.package_nodes.push((s, c));
                    }
                    self.node_scope.insert(c, s);
                    self.collect_scope(c, s);
                }
                ClassDecl => self.collect_class(c, scope),
                ModuleDecl | InterfaceDecl | ProgramDecl | CheckerDecl if self.designs => {
                    let Some((name, _)) = self.name_of(c) else {
                        continue;
                    };
                    let s = self.new_scope(ScopeKind::Design, &name, Some(scope));
                    self.node_scope.insert(c, s);
                    if let Some(h) = self.child(c, Header) {
                        // `module m import p::*; #(...)`
                        for i in self.children(h) {
                            if self.kind(i) == ImportDecl {
                                self.collect_import(i, s);
                            }
                        }
                    }
                    if let Some(pl) = self.child(c, Header).and_then(|h| self.child(h, ParamList)) {
                        self.collect_design_params(pl, s);
                    }
                    self.collect_scope(c, s);
                }
                GenerateRegion if self.designs => self.collect_scope(c, scope),
                IfGenerate | LoopGenerate | CaseGenerate | GenerateBlock | ElseClause
                    if self.designs && self.block_consts =>
                {
                    self.collect_block_consts(c, scope)
                }
                TypedefDecl | NetTypeDecl => {
                    if let Some((name, _)) = self.name_of(c) {
                        self.scopes[scope].typedefs.insert(name, c);
                    }
                }
                ImportDecl => self.collect_import(c, scope),
                ExportDecl => self.collect_export(c, scope),
                ParamDecl if self.designs && self.own_tokens(c).contains(&"type") => self.collect_type_params(c, scope),
                ParamDecl => self.collect_consts(c, scope),
                FunctionDecl | TaskDecl => {
                    // `function T C::f(...)`: an out-of-block body.
                    if let Some(n) = self.child(c, Name) {
                        let toks = self.tokens(n);
                        if toks.len() >= 3 {
                            let class = self.text(c.tree, toks[toks.len() - 3]).to_string();
                            let method = self.text(c.tree, toks[toks.len() - 1]).to_string();
                            self.bodies.entry((class, method)).or_insert(c);
                        } else if let Some(&t) = toks.last() {
                            let name = self.text(c.tree, t).to_string();
                            self.scopes[scope].values.entry(name).or_insert(Member::Sub { decl: c });
                        }
                    }
                }
                DpiImport => {
                    if let Some((name, _)) = self.name_of(c) {
                        self.scopes[scope].values.entry(name).or_insert(Member::Sub { decl: c });
                    }
                }
                DataDecl => {
                    for item in self.children(c) {
                        if self.kind(item) == Declarator {
                            if let Some((name, _)) = self.name_of(item) {
                                self.scopes[scope].values.entry(name).or_insert(Member::Var { decl: c, item });
                            }
                        }
                    }
                }
                _ => {}
            }
        }
    }

    /// `#(parameter type T = int, U = bit, int N = 1)` of a design unit.
    pub(crate) fn collect_block_consts(&mut self, r: NodeRef, scope: usize) {
        for c in self.children(r) {
            match self.kind(c) {
                IfGenerate | LoopGenerate | CaseGenerate | GenerateBlock | ElseClause | GenerateRegion => {
                    self.collect_block_consts(c, scope)
                }
                ParamDecl if !self.own_tokens(c).contains(&"type") => {
                    let fresh = self
                        .children(c)
                        .into_iter()
                        .filter(|d| self.kind(*d) == Declarator)
                        .all(|d| self.name_of(d).is_some_and(|n| !self.scopes[scope].consts.contains_key(&n.0)));
                    if fresh {
                        self.collect_consts(c, scope);
                    }
                }
                _ => {}
            }
        }
    }

    pub(crate) fn collect_design_params(&mut self, pl: NodeRef, s: usize) {
        let mut ty = false;
        for p in self.children(pl) {
            if self.kind(p) != ParamDecl {
                continue;
            }
            let own = self.own_tokens(p);
            if own.contains(&"type") {
                ty = true;
            } else if own.iter().any(|t| matches!(*t, "parameter" | "localparam")) || self.child(p, DataType).is_some()
            {
                ty = false;
            }
            if !ty {
                self.collect_consts(p, s);
                continue;
            }
            self.collect_type_params(p, s);
        }
    }

    /// The names of a `type` parameter declaration, with their defaults.
    pub(crate) fn collect_type_params(&mut self, p: NodeRef, s: usize) {
        {
            if let Some(n) = self.child(p, Name) {
                if let Some((name, _)) = self.tokens(n).last().map(|&t| (self.text(n.tree, t).to_string(), t)) {
                    let d = self.child(p, DataType);
                    self.scopes[s].type_params.insert(name, d);
                }
            }
            for d in self.children(p) {
                if self.kind(d) == Declarator {
                    if let Some((name, _)) = self.name_of(d) {
                        let v = self.children(d).into_iter().find(|c| !matches!(self.kind(*c), Name | Dim));
                        self.scopes[s].type_params.insert(name, v);
                    }
                }
            }
        }
    }

    /// `localparam int A = 1, B = A + 1;`
    pub(crate) fn collect_consts(&mut self, r: NodeRef, scope: usize) {
        if self.own_tokens(r).contains(&"type") {
            return;
        }
        let dt = self.child(r, DataType);
        for d in self.children(r) {
            if self.kind(d) != Declarator {
                continue;
            }
            if let Some((n, _)) = self.name_of(d) {
                let v = self.children(d).into_iter().find(|c| !matches!(self.kind(*c), Name | Dim));
                self.scopes[scope].consts.entry(n).or_insert((dt, v));
            }
        }
    }

    pub(crate) fn collect_import(&mut self, r: NodeRef, scope: usize) {
        let toks: Vec<&str> = self.tokens(r).iter().map(|&t| self.text(r.tree, t)).collect();
        // import a::*, b::x;
        let mut i = 1;
        while i + 2 < toks.len() {
            if toks[i + 1] == "::" {
                let item = if toks[i + 2] == "*" { None } else { Some(toks[i + 2].to_string()) };
                self.scopes[scope].imports.push((toks[i].to_string(), item));
                i += 3;
            } else {
                i += 1;
            }
            if i < toks.len() && toks[i] == "," {
                i += 1;
            }
        }
    }

    pub(crate) fn collect_export(&mut self, r: NodeRef, scope: usize) {
        let toks: Vec<&str> = self.tokens(r).iter().map(|&t| self.text(r.tree, t)).collect();
        // export *::*, a::*, b::x;
        let mut i = 1;
        while i + 2 < toks.len() {
            if toks[i + 1] == "::" {
                let pkg = if toks[i] == "*" { None } else { Some(toks[i].to_string()) };
                let item = if toks[i + 2] == "*" { None } else { Some(toks[i + 2].to_string()) };
                self.scopes[scope].exports.push((pkg, item));
                i += 3;
            } else {
                i += 1;
            }
            if i < toks.len() && toks[i] == "," {
                i += 1;
            }
        }
    }

    pub(crate) fn collect_class(&mut self, r: NodeRef, parent: usize) {
        let Some((name, _)) = self.name_of(r) else {
            return;
        };
        let idx = self.classes.len();
        let own = self.new_scope(ScopeKind::Class(idx), &name, Some(parent));
        let header = self.child(r, Header);
        let mut generic = false;
        let mut extends = None;
        let mut extra_extends = Vec::new();
        let mut implements = Vec::new();
        let mut params = Vec::new();
        if let Some(h) = header {
            if let Some(pl) = self.child(h, ParamList) {
                generic = true;
                // `type` carries over to the following parameters until a
                // data type or `parameter` says otherwise.
                let mut sticky_type = false;
                for p in self.children(pl) {
                    if self.kind(p) != ParamDecl {
                        continue;
                    }
                    let own_toks = self.own_tokens(p);
                    if own_toks.contains(&"type") {
                        sticky_type = true;
                    } else if own_toks.iter().any(|t| matches!(*t, "parameter" | "localparam"))
                        || self.child(p, DataType).is_some()
                    {
                        sticky_type = false;
                    }
                    let (pname, default) = if let Some(n) = self.child(p, Name) {
                        (self.tokens(n).last().map(|&t| self.text(n.tree, t).to_string()), self.child(p, DataType))
                    } else if let Some(d) = self.child(p, Declarator) {
                        let n = self.name_of(d).map(|(n, _)| n);
                        let v = self.children(d).into_iter().find(|c| !matches!(self.kind(*c), Name | Dim));
                        (n, v)
                    } else {
                        (None, None)
                    };
                    let Some(pname) = pname else { continue };
                    if sticky_type {
                        self.scopes[own].type_params.insert(pname.clone(), default);
                    } else {
                        let dt = self.child(p, DataType);
                        self.scopes[own].consts.insert(pname.clone(), (dt, default));
                    }
                    params.push((pname, sticky_type, default));
                }
            }
            // `implements` lists share the Extends node kind; separate `extends`
            // (including multi-extends for `interface class`) from `implements`.
            for e in self.children(h) {
                if self.kind(e) != Extends {
                    continue;
                }
                match self.own_tokens(e).first().copied() {
                    Some("extends") => {
                        let dts: Vec<NodeRef> =
                            self.children(e).into_iter().filter(|c| self.kind(*c) == DataType).collect();
                        if let Some((&first, rest)) = dts.split_first() {
                            if extends.is_none() {
                                extends = Some(first);
                                extra_extends.extend_from_slice(rest);
                            } else {
                                extra_extends.extend(dts);
                            }
                        }
                    }
                    Some("implements") => {
                        implements.extend(self.children(e).into_iter().filter(|c| self.kind(*c) == DataType));
                    }
                    _ => {}
                }
            }
        }
        let mut members = crate::fx::FxMap::default();
        for m in self.children(r) {
            match self.kind(m) {
                DataDecl => {
                    for item in self.children(m) {
                        if self.kind(item) == Declarator {
                            if let Some((n, _)) = self.name_of(item) {
                                members.entry(n).or_insert(Member::Var { decl: m, item });
                            }
                        }
                    }
                }
                FunctionDecl | TaskDecl | MethodPrototype => {
                    if let Some((n, _)) = self.name_of(m) {
                        members.entry(n).or_insert(Member::Sub { decl: m });
                    }
                }
                // An embedded covergroup is also a property of its type.
                CovergroupDecl => {
                    if let Some((n, _)) = self.name_of(m) {
                        members.entry(n).or_insert(Member::Var { decl: m, item: m });
                    }
                }
                _ => {}
            }
        }
        self.classes.push(ClassDef {
            name: name.clone(),
            node: r,
            parent,
            scope: own,
            generic,
            extends,
            extra_extends,
            implements,
            params,
            members,
        });
        self.scopes[parent].classes.entry(name).or_insert(idx);
        self.node_scope.insert(r, own);
        for c in self.children(r) {
            match self.kind(c) {
                ClassDecl => self.collect_class(c, own),
                TypedefDecl => {
                    if let Some((n, _)) = self.name_of(c) {
                        self.scopes[own].typedefs.insert(n, c);
                    }
                }
                ParamDecl => self.collect_consts(c, own),
                ImportDecl => self.collect_import(c, own),
                _ => {}
            }
        }
    }

    /// Identifiers used outside the name of their own declaration, each
    /// with the parameterized class whose body it is in (if any).
    pub(crate) fn collect_name_uses(
        &self,
        tree: usize,
        generics: &HashSet<&str>,
        uses: &mut HashSet<(String, Option<String>)>,
    ) {
        let t = &self.trees[tree];
        let mut own = HashSet::default();
        // Token ranges of generic class bodies (and their out-of-block
        // methods), innermost last after sorting by start.
        let mut regions: Vec<(u32, u32, String)> = Vec::new();
        for n in t.preorder() {
            let k = t.kind(n);
            match k {
                ClassDecl | ForwardTypedef | EndLabel | FunctionDecl | TaskDecl => {
                    if let Some(name) = t.child(n, Name) {
                        own.extend(t.token_range(name));
                    }
                    if k == EndLabel {
                        own.extend(t.token_range(n));
                    }
                }
                _ => {}
            }
            let owner = match k {
                ClassDecl => t.child(n, Name).and_then(|x| t.token_range(x).last().copied()),
                FunctionDecl | TaskDecl => t.child(n, Name).and_then(|x| {
                    let r = t.token_range(x);
                    (r.len() >= 3).then(|| r[r.len() - 3])
                }),
                _ => None,
            };
            if let Some(o) = owner {
                let name = &*t.tokens[o as usize].text;
                if generics.contains(name) {
                    let r = t.token_range(n);
                    if let (Some(&lo), Some(&hi)) = (r.first(), r.last()) {
                        regions.push((lo, hi, name.to_string()));
                    }
                }
            }
        }
        for (i, tok) in t.tokens.iter().enumerate() {
            let i = i as u32;
            if tok.kind != sv_syntax::TokenKind::Identifier || own.contains(&i) || !generics.contains(&*tok.text) {
                continue;
            }
            // The innermost generic region holding the use.
            let owner = regions
                .iter()
                .filter(|(lo, hi, _)| *lo <= i && i <= *hi)
                .min_by_key(|(lo, hi, _)| hi - lo)
                .map(|(_, _, n)| n.clone());
            uses.insert((tok.text.to_string(), owner));
        }
    }

    /// Parameterized classes something specializes: used from code that is
    /// itself elaborated (anything outside an unspecialized generic class).
    pub(crate) fn specialized_generics(&mut self) {
        let generics: HashSet<&str> = self.classes.iter().filter(|c| c.generic).map(|c| c.name.as_str()).collect();
        let mut uses = HashSet::default();
        for i in 0..self.trees.len() {
            self.collect_name_uses(i, &generics, &mut uses);
        }
        let mut live: crate::fx::FxSet<String> = Default::default();
        loop {
            let before = live.len();
            for (name, owner) in &uses {
                if owner.as_ref().is_none_or(|o| live.contains(o) && o != name) {
                    live.insert(name.clone());
                }
            }
            if live.len() == before {
                break;
            }
        }
        self.used_names = live;
    }

    /// Innermost scope around each token range: classes, packages and the
    /// out-of-block bodies of class methods.
    pub(crate) fn regions(&self, tree: usize) -> Vec<(u32, u32, usize)> {
        let t = &self.trees[tree];
        let mut out = Vec::new();
        let mut stack = vec![(t.root, self.unit_for(tree))];
        while let Some((n, scope)) = stack.pop() {
            let r = NodeRef { tree, node: n };
            let mut inner = scope;
            if let Some(&s) = self.node_scope.get(&r) {
                inner = s;
            } else if matches!(t.kind(n), FunctionDecl | TaskDecl) {
                // `function T C::f` belongs to class C.
                if let Some(name) = t.child(n, Name) {
                    let toks = t.token_range(name);
                    if toks.len() >= 3 {
                        let class = &*t.tokens[toks[toks.len() - 3] as usize].text;
                        if let Some(Found::Class(c)) = self.lookup(class, scope, 0) {
                            inner = self.classes[c].scope;
                        }
                    }
                }
            }
            if inner != scope {
                let r = t.token_range(n);
                if let (Some(&lo), Some(&hi)) = (r.first(), r.last()) {
                    out.push((lo, hi, inner));
                }
            }
            if matches!(t.kind(n), ClassDecl | PackageDecl | SourceFile | FunctionDecl | TaskDecl) || inner != scope {
                for c in t.children(n) {
                    stack.push((c, inner));
                }
            }
        }
        out
    }

    pub(crate) fn scope_at(regions: &ScopeMap, tok: u32, unit: usize) -> usize {
        match regions.by_tok.get(tok as usize) {
            Some(&s) if s != u32::MAX => s as usize,
            _ => unit,
        }
    }

    /// [`Self::regions`] indexed by token.
    pub(crate) fn scope_map(&self, tree: usize) -> ScopeMap {
        ScopeMap::new(&self.regions(tree), self.trees[tree].tokens.len())
    }

    /// The generic class whose (unspecialized) body holds `scope`, if any.
    pub(crate) fn generic_owner(&self, scope: usize) -> Option<usize> {
        let mut cur = Some(scope);
        while let Some(s) = cur {
            if let ScopeKind::Class(c) = self.scopes[s].kind {
                if self.classes[c].generic {
                    return Some(c);
                }
            }
            cur = self.scopes[s].parent;
        }
        None
    }

    /// For each specialized generic class, the specialization that prints
    /// first (slang reads the definition's members from that one).
    pub(crate) fn representatives(&mut self) {
        self.collect_block_typedefs();
        // Every specialization by its printed form. Uses inside a generic
        // class that depend on its parameters specialize once per
        // specialization of that class, so this runs to a fixpoint.
        // Keyed by the canonical form (bindings resolved through typedefs
        // and parameters), holding the printed form and the bindings.
        let mut uses = Vec::new();
        let generic: crate::fx::FxSet<&str> =
            self.classes.iter().filter(|c| c.generic).map(|c| c.name.as_str()).collect();
        for tree in 0..self.trees.len() {
            let regions = self.scope_map(tree);
            let t = &self.trees[tree];
            for n in t.preorder() {
                if !matches!(t.kind(n), DataType | NameExpr | ScopedExpr) {
                    continue;
                }
                if t.kind(n) == ScopedExpr && t.child(n, ParamList).is_none() {
                    continue;
                }
                let r = NodeRef { tree, node: n };
                let Some((first, _)) = t.token_bounds(n) else { continue };
                if t.tokens[first as usize].kind != sv_syntax::TokenKind::Identifier {
                    continue;
                }
                let toks = t.token_range(n);
                // Only a class named right here specializes it (not one a
                // typedef or parameter stands for).
                let head = toks.iter().take_while(|&&k| &*t.tokens[k as usize].text != "#").last().unwrap_or(&first);
                let head = &*t.tokens[*head as usize].text;
                if !generic.contains(head) {
                    continue;
                }
                let scope = Self::scope_at(&regions, first, self.unit_for(tree));
                let owner = self.generic_owner(scope);
                // The enclosing generic class (innermost first) whose
                // parameters the use depends on.
                let mut dependent = None;
                let mut cur = owner;
                while let Some(g) = cur {
                    if self.uses_type_param(r, g) {
                        dependent = Some(g);
                        break;
                    }
                    cur = self.scopes[self.classes[g].parent]
                        .parent
                        .and_then(|_| self.generic_owner(self.classes[g].parent));
                }
                uses.push(SpecUse { r, scope, head: head.to_string(), owner, dependent });
            }
        }
        // Representatives come from the named specializations only.
        let specs = self.spec_fixpoint(&uses, false);
        // The engine also elaborates each definition's default
        // specialization, and the uses inside it, so counts run the
        // fixpoint again seeded with the defaults.
        let full = self.spec_fixpoint(&uses, true);
        if let Ok(only) = std::env::var("SV_SPECS_LIST") {
            for (c, m) in &full {
                if self.classes[*c].name == only {
                    for (k, (shown, _)) in m {
                        eprintln!("{k}  =>  {shown}");
                    }
                }
            }
        }
        for c in 0..self.classes.len() {
            if self.classes[c].generic {
                self.spec_counts.insert(c, full.get(&c).map_or(0, |m| m.len()));
            }
        }
        self.spec_sets = full;
        self.named_sets = specs.clone();
        self.rep_env = specs
            .into_iter()
            .filter_map(|(c, m)| m.into_values().min_by(|a, b| a.0.cmp(&b.0)).map(|(_, env)| (c, env)))
            .collect();
        self.chain_cache.borrow_mut().clear();
    }

    pub(crate) fn collect_block_typedefs(&mut self) {
        let mut out: BlockTypedefs = HashMap::default();
        for (ti, t) in self.trees.iter().enumerate() {
            let mut stack = vec![t.root];
            while let Some(n) = stack.pop() {
                let in_block = !matches!(t.kind(n), ClassDecl | PackageDecl | ModuleDecl | InterfaceDecl | ProgramDecl)
                    && n != t.root;
                for c in t.children(n) {
                    if in_block && t.kind(c) == TypedefDecl {
                        let (Some(nm), Some((lo, hi)), Some((at, _))) =
                            (t.child(c, Name), t.token_bounds(n), t.token_bounds(c))
                        else {
                            continue;
                        };
                        out.entry(t.bare_text(nm)).or_default().push((ti, lo, hi, at, NodeRef { tree: ti, node: c }));
                    }
                    stack.push(c);
                }
            }
        }
        self.block_typedefs = out;
    }

    /// A typedef declared earlier in a block around `at`, innermost first.
    pub(crate) fn block_typedef(&self, name: &str, at: NodeRef) -> Option<NodeRef> {
        let first = self.trees[at.tree].token_bounds(at.node)?.0;
        self.block_typedefs
            .get(name)?
            .iter()
            .filter(|(t, lo, hi, decl, _)| *t == at.tree && *lo <= first && first <= *hi && *decl < first)
            .min_by_key(|(_, lo, hi, _, _)| hi - lo)
            .map(|x| x.4)
    }

    /// `env` with every unbound parameter of `c` bound to its default; a
    /// default sees the parameters before it (`type RSP = REQ`).
    pub(crate) fn complete_env(&self, c: usize, env: &Env) -> Env {
        let mut full: HashMap<String, Bound> = (**env).clone();
        for (name, _, d) in &self.classes[c].params {
            if full.contains_key(name) {
                continue;
            }
            if let Some(d) = d {
                let prev = std::rc::Rc::new(full.clone());
                full.insert(name.clone(), Bound { node: *d, scope: self.classes[c].scope, env: prev, vals: None });
            }
        }
        std::rc::Rc::new(full)
    }

    /// Specializations reachable from the uses, to a fixpoint, keyed by
    /// the canonical form and holding the printed form and bindings. With
    /// `defaults`, every generic's default specialization is a seed and
    /// code in any generic with one is elaborated.
    pub(crate) fn spec_fixpoint(&self, uses: &[SpecUse], defaults: bool) -> SpecSets {
        let mut specs: SpecSets = HashMap::default();
        // Each class's specialization keys in the order they were added
        // (entries are only ever added).
        let mut order: crate::fx::FxMap<usize, Vec<String>> = Default::default();
        if defaults {
            for c in 0..self.classes.len() {
                if self.classes[c].generic && self.classes[c].params.iter().all(|p| p.2.is_some()) {
                    let env = self.complete_env(c, &Env::default());
                    let key = self.class_key(c, &env);
                    let shown = self.print_class(c, &env, 0);
                    let m = specs.entry(c).or_default();
                    if !m.contains_key(&key) {
                        order.entry(c).or_default().push(key.clone());
                    }
                    m.insert(key, (shown, env));
                }
            }
        }
        // Whether each class's name is used (code inside an unspecialized
        // generic is never elaborated).
        let used: Vec<bool> = self.classes.iter().map(|k| self.used_names.contains(&k.name)).collect();
        // The (use, specialization) pairs already resolved: resolving one
        // again gives the same key, so only new specializations are visited:
        // a use has seen the first `seen[ui]` keys of its class's `order`
        // (and its one environment when it depends on none).
        let mut seen: Vec<usize> = vec![0; uses.len()];
        for _round in 0..32 {
            let mut changed = false;
            for (ui, u) in uses.iter().enumerate() {
                if let Some(g) = u.owner {
                    let live = used[g] || (defaults && specs.contains_key(&g));
                    if !live {
                        continue;
                    }
                }
                let envs: Vec<(String, Env)> = match u.dependent {
                    None if seen[ui] == 0 => {
                        seen[ui] = 1;
                        vec![(String::new(), Env::default())]
                    }
                    None => Vec::new(),
                    Some(g) => match (specs.get(&g), order.get(&g)) {
                        (Some(m), Some(o)) if o.len() > seen[ui] => {
                            // In key order, as the map lists them.
                            let mut new: Vec<(String, Env)> =
                                o[seen[ui]..].iter().map(|k| (k.clone(), m[k].1.clone())).collect();
                            new.sort_by(|a, b| a.0.cmp(&b.0));
                            seen[ui] = o.len();
                            new
                        }
                        _ => Vec::new(),
                    },
                };
                for (_ek, env) in envs {
                    let mut info = self.resolve_env(u.r, u.scope, &env, 0);
                    // `C #(..)::member` specializes C.
                    let named = matches!(info.resolved, Resolved::Class(c) if self.classes[c].name == u.head);
                    if defaults && !named && self.child(u.r, ParamList).is_some() {
                        let toks = self.own_tokens(u.r);
                        let at = toks.iter().position(|t| *t == u.head.as_str());
                        let path: Vec<&str> =
                            toks[..at.map_or(0, |a| a + 1)].iter().copied().filter(|t| *t != "::").collect();
                        let found = match path.len() {
                            0 => None,
                            1 => self.lookup(path[0], u.scope, 0),
                            _ => self.lookup_path(&path, u.scope, 0),
                        };
                        if let Some(Found::Class(c)) = found {
                            info.args = self.bind_args(c, u.r, u.scope, &env);
                            info.resolved = Resolved::Class(c);
                        }
                    }
                    let Resolved::Class(c) = info.resolved else {
                        continue;
                    };
                    if self.classes[c].name != u.head || !self.classes[c].generic {
                        continue;
                    }
                    let key = self.class_key(c, &info.args);
                    let m = specs.entry(c).or_default();
                    if m.len() < 256 && !m.contains_key(&key) {
                        order.entry(c).or_default().push(key.clone());
                        let shown = self.print_class(c, &info.args, 0);
                        let env = if defaults { self.complete_env(c, &info.args) } else { info.args };
                        m.insert(key, (shown, env));
                        changed = true;
                    }
                }
            }
            if !changed {
                break;
            }
        }
        specs
    }

    /// Whether a type use depends on a parameter of generic class `g`,
    /// directly or through typedefs and type arguments.
    pub(crate) fn uses_type_param(&self, r: NodeRef, g: usize) -> bool {
        let scope = {
            // Resolve from inside g, where its parameters are visible.
            self.classes[g].scope
        };
        self.depends(r, scope, g, 0)
    }

    pub(crate) fn depends(&self, r: NodeRef, scope: usize, g: usize, depth: usize) -> bool {
        if depth > 16 {
            return false;
        }
        let gscope = self.classes[g].scope;
        let toks: Vec<&str> = self.tokens(r).iter().map(|&t| self.text(r.tree, t)).collect();
        // Every identifier in the use (names, arguments, dimensions).
        for (k, name) in toks.iter().enumerate() {
            if k > 0 && toks[k - 1] == "::" {
                continue;
            }
            if self.classes[g].params.iter().any(|p| p.0 == *name) {
                return true;
            }
            match self.lookup(name, scope, depth + 1) {
                Some(Found::Param(_, s)) if s == gscope => return true,
                Some(Found::Typedef(t, s)) if self.is_within(s, gscope) => {
                    if let Some(dt) = self.child(t, DataType) {
                        if self.depends(dt, s, g, depth + 1) {
                            return true;
                        }
                    }
                }
                _ => {}
            }
        }
        false
    }

    /// `s` is `outer` or nested in it.
    pub(crate) fn is_within(&self, s: usize, outer: usize) -> bool {
        let mut cur = Some(s);
        while let Some(x) = cur {
            if x == outer {
                return true;
            }
            cur = self.scopes[x].parent;
        }
        false
    }

    /// A specialization as slang prints it: `name#(arg,...)`.
    pub(crate) fn print_class(&self, c: usize, env: &Env, depth: usize) -> String {
        self.class_string(c, env, depth)
    }

    // ---- lookup -----------------------------------------------------------

    /// A name seen from `scope`: a class, a typedef (with the scope it lives
    /// in) or nothing.
    pub(crate) fn lookup(&self, name: &str, scope: usize, depth: usize) -> Option<Found> {
        if depth > 32 {
            return None;
        }
        let mut cur = Some(scope);
        while let Some(s) = cur {
            if let Some(f) = self.lookup_in(name, s, depth) {
                return Some(f);
            }
            cur = self.scopes[s].parent;
        }
        None
    }

    /// Declared in `s`, inherited into it (classes) or imported into it.
    pub(crate) fn lookup_in(&self, name: &str, s: usize, depth: usize) -> Option<Found> {
        let sc = &self.scopes[s];
        if let Some(d) = sc.type_params.get(name) {
            return Some(Found::Param(*d, s));
        }
        if let Some(&c) = sc.classes.get(name) {
            return Some(Found::Class(c));
        }
        if let Some(&t) = sc.typedefs.get(name) {
            return Some(Found::Typedef(t, s));
        }
        if let ScopeKind::Class(c) = sc.kind {
            // Inherited typedefs, nested classes and parameters (including multi-extends on interface classes).
            if let Some(b) = self.base_of(c, depth + 1) {
                let bs = self.classes[b].scope;
                if bs != s {
                    if let Some(f) = self.lookup_in(name, bs, depth + 1) {
                        return Some(f);
                    }
                }
            }
            for eb in self.extra_bases_of(c, depth + 1) {
                let bs = self.classes[eb].scope;
                if bs != s {
                    if let Some(f) = self.lookup_in(name, bs, depth + 1) {
                        return Some(f);
                    }
                }
            }
        }
        for (pkg, item) in &sc.imports {
            if item.as_deref().is_some_and(|i| i != name) {
                continue;
            }
            if let Some(&p) = self.packages.get(pkg) {
                if p != s {
                    if let Some(f) = self.lookup_pkg_public(p, name, depth + 1) {
                        return Some(f);
                    }
                }
            }
        }
        None
    }

    pub(crate) fn lookup_pkg_public(&self, p: usize, name: &str, depth: usize) -> Option<Found> {
        if depth > 32 {
            return None;
        }
        let ps = &self.scopes[p];
        if let Some(&c) = ps.classes.get(name) {
            return Some(Found::Class(c));
        }
        if let Some(&t) = ps.typedefs.get(name) {
            return Some(Found::Typedef(t, p));
        }
        for (exp_pkg, exp_item) in &ps.exports {
            if exp_item.as_deref().is_some_and(|i| i != name) {
                continue;
            }
            for (imp_pkg, imp_item) in &ps.imports {
                if exp_pkg.as_deref().is_some_and(|ep| ep != imp_pkg) {
                    continue;
                }
                if imp_item.as_deref().is_some_and(|i| i != name) {
                    continue;
                }
                if let Some(&src) = self.packages.get(imp_pkg) {
                    if src != p {
                        if let Some(f) = self.lookup_pkg_public(src, name, depth + 1) {
                            return Some(f);
                        }
                    }
                }
            }
        }
        None
    }

    pub(crate) fn base_of(&self, c: usize, depth: usize) -> Option<usize> {
        self.base_env(c, &Env::default(), depth).map(|(b, _)| b)
    }

    pub(crate) fn extra_bases_of(&self, c: usize, depth: usize) -> Vec<usize> {
        if depth > 32 {
            return Vec::new();
        }
        let parent = self.classes[c].parent;
        self.classes[c]
            .extra_extends
            .iter()
            .filter_map(|&dt| match self.resolve_env(dt, parent, &Env::default(), depth + 1).resolved {
                Resolved::Class(b) if b != c => Some(b),
                _ => None,
            })
            .collect()
    }

    pub(crate) fn resolve_class_ref(&self, dt: NodeRef, c: usize, env: &Env, depth: usize) -> (String, Option<usize>) {
        if depth > 32 {
            return (String::new(), None);
        }
        let parent = self.classes[c].parent;
        let first = self.tokens(dt).first().map(|&t| self.text(dt.tree, t)).unwrap_or("");
        let own = self.classes[c].scope;
        let mut full = (**env).clone();
        for (name, is_type, default) in &self.classes[c].params {
            if *is_type && !full.contains_key(name) {
                if let Some(d) = default {
                    let prev = std::rc::Rc::new(full.clone());
                    full.insert(name.clone(), Bound { node: *d, scope: parent, env: prev, vals: None });
                }
            }
        }
        let env = &std::rc::Rc::new(full);
        let info = if let Some(b) = env.get(first) {
            self.resolve_env(b.node, b.scope, &b.env, depth + 1)
        } else if self.scopes[own].type_params.contains_key(first) {
            DeclTypeInfo { resolved: Resolved::Other, shape: TypeShape::Other, args: Env::default() }
        } else {
            self.resolve_env(dt, parent, env, depth + 1)
        };
        match info.resolved {
            Resolved::Class(b) if b != c => (self.classes[b].name.clone(), Some(b)),
            _ => {
                let dt = if self.kind(dt) == TypeExpr { self.child(dt, DataType).unwrap_or(dt) } else { dt };
                let toks: Vec<&str> = self.tokens(dt).iter().map(|&t| self.text(dt.tree, t)).collect();
                let end = toks.iter().position(|t| *t == "#").unwrap_or(toks.len());
                (toks[..end].last().copied().unwrap_or("").to_string(), None)
            }
        }
    }

    /// The base class of `c` specialized with `env`, and the base's own
    /// type arguments.
    pub(crate) fn base_env(&self, c: usize, env: &Env, depth: usize) -> Option<(usize, Env)> {
        if depth > 32 {
            return None;
        }
        if env.is_empty() {
            if let Some(hit) = self.base_cache.borrow().get(&c) {
                return hit.clone();
            }
            let r = self.base_env_uncached(c, env, depth);
            self.base_cache.borrow_mut().insert(c, r.clone());
            return r;
        }
        self.base_env_uncached(c, env, depth)
    }

    pub(crate) fn base_env_uncached(&self, c: usize, env: &Env, depth: usize) -> Option<(usize, Env)> {
        let dt = self.classes[c].extends?;
        let parent = self.classes[c].parent;
        // The class's own type parameters are visible in its extends clause
        // (`extends BASE`); nothing else of its scope is.
        let first = self.tokens(dt).first().map(|&t| self.text(dt.tree, t)).unwrap_or("");
        let own = self.classes[c].scope;
        // The extends clause sees the class's own parameters: bound by
        // `env`, else their defaults.
        let mut full = (**env).clone();
        for (name, is_type, default) in &self.classes[c].params {
            if *is_type && !full.contains_key(name) {
                if let Some(d) = default {
                    // A default sees the parameters before it.
                    let prev = std::rc::Rc::new(full.clone());
                    full.insert(name.clone(), Bound { node: *d, scope: parent, env: prev, vals: None });
                }
            }
        }
        let env = &std::rc::Rc::new(full);
        let info = if let Some(b) = env.get(first) {
            self.resolve_env(b.node, b.scope, &b.env, depth + 1)
        } else if self.scopes[own].type_params.contains_key(first) {
            return None;
        } else {
            self.resolve_env(dt, parent, env, depth + 1)
        };
        match info.resolved {
            Resolved::Class(b) if b != c => Some((b, info.args)),
            _ => None,
        }
    }

    /// `c` and its bases, with type arguments followed through.
    pub(crate) fn chain(&self, c: usize) -> Vec<usize> {
        let mut out = vec![c];
        let mut cur = (c, self.rep_env.get(&c).cloned().unwrap_or_default());
        while out.len() <= self.classes.len() {
            let Some(next) = self.base_env(cur.0, &cur.1, 0) else {
                break;
            };
            out.push(next.0);
            cur = next;
        }
        out
    }

    /// Resolves a type (a DataType, or a name expression standing for a
    /// type) seen from `scope`, with type parameters bound by `env`.
    pub(crate) fn resolve_env(&self, dt: NodeRef, scope: usize, env: &Env, depth: usize) -> DeclTypeInfo {
        let other = DeclTypeInfo { resolved: Resolved::Other, shape: TypeShape::Other, args: Env::default() };
        if depth > 32 {
            return other;
        }
        let dt = if self.kind(dt) == TypeExpr { self.child(dt, DataType).unwrap_or(dt) } else { dt };
        let toks: Vec<&str> = self.tokens(dt).iter().map(|&t| self.text(dt.tree, t)).collect();
        let Some(&first) = toks.first() else {
            return other;
        };
        if first == "virtual" || first == "interface" {
            return DeclTypeInfo { resolved: Resolved::Vif, ..other };
        }
        if matches!(first, "struct" | "union") {
            let packed = toks.get(1).is_some_and(|t| *t == "packed")
                || toks.get(2).is_some_and(|t| *t == "packed")
                || (first == "union" && toks.contains(&"soft"));
            let shape = if packed { TypeShape::Other } else { TypeShape::UnpackedStruct };
            return DeclTypeInfo { shape, ..other };
        }
        if self.trees[dt.tree].tokens[self.tokens(dt)[0] as usize].kind != sv_syntax::TokenKind::Identifier {
            let resolved = match first {
                "string" => Resolved::Str,
                "event" => Resolved::Event,
                "enum" => Resolved::Enum,
                _ => Resolved::Other,
            };
            return DeclTypeInfo { resolved, ..other };
        }
        // `a::b::c`, stopping at `#(` and dimensions.
        let mut path = vec![first];
        let mut i = 1;
        loop {
            // `C#(...)::T`: the arguments do not name anything here.
            let mut j = i;
            if toks.get(j) == Some(&"#") && toks.get(j + 1) == Some(&"(") {
                let mut depth = 0;
                j += 1;
                while j < toks.len() {
                    match toks[j] {
                        "(" => depth += 1,
                        ")" => {
                            depth -= 1;
                            if depth == 0 {
                                j += 1;
                                break;
                            }
                        }
                        _ => {}
                    }
                    j += 1;
                }
            }
            if j + 1 < toks.len() && toks[j] == "::" {
                path.push(toks[j + 1]);
                i = j + 2;
            } else {
                break;
            }
        }
        if path.len() == 1 {
            if let Some(b) = env.get(first) {
                return self.resolve_env(b.node, b.scope, &b.env, depth + 1);
            }
        }
        let (found, found_env) = if path.len() == 1 {
            (self.lookup(path[0], scope, depth + 1), env.clone())
        } else if let Some((f, fe)) = self.lookup_type_with_env(dt, scope, env) {
            (Some(f), fe)
        } else {
            (self.lookup_path(&path, scope, depth + 1), env.clone())
        };
        match found {
            Some(Found::Class(c)) => DeclTypeInfo {
                resolved: Resolved::Class(c),
                shape: TypeShape::Other,
                args: self.bind_args(c, dt, scope, env),
            },
            Some(Found::Typedef(t, s)) => {
                let tenv = if found_env.is_empty() && matches!(self.scopes[s].kind, ScopeKind::Class(_)) {
                    self.scope_env(s, &found_env)
                } else {
                    found_env
                };
                self.resolve_typedef(t, s, &tenv, depth + 1)
            }
            Some(Found::Param(Some(d), s)) => {
                // A type parameter: its default, which is what the
                // definition's own specialization uses.
                // Earlier parameters are visible in a default.
                self.resolve_env(d, s, env, depth + 1)
            }
            None => {
                if matches!(path.as_slice(), ["process", "state"] | ["std", "process", "state"]) {
                    return DeclTypeInfo {
                        resolved: Resolved::Std("process::state"),
                        shape: TypeShape::Other,
                        ..other
                    };
                }
                let name = if path.len() == 2 && path[0] == "std" { path[1] } else { path[0] };
                match (path.len() == 1 || (path.len() == 2 && path[0] == "std"), name) {
                    (true, "process") => DeclTypeInfo { resolved: Resolved::Std("process"), ..other },
                    (true, "semaphore") => DeclTypeInfo { resolved: Resolved::Std("semaphore"), ..other },
                    (true, "mailbox") => DeclTypeInfo { resolved: Resolved::Std("mailbox"), ..other },
                    _ => other,
                }
            }
            _ => other,
        }
    }

    /// The type arguments in `#(...)` after a class name.
    pub(crate) fn bind_args(&self, c: usize, node: NodeRef, scope: usize, env: &Env) -> Env {
        let Some(pl) = self.child(node, ParamList) else {
            return Env::default();
        };
        self.bind_args_from_pl(c, pl, scope, env)
    }

    pub(crate) fn bind_args_from_pl(&self, c: usize, pl: NodeRef, scope: usize, env: &Env) -> Env {
        let Some(al) = self.child(pl, ArgList) else {
            return Env::default();
        };
        let params = &self.classes[c].params;
        let captured_vals = Some(self.inst.borrow().clone());
        let mut map = HashMap::default();
        let mut pos = 0;
        for a in self.children(al) {
            if self.kind(a) != Arg {
                continue;
            }
            let own = self.own_tokens(a);
            let name = if own.first() == Some(&".") {
                own.get(1).map(|s| s.to_string())
            } else {
                pos += 1;
                params.get(pos - 1).map(|p| p.0.clone())
            };
            let Some(name) = name else { continue };
            let Some(value) = self.children(a).into_iter().next() else {
                continue;
            };
            if params.iter().any(|p| p.0 == name) {
                map.insert(name, Bound { node: value, scope, env: env.clone(), vals: captured_vals.clone() });
            }
        }
        std::rc::Rc::new(map)
    }

    pub(crate) fn lookup_path(&self, path: &[&str], scope: usize, depth: usize) -> Option<Found> {
        // The first segment is a package or a class.
        let mut cur = if let Some(&p) = self.packages.get(path[0]) {
            p
        } else {
            match self.lookup(path[0], scope, depth)? {
                Found::Class(c) => self.classes[c].scope,
                // `typedef C #(T) t;` then `t::x`.
                Found::Typedef(t, s) => match self.resolve_typedef(t, s, &Env::default(), depth + 1).resolved {
                    Resolved::Class(c) => self.classes[c].scope,
                    _ => return None,
                },
                _ => return None,
            }
        };
        for (k, seg) in path[1..].iter().enumerate() {
            let last = k == path.len() - 2;
            let f = self.lookup_in(seg, cur, depth + 1)?;
            if last {
                return Some(f);
            }
            match f {
                Found::Class(c) => cur = self.classes[c].scope,
                _ => return None,
            }
        }
        None
    }

    pub(crate) fn resolve_typedef(&self, td: NodeRef, scope: usize, env: &Env, depth: usize) -> DeclTypeInfo {
        let Some(dt) = self.child(td, DataType) else {
            return DeclTypeInfo { resolved: Resolved::Other, shape: TypeShape::Other, args: Env::default() };
        };
        let mut info = self.resolve_env(dt, scope, env, depth + 1);
        // Unpacked dimensions after the typedef's name.
        if let Some(d) = self.children(td).into_iter().find(|c| self.kind(*c) == Dim) {
            info.shape = self.dim_shape(d, scope, depth);
        }
        info
    }

    /// The array kind of one unpacked dimension.
    pub(crate) fn dim_shape(&self, d: NodeRef, scope: usize, depth: usize) -> TypeShape {
        let toks: Vec<&str> = self.tokens(d).iter().map(|&t| self.text(d.tree, t)).collect();
        let inner = &toks[1..toks.len().saturating_sub(1)];
        match inner {
            [] => TypeShape::DynamicArray,
            ["$", ..] => TypeShape::Queue,
            ["*"] => TypeShape::AssociativeArray,
            [t] if sv_syntax::is_builtin_type(t) => TypeShape::AssociativeArray,
            _ => {
                // `[name]`: a type makes it associative, a value fixed.
                let first = inner[0];
                let is_type = inner.len() == 1
                    && self.tree(d).tokens[self.tokens(d)[1] as usize].kind == sv_syntax::TokenKind::Identifier
                    && matches!(
                        self.lookup(first, scope, depth + 1),
                        Some(Found::Class(_)) | Some(Found::Typedef(..)) | Some(Found::Param(..))
                    );
                if is_type {
                    TypeShape::AssociativeArray
                } else {
                    TypeShape::FixedUnpackedArray
                }
            }
        }
    }

    // ---- model --------------------------------------------------------------

    pub(crate) fn finish(mut self) -> Design {
        // Ids: plain classes first, then parameterized definitions, as in
        // slang's model.
        let mut order: Vec<usize> = (0..self.classes.len()).filter(|&c| !self.classes[c].generic).collect();
        order.extend((0..self.classes.len()).filter(|&c| self.classes[c].generic));
        let mut ids = vec![0 as ClassId; self.classes.len()];
        for (id, &c) in order.iter().enumerate() {
            ids[c] = id as ClassId;
        }
        let mut out = Vec::with_capacity(order.len());
        for (id, &c) in order.iter().enumerate() {
            out.push(self.make_class(c, id as ClassId, &ids));
        }
        // A definition nothing specialized takes its base, extra bases, and implements by name.
        for i in 0..out.len() {
            if out[i].base.is_none() && !out[i].base_name.is_empty() {
                let name = out[i].base_name.clone();
                if let Some(b) = out.iter().position(|c| c.name == name) {
                    if b != i {
                        out[i].base = Some(b as ClassId);
                    }
                }
            }
            if out[i].extra_bases.len() < out[i].extra_base_names.len() {
                let names = out[i].extra_base_names.clone();
                let mut resolved = out[i].extra_bases.clone();
                for name in names {
                    if let Some(b) = out.iter().position(|c| c.name == name) {
                        if b != i && !resolved.contains(&(b as ClassId)) {
                            resolved.push(b as ClassId);
                        }
                    }
                }
                out[i].extra_bases = resolved;
            }
            if out[i].implements.len() < out[i].implements_names.len() {
                let names = out[i].implements_names.clone();
                let mut resolved = out[i].implements.clone();
                for name in names {
                    if let Some(b) = out.iter().position(|c| c.name == name) {
                        if b != i && !resolved.contains(&(b as ClassId)) {
                            resolved.push(b as ClassId);
                        }
                    }
                }
                out[i].implements = resolved;
            }
        }
        // Specialized classes record their resolved inheritance lineage
        // (including type-parameterized bases); unspecialized generic classes
        // leave `lineage` empty.
        for (id, &c) in order.iter().enumerate() {
            if !self.classes[c].generic || self.used_names.contains(&self.classes[c].name) {
                out[id].lineage = self.chain(c).into_iter().map(|x| ids[x]).collect();
            }
        }
        let pkg_nodes = std::mem::take(&mut self.package_nodes);
        let mut packages = Vec::with_capacity(pkg_nodes.len());
        for (ps, pn) in pkg_nodes {
            let name = self.scopes[ps].name.clone();
            let (_, tok) = self.name_of(pn).unwrap_or_default();
            let loc = self.loc(pn.tree, tok);
            let span = self.node_span(pn);
            let imports = self.scopes[ps]
                .imports
                .iter()
                .map(|(pkg, item)| format!("{pkg}::{}", item.as_deref().unwrap_or("*")))
                .collect();
            let mut typedefs = Vec::new();
            for ch in self.children(pn) {
                if self.kind(ch) == TypedefDecl {
                    if let Some((tname, ttok)) = self.name_of(ch) {
                        typedefs.push(Typedef { name: tname, loc: self.loc(ch.tree, ttok) });
                    }
                }
            }
            packages.push(Package { name, loc, span, imports, typedefs });
        }
        let files = std::mem::take(&mut self.locator).into_files();
        let counts = order.iter().map(|c| self.spec_counts.get(c).map_or(1, |&n| n as u32)).collect();
        let mut d = Design::from_parts(files, out, 0, Timings::default());
        d.set_specializations(counts);
        d.set_packages(packages);
        d
    }

    pub(crate) fn make_class(&mut self, c: usize, id: ClassId, ids: &[ClassId]) -> Class {
        let (r, generic, scope_idx, parent) =
            (self.classes[c].node, self.classes[c].generic, self.classes[c].scope, self.classes[c].parent);
        let name = self.classes[c].name.clone();
        let (_, name_tok) = self.name_of(r).unwrap_or_default();
        let loc = self.loc(r.tree, name_tok);
        let span = self.node_span(r);
        let scope = match self.scopes[parent].kind {
            ScopeKind::Package | ScopeKind::Class(_) | ScopeKind::Design => self.scopes[parent].name.clone(),
            ScopeKind::Unit => String::new(),
        };
        let own = self.own_tokens(r);
        let is_interface = own.contains(&"interface");
        let is_virtual = own.contains(&"virtual");
        let specialized = !generic || self.used_names.contains(&name);
        let imports: Vec<String> = self.scopes[scope_idx]
            .imports
            .iter()
            .map(|(pkg, item)| format!("{pkg}::{}", item.as_deref().unwrap_or("*")))
            .collect();
        let mut class = Class {
            id,
            name,
            scope,
            base_name: String::new(),
            base: None,
            extra_base_names: Vec::new(),
            extra_bases: Vec::new(),
            implements_names: Vec::new(),
            implements: Vec::new(),
            imports,
            lineage: Vec::new(),
            is_virtual,
            is_parameterized: generic,
            is_library: false,
            is_interface,
            loc,
            span,
            properties: Vec::new(),
            methods: Vec::new(),
            constraints: Vec::new(),
            macros: self.macros_in(r),
            typedefs: Vec::new(),
        };
        if !specialized {
            // No specialization to read members from: the base as written
            // and the macros used, nothing else.
            class.is_virtual = false;
            class.is_interface = false;
            if let Some(dt) = self.classes[c].extends {
                let toks: Vec<&str> = self.tokens(dt).iter().map(|&t| self.text(dt.tree, t)).collect();
                let end = toks.iter().position(|t| *t == "#").unwrap_or(toks.len());
                class.base_name = toks[..end].last().copied().unwrap_or("").to_string();
            }
            for &dt in &self.classes[c].extra_extends {
                let toks: Vec<&str> = self.tokens(dt).iter().map(|&t| self.text(dt.tree, t)).collect();
                let end = toks.iter().position(|t| *t == "#").unwrap_or(toks.len());
                let n = toks[..end].last().copied().unwrap_or("").to_string();
                if !n.is_empty() {
                    class.extra_base_names.push(n);
                }
            }
            for &dt in &self.classes[c].implements {
                let toks: Vec<&str> = self.tokens(dt).iter().map(|&t| self.text(dt.tree, t)).collect();
                let end = toks.iter().position(|t| *t == "#").unwrap_or(toks.len());
                let n = toks[..end].last().copied().unwrap_or("").to_string();
                if !n.is_empty() {
                    class.implements_names.push(n);
                }
            }
            return class;
        }
        let env = self.rep_env.get(&c).cloned().unwrap_or_default();
        if let Some((b, _)) = self.base_env(c, &env, 0) {
            class.base_name = self.classes[b].name.clone();
            class.base = Some(ids[b]);
        }
        let extra_dts = self.classes[c].extra_extends.clone();
        for dt in extra_dts {
            let (bname, bid) = self.resolve_class_ref(dt, c, &env, 0);
            if !bname.is_empty() {
                class.extra_base_names.push(bname);
            }
            if let Some(b) = bid {
                let mapped = ids[b];
                if !class.extra_bases.contains(&mapped) {
                    class.extra_bases.push(mapped);
                }
            }
        }
        let impl_dts = self.classes[c].implements.clone();
        for dt in impl_dts {
            let (iname, iid) = self.resolve_class_ref(dt, c, &env, 0);
            if !iname.is_empty() {
                class.implements_names.push(iname);
            }
            if let Some(i) = iid {
                let mapped = ids[i];
                if !class.implements.contains(&mapped) {
                    class.implements.push(mapped);
                }
            }
        }
        for m in self.children(r) {
            match self.kind(m) {
                DataDecl => self.properties(m, scope_idx, &env, ids, &mut class.properties),
                CovergroupDecl => {
                    // An embedded covergroup is also a property of its type.
                    if let Some((n, t)) = self.name_of(m) {
                        let loc = self.loc(m.tree, t);
                        class.properties.push(Property {
                            name: n,
                            ty: "<unnamed covergroup>".into(),
                            type_class: None,
                            visibility: Visibility::Public,
                            is_static: false,
                            // The covergroup handle cannot be reassigned.
                            is_const: true,
                            is_rand: false,
                            is_virtual_interface: false,
                            loc,
                        });
                    }
                }
                FunctionDecl | TaskDecl => {
                    if let Some(method) = self.method(m, m, false, c, &env, ids) {
                        class.methods.push(method);
                    }
                }
                MethodPrototype => {
                    let own = self.own_tokens(m);
                    let pure = own.contains(&"pure");
                    let body =
                        self.name_of(m).and_then(|(n, _)| self.bodies.get(&(self.classes[c].name.clone(), n)).copied());
                    let body = if pure { Some(m) } else { body };
                    if let Some(b) = body {
                        if let Some(method) = self.method(m, b, true, c, &env, ids) {
                            class.methods.push(method);
                        }
                    }
                }
                ConstraintDecl | ConstraintPrototype => {
                    if let Some((n, t)) = self.name_of(m) {
                        let loc = self.loc(m.tree, t);
                        class.constraints.push(Constraint { name: n, loc });
                    }
                }
                TypedefDecl => {
                    if let Some((n, t)) = self.name_of(m) {
                        let loc = self.loc(m.tree, t);
                        class.typedefs.push(Typedef { name: n, loc });
                    }
                }
                _ => {}
            }
        }
        add_builtins(&mut class.methods, is_interface);
        class
    }

    /// Top-level macro uses that start inside the class's text (same file).
    pub(crate) fn macros_in(&mut self, r: NodeRef) -> Vec<MacroUse> {
        let t = self.tree(r);
        let Some((first, last)) = t.token_bounds(r.node) else {
            return Vec::new();
        };
        let (a, b) = (&t.tokens[first as usize], &t.tokens[last as usize]);
        // A class written by a macro has no text of its own to search.
        if a.from_macro || b.from_macro || a.origin.file != b.origin.file {
            return Vec::new();
        }
        let (file, start, end) = (a.origin.file, a.origin.offset, b.origin.offset + b.text.len() as u32);
        let uses: Vec<_> = t
            .macro_uses
            .iter()
            .filter(|u| u.origin.file == file && u.origin.offset >= start && u.origin.offset < end)
            .cloned()
            .collect();
        uses.into_iter()
            .map(|u| {
                let (f, line, column) = self.position(r.tree, u.origin);
                MacroUse { name: u.name.to_string(), loc: Loc { file: f, line, column, expansion: None } }
            })
            .collect()
    }

    pub(crate) fn class_id(&self, r: Resolved, ids: &[ClassId]) -> Option<ClassId> {
        match r {
            Resolved::Class(c) => Some(ids[c]),
            _ => None,
        }
    }

    pub(crate) fn properties(&mut self, d: NodeRef, scope: usize, env: &Env, ids: &[ClassId], out: &mut Vec<Property>) {
        let own = self.own_tokens(d);
        let visibility = visibility(&own);
        let (is_static, is_const) = (own.contains(&"static"), own.contains(&"const"));
        let is_rand = own.contains(&"rand") || own.contains(&"randc");
        let info = self.child(d, DataType).map(|dt| self.resolve_env(dt, scope, env, 0));
        let resolved = info.as_ref().map_or(Resolved::Other, |i| i.resolved);
        let array_type = info.as_ref().is_some_and(|i| i.shape != TypeShape::Other);
        for decl in self.children(d) {
            if self.kind(decl) != Declarator {
                continue;
            }
            let Some((name, t)) = self.name_of(decl) else {
                continue;
            };
            let loc = self.loc(decl.tree, t);
            // An array of class handles is not a class.
            let array = array_type || self.child(decl, Dim).is_some();
            let ty = self.type_string(self.child(d, DataType), Some(decl), scope, env, false);
            out.push(Property {
                name,
                ty,
                type_class: if array { None } else { self.class_id(resolved, ids) },
                visibility,
                is_static,
                is_const,
                is_rand,
                is_virtual_interface: resolved == Resolved::Vif,
                loc,
            });
        }
    }

    /// A method from its declaration `decl` (qualifiers) and `body`
    /// (name, ports, locals); the same node unless the body is out of block.
    pub(crate) fn method(
        &mut self,
        decl: NodeRef,
        body: NodeRef,
        is_extern: bool,
        c: usize,
        env: &Env,
        ids: &[ClassId],
    ) -> Option<Method> {
        let own = self.own_tokens(decl);
        let kw = own.iter().position(|t| *t == "function" || *t == "task")?;
        let is_task = own[kw] == "task";
        let (name, t) = self.name_of(body)?;
        let loc = self.loc(body.tree, t);
        let span = self.node_span(body);
        let declared_virtual = own.contains(&"virtual");
        let is_pure = own.contains(&"pure");
        let is_static = own[..kw].contains(&"static");
        let scope = self.classes[c].scope;
        let returns_void = is_task
            || self
                .child(body, ReturnType)
                .is_some_and(|r| self.tokens(r).iter().map(|&t| self.text(r.tree, t)).collect::<Vec<_>>() == ["void"])
            || name == "new";
        let overrides = name != "new" && self.overrides_virtual(c, &name);
        let is_virtual = name != "new" && (declared_virtual || overrides);
        // An out-of-block body that overrides a virtual method is marked
        // virtual like its base (slang sets the flag when it joins them).
        let declared_virtual = declared_virtual || (is_extern && !is_pure && overrides);
        let return_type = if is_task || name == "new" {
            "void".to_string()
        } else {
            let dt = self.child(body, ReturnType).and_then(|r| self.child(r, DataType));
            self.type_string(dt, None, scope, env, false)
        };
        let arguments = self.arguments(body, scope, env, ids);
        let locals = self.locals(body, scope, env);
        let facts = self.body_facts(decl, body, c, env, &name);
        Some(Method {
            name,
            visibility: visibility(&own),
            is_task,
            is_virtual,
            is_pure,
            is_static,
            declared_virtual,
            is_builtin: false,
            is_extern,
            return_type,
            returns_void,
            loc,
            span,
            arguments,
            locals,
            calls: facts.calls,
            assignments: facts.assignments,
            timing_controls: facts.timing,
            calls_super_new: facts.calls_super_new || facts.super_new.is_some(),
            super_new: facts.super_new,
        })
    }

    /// A base class or implemented interface class declares (or inherits) a
    /// virtual method of this name.
    pub(crate) fn overrides_virtual(&self, c: usize, name: &str) -> bool {
        // The nearest base that declares the name decides.
        let chain = self.chain_cached(c);
        let mut found_non_virtual = false;
        for (k, &b) in chain.iter().enumerate().skip(1) {
            if let Some(&(first_virtual, _)) = self.method_decls(b).get(name) {
                if first_virtual {
                    return true;
                }
                // Not declared virtual: virtual if an ancestor or interface declares it virtual.
                if chain[k + 1..].iter().any(|&x| self.method_decls(x).get(name).is_some_and(|d| d.1)) {
                    return true;
                }
                found_non_virtual = true;
                break;
            }
        }
        let mut visited = HashSet::default();
        let mut iface_queue: std::collections::VecDeque<usize> = std::collections::VecDeque::new();
        for &anc in chain.iter() {
            for eb in self.extra_bases_of(anc, 0) {
                iface_queue.push_back(eb);
            }
            let parent = self.classes[anc].parent;
            for &imp in &self.classes[anc].implements {
                if let Resolved::Class(ic) = self.resolve_env(imp, parent, &Env::default(), 0).resolved {
                    iface_queue.push_back(ic);
                }
            }
        }
        while let Some(ic) = iface_queue.pop_front() {
            if ic == c || !visited.insert(ic) {
                continue;
            }
            if self.method_decls(ic).contains_key(name) {
                return true;
            }
            if let Some(b) = self.base_of(ic, 0) {
                iface_queue.push_back(b);
            }
            for eb in self.extra_bases_of(ic, 0) {
                iface_queue.push_back(eb);
            }
        }
        let _ = found_non_virtual;
        false
    }

    /// [`Self::chain`], remembered per class (bindings are fixed by then).
    pub(crate) fn chain_cached(&self, c: usize) -> Rc<Vec<usize>> {
        if let Some(v) = self.chain_cache.borrow().get(&c) {
            return v.clone();
        }
        let v = Rc::new(self.chain(c));
        self.chain_cache.borrow_mut().insert(c, v.clone());
        v
    }

    /// Methods a class declares by name: whether the first declaration has
    /// `virtual`, and whether any does.
    pub(crate) fn method_decls(&self, c: usize) -> MethodDecls<'t> {
        if let Some(v) = self.decl_cache.borrow().get(&c) {
            return v.clone();
        }
        let mut map: HashMap<&'t str, (bool, bool)> = HashMap::default();
        for m in self.children(self.classes[c].node) {
            if !matches!(self.kind(m), FunctionDecl | TaskDecl | MethodPrototype) {
                continue;
            }
            let Some((n, _)) = self.name_str(m) else {
                continue;
            };
            let v = self.own_tokens(m).contains(&"virtual");
            let e = map.entry(n).or_insert((v, false));
            e.1 |= v;
        }
        let v = Rc::new(map);
        self.decl_cache.borrow_mut().insert(c, v.clone());
        v
    }

    pub(crate) fn arguments(&mut self, body: NodeRef, scope: usize, env: &Env, ids: &[ClassId]) -> Vec<Argument> {
        let mut out = Vec::new();
        let Some(pl) = self.child(body, PortList) else {
            return out;
        };
        let mut dir = Direction::In;
        let mut ty: Option<NodeRef> = None;
        for p in self.children(pl) {
            if self.kind(p) != Port {
                continue;
            }
            let own = self.own_tokens(p);
            let explicit_dir = own.iter().find_map(|t| match *t {
                "input" => Some(Direction::In),
                "output" => Some(Direction::Out),
                "inout" => Some(Direction::InOut),
                "ref" => Some(Direction::Ref),
                _ => None,
            });
            let dt = self.child(p, DataType);
            match (explicit_dir, dt) {
                (_, Some(d)) => ty = Some(d),
                // A direction without a type means logic.
                (Some(_), None) => ty = None,
                // Neither: both carry over from the previous port.
                (None, None) => {}
            }
            if let Some(d) = explicit_dir {
                dir = d;
            }
            let Some(decl) = self.child(p, Declarator) else {
                continue;
            };
            let Some((name, t)) = self.name_of(decl) else {
                continue;
            };
            let loc = self.loc(decl.tree, t);
            let info = ty.map(|d| self.resolve_env(d, scope, env, 0));
            let mut shape = info.as_ref().map_or(TypeShape::Other, |i| i.shape);
            if let Some(d) = self.children(decl).into_iter().find(|c| self.kind(*c) == Dim) {
                shape = self.dim_shape(d, scope, 0);
            }
            let type_class =
                if shape == TypeShape::Other { info.and_then(|i| self.class_id(i.resolved, ids)) } else { None };
            out.push(Argument {
                name,
                ty: self.type_string(ty, Some(decl), scope, env, false),
                canonical_type: self.type_string(ty, Some(decl), scope, env, true),
                type_class,
                direction: dir,
                shape,
                loc,
            });
        }
        out
    }

    pub(crate) fn locals(&mut self, body: NodeRef, scope: usize, env: &Env) -> Vec<Local> {
        let mut out = Vec::new();
        let Some(b) = self.child(body, Body) else {
            return out;
        };
        for d in self.children(b) {
            if self.kind(d) != DataDecl {
                continue;
            }
            let vif =
                self.child(d, DataType).is_some_and(|dt| self.resolve_env(dt, scope, env, 0).resolved == Resolved::Vif);
            for decl in self.children(d) {
                if self.kind(decl) != Declarator {
                    continue;
                }
                if let Some((name, t)) = self.name_of(decl) {
                    let loc = self.loc(decl.tree, t);
                    let ty = self.type_string(self.child(d, DataType), Some(decl), scope, env, false);
                    out.push(Local { name, ty, is_virtual_interface: vif, loc });
                }
            }
        }
        out
    }
}

/// One instance's declared signals, for [`Builder::sig_scopes`].
#[derive(Clone, Default)]
pub(crate) struct SigScope {
    pub(crate) types: fx::FxMap<String, elab_ir::RtlType>,
    pub(crate) prefix: String,
}

#[derive(Clone, Copy)]
pub(crate) enum Found {
    Class(usize),
    Typedef(NodeRef, usize),
    /// A type parameter with its default type, and the class scope.
    Param(Option<NodeRef>, usize),
}

pub(crate) fn visibility(own: &[&str]) -> Visibility {
    if own.contains(&"local") {
        Visibility::Local
    } else if own.contains(&"protected") {
        Visibility::Protected
    } else {
        Visibility::Public
    }
}

/// The methods every class has (randomize and friends), after its own
/// members, unless the class declares one itself.
/// Built-in class methods (IEEE 1800 18.5-18.13). Interface classes get
/// all but rand_mode and constraint_mode, as in Slang.
pub(crate) fn add_builtins(methods: &mut Vec<Method>, is_interface: bool) {
    let arg_ty = |a: &str| match a {
        "seed" => "int",
        "state" => "string",
        _ => "bit",
    };
    let builtin = |name: &str, virt: bool, void: bool, arg: Option<&str>| Method {
        name: name.to_string(),
        visibility: Visibility::Public,
        is_task: false,
        is_virtual: virt,
        is_pure: false,
        is_static: false,
        declared_virtual: virt,
        is_builtin: true,
        is_extern: false,
        return_type: match name {
            "randomize" => "int",
            "get_randstate" => "string",
            _ => "void",
        }
        .to_string(),
        returns_void: void,
        loc: Loc::default(),
        span: SourceSpan::default(),
        arguments: arg
            .map(|a| Argument {
                name: a.to_string(),
                ty: arg_ty(a).to_string(),
                canonical_type: arg_ty(a).to_string(),
                type_class: None,
                direction: Direction::In,
                shape: TypeShape::Other,
                loc: Loc::default(),
            })
            .into_iter()
            .collect(),
        locals: Vec::new(),
        calls: Vec::new(),
        assignments: Vec::new(),
        timing_controls: Vec::new(),
        calls_super_new: false,
        super_new: None,
    };
    for (name, virt, void, arg) in [
        ("randomize", true, false, None),
        ("pre_randomize", false, true, None),
        ("post_randomize", false, true, None),
        ("get_randstate", false, false, None),
        ("set_randstate", false, true, Some("state")),
        ("srandom", false, true, Some("seed")),
        ("rand_mode", false, true, Some("on_ff")),
        ("constraint_mode", false, true, Some("on_ff")),
    ] {
        if is_interface && name.ends_with("_mode") {
            continue;
        }
        if !methods.iter().any(|m| m.name == name) {
            methods.push(builtin(name, virt, void, arg));
        }
    }
}
