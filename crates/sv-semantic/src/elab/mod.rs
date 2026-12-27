//! Elaboration (builder phase N4): the instance tree of a design. From each
//! top module down, every instance (arrays expanded), every generate block
//! that is taken (loops unrolled, `if` and `case` decided) and every value
//! parameter with the value it has in that instance, plus the arena-backed
//! [`crate::elab_ir::ElaboratedDesign`] object model.
//!
//! Lines in [`Elab::out`] are those of `svlang_sym_dump --hier`:
//!
//! ```text
//! <path> instance <name> : <definition>
//! <path> generate <name>
//! <path> parameter <name> = <value>
//! ```
//!
//! # Submodules
//!
//! - `bind_specify`: `bind`, `defparam`, gates, net aliases, and `specify` blocks.
//! - `checker`: IEEE 1800-2023 Clause 17 `checker` instantiation and ports.
//! - `config`: IEEE 1800-2023 Clause 33 `config ... endconfig` resolution.
//! - `decls`: ports, data declarations, parameter bindings, and variable driver checks.
//! - `generate`: `if`/`case`/`for` generate constructs and body item walking.
//! - `inst`: child instantiation, port extraction, black-box stubs, and port validation.
//! - `packages`: package/`$unit` scopes, typedefs, enums, imports, modports, and timescales.
//! - `udp`: IEEE 1800-2023 Clause 29 User-Defined Primitives (`primitive`).

mod bind_specify;
mod checker;
mod config;
mod decls;
mod generate;
mod inst;
mod packages;
mod udp;

use decls::parse_port_dir;

use super::packed::Ty;
use super::types::CVal;
use super::*;
use crate::elab_ir::{
    ArrayPortMode, ArrayPortSlice, ChargeStrength, CheckerEventBinding, CheckerUntypedBinding, DriveStrength,
    DriveStrengthPair, ElabItem, ElabItemKind, ElaboratedDesign, GateInstInfo, GateKind, Instance as DesignInstance,
    InstanceId, NetAliasInfo, PackageScope, PortBinding, PortConn, PortDir, PulseStyleInfo, PulseStyleKind, RtlType,
    SpecifyBlockInfo, SpecifyEdge, SpecifyPathInfo, SpecifyPathKind, SpecparamInfo, Symbol as DesignSymbol, SymbolId,
    SymbolKind, Timescale, TimingCheckInfo, TimingCheckKind, UdpDef, UdpInputSym, UdpOutSym, UdpRow,
};

/// Instances deeper than this are not elaborated (recursive designs).
const MAX_DEPTH: usize = 64;
/// Generate loop iterations allowed in one loop.
const MAX_ITER: i128 = 1 << 16;

const NET_KEYWORDS: &[&str] = &[
    "wire",
    "tri",
    "wand",
    "wor",
    "triand",
    "trior",
    "tri0",
    "tri1",
    "trireg",
    "supply0",
    "supply1",
    "uwire",
    "interconnect",
];

const DIR_KEYWORDS: &[&str] = &["input", "output", "inout", "ref"];

/// Parameter and genvar values in scope: a block's own, then its parents'.
/// Cloning shares; a block adds a small scope of its own instead of
/// copying every value above it.
#[derive(Clone, Default)]
pub(crate) struct Vals(Rc<Scope>);

#[derive(Clone, Default)]
struct Scope {
    /// `None`: removed here (hides a parent's value).
    own: crate::fx::FxMap<String, Option<Option<CVal>>>,
    parent: Option<Vals>,
    /// Lookups found here (a loop checks whether its body read the genvar).
    hits: std::cell::Cell<u32>,
}

impl Vals {
    /// A new scope below this one.
    fn child(&self) -> Vals {
        Vals(Rc::new(Scope { own: Default::default(), parent: Some(self.clone()), hits: Default::default() }))
    }

    /// Looks up parameter or genvar `k` from this scope outward, recording hits for loop-unroll caching.
    pub(crate) fn get(&self, k: &str) -> Option<&Option<CVal>> {
        let mut s = &*self.0;
        loop {
            if let Some(v) = s.own.get(k) {
                s.hits.set(s.hits.get().wrapping_add(1));
                return v.as_ref();
            }
            s = &*s.parent.as_ref()?.0;
        }
    }

    /// This scope's own values, printed in full (to compare instances).
    pub(crate) fn pairs(&self) -> Vec<(String, String)> {
        self.0.own.iter().map(|(k, v)| (k.clone(), format!("{v:?}"))).collect()
    }

    /// Active constant values visible here (innermost binding wins).
    pub(crate) fn active_consts(&self) -> Vec<(String, CVal)> {
        let mut seen = HashSet::default();
        let mut out = Vec::new();
        let mut cur = Some(&*self.0);
        while let Some(s) = cur {
            for (k, v) in &s.own {
                if seen.insert(k.clone()) {
                    if let Some(Some(cv)) = v {
                        out.push((k.clone(), cv.clone()));
                    }
                }
            }
            cur = s.parent.as_ref().map(|p| &*p.0);
        }
        out.sort_by(|a, b| a.0.cmp(&b.0));
        out
    }

    fn insert(&mut self, k: String, v: Option<CVal>) {
        Rc::make_mut(&mut self.0).own.insert(k, Some(v));
    }

    fn remove(&mut self, k: &str) {
        Rc::make_mut(&mut self.0).own.insert(k.to_string(), None);
    }
}

/// An override of a parameter: its expression where the instance (or
/// defparam) is, or a CLI `-G` value string, and its value when integral.
/// Parameter override value recorded for an instance (positional, named, defparam, or CLI `-G`).
#[derive(Clone)]
pub(super) struct Over {
    val: Option<CVal>,
    node: NodeRef,
    scope: usize,
    vals: Vals,
    env: Env,
    cli_raw: Option<String>,
    cli_indices: Vec<usize>,
}

type Overrides = HashMap<String, Over>;

/// A `bind`: its target (a definition or instance path), the instances
/// listed after `:` (if any), the directive, the definition holding it,
/// the generate-block prefix where it sits, and optional active constant
/// values (`genvar` / parameter values) from the elaborated scope where
/// the `bind` sat.
#[derive(Clone)]
struct BindEntry {
    target: String,
    list: Option<Vec<String>>,
    node: NodeRef,
    container: Option<NodeRef>,
    gen_prefix: String,
    vals: Option<Vals>,
}

