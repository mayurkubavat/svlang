//! Semantic model builder (`Builder`) and lexical/class scope resolution.
//!
//! # Architecture
//!
//! [`Builder`] constructs the semantic scope table over parsed [`sv_syntax::Tree`]s,
//! collects packages, `$unit`, classes, typedefs, parameters, and out-of-block
//! method bodies, resolves class specializations (`spec_sets` / `named_sets`),
//! and produces a [`Design`].
//!
//! Internal submodules split responsibilities cleanly:
//! - [`scope_collect`]: lexical/package/class/design AST scope collection.
//! - [`spec_resolve`]: parameterized class specialization fixpoint and scope maps.
//! - [`lookup`]: lexical/package/class/base lookup and type-argument binding.
//! - [`emit`]: semantic model emission (`finish`, `make_class`, `method`, etc.).
//!
//! Extension modules (`body`, `consteval`, `packed`, `types`, `oracle`, `elab`)
//! implement additional `impl Builder<'_>` methods on top of the core data
//! structures defined here.

mod emit;
mod lookup;
mod scope_collect;
mod spec_resolve;
#[cfg(test)]
mod tests;

use std::cell::{Cell, RefCell};
use std::hash::Hash;
use std::rc::Rc;

use sv_syntax::{NodeId, SyntaxKind, Tree};
use SyntaxKind::*;

use crate::fx::{self, FxMap as HashMap};
use crate::{elab, elab_ir, packed, types, Loc, Locator, SourceSpan, TypeShape};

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
    /// A module, interface or program (only with [`CollectConfig::collect_designs`]).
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
pub(crate) type Env = Rc<HashMap<String, Bound>>;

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

/// One instance's declared signals, for [`EvalState::sig_scopes`].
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

// ---- configuration, ambient evaluation state, caches & RAII guards ----

/// Configuration controlling which non-class AST declarations [`Builder::collect`] indexes.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub(crate) struct CollectConfig {
    /// Also make scopes for modules, interfaces, programs, and checkers (builder
    /// typing, phase N2); the class model leaves them out.
    pub(crate) collect_designs: bool,
    /// Also take the localparams of generate blocks as their design's
    /// (the first of a name; for typing expressions in them).
    pub(crate) collect_block_consts: bool,
}

impl CollectConfig {
    pub(crate) const fn designs_only() -> Self {
        Self { collect_designs: true, collect_block_consts: false }
    }

    pub(crate) const fn designs_and_block_consts() -> Self {
        Self { collect_designs: true, collect_block_consts: true }
    }
}

/// Dynamic ambient state mutated during constant/type evaluation and elaboration.
///
/// Temporary mutations should go through the RAII guards ([`CellGuard`],
/// [`RefCellGuard`], [`FrameGuard`], [`SetInsertGuard`]) so early returns or
/// panics cannot leak stale ambient state.
#[derive(Default)]
pub(crate) struct EvalState {
    /// Set while [`Builder::class_key`] prints: class types print canonically.
    pub(crate) keying: Cell<bool>,
    /// Signals declared so far in each instance being elaborated (innermost
    /// last), by path within the instance, with the generate prefix elaboration is in.
    /// `$bits(signal)` in a parameter reads them.
    pub(crate) sig_scopes: RefCell<Vec<SigScope>>,
    /// Above zero while an uninstantiated body is walked: no signal is in scope.
    pub(crate) sig_off: Cell<u32>,
    /// Locals of the constant functions being run (see `consteval`).
    pub(crate) frames: RefCell<Vec<HashMap<String, types::CVal>>>,
    /// The declared types of those locals (with `""` for the return value).
    pub(crate) ftypes: RefCell<Vec<HashMap<String, packed::Ty>>>,
    /// Active dimension nodes being evaluated, breaking mutual dim/func cycles.
    pub(crate) dim_visiting: RefCell<fx::FxSet<NodeRef>>,
    /// Set when an evaluation met an invalid constant (a zero replication
    /// or a cast to zero width): slang leaves such a value `<unset>`.
    pub(crate) invalid: Cell<bool>,
    /// Parameters and genvars of the instance being elaborated (see `elab`).
    /// `None`: a parameter with no value here (its declaration's must not be used).
    pub(crate) inst: RefCell<elab::Vals>,
}