#[derive(Clone)]
struct Def {
    decl: NodeRef,
    scope: usize,
    library: String,
}

type LibCellKey = (Option<String>, String);
type ConfigUseTarget = (Option<String>, String, NodeRef);

#[derive(Clone, Debug)]
struct ConfigSpec {
    name: String,
    decl: NodeRef,
    /// `(lib_opt, cell_name, rule_node)` from `design [lib.]cell ...;`
    design_tops: Vec<ConfigUseTarget>,
    /// `default liblist lib1 lib2 ...;`
    default_liblist: Vec<String>,
    /// `instance <path> use [lib.]<cell>` -> `(lib_opt, bound_cell, rule_node)`
    inst_uses: HashMap<String, ConfigUseTarget>,
    /// `instance <path> liblist lib1 lib2 ...;`
    inst_liblists: HashMap<String, (Vec<String>, NodeRef)>,
    /// `cell [lib.]<src> use [lib.]<cell>` -> `(lib_opt, bound_cell, rule_node)`
    cell_uses: HashMap<LibCellKey, ConfigUseTarget>,
    /// `cell [lib.]<src> liblist lib1 lib2 ...;`
    cell_liblists: HashMap<LibCellKey, (Vec<String>, NodeRef)>,
}

struct NonAnsiPortEntry {
    dir: PortDir,
    dir_dt: Option<NodeRef>,
    decl_dt: Option<NodeRef>,
    decl_item: Option<NodeRef>,
    has_net_kw: bool,
    net_kw: Option<String>,
    has_var_kw: bool,
    init_node: Option<NodeRef>,
}

impl Default for NonAnsiPortEntry {
    fn default() -> Self {
        Self {
            dir: PortDir::Inout,
            dir_dt: None,
            decl_dt: None,
            decl_item: None,
            has_net_kw: false,
            net_kw: None,
            has_var_kw: false,
            init_node: None,
        }
    }
}

#[derive(Default)]
struct NonAnsiPorts {
    active: bool,
    ordered: Vec<(String, NodeRef)>,
    entries: HashMap<String, NonAnsiPortEntry>,
}

/// Descriptor passed to [`Elab::add_symbol`] to register a symbol in the active instance.
pub(super) struct SymbolSpec<'a> {
    pub raw_name: &'a str,
    pub gen_prefix: &'a str,
    pub kind: SymbolKind,
    pub ty: RtlType,
    pub packed_bounds: Option<(i128, i128)>,
    pub decl: NodeRef,
    pub init_node: Option<NodeRef>,
    pub cval: Option<CVal>,
}

/// Parameters describing one module/interface/program instantiation call.
struct InstSpec<'a> {
    def: &'a str,
    leaf_name: &'a str,
    path: &'a str,
    over: &'a Overrides,
    port_conns: Vec<PortConn>,
    loc: crate::Loc,
    depth: usize,
}

/// Lexical scope and override context threaded through [`Elab::items`], [`Elab::walk`],
/// [`Elab::block`], and [`Elab::params`].
#[derive(Clone, Copy)]
pub(super) struct WalkScope<'a> {
    pub path: &'a str,
    pub scope: usize,
    pub over: &'a Overrides,
    pub body_params: bool,
    pub depth: usize,
}

/// Resolved `checker` target and call-site metadata passed to [`Elab::instantiate_checker`].
pub(super) struct CheckerTarget<'a> {
    pub key: &'a str,
    pub decl: NodeRef,
    pub scope: usize,
    pub path: &'a str,
    pub parent_scope: usize,
    pub depth: usize,
}

/// Elaboration driver turning parsed CSTs and [`Builder`] tables into an [`ElaboratedDesign`].
pub(crate) struct Elab<'b, 't> {
    b: &'b Builder<'t>,
    defs: HashMap<String, Def>,
    /// Definitions keyed by `(library_name, cell_name)` for IEEE §33 multi-library view resolution.
    lib_defs: HashMap<(String, String), Def>,
    checkers: HashMap<String, Def>,
    configs: HashMap<String, ConfigSpec>,
    /// Stack of active IEEE §33 `liblist` search orders inherited down the instance tree.
    liblist_stack: Vec<Vec<String>>,
    covergroups: HashSet<String>,
    nettypes: HashSet<String>,
    proc_clock_ctx: Option<(usize, NodeId)>,
    orig_binds: Vec<BindEntry>,
    binds: Vec<BindEntry>,
    discovered_binds: Vec<BindEntry>,
    upward_defparams: HashMap<(String, String), Over>,
    defparams: Vec<Vec<(Vec<String>, Over)>>,
    envs: Vec<Env>,
    pub out: Vec<String>,
    pub diags: Vec<crate::names::Diag>,
    checked: HashSet<NodeRef>,
    /// `-top` names; empty: every module nothing instantiates.
    pub top: Vec<String>,
    /// CLI parameter overrides (`-G name=val` or `-G path.name=val`).
    pub cli_params: Vec<(String, String)>,
    /// Module names allowed to elaborate as source-less black-box stubs (`-bbox_m`).
    pub black_box_modules: HashSet<String>,
    taken: HashSet<NodeRef>,
    considered: HashSet<NodeRef>,
    reached: HashSet<NodeRef>,
    pub skipped: Vec<NodeRef>,
    pub copies: HashMap<NodeRef, (usize, usize)>,
    uninst: usize,
    bound: usize,
    recording: usize,
    rec: Vec<(NodeRef, usize)>,
    pub(crate) inst_log: Vec<InstLog>,
    inst_stack: Vec<usize>,
    /// Arena-backed elaborated design object model.
    pub design: ElaboratedDesign,
    locator: crate::Locator,
    design_stack: Vec<InstanceId>,
    gen_stack: Vec<String>,
    non_ansi_stack: Vec<NonAnsiPorts>,
    matched_cli_params: HashSet<usize>,
    active_binds: HashSet<NodeRef>,
    matched_binds: HashSet<NodeRef>,
    matched_bind_items: HashSet<(NodeRef, usize)>,
}

/// One elaborated instance (see `Elab::inst_log`).
pub(crate) struct InstLog {
    pub decl: NodeRef,
    pub vals: Vals,
    pub env: Env,
    pub copies: HashMap<NodeRef, usize>,
    pub sig_scope: crate::SigScope,
}

impl<'b, 't> Elab<'b, 't> {
    pub fn new(b: &'b Builder<'t>) -> Self {
        let mut defs = HashMap::default();
        let mut lib_defs = HashMap::default();
        let mut checkers = HashMap::default();
        let mut configs = HashMap::default();
        let mut covergroups = HashSet::default();
        let mut nettypes = HashSet::default();
        for (ti, t) in b.trees.iter().enumerate() {
            let tree_lib = t.library_name.clone().unwrap_or_else(|| "work".to_string());
            let mut cur_pkg: Option<(String, u32)> = None;
            for n in t.preorder() {
                if let Some((_, hi)) = cur_pkg {
                    if t.token_bounds(n).is_some_and(|(lo, _)| lo > hi) {
                        cur_pkg = None;
                    }
                }
                match t.kind(n) {
                    PackageDecl => {
                        let r = NodeRef { tree: ti, node: n };
                        if let (Some((pname, _)), Some((_, hi))) = (b.name_of(r), t.token_bounds(n)) {
                            cur_pkg = Some((pname, hi));
                        }
                    }
                    ModuleDecl | InterfaceDecl | ProgramDecl => {
                        let r = NodeRef { tree: ti, node: n };
                        let Some((name, _)) = b.name_of(r) else { continue };
                        let Some(&scope) = b.node_scope.get(&r) else { continue };
                        let def_entry = Def { decl: r, scope, library: tree_lib.clone() };
                        lib_defs.entry((tree_lib.clone(), name.clone())).or_insert_with(|| def_entry.clone());
                        defs.entry(name).or_insert(def_entry);
                    }
                    CheckerDecl => {
                        let r = NodeRef { tree: ti, node: n };
                        let Some((name, _)) = b.name_of(r) else { continue };
                        let Some(&scope) = b.node_scope.get(&r) else { continue };
                        let def_entry = Def { decl: r, scope, library: tree_lib.clone() };
                        if let Some((pkg, _)) = &cur_pkg {
                            checkers.entry(format!("{pkg}::{name}")).or_insert(def_entry);
                        } else {
                            checkers.entry(name).or_insert(def_entry);
                        }
                    }
                    CovergroupDecl => {
                        let r = NodeRef { tree: ti, node: n };
                        if let Some((name, _)) = b.name_of(r) {
                            covergroups.insert(name);
                        }
                    }
                    NetTypeDecl => {
                        let r = NodeRef { tree: ti, node: n };
                        if let Some((name, _)) = b.name_of(r) {
                            nettypes.insert(name);
                        }
                    }
                    ConfigDecl => {
                        let r = NodeRef { tree: ti, node: n };
                        if let Some(cfg) = Self::parse_config_decl(b, r) {
                            configs.entry(cfg.name.clone()).or_insert(cfg);
                        }
                    }
                    _ => {}
                }
            }
        }
        let mut binds = Vec::new();
        for (ti, t) in b.trees.iter().enumerate() {
            let mut ends: Vec<(u32, NodeRef)> = Vec::new();
            for n in t.preorder() {
                if matches!(t.kind(n), ModuleDecl | InterfaceDecl | ProgramDecl) {
                    if let Some((_, hi)) = t.token_bounds(n) {
                        ends.push((hi, NodeRef { tree: ti, node: n }));
                    }
                }
                if t.kind(n) != BindDirective {
                    continue;
                }
                let at = t.token_bounds(n).map_or(0, |(lo, _)| lo);
                let container = ends
                    .iter()
                    .rev()
                    .find(|(hi, d)| t.token_bounds(d.node).is_some_and(|(lo, _)| lo <= at) && at <= *hi);
                let container = container.map(|c| c.1);
                let r = NodeRef { tree: ti, node: n };
                let kids: Vec<NodeRef> = b.children(r).into_iter().filter(|k| b.kind(*k) != Attribute).collect();
                let Some(&target) = kids.first() else { continue };
                if b.kind(target) == DataType {
                    continue;
                }
                let target = b.toks_of(target).concat();
                let list = b.own_tokens(r).contains(&":").then(|| {
                    kids.iter()
                        .skip(1)
                        .take_while(|k| b.kind(**k) != DataType)
                        .map(|k| b.toks_of(*k).concat())
                        .collect()
                });
                binds.push(BindEntry { target, list, node: r, container, gen_prefix: String::new(), vals: None });
            }
        }
        let orig_binds = binds.clone();
        Elab {
            b,
            defs,
            lib_defs,
            checkers,
            configs,
            liblist_stack: Vec::new(),
            covergroups,
            nettypes,
            proc_clock_ctx: None,
            orig_binds,
            binds,
            discovered_binds: Vec::new(),
            upward_defparams: HashMap::default(),
            defparams: Vec::new(),
            envs: vec![Rc::new(HashMap::default())],
            out: Vec::new(),
            diags: Vec::new(),
            checked: HashSet::default(),
            top: Vec::new(),
            cli_params: Vec::new(),
            black_box_modules: HashSet::default(),
            taken: HashSet::default(),
            considered: HashSet::default(),
            reached: HashSet::default(),
            skipped: Vec::new(),
            copies: HashMap::default(),
            uninst: 0,
            bound: 0,
            recording: 0,
            rec: Vec::new(),
            inst_log: Vec::new(),
            inst_stack: Vec::new(),
            design: ElaboratedDesign::default(),
            locator: crate::Locator::default(),
            design_stack: Vec::new(),
            gen_stack: Vec::new(),
            non_ansi_stack: Vec::new(),
            matched_cli_params: HashSet::default(),
            active_binds: HashSet::default(),
            matched_binds: HashSet::default(),
            matched_bind_items: HashSet::default(),
        }
    }

    pub(super) fn loc_of(&mut self, r: NodeRef) -> crate::Loc {
        let t = &self.b.trees[r.tree];
        t.token_bounds(r.node).map_or_else(crate::Loc::default, |(tok, _)| self.locator.loc(r.tree, t, tok))
    }