/// Interior-mutable memoization caches populated lazily during semantic queries.
#[derive(Default)]
pub(crate) struct CacheState<'t> {
    /// Values of parameters outside class specializations, by scope.
    pub(crate) const_cache: RefCell<fx::FxMap<(usize, String), Option<types::CVal>>>,
    /// Literal values by node.
    pub(crate) lit_cache: RefCell<fx::FxMap<NodeRef, Option<types::CVal>>>,
    /// Scope -> the members of the enum typedefs declared in it, first wins.
    pub(crate) enum_cache: RefCell<HashMap<usize, Rc<HashMap<String, types::CVal>>>>,
    /// Scope -> member name -> the enum typedef declared in it that names it, first wins.
    pub(crate) enum_typedefs: RefCell<HashMap<usize, Rc<HashMap<String, NodeRef>>>>,
    /// Enum type strings outside any specialization, by (tree, node, scope, alias).
    pub(crate) enum_strings: RefCell<HashMap<EnumStringKey, String>>,
    /// `base_env` of each class with no bindings, as lookups ask it often.
    pub(crate) base_cache: RefCell<HashMap<usize, Option<(usize, Env)>>>,
    /// Cached inheritance chain per class (bindings are fixed once populated).
    pub(crate) chain_cache: RefCell<HashMap<usize, Rc<Vec<usize>>>>,
    /// Per class, see [`Builder::method_decls`].
    pub(crate) decl_cache: RefCell<HashMap<usize, MethodDecls<'t>>>,
}

/// Zero-overhead RAII guard restoring a [`Cell<T>`] to its previous value on drop.
#[must_use = "guard restores state immediately if dropped"]
pub(crate) struct CellGuard<'a, T: Copy> {
    cell: &'a Cell<T>,
    prev: T,
}

impl<'a, T: Copy> CellGuard<'a, T> {
    pub(crate) fn replace(cell: &'a Cell<T>, next: T) -> Self {
        let prev = cell.replace(next);
        Self { cell, prev }
    }
}

impl<T: Copy> Drop for CellGuard<'_, T> {
    fn drop(&mut self) {
        self.cell.set(self.prev);
    }
}

/// Zero-overhead RAII guard restoring a [`RefCell<T>`] to its previous value on drop.
#[must_use = "guard restores state immediately if dropped"]
pub(crate) struct RefCellGuard<'a, T> {
    cell: &'a RefCell<T>,
    prev: Option<T>,
}

impl<'a, T> RefCellGuard<'a, T> {
    pub(crate) fn replace(cell: &'a RefCell<T>, next: T) -> Self {
        let prev = cell.replace(next);
        Self { cell, prev: Some(prev) }
    }
}

impl<T> Drop for RefCellGuard<'_, T> {
    fn drop(&mut self) {
        if let Some(prev) = self.prev.take() {
            *self.cell.borrow_mut() = prev;
        }
    }
}

/// Zero-overhead RAII guard pushing a frame onto a [`RefCell<Vec<T>>`] stack and popping on drop.
#[must_use = "guard pops frame immediately if dropped"]
pub(crate) struct FrameGuard<'a, T> {
    stack: &'a RefCell<Vec<T>>,
    active: bool,
}

impl<'a, T> FrameGuard<'a, T> {
    pub(crate) fn push(stack: &'a RefCell<Vec<T>>, item: T) -> Self {
        stack.borrow_mut().push(item);
        Self { stack, active: true }
    }

    /// Pops and returns the pushed frame early, disarming the `Drop` pop.
    pub(crate) fn pop(mut self) -> Option<T> {
        self.active = false;
        self.stack.borrow_mut().pop()
    }
}

impl<T> Drop for FrameGuard<'_, T> {
    fn drop(&mut self) {
        if self.active {
            self.stack.borrow_mut().pop();
        }
    }
}

/// Zero-overhead RAII guard removing an inserted key from a [`RefCell<fx::FxSet<T>>`] on drop.
#[must_use = "guard removes set entry immediately if dropped"]
pub(crate) struct SetInsertGuard<'a, T: Eq + Hash + Copy> {
    set: &'a RefCell<fx::FxSet<T>>,
    key: T,
}