    /// Tells the constant evaluator which generate scope `$bits(signal)` is asked from.
    fn set_sig_prefix(&self) {
        if let Some(top) = self.b.sig_scopes.borrow_mut().last_mut() {
            top.prefix = self.cur_gen_prefix();
        }
    }

    fn cur_gen_prefix(&self) -> String {
        self.gen_stack.last().cloned().unwrap_or_default()
    }

    /// Registers a symbol in the currently active [`DesignInstance`] (no-op inside uninstantiated branches).
    pub(super) fn add_symbol(&mut self, spec: SymbolSpec<'_>) -> Option<SymbolId> {
        let SymbolSpec { raw_name, gen_prefix, kind, ty, packed_bounds, decl, init_node, cval } = spec;
        if self.uninst > 0 {
            return None;
        }
        let &inst_id = self.design_stack.last()?;
        let name = raw_name.strip_prefix('\\').unwrap_or(raw_name).to_string();
        if name.is_empty() {
            return None;
        }
        let rel_path = if gen_prefix.is_empty() { name.clone() } else { format!("{gen_prefix}.{name}") };
        let inst_path = self.design.instances[inst_id.0 as usize].path.clone();
        let full_path = format!("{inst_path}.{rel_path}");
        let loc = self.loc_of(decl);
        if let Some(top) = self.b.sig_scopes.borrow_mut().last_mut() {
            top.types.insert(rel_path.clone(), ty.clone());
        }
        let id = SymbolId(self.design.symbols.len() as u32);
        self.design.symbols.push(DesignSymbol {
            id,
            instance: inst_id,
            name,
            rel_path: rel_path.clone(),
            full_path: full_path.clone(),
            kind,
            ty,
            packed_bounds,
            decl_node: (decl.tree, decl.node),
            init_node: init_node.map(|n| (n.tree, n.node)),
            init_scope_prefix: gen_prefix.to_string(),
            cval,
            loc,
        });
        let inst = &mut self.design.instances[inst_id.0 as usize];
        inst.symbols.push(id);
        inst.sym_by_rel.insert(rel_path, id);
        self.design.sym_by_path.insert(full_path, id);
        Some(id)
    }

    pub(super) fn push_item(&mut self, kind: ElabItemKind, r: NodeRef, vals: &Vals) {
        if self.uninst > 0 {
            return;
        }
        let Some(&inst_id) = self.design_stack.last() else { return };
        let scope_prefix = self.cur_gen_prefix();
        if matches!(kind, ElabItemKind::FunctionDecl | ElabItemKind::TaskDecl) {
            if let Some(n) = self.b.child(r, Name) {
                let toks = self.b.toks_of(n);
                if !toks.contains(&"::") {
                    if let Some(&last) = toks.last() {
                        let clean = last.strip_prefix('\\').unwrap_or(last);
                        self.design.instances[inst_id.0 as usize].subroutines.push((
                            scope_prefix.clone(),
                            clean.to_string(),
                            kind,
                            r.tree,
                            r.node,
                        ));
                    }
                }
            }
        }
        let loc = self.loc_of(r);
        let gen_consts = vals.active_consts();
        self.design.instances[inst_id.0 as usize].items.push(ElabItem {
            kind,
            tree: r.tree,
            node: r.node,
            scope_prefix,
            gen_consts,
            loc,
        });
    }

    pub(super) fn eval_init(
        &self,
        init: NodeRef,
        dt: Option<NodeRef>,
        ty: &RtlType,
        scope: usize,
        vals: &Vals,
    ) -> Option<CVal> {
        if !ty.is_packed() {
            return None;
        }
        let b = self.b;
        let env = self.env();
        *b.inst.borrow_mut() = vals.clone();
        let res = match dt {
            Some(d) if b.kind(init) == AssignPattern => b.eval_typed(init, Ty::of(d, scope), scope, &env, 0),
            _ => {
                let two = !ty.is_four_state();
                b.eval_xz(init, scope, &env, two).map(|c| match ty.integral_shape() {
                    Some((w, s, _)) if c.w < w => {
                        let x = b.eval_ctx(init, w, s, scope, &env, 0).unwrap_or_else(|| c.cast(w, s));
                        if two {
                            x.two_state()
                        } else {
                            x
                        }
                    }
                    Some((w, s, _)) => c.cast(w, s),
                    None => c,
                })
            }
        };
        *b.inst.borrow_mut() = Vals::default();
        res
    }

    /// Counts one copy of a body or generate item.
    fn copy(&mut self, n: NodeRef) {
        if self.bound > 0 {
            return;
        }
        let e = self.copies.entry(n).or_default();
        e.0 += 1;
        if self.uninst == 0 {
            e.1 += 1;
        }
        if let Some(&i) = self.inst_stack.last() {
            *self.inst_log[i].copies.entry(n).or_default() += 1;
        }
        if self.recording > 0 {
            self.rec.push((n, 1));
        }
    }

    /// Counts `times` more of copies an uninstantiated walk logged.
    fn repeat(&mut self, log: &[(NodeRef, usize)], times: usize) {
        if times == 0 {
            return;
        }
        for &(n, c) in log {
            self.copies.entry(n).or_default().0 += c * times;
            if let Some(&i) = self.inst_stack.last() {
                *self.inst_log[i].copies.entry(n).or_default() += c * times;
            }
            if self.recording > 0 {
                self.rec.push((n, c * times));
            }
        }
    }

    /// Modules no design unit instantiates (and that need no parameter value).
    pub fn tops(&self) -> Vec<String> {
        if !self.top.is_empty() {
            let mut tops: Vec<String> = Vec::new();
            for t in &self.top {
                if self.defs.contains_key(t) {
                    tops.push(t.clone());
                } else if let Some(cfg) = self.configs.get(t) {
                    for (_, cell, _) in &cfg.design_tops {
                        if self.defs.contains_key(cell) {
                            tops.push(cell.clone());
                        }
                    }
                }
            }
            tops.sort();
            tops.dedup();
            return tops;
        }
        let b = self.b;
        let mut used = HashSet::default();
        for t in b.trees {
            for n in t.preorder() {
                if matches!(t.kind(n), Instantiation | BindDirective) {
                    if let Some(dt) = t.child(n, DataType) {
                        if let Some(c) = t.token_bounds(dt) {
                            used.insert(t.tokens[c.0 as usize].text.to_string());
                        }
                    }
                }
            }
        }
        let mut tops: Vec<String> = self
            .defs
            .iter()
            .filter(|(n, d)| {
                !used.contains(*n)
                    && !b.trees[d.decl.tree].library
                    && matches!(b.kind(d.decl), ModuleDecl | ProgramDecl)
                    && !self.needs_params_for_top(n, d.decl)
            })
            .map(|(n, _)| n.clone())
            .collect();
        tops.sort();
        tops
    }

    /// A top-level module's interface ports have nothing to connect to
    /// (23.3.3.4).
    fn interface_ports(&mut self, top: &str) {
        let b = self.b;
        let Some(def) = self.defs.get(top) else { return };
        let decl = def.decl;
        let Some(pl) = b.child(decl, Header).and_then(|h| b.child(h, PortList)) else { return };
        let is_iface = |name: &str| self.defs.get(name).is_some_and(|d| b.kind(d.decl) == InterfaceDecl);
        let body = b.children(decl);
        for port in b.children(pl).into_iter().filter(|p| b.kind(*p) == Port) {
            let own = b.own_tokens(port);
            let Some(d) = b.child(port, Declarator) else { continue };
            let Some((name, _)) = b.name_of(d) else { continue };
            let dtype = b.child(port, DataType).map(|t| b.toks_of(t));
            let iface = match own.first().copied() {
                Some("interface") => true,
                Some(n) if own.get(1) == Some(&".") => is_iface(n),
                None => match dtype {
                    Some(t) => t.len() == 1 && is_iface(t[0]),
                    None => body.iter().filter(|c| b.kind(**c) == DataDecl).any(|c| {
                        let named = b
                            .children(*c)
                            .into_iter()
                            .any(|x| b.kind(x) == Declarator && b.name_of(x).is_some_and(|(n, _)| n == name));
                        let t = b.child(*c, DataType).map(|t| b.toks_of(t)).unwrap_or_default();
                        named && !t.is_empty() && is_iface(t[0]) && (t.len() == 1 || t.get(1) == Some(&"."))
                    }),
                },
                _ => false,
            };
            if iface {
                self.diags.push(crate::names::Diag {
                    tree: d.tree,
                    node: d.node,
                    message: format!("top-level module '{top}' has unconnected interface port '{name}'"),
                });
            }
        }
    }

    fn has_cli_override(&self, mod_name: &str, param_name: &str) -> bool {
        let scoped = format!("{mod_name}.{param_name}");
        self.cli_params.iter().any(|(k, _)| k == param_name || k == &scoped)
    }

    /// A header parameter without a default (unless supplied via `-G`).
    fn needs_params_for_top(&self, mod_name: &str, decl: NodeRef) -> bool {
        let b = self.b;
        let Some(pl) = b.child(decl, Header).and_then(|h| b.child(h, ParamList)) else { return false };
        b.children(pl).into_iter().filter(|p| b.kind(*p) == ParamDecl).any(|p| {
            let own = b.own_tokens(p);
            if own.contains(&"type")
                && !own.contains(&"=")
                && b.children(p).into_iter().all(|d| b.kind(d) != Declarator)
            {
                return true;
            }
            b.children(p).into_iter().filter(|d| b.kind(*d) == Declarator).any(|d| {
                let no_default = b.children(d).into_iter().all(|c| matches!(b.kind(c), Name | Dim));
                if !no_default {
                    return false;
                }
                match b.name_of(d) {
                    Some((pname, _)) => !self.has_cli_override(mod_name, &pname),
                    None => true,
                }
            })
        })
    }

    fn needs_params(&self, decl: NodeRef) -> bool {
        let b = self.b;
        let Some(pl) = b.child(decl, Header).and_then(|h| b.child(h, ParamList)) else { return false };
        b.children(pl).into_iter().filter(|p| b.kind(*p) == ParamDecl).any(|p| {
            let own = b.own_tokens(p);
            if own.contains(&"type")
                && !own.contains(&"=")
                && b.children(p).into_iter().all(|d| b.kind(d) != Declarator)
            {
                return true;
            }
            b.children(p)
                .into_iter()
                .filter(|d| b.kind(*d) == Declarator)
                .any(|d| b.children(d).into_iter().all(|c| matches!(b.kind(c), Name | Dim)))
        })
    }