impl<'a, T: Eq + Hash + Copy> SetInsertGuard<'a, T> {
    /// Inserts `key` and returns a guard removing it on drop, or `None` if already present.
    pub(crate) fn insert(set: &'a RefCell<fx::FxSet<T>>, key: T) -> Option<Self> {
        if set.borrow_mut().insert(key) {
            Some(Self { set, key })
        } else {
            None
        }
    }
}

impl<T: Eq + Hash + Copy> Drop for SetInsertGuard<'_, T> {
    fn drop(&mut self) {
        self.set.borrow_mut().remove(&self.key);
    }
}

// ---- Builder ----------------------------------------------------------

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
    /// Typedefs declared in blocks and routines, by name.
    pub(crate) block_typedefs: BlockTypedefs,
    /// Specializations slang elaborates per generic class (default included).
    pub(crate) spec_counts: HashMap<usize, usize>,
    /// Those specializations' bindings, keyed by identity.
    pub(crate) spec_sets: SpecSets,
    /// Only the specializations the design names (slang suppresses
    /// diagnostics in default ones and in what they elaborate).
    pub(crate) named_sets: SpecSets,
    /// Set when [`Self::spec_fixpoint`] hits its round limit ([`MAX_SPEC_ROUNDS`])
    /// or per-class specialization cap ([`MAX_SPECS_PER_CLASS`]).
    pub(crate) spec_truncated: bool,
    /// Scope of each class and package node.
    pub(crate) node_scope: crate::fx::FxMap<NodeRef, usize>,
    pub(crate) locator: Locator,
    pub(crate) config: CollectConfig,
    pub(crate) eval: EvalState,
    pub(crate) cache: CacheState<'t>,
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
            block_typedefs: HashMap::default(),
            spec_counts: HashMap::default(),
            spec_sets: HashMap::default(),
            named_sets: HashMap::default(),
            spec_truncated: false,
            node_scope: Default::default(),
            locator: Locator::default(),
            config: CollectConfig::default(),
            eval: EvalState::default(),
            cache: CacheState::default(),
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

    pub(crate) fn with_collect_config(mut self, config: CollectConfig) -> Self {
        self.config = config;
        self
    }

    pub(crate) fn unit_for(&self, tree: usize) -> usize {
        self.tree_units.get(tree).copied().unwrap_or(self.unit)
    }

    // ---- RAII ambient-state guard helpers -------------------------------

    pub(crate) fn enter_keying(&self) -> CellGuard<'_, bool> {
        CellGuard::replace(&self.eval.keying, true)
    }

    pub(crate) fn enter_sig_off(&self) -> CellGuard<'_, u32> {
        CellGuard::replace(&self.eval.sig_off, self.eval.sig_off.get() + 1)
    }

    pub(crate) fn enter_invalid_scope(&self) -> CellGuard<'_, bool> {
        CellGuard::replace(&self.eval.invalid, false)
    }

    pub(crate) fn replace_inst(&self, vals: elab::Vals) -> RefCellGuard<'_, elab::Vals> {
        RefCellGuard::replace(&self.eval.inst, vals)
    }

    pub(crate) fn maybe_replace_inst(&self, vals: Option<elab::Vals>) -> Option<RefCellGuard<'_, elab::Vals>> {
        vals.map(|v| RefCellGuard::replace(&self.eval.inst, v))
    }

    pub(crate) fn push_frame(
        &self,
        frame: HashMap<String, types::CVal>,
    ) -> FrameGuard<'_, HashMap<String, types::CVal>> {
        FrameGuard::push(&self.eval.frames, frame)
    }

    pub(crate) fn push_ftypes(
        &self,
        ftypes: HashMap<String, packed::Ty>,
    ) -> FrameGuard<'_, HashMap<String, packed::Ty>> {
        FrameGuard::push(&self.eval.ftypes, ftypes)
    }

    pub(crate) fn push_sig_scope(&self) -> FrameGuard<'_, SigScope> {
        FrameGuard::push(&self.eval.sig_scopes, SigScope::default())
    }

    pub(crate) fn enter_dim_visiting(&self, d: NodeRef) -> Option<SetInsertGuard<'_, NodeRef>> {
        SetInsertGuard::insert(&self.eval.dim_visiting, d)
    }

    // ---- CST / token helpers --------------------------------------------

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
}