    #[allow(clippy::type_complexity)]
    pub fn run(&mut self) {
        let mut prev_sig: Option<(
            Vec<(String, Option<Vec<String>>, NodeRef, String)>,
            Vec<(String, String, Option<CVal>)>,
        )> = None;
        for _ in 0..8 {
            self.run_once();
            let mut next_binds: Vec<BindEntry> =
                self.orig_binds.iter().filter(|bd| bd.container.is_none()).cloned().collect();
            next_binds.extend(self.discovered_binds.iter().cloned());
            let bind_sig: Vec<(String, Option<Vec<String>>, NodeRef, String)> =
                next_binds.iter().map(|b| (b.target.clone(), b.list.clone(), b.node, b.gen_prefix.clone())).collect();
            let mut dp_sig: Vec<(String, String, Option<CVal>)> =
                self.upward_defparams.iter().map(|((p, k), o)| (p.clone(), k.clone(), o.val.clone())).collect();
            dp_sig.sort_by(|a, b| (a.0.as_str(), a.1.as_str()).cmp(&(b.0.as_str(), b.1.as_str())));
            let cur_sig = (bind_sig, dp_sig);
            let cur_active_sig: Vec<(String, Option<Vec<String>>, NodeRef, String)> =
                self.binds.iter().map(|b| (b.target.clone(), b.list.clone(), b.node, b.gen_prefix.clone())).collect();
            if cur_active_sig == cur_sig.0 && prev_sig.as_ref().is_some_and(|ps| ps.1 == cur_sig.1) {
                break;
            }
            prev_sig = Some(cur_sig);
            self.binds = next_binds;
            self.reset();
        }
        if !self.design.tops.is_empty() {
            let inst_defs: HashSet<&str> = self.design.instances.iter().map(|i| i.definition.as_str()).collect();
            for be in &self.binds {
                let (target, list, bd) = (&be.target, &be.list, &be.node);
                let target_exists =
                    self.defs.contains_key(target.as_str()) || self.checkers.contains_key(target.as_str());
                match list {
                    None => {
                        if !self.matched_binds.contains(bd) && !target_exists && self.checked.insert(*bd) {
                            self.diags.push(crate::names::Diag {
                                tree: bd.tree,
                                node: bd.node,
                                message: format!("bind target '{target}' not found"),
                            });
                        }
                    }
                    Some(items) => {
                        if !target_exists && self.checked.insert(*bd) {
                            self.diags.push(crate::names::Diag {
                                tree: bd.tree,
                                node: bd.node,
                                message: format!("bind target '{target}' not found"),
                            });
                        } else if inst_defs.contains(target.as_str()) {
                            for (idx, item) in items.iter().enumerate() {
                                if !self.matched_bind_items.contains(&(*bd, idx)) && self.checked.insert(*bd) {
                                    self.diags.push(crate::names::Diag {
                                        tree: bd.tree,
                                        node: bd.node,
                                        message: format!("bind target instance '{item}' of '{target}' not found"),
                                    });
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    fn format_elab_task_msg(b: &Builder, c: NodeRef) -> String {
        let Some(al) = b.child(c, CallExpr).and_then(|ce| b.child(ce, ArgList)).or_else(|| b.child(c, ArgList)) else {
            return String::new();
        };
        let args: Vec<NodeRef> = b
            .children(al)
            .into_iter()
            .filter(|a| b.kind(*a) == Arg)
            .filter_map(|a| b.children(a).into_iter().next())
            .collect();
        for a in args {
            let toks = b.toks_of(a);
            if let [lit] = toks.as_slice() {
                if lit.starts_with('"') && lit.ends_with('"') && lit.len() >= 2 {
                    return lit[1..lit.len() - 1].to_string();
                }
            }
        }
        String::new()
    }

    fn reset(&mut self) {
        self.defparams.clear();
        self.envs = vec![Rc::new(HashMap::default())];
        self.out.clear();
        self.diags.clear();
        self.checked.clear();
        self.taken.clear();
        self.considered.clear();
        self.reached.clear();
        self.skipped.clear();
        self.copies.clear();
        self.uninst = 0;
        self.bound = 0;
        self.recording = 0;
        self.rec.clear();
        self.inst_log.clear();
        self.inst_stack.clear();
        self.design = ElaboratedDesign::default();
        self.locator = crate::Locator::default();
        self.design_stack.clear();
        self.gen_stack.clear();
        self.liblist_stack.clear();
        self.non_ansi_stack.clear();
        self.matched_cli_params.clear();
        self.active_binds.clear();
        self.discovered_binds.clear();
        self.matched_binds.clear();
        self.matched_bind_items.clear();
    }

    fn run_once(&mut self) {
        self.collect_packages_and_unit();
        self.collect_udps();
        self.validate_configs();
        let tops = self.tops();
        for top in &tops {
            self.interface_ports(top);
            self.out.push(format!("$root instance {top} : {top}"));
            let cfg_top_def = self.active_config_for(top).and_then(|cfg| {
                cfg.design_tops
                    .iter()
                    .find(|(_, c, _)| c == top)
                    .and_then(|(lib_opt, c, _)| self.lookup_def(lib_opt.as_deref(), c))
                    .cloned()
            });
            let top_liblist = self.active_config_for(top).map(|cfg| cfg.default_liblist.clone()).unwrap_or_default();
            let resolved_top = cfg_top_def.or_else(|| self.defs.get(top).cloned());
            let decl = resolved_top.as_ref().map(|d| d.decl).unwrap_or(NodeRef { tree: 0, node: NodeId(0) });
            let (over, pend) = self.cli_overrides_for_top(top, decl);
            let loc = self.loc_of(decl);
            self.liblist_stack.push(top_liblist);
            self.instance_with_def(
                InstSpec { def: top, leaf_name: top, path: top, over: &over, port_conns: Vec::new(), loc, depth: 0 },
                resolved_top,
                pend,
                Rc::new(HashMap::default()),
            );
            self.liblist_stack.pop();
        }
        // Check that every `-G` parameter override matched at least one elaborated parameter.
        let diag_anchor = tops
            .first()
            .and_then(|t| self.defs.get(t).map(|d| d.decl))
            .or_else(|| (!self.b.trees.is_empty()).then(|| NodeRef { tree: 0, node: self.b.trees[0].root }));
        if let Some(anchor) = diag_anchor {
            for (idx, (k, _)) in self.cli_params.iter().enumerate() {
                if !self.matched_cli_params.contains(&idx) {
                    self.diags.push(crate::names::Diag {
                        tree: anchor.tree,
                        node: anchor.node,
                        message: format!("unknown parameter override '{k}'"),
                    });
                }
            }
        }
        self.design.files = self.locator.files().to_vec();
        self.out.sort();
        let mut skipped: Vec<NodeRef> = self.considered.difference(&self.taken).copied().collect();
        for d in self.defs.values() {
            if !self.reached.contains(&d.decl) && self.needs_params(d.decl) {
                skipped.push(d.decl);
            }
        }
        skipped.sort_by_key(|r| (r.tree, r.node.0));
        self.skipped = skipped;
    }

    fn cli_overrides_for_top(&mut self, top: &str, decl: NodeRef) -> (Overrides, Vec<(Vec<String>, Over)>) {
        let mut over = Overrides::default();
        let mut pend = Vec::new();
        let order = self.param_order(decl);
        let insert_cli_over = |over: &mut Overrides, key: String, mut next: Over| {
            if let Some(prev) = over.remove(&key) {
                next.cli_indices.extend(prev.cli_indices);
            }
            over.insert(key, next);
        };
        for (idx, (key, raw)) in self.cli_params.iter().enumerate() {
            let mk_over = |raw: &str, idx: usize| Over {
                val: eval_cli_expr(raw, None, false).map(|x| x.0),
                node: decl,
                scope: self.b.unit,
                vals: Vals::default(),
                env: Rc::new(HashMap::default()),
                cli_raw: Some(raw.to_string()),
                cli_indices: vec![idx],
            };
            if !key.contains('.') {
                if order.iter().any(|(n, is_ty)| !*is_ty && n == key) {
                    insert_cli_over(&mut over, key.clone(), mk_over(raw, idx));
                }
                continue;
            }
            let segs: Vec<String> = key.split('.').map(str::to_string).collect();
            if segs.first().map(String::as_str) == Some(top) {
                if segs.len() == 2 {
                    if order.iter().any(|(n, is_ty)| !*is_ty && n == &segs[1]) {
                        insert_cli_over(&mut over, segs[1].clone(), mk_over(raw, idx));
                    }
                } else if segs.len() > 2 {
                    pend.push((segs[1..].to_vec(), mk_over(raw, idx)));
                }
            } else {
                pend.push((segs, mk_over(raw, idx)));
            }
        }
        (over, pend)
    }

    /// One instance of definition `spec.def` at `spec.path`.
    fn instance_with_def(
        &mut self,
        spec: InstSpec<'_>,
        resolved_def: Option<Def>,
        pend: Vec<(Vec<String>, Over)>,
        env: Env,
    ) {
        let Some(d) = resolved_def.or_else(|| self.defs.get(spec.def).cloned()) else { return };
        if spec.depth > MAX_DEPTH {
            if self.checked.insert(d.decl) {
                self.diags.push(crate::names::Diag {
                    tree: d.decl.tree,
                    node: d.decl.node,
                    message: format!("maximum instance elaboration depth ({MAX_DEPTH}) exceeded in '{}'", spec.def),
                });
            }
            return;
        }
        self.defparams.push(pend);
        self.envs.push(env);
        self.instance_body(spec, d);
        self.envs.pop();
        self.defparams.pop();
    }

    pub(super) fn env(&self) -> Env {
        self.envs.last().cloned().unwrap_or_default()
    }

    /// Elaborates the body of one resolved module, interface, or program instance.
    fn instance_body(&mut self, spec: InstSpec<'_>, d: Def) {
        let InstSpec { def, leaf_name, path, over, port_conns, loc, depth } = spec;
        let (decl, scope) = (d.decl, d.scope);
        let is_cell = self.b.trees[decl.tree].is_in_celldefine(decl.node);
        self.reached.insert(decl);
        let logged = self.bound == 0;
        if logged {
            self.inst_log.push(InstLog {
                decl,
                vals: Vals::default(),
                env: self.env(),
                copies: HashMap::default(),
                sig_scope: Default::default(),
            });
            self.inst_stack.push(self.inst_log.len() - 1);
        }
        let pushed_design = self.uninst == 0;
        if pushed_design {
            let parent = self.design_stack.last().copied();
            let rel_path = match parent {
                Some(pid) => {
                    let ppath = &self.design.instances[pid.0 as usize].path;
                    path.strip_prefix(&format!("{ppath}.")).unwrap_or(leaf_name).to_string()
                }
                None => leaf_name.to_string(),
            };
            let inst_id = InstanceId(self.design.instances.len() as u32);
            let is_interface = self.b.kind(decl) == InterfaceDecl;
            let timescale = self.resolve_design_timescale(decl);
            self.design.instances.push(DesignInstance {
                id: inst_id,
                parent,
                name: leaf_name.to_string(),
                rel_path,
                path: path.to_string(),
                definition: def.to_string(),
                library: d.library,
                is_cell,
                is_interface,
                is_checker: false,
                is_bound: self.bound > 0,
                is_blackbox_stub: false,
                checker_events: Vec::new(),
                checker_untyped: Vec::new(),
                def_node: (decl.tree, decl.node),
                timescale,
                params: Vec::new(),
                type_params: Vec::new(),
                typedefs: Vec::new(),
                typedef_bounds: Vec::new(),
                array_meta: None,
                imports: Vec::new(),
                ports: Vec::new(),
                port_conns,
                symbols: Vec::new(),
                enum_consts: Vec::new(),
                modports: Vec::new(),
                items: Vec::new(),
                subroutines: Vec::new(),
                children: Vec::new(),
                net_strengths: HashMap::default(),
                charge_strengths: HashMap::default(),
                gate_insts: Vec::new(),
                net_aliases: Vec::new(),
                specify_blocks: Vec::new(),
                loc,
                sym_by_rel: HashMap::default(),
            });
            self.design.inst_by_path.insert(path.to_string(), inst_id);
            match parent {
                Some(pid) => self.design.instances[pid.0 as usize].children.push(inst_id),
                None => self.design.tops.push(inst_id),
            }
            self.design_stack.push(inst_id);
            self.gen_stack.push(String::new());
            self.b.sig_scopes.borrow_mut().push(Default::default());
            self.non_ansi_stack.push(NonAnsiPorts::default());
        }
        self.copy(decl);
        let mut eff_over = over.clone();
        for ((inst_p, param_k), ov) in &self.upward_defparams {
            if inst_p == path {
                eff_over.insert(param_k.clone(), ov.clone());
            }
        }
        let b = self.b;
        let mut vals = Vals::default();
        // Header parameters: `#(parameter A = 1, int B = 2, localparam C = 3)`.
        let header = b.child(decl, Header).and_then(|h| b.child(h, ParamList));
        if let Some(pl) = header {
            let (mut dt, mut local, mut ty) = (None, false, false);
            for p in b.children(pl) {
                if b.kind(p) != ParamDecl {
                    continue;
                }
                let own = b.own_tokens(p);
                if own.contains(&"type") {
                    ty = true;
                    local = own.contains(&"localparam");
                    self.record_type_params(p, scope, &vals);
                    continue;
                }
                let kw = own.iter().any(|t| matches!(*t, "parameter" | "localparam"));
                if kw {
                    local = own.contains(&"localparam");
                }
                if kw || b.child(p, DataType).is_some() {
                    dt = b.child(p, DataType);
                    ty = false;
                }
                if ty {
                    self.record_type_params(p, scope, &vals);
                    continue;
                }
                let pctx = WalkScope { path, scope, over: &eff_over, body_params: !local, depth };
                self.params(p, dt, pctx, &mut vals);
            }
        }
        if pushed_design {
            if let Some(h) = b.child(decl, Header) {
                for imp in b.children(h) {
                    if b.kind(imp) == ImportDecl {
                        self.record_import(imp);
                    }
                }
            }
            self.collect_header_ports(decl, scope, &vals);
        }
        let body: Vec<NodeRef> = b.children(decl);
        self.defparams_of(&body, path, scope, &mut eff_over, header.is_none(), &vals);
        let body_ctx = WalkScope { path, scope, over: &eff_over, body_params: header.is_none(), depth };
        self.items(&body, body_ctx, &mut vals);
        if pushed_design {
            self.finalize_non_ansi_ports(scope, &vals);
        }
        self.check_selects(decl, scope, &vals);
        let logged_idx = if logged {
            let idx = self.inst_stack.pop();
            if let Some(i) = idx {
                self.inst_log[i].vals = vals.clone();
            }
            idx
        } else {
            None
        };
        // Instances bound into this one: keep `design_stack` active so bound children attach under `inst_id`!
        let matches_inst_path = |rel: &str,
                                 container: Option<NodeRef>,
                                 gen_prefix: &str,
                                 stack: &[InstanceId],
                                 insts: &[DesignInstance]| {
            if let Some(c_decl) = container {
                if path == rel {
                    return true;
                }
                stack.iter().any(|&anc_id| {
                    let anc = &insts[anc_id.0 as usize];
                    if anc.def_node != (c_decl.tree, c_decl.node) {
                        return false;
                    }
                    // Walk from the bind's enclosing generate prefix outward to the module scope.
                    let mut gp = gen_prefix;
                    loop {
                        let cand = if gp.is_empty() {
                            format!("{}.{rel}", anc.path)
                        } else {
                            format!("{}.{gp}.{rel}", anc.path)
                        };
                        if cand == path {
                            return true;
                        }
                        if gp.is_empty() {
                            break;
                        }
                        gp = match gp.rfind('.') {
                            Some(i) => &gp[..i],
                            None => "",
                        };
                    }
                    false
                })
            } else {
                path == rel || path.ends_with(&format!(".{rel}"))
            }
        };
        let mut binds = Vec::new();
        if self.uninst == 0 {
            for be in &self.binds {
                let (target, list, bd, container, gen_prefix, bd_vals) =
                    (&be.target, &be.list, be.node, be.container, be.gen_prefix.as_str(), &be.vals);
                let matched = match list {
                    None if target == def => true,
                    None => {
                        matches_inst_path(target, container, gen_prefix, &self.design_stack, &self.design.instances)
                    }
                    Some(l) if target == def => {
                        let mut any_item = false;
                        for (idx, item) in l.iter().enumerate() {
                            if matches_inst_path(
                                item,
                                container,
                                gen_prefix,
                                &self.design_stack,
                                &self.design.instances,
                            ) {
                                self.matched_bind_items.insert((bd, idx));
                                any_item = true;
                            }
                        }
                        any_item
                    }
                    Some(_) => false,
                };
                if matched {
                    self.matched_binds.insert(bd);
                    binds.push((bd, bd_vals.clone()));
                }
            }
        }
        for (bd, bd_vals) in binds {
            self.bound += 1;
            // Merge target instance parameters with enclosing bind-site constants (genvars / localparams).
            let merged_vals = if let Some(bv) = bd_vals {
                let mut m = vals.child();
                for (k, cv) in bv.active_consts() {
                    if vals.get(&k).is_none() {
                        m.insert(k, Some(cv));
                    }
                }
                m
            } else {
                vals.clone()
            };
            self.instantiation(bd, path, scope, &merged_vals, depth);
            self.bound -= 1;
        }
        if pushed_design {
            self.check_variable_drivers();
            self.non_ansi_stack.pop();
            self.gen_stack.pop();
            self.design_stack.pop();
            if let Some(ss) = self.b.sig_scopes.borrow_mut().pop() {
                if let Some(i) = logged_idx {
                    self.inst_log[i].sig_scope = ss;
                }
            }
        }
    }
}
/// Evaluates a CLI `-G <name>=<raw>` SystemVerilog constant expression in isolation,
/// rejecting syntax errors or undeclared identifiers fail-closed.
fn eval_cli_expr(raw: &str, shape: Option<(u32, bool)>, two_state: bool) -> Option<(CVal, String)> {
    let trimmed = raw.trim();
    if trimmed.is_empty() {
        return None;
    }
    let dt_str = match shape {
        Some((w, s)) => {
            let kw = if two_state { "bit" } else { "logic" };
            let sg = if s { " signed" } else { "" };
            format!("{kw}{sg} [{}:0]", w.max(1) - 1)
        }
        None => String::new(),
    };
    let src = if dt_str.is_empty() {
        format!("module __svlang_cli_param; parameter __v = {trimmed}; endmodule\n")
    } else {
        format!("module __svlang_cli_param; parameter {dt_str} __v = {trimmed}; endmodule\n")
    };
    let tree = sv_syntax::parse_source(&src, "<cli-param>", sv_syntax::Options::default());
    if !tree.errors.is_empty() || !tree.pp_diagnostics.is_empty() {
        return None;
    }
    let trees = [tree];
    let scopes = crate::scopes::build(&trees);
    if !crate::names::check(&trees, &scopes).is_empty() {
        return None;
    }
    let mut b = Builder::new(&trees);
    b.designs = true;
    b.collect_names();
    b.collect();
    let p = trees[0].preorder().into_iter().find(|&n| trees[0].kind(n) == ParamDecl)?;
    let pr = NodeRef { tree: 0, node: p };
    let dt = b.child(pr, DataType);
    let d = b.children(pr).into_iter().find(|c| b.kind(*c) == Declarator)?;
    let v = b.children(d).into_iter().find(|c| !matches!(b.kind(*c), Name | Dim))?;
    let empty: Env = Rc::new(HashMap::default());
    let val = b.eval_xz(v, b.unit, &empty, two_state).map(|c| match shape {
        Some((w, s)) if c.w < w => {
            let x = b.eval_ctx(v, w, s, b.unit, &empty, 0).unwrap_or_else(|| c.cast(w, s));
            if two_state {
                x.two_state()
            } else {
                x
            }
        }
        Some((w, s)) => c.cast(w, s),
        None => c,
    })?;
    let text = b.value_text(dt, v, b.unit, &empty).unwrap_or_else(|| val.show());
    Some((val, text))
}
