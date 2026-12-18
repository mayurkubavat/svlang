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
#[derive(Clone)]
struct Over {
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

    fn loc_of(&mut self, r: NodeRef) -> crate::Loc {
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

    #[allow(clippy::too_many_arguments)]
    fn add_symbol(
        &mut self,
        raw_name: &str,
        gen_prefix: &str,
        kind: SymbolKind,
        ty: RtlType,
        packed_bounds: Option<(i128, i128)>,
        decl: NodeRef,
        init_node: Option<NodeRef>,
        cval: Option<CVal>,
    ) -> Option<SymbolId> {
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

    fn push_item(&mut self, kind: ElabItemKind, r: NodeRef, vals: &Vals) {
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

    fn record_typedef(&mut self, td: NodeRef, tname: &str, scope: usize, vals: &Vals) {
        if self.uninst > 0 {
            return;
        }
        let Some(&inst_id) = self.design_stack.last() else { return };
        let b = self.b;
        let Some(dt) = b.child(td, DataType) else { return };
        let env = self.env();
        *b.inst.borrow_mut() = vals.clone();
        let udims: Vec<NodeRef> = b.children(td).into_iter().filter(|c| b.kind(*c) == Dim).collect();
        let resolved = if udims.is_empty() {
            b.rtl_data_type(dt, scope, &env, Some(tname.to_string()), 0)
        } else {
            b.rtl_type(Some(dt), Some(td), scope, &env, 0)
        };
        *b.inst.borrow_mut() = Vals::default();
        let prefix = self.cur_gen_prefix();
        self.design.instances[inst_id.0 as usize].typedefs.push((prefix, tname.to_string(), resolved));
    }

    fn record_import(&mut self, imp: NodeRef) {
        if self.uninst > 0 {
            return;
        }
        let Some(&inst_id) = self.design_stack.last() else { return };
        let toks = self.b.toks_of(imp);
        let prefix = self.cur_gen_prefix();
        let mut i = 1;
        while i + 2 < toks.len() {
            if toks[i + 1] == "::" {
                let item = if toks[i + 2] == "*" { None } else { Some(toks[i + 2].to_string()) };
                self.design.instances[inst_id.0 as usize].imports.push((prefix.clone(), toks[i].to_string(), item));
                i += 3;
            } else {
                i += 1;
            }
            if i < toks.len() && toks[i] == "," {
                i += 1;
            }
        }
    }

    fn parse_timeunit_decl(&self, node: NodeRef) -> (Option<i32>, Option<i32>) {
        let toks = self.b.toks_of(node);
        let Some(&kw) = toks.first() else { return (None, None) };
        if kw == "timeunit" {
            let u = toks.get(1).and_then(|s| sv_syntax::parse_time_unit_exp(s));
            let p = if toks.get(2) == Some(&"/") {
                toks.get(3).and_then(|s| sv_syntax::parse_time_unit_exp(s))
            } else {
                None
            };
            (u, p)
        } else if kw == "timeprecision" {
            let p = toks.get(1).and_then(|s| sv_syntax::parse_time_unit_exp(s));
            (None, p)
        } else {
            (None, None)
        }
    }

    fn record_global_precision(&mut self, prec: i32) {
        self.design.global_time_precision = Some(match self.design.global_time_precision {
            Some(cur) => cur.min(prec),
            None => prec,
        });
    }

    fn resolve_design_timescale(&mut self, decl: NodeRef) -> Option<Timescale> {
        let b = self.b;
        let t = &b.trees[decl.tree];
        let mut local_u = None;
        let mut local_p = None;
        let scan = |parent: NodeRef, lu: &mut Option<i32>, lp: &mut Option<i32>| {
            for c in b.children(parent) {
                if b.kind(c) == TimeunitDecl {
                    let (u, p) = self.parse_timeunit_decl(c);
                    if u.is_some() && lu.is_none() {
                        *lu = u;
                    }
                    if p.is_some() && lp.is_none() {
                        *lp = p;
                    }
                }
            }
        };
        scan(decl, &mut local_u, &mut local_p);
        if let Some(body) = b.child(decl, Body) {
            scan(body, &mut local_u, &mut local_p);
        }
        let mut unit_u = None;
        let mut unit_p = None;
        let root = NodeRef { tree: decl.tree, node: t.root };
        scan(root, &mut unit_u, &mut unit_p);

        let at = t.token_bounds(decl.node).map_or(0, |x| x.0);
        let pp_ts = t.timescale_specs.iter().take_while(|(idx, _)| *idx <= at).last().and_then(|x| x.1);

        let eff_u = local_u.or(unit_u).or(pp_ts.map(|(u, _)| u));
        let eff_p = local_p.or(unit_p).or(pp_ts.map(|(_, p)| p)).or(eff_u);
        let ts = match (eff_u, eff_p) {
            (Some(u), Some(p)) => Some(Timescale { unit: u, precision: p }),
            (None, Some(p)) => Some(Timescale { unit: sv_syntax::DEFAULT_TIME_UNIT.max(p), precision: p }),
            _ => None,
        };
        if let Some(ts) = ts {
            self.record_global_precision(ts.precision);
        }
        ts
    }

    fn collect_packages_and_unit(&mut self) {
        let pkg_entries: Vec<(String, usize)> = self.b.packages.iter().map(|(k, &v)| (k.clone(), v)).collect();
        for (pkg_name, scope_idx) in pkg_entries {
            let pscope = self.build_package_scope(&pkg_name, scope_idx, None);
            self.design.packages.insert(pkg_name, pscope);
        }
        let any_isolated = self.b.trees.iter().any(|t| t.isolated_unit);
        if any_isolated {
            for ti in 0..self.b.trees.len() {
                let sc = self.b.unit_for(ti);
                let ps = self.build_package_scope("$unit", sc, Some(ti));
                self.design.unit_scopes.push(ps);
            }
            if let Some(first) = self.design.unit_scopes.first().cloned() {
                self.design.unit_scope = first;
            }
        } else {
            let unit_scope = self.build_package_scope("$unit", self.b.unit, None);
            self.design.unit_scope = unit_scope;
        }
        // Record any compilation-unit / package-level `timeprecision` or `` `timescale `` in global precision.
        for (ti, t) in self.b.trees.iter().enumerate() {
            for &(_, spec) in &t.timescale_specs {
                if let Some((_, p)) = spec {
                    self.record_global_precision(p);
                }
            }
            let root = NodeRef { tree: ti, node: t.root };
            for c in self.b.children(root) {
                if self.b.kind(c) == TimeunitDecl {
                    let (u, p) = self.parse_timeunit_decl(c);
                    if let Some(p) = p.or(u) {
                        self.record_global_precision(p);
                    }
                } else if self.b.kind(c) == PackageDecl {
                    for pc in self.b.children(c) {
                        if self.b.kind(pc) == TimeunitDecl {
                            let (u, p) = self.parse_timeunit_decl(pc);
                            if let Some(p) = p.or(u) {
                                self.record_global_precision(p);
                            }
                        }
                    }
                }
            }
        }
    }

    fn build_package_scope(&mut self, name: &str, scope_idx: usize, only_tree: Option<usize>) -> PackageScope {
        let b = self.b;
        let empty: Env = Rc::new(HashMap::default());
        let mut out = PackageScope {
            name: name.to_string(),
            imports: b.scopes[scope_idx].imports.clone(),
            params: Vec::new(),
            enum_consts: Vec::new(),
            typedefs: Vec::new(),
            subroutines: Vec::new(),
            array_params: Vec::new(),
        };
        for (ti, t) in b.trees.iter().enumerate() {
            if let Some(want) = only_tree {
                if ti != want {
                    continue;
                }
            }
            let root = NodeRef { tree: ti, node: t.root };
            for c in b.children(root) {
                match b.kind(c) {
                    PackageDecl if name != "$unit" => {
                        if b.name_of(c).is_some_and(|(n, _)| n == name) {
                            for item in b.children(c) {
                                self.populate_pkg_item(&mut out, item, scope_idx, &empty);
                            }
                        }
                    }
                    ParamDecl | TypedefDecl | DataDecl | FunctionDecl | TaskDecl | LetDecl | SequenceDecl
                    | PropertyDecl
                        if name == "$unit" =>
                    {
                        self.populate_pkg_item(&mut out, c, scope_idx, &empty);
                    }
                    _ => {}
                }
            }
        }
        out
    }

    fn populate_pkg_item(&mut self, out: &mut PackageScope, item: NodeRef, scope_idx: usize, empty: &Env) {
        let b = self.b;
        match b.kind(item) {
            ParamDecl if !b.own_tokens(item).contains(&"type") && !b.own_tokens(item).contains(&"defparam") => {
                let dt = b.child(item, DataType);
                let shape = dt.and_then(|t| b.int_shape(t, scope_idx, empty, 0));
                let two = dt.is_some_and(|t| b.two_state(t));
                for d in b.children(item).into_iter().filter(|d| b.kind(*d) == Declarator) {
                    let Some((pname, _)) = b.name_of(d) else { continue };
                    let Some(vnode) = b.children(d).into_iter().find(|k| !matches!(b.kind(*k), Name | Dim)) else {
                        continue;
                    };
                    // A table: kept as its initializer, bound against the type where it is read.
                    if dt.is_some() && b.child(d, Dim).is_some() {
                        let pty = b.rtl_type(dt, Some(d), scope_idx, empty, 0);
                        if !pty.is_packed() && !matches!(pty, RtlType::NonSynthesizable(_)) {
                            out.array_params.push((pname, pty, vnode.tree, vnode.node));
                            continue;
                        }
                    }
                    let val = match dt {
                        Some(t) if b.kind(vnode) == AssignPattern => {
                            b.eval_typed(vnode, Ty::of(t, scope_idx), scope_idx, empty, 0)
                        }
                        _ => b.eval_xz(vnode, scope_idx, empty, two).map(|c| match shape {
                            Some((w, s)) if c.w < w => {
                                let x = b.eval_ctx(vnode, w, s, scope_idx, empty, 0).unwrap_or_else(|| c.cast(w, s));
                                if two {
                                    x.two_state()
                                } else {
                                    x
                                }
                            }
                            Some((w, s)) => c.cast(w, s),
                            None => c,
                        }),
                    };
                    if let Some(cv) = val {
                        let pty = match dt {
                            Some(_) => b.rtl_type(dt, Some(d), scope_idx, empty, 0),
                            None => RtlType::Integral { width: cv.w.max(1), signed: cv.s, four_state: !cv.known() },
                        };
                        let loc = self.loc_of(d);
                        out.params.push((pname, cv, pty, loc));
                    }
                }
            }
            TypedefDecl | NetTypeDecl => {
                let alias = b.name_of(item).map(|x| x.0);
                if let Some(dt) = b.child(item, DataType) {
                    let rty = b.rtl_type(Some(dt), Some(item), scope_idx, empty, 0);
                    if let RtlType::Enum { variants, .. } = &rty {
                        for (vn, vc) in variants {
                            out.enum_consts.push((vn.clone(), vc.clone(), rty.clone()));
                        }
                    }
                    if let Some(tname) = alias {
                        out.typedefs.push((tname, rty));
                    }
                }
            }
            DataDecl => {
                if let Some(dt) = b.child(item, DataType) {
                    if b.own_tokens(dt).first() == Some(&"enum") {
                        let rty = b.rtl_data_type(dt, scope_idx, empty, None, 0);
                        if let RtlType::Enum { variants, .. } = &rty {
                            for (vn, vc) in variants {
                                out.enum_consts.push((vn.clone(), vc.clone(), rty.clone()));
                            }
                        }
                    }
                }
            }
            FunctionDecl | TaskDecl | LetDecl | SequenceDecl | PropertyDecl => {
                if let Some(n) = b.child(item, Name) {
                    let toks = b.toks_of(n);
                    if !toks.contains(&"::") {
                        if let Some(&last) = toks.last() {
                            let clean = last.strip_prefix('\\').unwrap_or(last);
                            let kind = match b.kind(item) {
                                FunctionDecl => ElabItemKind::FunctionDecl,
                                TaskDecl => ElabItemKind::TaskDecl,
                                LetDecl => ElabItemKind::LetDecl,
                                SequenceDecl => ElabItemKind::SequenceDecl,
                                _ => ElabItemKind::PropertyDecl,
                            };
                            let loc = self.loc_of(item);
                            out.subroutines.push((clean.to_string(), kind, item.tree, item.node, loc));
                        }
                    }
                }
            }
            _ => {}
        }
    }

    fn record_enums_in(&mut self, n: NodeRef, scope: usize, vals: &Vals, alias: Option<String>) {
        if self.uninst > 0 {
            return;
        }
        let Some(&inst_id) = self.design_stack.last() else { return };
        let b = self.b;
        let env = self.env();
        *b.inst.borrow_mut() = vals.clone();
        let mut stack: Vec<(NodeRef, Option<String>)> =
            b.children(n).into_iter().filter(|c| b.kind(*c) == DataType).map(|c| (c, alias.clone())).collect();
        for c in b.children(n).into_iter().filter(|c| b.kind(*c) == Declarator) {
            stack.extend(b.children(c).into_iter().filter(|d| b.kind(*d) == DataType).map(|d| (d, None)));
        }
        let prefix = self.cur_gen_prefix();
        while let Some((dt, al)) = stack.pop() {
            match b.own_tokens(dt).first().copied() {
                Some("enum") => {
                    let ety = b.rtl_data_type(dt, scope, &env, al, 0);
                    if let RtlType::Enum { variants, .. } = &ety {
                        for (vname, cval) in variants {
                            self.design.instances[inst_id.0 as usize].enum_consts.push((
                                prefix.clone(),
                                vname.clone(),
                                cval.clone(),
                                ety.clone(),
                            ));
                        }
                    }
                }
                Some("struct" | "union") => {}
                _ => {
                    stack.extend(b.children(dt).into_iter().filter(|c| b.kind(*c) == DataType).map(|c| (c, None)));
                }
            }
        }
        *b.inst.borrow_mut() = Vals::default();
    }

    fn record_modport(&mut self, n: NodeRef) {
        if self.uninst > 0 {
            return;
        }
        let Some(&inst_id) = self.design_stack.last() else { return };
        let b = self.b;
        let t = b.tree(n);
        for d in b.children(n).into_iter().filter(|c| b.kind(*c) == Declarator) {
            let Some((mp_name, _)) = b.name_of(d) else { continue };
            let mut ports = Vec::new();
            let mut dir = PortDir::Inout;
            let mut in_parens = false;
            let mut skip_depth = 0usize;
            for &ti in &t.token_range(d.node) {
                let txt = &*t.tokens[ti as usize].text;
                if txt == "(" {
                    if in_parens {
                        skip_depth += 1;
                    } else {
                        in_parens = true;
                    }
                    continue;
                }
                if txt == ")" {
                    if skip_depth > 0 {
                        skip_depth -= 1;
                    } else {
                        in_parens = false;
                    }
                    continue;
                }
                if !in_parens || skip_depth > 0 {
                    continue;
                }
                match txt {
                    "input" => dir = PortDir::Input,
                    "output" => dir = PortDir::Output,
                    "inout" => dir = PortDir::Inout,
                    "ref" => dir = PortDir::Ref,
                    "," | "." | "clocking" | "import" | "export" | "function" | "task" => {}
                    ident => {
                        let clean = ident.strip_prefix('\\').unwrap_or(ident);
                        if !clean.is_empty()
                            && clean.chars().next().is_some_and(|c| c.is_ascii_alphabetic() || c == '_')
                        {
                            ports.push((clean.to_string(), dir));
                        }
                    }
                }
            }
            self.design.instances[inst_id.0 as usize].modports.push((mp_name, ports));
        }
    }

    fn eval_init(&self, init: NodeRef, dt: Option<NodeRef>, ty: &RtlType, scope: usize, vals: &Vals) -> Option<CVal> {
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
                top,
                resolved_top,
                top,
                top,
                &over,
                pend,
                Rc::new(HashMap::default()),
                Vec::new(),
                loc,
                0,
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

    /// The items of an `if` (with its `else if` chain) or `case` generate.
    fn branches(&self, c: NodeRef, out: &mut Vec<NodeRef>) {
        let b = self.b;
        let kids = b.children(c);
        if b.kind(c) == IfGenerate {
            out.extend(kids.get(1).copied());
            if let Some(e) = kids.iter().find(|k| b.kind(**k) == ElseClause) {
                if let Some(&item) = b.children(*e).first() {
                    if b.kind(item) == IfGenerate {
                        self.branches(item, out);
                    } else {
                        out.push(item);
                    }
                }
            }
            return;
        }
        let t = b.tree(c);
        let mut after_colon = false;
        for ch in &t.node(c.node).children {
            match *ch {
                sv_syntax::Child::Token(i) => after_colon |= &*t.tokens[i as usize].text == ":",
                sv_syntax::Child::Node(n) if after_colon => {
                    out.push(NodeRef { tree: c.tree, node: n });
                    after_colon = false;
                }
                _ => {}
            }
        }
    }

    /// Every condition, selector and label of the construct evaluates.
    fn decided(&self, c: NodeRef, scope: usize, vals: &Vals) -> bool {
        let b = self.b;
        let kids = b.children(c);
        if b.kind(c) == IfGenerate {
            let Some(cond) = kids.first().and_then(|k| self.eval(*k, scope, vals)) else { return false };
            if cond.is_true() {
                return true;
            }
            return match kids.iter().find(|k| b.kind(**k) == ElseClause).and_then(|e| b.children(*e).first().copied()) {
                Some(i) if b.kind(i) == IfGenerate => self.decided(i, scope, vals),
                _ => true,
            };
        }
        let mut items = Vec::new();
        self.branches(c, &mut items);
        kids.iter().filter(|k| !items.contains(k)).all(|k| self.eval(*k, scope, vals).is_some())
    }

    /// One instance of definition `def` at `path`.
    #[allow(clippy::too_many_arguments)]
    fn instance_with_def(
        &mut self,
        def: &str,
        resolved_def: Option<Def>,
        leaf_name: &str,
        path: &str,
        over: &Overrides,
        pend: Vec<(Vec<String>, Over)>,
        env: Env,
        port_conns: Vec<PortConn>,
        loc: crate::Loc,
        depth: usize,
    ) {
        let Some(d) = resolved_def.or_else(|| self.defs.get(def).cloned()) else { return };
        if depth > MAX_DEPTH {
            if self.checked.insert(d.decl) {
                self.diags.push(crate::names::Diag {
                    tree: d.decl.tree,
                    node: d.decl.node,
                    message: format!("maximum instance elaboration depth ({MAX_DEPTH}) exceeded in '{def}'"),
                });
            }
            return;
        }
        self.defparams.push(pend);
        self.envs.push(env);
        self.instance_body(def, d, leaf_name, path, over, port_conns, loc, depth);
        self.envs.pop();
        self.defparams.pop();
    }

    fn env(&self) -> Env {
        self.envs.last().cloned().unwrap_or_default()
    }

    #[allow(clippy::too_many_arguments)]
    fn instance_body(
        &mut self,
        def: &str,
        d: Def,
        leaf_name: &str,
        path: &str,
        over: &Overrides,
        port_conns: Vec<PortConn>,
        loc: crate::Loc,
        depth: usize,
    ) {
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
                self.params(p, dt, !local, path, scope, &eff_over, &mut vals);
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
        self.items(&body, path, scope, &eff_over, header.is_none(), &mut vals, depth);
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

    /// IEEE 1800 section 6.5: a variable takes one continuous assignment, or procedural
    /// assignments, never both and never two continuous ones. Checked on the elaborated
    /// items of the instance being closed, for assignments to the whole variable (a
    /// select of it is left to the bit-level driver check of netlist lowering).
    fn check_variable_drivers(&mut self) {
        let Some(&inst_id) = self.design_stack.last() else { return };
        let b = self.b;
        let inst = &self.design.instances[inst_id.0 as usize];
        // Whole-variable targets: symbol -> (node of the first continuous assignment, any procedural one).
        let mut continuous: HashMap<SymbolId, NodeRef> = HashMap::default();
        let mut procedural: HashMap<SymbolId, NodeRef> = HashMap::default();
        let mut found: Vec<(NodeRef, String)> = Vec::new();
        let is_variable = |sid: SymbolId| {
            let sym = &self.design.symbols[sid.0 as usize];
            matches!(sym.kind, SymbolKind::Var | SymbolKind::Port { is_net: false, .. })
        };
        let target = |assign: NodeRef, prefix: &str| -> Option<(SymbolId, NodeRef)> {
            let lhs = *b.children(assign).first()?;
            if b.kind(lhs) != NameExpr {
                return None;
            }
            let toks = b.toks_of(lhs);
            let [name] = toks.as_slice() else { return None };
            let sid = inst.resolve_lexical(prefix, name.strip_prefix('\\').unwrap_or(name))?;
            is_variable(sid).then_some((sid, lhs))
        };
        for item in &inst.items {
            let root = NodeRef { tree: item.tree, node: item.node };
            match item.kind {
                ElabItemKind::ContinuousAssign => {
                    for a in b.children(root) {
                        if b.kind(a) != BinaryExpr || b.own_tokens(a).first() != Some(&"=") {
                            continue;
                        }
                        let Some((sid, lhs)) = target(a, &item.scope_prefix) else { continue };
                        if continuous.insert(sid, lhs).is_some() {
                            let name = &self.design.symbols[sid.0 as usize].name;
                            found.push((
                                lhs,
                                format!("cannot have multiple continuous assignments to variable '{name}'"),
                            ));
                        }
                    }
                }
                ElabItemKind::ProceduralBlock => {
                    let t = &b.trees[item.tree];
                    let mut nodes = vec![item.node];
                    let mut at = 0;
                    while at < nodes.len() {
                        nodes.extend(t.children(nodes[at]));
                        at += 1;
                    }
                    // A name the block declares itself is its own variable, not the module's.
                    let local: HashSet<String> = nodes
                        .iter()
                        .filter(|&&n| t.kind(n) == Declarator)
                        .filter_map(|&n| t.child(n, Name).map(|nm| t.bare_text(nm).trim().to_string()))
                        .collect();
                    for &n in &nodes {
                        if t.kind(n) != ExprStmt {
                            continue;
                        }
                        let stmt = NodeRef { tree: item.tree, node: n };
                        let Some(a) = b.children(stmt).into_iter().find(|c| b.kind(*c) == BinaryExpr) else { continue };
                        if !matches!(b.own_tokens(a).first(), Some(&"=") | Some(&"<=")) {
                            continue;
                        }
                        let Some((sid, lhs)) = target(a, &item.scope_prefix) else { continue };
                        if !local.contains(&self.design.symbols[sid.0 as usize].name) {
                            procedural.entry(sid).or_insert(lhs);
                        }
                    }
                }
                _ => {}
            }
        }
        for (sid, lhs) in &procedural {
            if continuous.contains_key(sid) {
                let name = &self.design.symbols[sid.0 as usize].name;
                found.push((*lhs, format!("cannot mix continuous and procedural assignments to variable '{name}'")));
            }
        }
        found.sort_by_key(|(n, _)| (n.tree, n.node.0));
        for (n, message) in found {
            if self.checked.insert(n) {
                self.diags.push(crate::names::Diag { tree: n.tree, node: n.node, message });
            }
        }
    }

    fn record_type_params(&mut self, p: NodeRef, scope: usize, vals: &Vals) {
        if self.uninst > 0 {
            return;
        }
        let Some(&inst_id) = self.design_stack.last() else { return };
        let b = self.b;
        let env = self.env();
        *b.inst.borrow_mut() = vals.clone();
        // `parameter type T = logic` names its one type on the declaration itself;
        // `parameter type T = logic, U = int` has a declarator for each.
        let mut decls: Vec<NodeRef> = b.children(p).into_iter().filter(|d| b.kind(*d) == Declarator).collect();
        if decls.is_empty() {
            decls.push(p);
        }
        for d in decls {
            let Some((name, _)) = b.name_of(d) else { continue };
            let (actual_dt, actual_scope, actual_env) = if let Some(bd) = env.get(&name) {
                (Some((bd.node, bd.scope, bd.env.clone())), bd.scope, bd.env.clone())
            } else if let Some(def_dt) = b.child(d, DataType).or_else(|| b.child(p, DataType)) {
                (Some((def_dt, scope, env.clone())), scope, env.clone())
            } else {
                (None, scope, env.clone())
            };
            let bound_vals = env.get(&name).and_then(|bd| bd.vals.clone());
            let rty = match &actual_dt {
                Some((dt_node, dt_scope, dt_env)) => {
                    let saved = bound_vals.map(|v| b.inst.replace(v));
                    let r = b.rtl_data_type(*dt_node, *dt_scope, dt_env, Some(name.clone()), 0);
                    if let Some(sv) = saved {
                        *b.inst.borrow_mut() = sv;
                    }
                    r
                }
                None => {
                    if self.checked.insert(d) {
                        self.diags.push(crate::names::Diag {
                            tree: d.tree,
                            node: d.node,
                            message: format!("type parameter '{name}' has no type assigned"),
                        });
                    }
                    RtlType::Integral { width: 1, signed: false, four_state: true }
                }
            };
            // IEEE 1800-2023 §6.20.3: enforce type parameter restriction (`type enum/struct/union/class/interface class`).
            let d_own = b.own_tokens(d);
            let p_own = b.own_tokens(p);
            let restr = ["interface", "enum", "struct", "union", "class"].into_iter().find(|k| {
                d_own.contains(k)
                    || (d == p && p_own.contains(k))
                    || (!d_own.iter().any(|x| ["enum", "struct", "union", "class", "interface"].contains(x))
                        && p_own.contains(k))
            });
            if let (Some(rk), Some((dt_node, _, _))) = (restr, &actual_dt) {
                let ts_str = b.ts(*dt_node, actual_scope, &actual_env, true, 0);
                let is_iface_cls = rk == "interface" && (d_own.contains(&"class") || p_own.contains(&"class"));
                let ok = match rk {
                    "enum" => matches!(rty, RtlType::Enum { .. }) || ts_str.starts_with("enum"),
                    "struct" => {
                        matches!(rty, RtlType::PackedStruct { .. } | RtlType::UnpackedStruct { .. })
                            || ts_str.starts_with("struct")
                    }
                    "union" => {
                        matches!(rty, RtlType::PackedUnion { .. } | RtlType::TaggedUnion { .. })
                            || ts_str.starts_with("union")
                    }
                    "interface" if is_iface_cls => {
                        !matches!(
                            rty,
                            RtlType::Integral { .. }
                                | RtlType::Enum { .. }
                                | RtlType::PackedStruct { .. }
                                | RtlType::PackedUnion { .. }
                                | RtlType::TaggedUnion { .. }
                                | RtlType::PackedArray { .. }
                                | RtlType::UnpackedStruct { .. }
                                | RtlType::UnpackedArray { .. }
                        ) && !matches!(
                            ts_str.as_str(),
                            "int"
                                | "integer"
                                | "logic"
                                | "bit"
                                | "reg"
                                | "byte"
                                | "shortint"
                                | "longint"
                                | "string"
                                | "real"
                                | "shortreal"
                                | "realtime"
                                | "time"
                                | "void"
                        )
                    }
                    "class" => {
                        !matches!(
                            rty,
                            RtlType::Integral { .. }
                                | RtlType::Enum { .. }
                                | RtlType::PackedStruct { .. }
                                | RtlType::PackedUnion { .. }
                                | RtlType::TaggedUnion { .. }
                                | RtlType::PackedArray { .. }
                                | RtlType::UnpackedStruct { .. }
                                | RtlType::UnpackedArray { .. }
                        ) && !matches!(
                            ts_str.as_str(),
                            "int"
                                | "integer"
                                | "logic"
                                | "bit"
                                | "reg"
                                | "byte"
                                | "shortint"
                                | "longint"
                                | "string"
                                | "real"
                                | "shortreal"
                                | "realtime"
                                | "time"
                                | "void"
                        )
                    }
                    _ => true,
                };
                if !ok && self.checked.insert(d) {
                    let label = if is_iface_cls { "interface class" } else { rk };
                    self.diags.push(crate::names::Diag {
                        tree: d.tree,
                        node: d.node,
                        message: format!("type parameter '{name}' requires a {label} type"),
                    });
                }
            }
            self.design.instances[inst_id.0 as usize].type_params.push((name, rty));
        }
        *b.inst.borrow_mut() = Vals::default();
    }

    fn collect_header_ports(&mut self, decl: NodeRef, scope: usize, vals: &Vals) {
        let b = self.b;
        let Some(pl) = b.child(decl, Header).and_then(|h| b.child(h, PortList)) else { return };
        let ports: Vec<NodeRef> = b.children(pl).into_iter().filter(|p| b.kind(*p) == Port).collect();
        if ports.is_empty() {
            return;
        }
        let is_ansi = {
            let p0 = ports[0];
            let kids = b.children(p0);
            let own = b.own_tokens(p0);
            let bare = own.is_empty()
                && kids.len() == 1
                && b.kind(kids[0]) == Declarator
                && b.children(kids[0]).len() == 1
                && b.child(kids[0], Name).is_some();
            let lead = b.toks_of(p0).first().copied();
            !(bare || lead == Some(".") || lead == Some("{"))
        };
        if !is_ansi {
            if let Some(na) = self.non_ansi_stack.last_mut() {
                na.active = true;
                for p in ports {
                    let own = b.own_tokens(p);
                    if own.first() == Some(&".") {
                        if let Some((pname, _)) = b.name_of(p) {
                            na.ordered.push((pname, p));
                        }
                    } else if let Some(d) = b.child(p, Declarator) {
                        if let Some((pname, _)) = b.name_of(d) {
                            na.ordered.push((pname, d));
                        }
                    }
                }
            }
            return;
        }
        let env = self.env();
        let mut dir = PortDir::Inout;
        let mut cur_dt: Option<NodeRef> = None;
        let mut cur_iface: Option<RtlType> = None;
        let mut explicit_net = false;
        let mut cur_net_kw: Option<&str> = None;
        let mut explicit_var = false;
        for p in ports {
            self.record_enums_in(p, scope, vals, None);
            let own = b.own_tokens(p);
            let dt = b.child(p, DataType);
            let Some(d) = b.child(p, Declarator) else { continue };
            let Some((pname, _)) = b.name_of(d) else { continue };
            // Interface port (`interface p`, `bus.master p`, `bus p`, or comma-chained `bus p1, p2`).
            let is_iface_name = |nm: &str| self.defs.get(nm).is_some_and(|x| b.kind(x.decl) == InterfaceDecl);
            if own.first() == Some(&"interface") {
                let mp = (own.get(1) == Some(&".")).then(|| own.get(2).map(|s| s.to_string())).flatten();
                let ty = RtlType::Interface { def: "interface".into(), modport: mp };
                cur_iface = Some(ty.clone());
                cur_dt = None;
                if let Some(sid) = self.add_symbol(
                    &pname,
                    "",
                    SymbolKind::Port { dir: PortDir::Inout, is_net: false },
                    ty,
                    None,
                    d,
                    None,
                    None,
                ) {
                    if let Some(&inst_id) = self.design_stack.last() {
                        self.design.instances[inst_id.0 as usize].ports.push(sid);
                    }
                }
                continue;
            }
            if dt.is_none() && own.get(1) == Some(&".") && own.first().is_some_and(|n| is_iface_name(n)) {
                let ty = RtlType::Interface { def: own[0].to_string(), modport: own.get(2).map(|s| s.to_string()) };
                cur_iface = Some(ty.clone());
                cur_dt = None;
                if let Some(sid) = self.add_symbol(
                    &pname,
                    "",
                    SymbolKind::Port { dir: PortDir::Inout, is_net: false },
                    ty,
                    None,
                    d,
                    None,
                    None,
                ) {
                    if let Some(&inst_id) = self.design_stack.last() {
                        self.design.instances[inst_id.0 as usize].ports.push(sid);
                    }
                }
                continue;
            }
            if !own.iter().any(|x| DIR_KEYWORDS.contains(x)) {
                if let Some(dnode) = dt {
                    let dtoks = b.toks_of(dnode);
                    if dtoks.len() == 1 && is_iface_name(dtoks[0]) {
                        let ty = RtlType::Interface { def: dtoks[0].to_string(), modport: None };
                        cur_iface = Some(ty.clone());
                        cur_dt = None;
                        if let Some(sid) = self.add_symbol(
                            &pname,
                            "",
                            SymbolKind::Port { dir: PortDir::Inout, is_net: false },
                            ty,
                            None,
                            d,
                            None,
                            None,
                        ) {
                            if let Some(&inst_id) = self.design_stack.last() {
                                self.design.instances[inst_id.0 as usize].ports.push(sid);
                            }
                        }
                        continue;
                    }
                }
            }
            let new_dir = own.iter().find_map(|&t| parse_port_dir(t));
            let port_net_kw = own.iter().find(|t| NET_KEYWORDS.contains(t)).copied();
            let has_net = port_net_kw.is_some();
            let has_var = own.contains(&"var");
            if new_dir.is_none() && dt.is_none() && !has_net && !has_var {
                if let Some(ty) = cur_iface.clone() {
                    if let Some(sid) = self.add_symbol(
                        &pname,
                        "",
                        SymbolKind::Port { dir: PortDir::Inout, is_net: false },
                        ty,
                        None,
                        d,
                        None,
                        None,
                    ) {
                        if let Some(&inst_id) = self.design_stack.last() {
                            self.design.instances[inst_id.0 as usize].ports.push(sid);
                        }
                    }
                    continue;
                }
            }
            if new_dir.is_some() || dt.is_some() || has_net || has_var {
                cur_iface = None;
                if let Some(nd) = new_dir {
                    dir = nd;
                }
                cur_dt = dt;
                explicit_net = has_net;
                cur_net_kw = port_net_kw;
                explicit_var = has_var;
            }
            *b.inst.borrow_mut() = vals.clone();
            let ty = b.rtl_type(cur_dt, Some(d), scope, &env, 0);
            let pbounds = b.packed_1d_bounds(cur_dt, scope, &env, 0);
            *b.inst.borrow_mut() = Vals::default();
            let explicit_dt = cur_dt
                .and_then(|dn| b.toks_of(dn).first().copied())
                .is_some_and(|f| !matches!(f, "[" | "signed" | "unsigned"));
            let is_user_nettype =
                cur_dt.and_then(|dn| b.own_tokens(dn).last().copied()).is_some_and(|nm| self.nettypes.contains(nm));
            let is_net = explicit_net
                || is_user_nettype
                || !(explicit_var
                    || dir == PortDir::Ref
                    || !ty.is_packed()
                    || !ty.is_four_state()
                    || (dir != PortDir::Inout
                        && matches!(
                            ty,
                            RtlType::PackedStruct { .. }
                                | RtlType::PackedUnion { .. }
                                | RtlType::TaggedUnion { .. }
                                | RtlType::Enum { .. }
                        ))
                    || (dir == PortDir::Output && explicit_dt));
            let init = b.children(d).into_iter().find(|c| !matches!(b.kind(*c), Name | Dim));
            let cval = init.and_then(|iv| self.eval_init(iv, cur_dt, &ty, scope, vals));
            if let Some(sid) = self.add_symbol(&pname, "", SymbolKind::Port { dir, is_net }, ty, pbounds, d, init, cval)
            {
                if let Some(nk) = cur_net_kw {
                    self.design.port_net_types.insert(sid, nk.to_string());
                }
                if let Some(&inst_id) = self.design_stack.last() {
                    self.design.instances[inst_id.0 as usize].ports.push(sid);
                }
            }
        }
    }

    fn finalize_non_ansi_ports(&mut self, scope: usize, vals: &Vals) {
        let Some(na) = self.non_ansi_stack.last() else { return };
        if !na.active {
            return;
        }
        let ordered = na.ordered.clone();
        let b = self.b;
        let env = self.env();
        for (pname, port_node) in ordered {
            let entry = self.non_ansi_stack.last().and_then(|s| s.entries.get(&pname));
            let dir = entry.map_or(PortDir::Inout, |e| e.dir);
            let dt = entry.and_then(|e| e.decl_dt.or(e.dir_dt));
            let decl_item = entry.and_then(|e| e.decl_item).unwrap_or(port_node);
            let has_net_kw = entry.is_some_and(|e| e.has_net_kw);
            let net_kw = entry.and_then(|e| e.net_kw.clone());
            let has_var_kw = entry.is_some_and(|e| e.has_var_kw);
            let init = entry.and_then(|e| e.init_node);
            *b.inst.borrow_mut() = vals.clone();
            let ty = b.rtl_type(dt, Some(decl_item), scope, &env, 0);
            let pbounds = b.packed_1d_bounds(dt, scope, &env, 0);
            *b.inst.borrow_mut() = Vals::default();
            let explicit_dt = dt
                .and_then(|dn| b.toks_of(dn).first().copied())
                .is_some_and(|f| !matches!(f, "[" | "signed" | "unsigned"));
            let is_user_nettype =
                dt.and_then(|dn| b.own_tokens(dn).last().copied()).is_some_and(|nm| self.nettypes.contains(nm));
            let is_net = has_net_kw
                || is_user_nettype
                || !(has_var_kw
                    || dir == PortDir::Ref
                    || !ty.is_packed()
                    || !ty.is_four_state()
                    || (dir != PortDir::Inout && explicit_dt));
            let cval = init.and_then(|iv| self.eval_init(iv, dt, &ty, scope, vals));
            if let Some(sid) =
                self.add_symbol(&pname, "", SymbolKind::Port { dir, is_net }, ty, pbounds, decl_item, init, cval)
            {
                if let Some(nk) = net_kw {
                    self.design.port_net_types.insert(sid, nk);
                }
                if let Some(&inst_id) = self.design_stack.last() {
                    self.design.instances[inst_id.0 as usize].ports.push(sid);
                }
            }
        }
    }

    fn record_data_decl(&mut self, c: NodeRef, scope: usize, vals: &Vals) {
        if self.uninst > 0 {
            return;
        }
        self.record_enums_in(c, scope, vals, None);
        let b = self.b;
        let own = b.own_tokens(c);
        let dt = b.child(c, DataType);
        let gen_prefix = self.cur_gen_prefix();
        let dir_kw = own.first().copied().and_then(parse_port_dir);
        let decl_net_kw = own.iter().find(|t| NET_KEYWORDS.contains(t)).copied();
        let has_net_kw = decl_net_kw.is_some();
        let has_var_kw = own.iter().any(|&t| t == "var" || t == "reg");

        // At module root, merge directional `input`/`output` declarations and matching non-ANSI port
        // redeclarations (`reg [7:0] q;`) into `NonAnsiPorts`.
        if gen_prefix.is_empty() {
            if let Some(na) = self.non_ansi_stack.last_mut().filter(|na| na.active) {
                let mut all_consumed = true;
                for d in b.children(c).into_iter().filter(|d| b.kind(*d) == Declarator) {
                    let Some((name, _)) = b.name_of(d) else { continue };
                    let is_port = dir_kw.is_some() || na.ordered.iter().any(|(pn, _)| pn == &name);
                    if is_port {
                        let e = na
                            .entries
                            .entry(name)
                            .or_insert_with(|| NonAnsiPortEntry { dir: PortDir::Inout, ..NonAnsiPortEntry::default() });
                        if let Some(dk) = dir_kw {
                            e.dir = dk;
                            if dt.is_some() {
                                e.dir_dt = dt;
                            }
                        } else if dt.is_some() {
                            e.decl_dt = dt;
                        }
                        e.decl_item = Some(d);
                        e.has_net_kw |= has_net_kw;
                        if let Some(nk) = decl_net_kw {
                            e.net_kw = Some(nk.to_string());
                        }
                        e.has_var_kw |= has_var_kw;
                        if let Some(iv) = b.children(d).into_iter().find(|k| !matches!(b.kind(*k), Name | Dim)) {
                            e.init_node = Some(iv);
                        }
                    } else {
                        all_consumed = false;
                    }
                }
                if all_consumed {
                    return;
                }
            }
        }

        let env = self.env();
        let net_kw = own.iter().find(|t| NET_KEYWORDS.contains(t)).copied();
        let user_nt = dt.and_then(|dn| b.own_tokens(dn).last().copied()).filter(|nm| self.nettypes.contains(*nm));
        let is_cg_var =
            dt.and_then(|dn| b.own_tokens(dn).last().copied()).is_some_and(|nm| self.covergroups.contains(nm));
        if is_cg_var {
            return;
        }
        let (net_drive_strength, net_charge_strength) = Self::extract_strengths_from_toks(&own);
        for d in b.children(c).into_iter().filter(|d| b.kind(*d) == Declarator) {
            let Some((name, _)) = b.name_of(d) else { continue };
            if gen_prefix.is_empty()
                && self
                    .non_ansi_stack
                    .last()
                    .is_some_and(|na| na.active && na.ordered.iter().any(|(pn, _)| pn == &name))
            {
                continue;
            }
            *b.inst.borrow_mut() = vals.clone();
            let ty = b.rtl_type(dt, Some(d), scope, &env, 0);
            let pbounds = b.packed_1d_bounds(dt, scope, &env, 0);
            *b.inst.borrow_mut() = Vals::default();
            let init = b.children(d).into_iter().find(|k| !matches!(b.kind(*k), Name | Dim));
            let cval = init.and_then(|iv| self.eval_init(iv, dt, &ty, scope, vals));
            let kind = match (net_kw, user_nt) {
                (Some(nk), _) => SymbolKind::Net { net_type: nk.to_string() },
                (None, Some(unt)) => SymbolKind::Net { net_type: unt.to_string() },
                (None, None) => SymbolKind::Var,
            };
            if let Some(sid) = self.add_symbol(&name, &gen_prefix, kind, ty, pbounds, d, init, cval) {
                if let Some(&inst_id) = self.design_stack.last() {
                    if let Some(ds) = net_drive_strength {
                        self.design.instances[inst_id.0 as usize].net_strengths.insert(sid, ds);
                    }
                    if let Some(cs) = net_charge_strength {
                        self.design.instances[inst_id.0 as usize].charge_strengths.insert(sid, cs);
                    }
                }
            }
        }
    }

    /// The declarators of one parameter declaration.
    #[allow(clippy::too_many_arguments)]
    fn params(
        &mut self,
        p: NodeRef,
        dt: Option<NodeRef>,
        overridable: bool,
        path: &str,
        scope: usize,
        over: &Overrides,
        vals: &mut Vals,
    ) {
        self.record_enums_in(p, scope, vals, None);
        let b = self.b;
        let empty = self.env();
        let gen_prefix = self.cur_gen_prefix();
        for d in b.children(p) {
            if b.kind(d) != Declarator {
                continue;
            }
            let Some((name, _)) = b.name_of(d) else { continue };
            *b.inst.borrow_mut() = vals.clone();
            let shape = dt.and_then(|t| b.int_shape(t, scope, &empty, 0));
            let two_state_dt = dt.is_some_and(|t| b.two_state(t));
            let (text, val) = match over.get(&name).filter(|_| overridable) {
                Some(o) if o.cli_raw.is_some() => {
                    if self.uninst == 0 {
                        for &ci in &o.cli_indices {
                            self.matched_cli_params.insert(ci);
                        }
                    }
                    let raw = o.cli_raw.as_deref().unwrap_or_default();
                    match eval_cli_expr(raw, shape, two_state_dt) {
                        Some((cv, txt)) => (if self.uninst == 0 { Some(txt) } else { None }, Some(cv)),
                        None => {
                            if self.uninst == 0 {
                                self.diags.push(crate::names::Diag {
                                    tree: d.tree,
                                    node: d.node,
                                    message: format!("invalid parameter override for '{name}': '{raw}'"),
                                });
                            }
                            (None, None)
                        }
                    }
                }
                Some(o) => match o.val.clone().filter(|_| shape.is_some() || dt.is_none()) {
                    Some(v) => {
                        let v = match shape {
                            Some((w, s)) => {
                                *b.inst.borrow_mut() = o.vals.clone();
                                let c = b.eval_ctx(o.node, w, s, o.scope, &o.env, 0);
                                *b.inst.borrow_mut() = vals.clone();
                                c.unwrap_or_else(|| v.cast(w, s))
                            }
                            None => v,
                        };
                        (Some(v.show()), Some(v))
                    }
                    None => {
                        *b.inst.borrow_mut() = o.vals.clone();
                        let val = dt.and_then(|t| b.eval_typed(o.node, Ty::of(t, scope), o.scope, &o.env, 0));
                        let text = match &val {
                            _ if self.uninst > 0 => None,
                            Some(v) => Some(v.show()),
                            None => b.value_text(dt, o.node, o.scope, &o.env),
                        };
                        (text, val)
                    }
                },
                None => {
                    let v = b.children(d).into_iter().find(|c| !matches!(b.kind(*c), Name | Dim));
                    match v {
                        Some(v) => {
                            let text = if self.uninst == 0 { b.value_text(dt, v, scope, &empty) } else { None };
                            let two = two_state_dt;
                            let val = match dt {
                                Some(t) if b.kind(v) == AssignPattern => {
                                    b.eval_typed(v, Ty::of(t, scope), scope, &empty, 0)
                                }
                                _ => b.eval_xz(v, scope, &empty, two).map(|c| match shape {
                                    Some((w, s)) if c.w < w => {
                                        let x = b.eval_ctx(v, w, s, scope, &empty, 0).unwrap_or_else(|| c.cast(w, s));
                                        if two {
                                            x.two_state()
                                        } else {
                                            x
                                        }
                                    }
                                    Some((w, s)) => c.cast(w, s),
                                    None => c,
                                }),
                            };
                            (text, val)
                        }
                        None => (None, None),
                    }
                }
            };
            if let Some(t) = text {
                if self.uninst == 0 && !path.is_empty() {
                    self.out.push(format!("{path} parameter {name} = {t}"));
                }
            }
            if self.uninst == 0 && !path.is_empty() {
                *b.inst.borrow_mut() = vals.clone();
                let pty = match dt {
                    Some(_) => b.rtl_type(dt, Some(d), scope, &empty, 0),
                    None => match &val {
                        Some(cv) => RtlType::Integral { width: cv.w.max(1), signed: cv.s, four_state: !cv.known() },
                        None => RtlType::Integral { width: 32, signed: true, four_state: false },
                    },
                };
                let pbounds = b.packed_1d_bounds(dt, scope, &empty, 0);
                *b.inst.borrow_mut() = Vals::default();
                // The declaration's initializer is the parameter's value only where no
                // override replaced it; an override with no folded value leaves none.
                let overridden = overridable && over.get(&name).is_some();
                let init = b
                    .children(d)
                    .into_iter()
                    .find(|c| !matches!(b.kind(*c), Name | Dim))
                    .filter(|_| !overridden || val.is_some());
                self.add_symbol(
                    &name,
                    &gen_prefix,
                    SymbolKind::Param { local: !overridable },
                    pty,
                    pbounds,
                    d,
                    init,
                    val.clone(),
                );
                if gen_prefix.is_empty() {
                    if let Some(&inst_id) = self.design_stack.last() {
                        self.design.instances[inst_id.0 as usize].params.push((name.clone(), val.clone()));
                    }
                }
            }
            *b.inst.borrow_mut() = Vals::default();
            vals.insert(name, val);
        }
    }

    /// The items of a module body or generate block.
    #[allow(clippy::too_many_arguments)]
    fn items(
        &mut self,
        items: &[NodeRef],
        path: &str,
        scope: usize,
        over: &Overrides,
        body_params: bool,
        vals: &mut Vals,
        depth: usize,
    ) {
        let mut construct = 0;
        self.walk(items, path, scope, over, body_params, vals, depth, &mut construct);
    }

    #[allow(clippy::too_many_arguments)]
    fn walk(
        &mut self,
        items: &[NodeRef],
        path: &str,
        scope: usize,
        over: &Overrides,
        body_params: bool,
        vals: &mut Vals,
        depth: usize,
        construct: &mut usize,
    ) {
        let b = self.b;
        for &c in items {
            match b.kind(c) {
                ParamDecl => {
                    let own = b.own_tokens(c);
                    if own.contains(&"defparam") {
                        continue;
                    }
                    if own.contains(&"type") {
                        self.record_type_params(c, scope, vals);
                        continue;
                    }
                    let overridable = body_params && own.contains(&"parameter");
                    self.params(c, b.child(c, DataType), overridable, path, scope, over, vals);
                }
                TypedefDecl | NetTypeDecl => {
                    let alias = b.name_of(c).map(|x| x.0);
                    self.record_enums_in(c, scope, vals, alias.clone());
                    if let Some(tname) = alias {
                        self.record_typedef(c, &tname, scope, vals);
                    }
                }
                ImportDecl => self.record_import(c),
                DataDecl => self.record_data_decl(c, scope, vals),
                ModportDecl => {
                    self.record_modport(c);
                    self.push_item(ElabItemKind::ModportDecl, c, vals);
                }
                ProceduralBlock => {
                    self.push_item(ElabItemKind::ProceduralBlock, c, vals);
                    self.elaborate_procedural_checkers(c, path, scope, vals, depth);
                }
                ContinuousAssign => self.push_item(ElabItemKind::ContinuousAssign, c, vals),
                AssertStmt => self.push_item(ElabItemKind::AssertStmt, c, vals),
                ConcurrentAssert => self.push_item(ElabItemKind::ConcurrentAssert, c, vals),
                ClockingDecl => self.push_item(ElabItemKind::ClockingDecl, c, vals),
                DefaultDisable => self.push_item(ElabItemKind::DefaultDisable, c, vals),
                FunctionDecl => self.push_item(ElabItemKind::FunctionDecl, c, vals),
                TaskDecl => self.push_item(ElabItemKind::TaskDecl, c, vals),
                SequenceDecl => self.push_item(ElabItemKind::SequenceDecl, c, vals),
                PropertyDecl => self.push_item(ElabItemKind::PropertyDecl, c, vals),
                LetDecl => self.push_item(ElabItemKind::LetDecl, c, vals),
                GateInst => {
                    self.push_item(ElabItemKind::GateInst, c, vals);
                    self.record_gate_inst(c);
                }
                NetAlias => {
                    self.push_item(ElabItemKind::NetAlias, c, vals);
                    self.record_net_alias(c);
                }
                SpecifyBlock => {
                    self.push_item(ElabItemKind::SpecifyBlock, c, vals);
                    self.record_specify_block(c, scope, vals);
                }
                ElabTask => {
                    if self.uninst == 0 {
                        let toks = b.toks_of(c);
                        let first = toks.first().copied().unwrap_or("");
                        if matches!(first, "$error" | "$fatal") && self.checked.insert(c) {
                            let detail = Self::format_elab_task_msg(b, c);
                            self.diags.push(crate::names::Diag {
                                tree: c.tree,
                                node: c.node,
                                message: if detail.is_empty() {
                                    format!("{first} encountered")
                                } else {
                                    format!("{first} encountered: {detail}")
                                },
                            });
                        }
                    }
                }
                GenerateRegion => self.walk(&b.children(c), path, scope, over, body_params, vals, depth, construct),
                BindDirective => {
                    if self.uninst == 0 {
                        self.active_binds.insert(c);
                        self.record_active_bind(c, scope, vals);
                    }
                }
                Instantiation => self.instantiation(c, path, scope, vals, depth),
                LoopGenerate => {
                    *construct += 1;
                    self.loop_gen(c, path, scope, vals, depth, *construct);
                }
                GenerateBlock => {
                    *construct += 1;
                    self.block(c, None, None, path, scope, vals, depth, *construct);
                }
                IfGenerate | CaseGenerate => {
                    *construct += 1;
                    let n = *construct;
                    if self.uninst > 0 {
                        let mut all = Vec::new();
                        self.branches(c, &mut all);
                        for item in all {
                            self.block(item, None, None, path, scope, vals, depth, n);
                        }
                        continue;
                    }
                    if self.decided(c, scope, vals) {
                        let mut all = Vec::new();
                        self.branches(c, &mut all);
                        self.considered.extend(all);
                    }
                    let mut item = self.choose(c, scope, vals);
                    let mut chain = vec![c];
                    for _ in 0..64 {
                        match item {
                            Some(i) if matches!(b.kind(i), IfGenerate | CaseGenerate) => {
                                chain.push(i);
                                item = self.choose(i, scope, vals)
                            }
                            _ => break,
                        }
                    }
                    if let Some(item) = item {
                        self.taken.insert(item);
                        self.block(item, None, None, path, scope, vals, depth, n);
                    }
                    let mut rest = Vec::new();
                    for &k in &chain {
                        self.branches(k, &mut rest);
                    }
                    self.uninst += 1;
                    self.b.sig_off.set(self.b.sig_off.get() + 1);
                    for r in rest {
                        if Some(r) != item && !chain.contains(&r) {
                            self.block(r, None, None, path, scope, vals, depth, n);
                        }
                    }
                    self.uninst -= 1;
                    self.b.sig_off.set(self.b.sig_off.get() - 1);
                }
                _ => {}
            }
        }
    }

    /// The item an `if` or `case` generate takes (`None`: none, or unknown).
    fn choose(&self, c: NodeRef, scope: usize, vals: &Vals) -> Option<NodeRef> {
        let b = self.b;
        let t = b.tree(c);
        if b.kind(c) == IfGenerate {
            let kids = b.children(c);
            let cond = self.eval(*kids.first()?, scope, vals)?;
            if cond.is_true() {
                return kids.get(1).copied();
            }
            let e = kids.into_iter().find(|k| b.kind(*k) == ElseClause)?;
            let item = *b.children(e).first()?;
            return if b.kind(item) == IfGenerate { self.choose(item, scope, vals) } else { Some(item) };
        }
        let mut kids = b.children(c).into_iter();
        let sel = self.eval(kids.next()?, scope, vals)?;
        let mut labels: Vec<NodeRef> = Vec::new();
        let mut default = false;
        let mut default_item = None;
        let mut after_colon = false;
        for ch in &t.node(c.node).children {
            match *ch {
                sv_syntax::Child::Token(i) => match &*t.tokens[i as usize].text {
                    ":" => after_colon = true,
                    "default" => default = true,
                    _ => {}
                },
                sv_syntax::Child::Node(n) => {
                    let r = NodeRef { tree: c.tree, node: n };
                    if r.node == b.children(c)[0].node {
                        continue;
                    }
                    if after_colon {
                        if default {
                            default_item = Some(r);
                        } else {
                            for l in &labels {
                                let v = self.eval(*l, scope, vals)?;
                                let w = v.w.max(sel.w);
                                if v.cast(w, v.s && sel.s).v == sel.cast(w, v.s && sel.s).v {
                                    return Some(r);
                                }
                            }
                        }
                        labels.clear();
                        default = false;
                        after_colon = false;
                    } else {
                        labels.push(r);
                    }
                }
            }
        }
        default_item
    }

    fn eval(&self, e: NodeRef, scope: usize, vals: &Vals) -> Option<CVal> {
        *self.b.inst.borrow_mut() = vals.clone();
        self.b.eval(e, scope, &self.env(), 0)
    }

    /// A taken generate item: a block of its own (named, or `genblk<n>`).
    #[allow(clippy::too_many_arguments)]
    fn block(
        &mut self,
        item: NodeRef,
        index: Option<i128>,
        genvar: Option<(&str, &CVal, NodeRef)>,
        path: &str,
        scope: usize,
        vals: &Vals,
        depth: usize,
        construct: usize,
    ) {
        let b = self.b;
        let items: Vec<NodeRef> = if b.kind(item) == GenerateBlock {
            b.children(item).into_iter().filter(|k| !matches!(b.kind(*k), EndLabel | StmtLabel)).collect()
        } else {
            vec![item]
        };
        if self.uninst > 0 {
            self.copy(item);
            let mut v = vals.child();
            self.items(&items, path, scope, &Overrides::default(), false, &mut v, depth);
            return;
        }
        let label = if b.kind(item) == GenerateBlock { self.label(item) } else { None };
        let mut name = label.unwrap_or_else(|| format!("genblk{construct}"));
        if let Some(i) = index {
            name = format!("{name}[{i}]");
        }
        self.copy(item);
        if self.uninst == 0 {
            self.out.push(format!("{path} generate {name}"));
        }
        let inner = format!("{path}.{name}");
        let cur_gen = self.cur_gen_prefix();
        let next_gen = if cur_gen.is_empty() { name } else { format!("{cur_gen}.{name}") };
        self.gen_stack.push(next_gen.clone());
        self.set_sig_prefix();
        if let Some((gv_name, gv_val, gv_node)) = genvar {
            self.add_symbol(
                gv_name,
                &next_gen,
                SymbolKind::Genvar,
                RtlType::Integral { width: 32, signed: true, four_state: false },
                None,
                gv_node,
                None,
                Some(gv_val.clone()),
            );
        }
        let mut v = vals.child();
        let mut blk_over = Overrides::default();
        self.defparams_of(&items, &inner, scope, &mut blk_over, false, &v);
        self.items(&items, &inner, scope, &blk_over, false, &mut v, depth);
        self.gen_stack.pop();
        self.set_sig_prefix();
    }

    fn label(&self, block: NodeRef) -> Option<String> {
        let b = self.b;
        let l = b.child(block, StmtLabel).or_else(|| b.child(block, EndLabel))?;
        b.own_tokens(l).last().map(|s| s.to_string()).filter(|s| *s != ":")
    }

    /// `for (i = 0; i < N; i++) begin : g ... end`
    fn loop_gen(&mut self, c: NodeRef, path: &str, scope: usize, vals: &Vals, depth: usize, construct: usize) {
        let b = self.b;
        let t = b.tree(c);
        let mut part = 0;
        let mut parts: [Vec<NodeRef>; 4] = Default::default();
        let mut var = None;
        let mut var_node = c;
        for ch in &t.node(c.node).children {
            match *ch {
                sv_syntax::Child::Token(i) => {
                    if matches!(&*t.tokens[i as usize].text, ";" | ")") {
                        part += 1;
                    }
                }
                sv_syntax::Child::Node(n) => {
                    let r = NodeRef { tree: c.tree, node: n };
                    if part == 0 && b.kind(r) == Name {
                        var = b.own_tokens(r).last().map(|s| s.to_string());
                        var_node = r;
                        continue;
                    }
                    parts[part.min(3)].push(r);
                }
            }
        }
        let Some(var) = var else { return };
        let (Some(&init), Some(&cond), Some(&step), Some(&body)) =
            (parts[0].first(), parts[1].first(), parts[2].first(), parts[3].first())
        else {
            return;
        };
        let mut v = vals.child();
        let Some(mut i) = self.eval(init, scope, &v).map(|x| x.cast(32, true)) else {
            if self.uninst > 0 {
                self.block(body, None, None, path, scope, &v, depth, construct);
            }
            return;
        };
        let mut same: Option<Vec<(NodeRef, usize)>> = None;
        let mut skipped = 0;
        for k in 0..MAX_ITER {
            *self.b.inst.borrow_mut() = Vals::default();
            v.insert(var.clone(), Some(i.clone()));
            match self.eval(cond, scope, &v) {
                Some(x) if x.is_true() => {}
                c if k == 0 && (c.is_some() || self.uninst > 0) => {
                    *self.b.inst.borrow_mut() = Vals::default();
                    v.remove(&var);
                    self.uninst += 1;
                    self.b.sig_off.set(self.b.sig_off.get() + 1);
                    self.block(body, None, None, path, scope, &v, depth, construct);
                    self.uninst -= 1;
                    self.b.sig_off.set(self.b.sig_off.get() - 1);
                    break;
                }
                _ => break,
            }
            let before = self.out.len();
            if same.is_some() {
                skipped += 1;
            } else if self.uninst > 0 {
                let start = self.rec.len();
                let h0 = v.0.hits.get();
                self.recording += 1;
                self.block(body, Some(i.i()), None, path, scope, &v, depth, construct);
                self.recording -= 1;
                if v.0.hits.get() == h0 {
                    same = Some(self.rec[start..].to_vec());
                }
                if self.recording == 0 {
                    self.rec.truncate(start);
                }
            } else {
                self.block(body, Some(i.i()), Some((&var, &i, var_node)), path, scope, &v, depth, construct);
            }
            if self.uninst == 0 && self.out.len() > before {
                let head = self.out[before].clone();
                if let Some(name) = head.strip_prefix(&format!("{path} generate ")) {
                    self.out.push(format!("{path}.{name} parameter {var} = {}", i.show()));
                }
            }
            let Some(n) = self.step(step, &var, scope, &v) else { break };
            if n.v == i.v {
                break;
            }
            i = n;
        }
        if let Some(log) = same {
            self.repeat(&log, skipped);
        }
    }

    /// The genvar's next value: `i++`, `i--`, `i = e`, `i += e` ...
    fn step(&self, s: NodeRef, var: &str, scope: usize, vals: &Vals) -> Option<CVal> {
        let b = self.b;
        let cur = vals.get(var)?.clone()?;
        let kids = b.children(s);
        let op = *b.own_tokens(s).first()?;
        let v = match (b.kind(s), op) {
            (PostfixExpr | PrefixExpr, "++") => cur.bump(1),
            (PostfixExpr | PrefixExpr, "--") => cur.bump(-1),
            (BinaryExpr, "=") => self.eval(*kids.get(1)?, scope, vals)?,
            (BinaryExpr, op) => {
                let r = self.eval(*kids.get(1)?, scope, vals)?;
                types::binary_op(op.strip_suffix('=')?, cur, r)?
            }
            _ => return None,
        };
        Some(v.cast(32, true))
    }

    fn extract_port_conns(&mut self, inst_node: NodeRef, vals: &Vals) -> Vec<PortConn> {
        let b = self.b;
        let Some(al) = b.child(inst_node, ArgList) else { return Vec::new() };
        let scope_prefix = self.cur_gen_prefix();
        let gen_consts = vals.active_consts();
        let inst_loc = self.loc_of(al);
        let t = b.tree(al);
        let mut out = Vec::new();
        let mut need_arg = true;
        let mut saw_comma = false;
        for ch in &t.node(al.node).children {
            match *ch {
                sv_syntax::Child::Token(ti) => match &*t.tokens[ti as usize].text {
                    "(" => need_arg = true,
                    "," => {
                        saw_comma = true;
                        if need_arg {
                            let idx = out.len();
                            out.push(PortConn {
                                port_name: None,
                                arg_index: idx,
                                expr: None,
                                implicit_named: false,
                                wildcard: false,
                                scope_prefix: scope_prefix.clone(),
                                gen_consts: gen_consts.clone(),
                                loc: inst_loc,
                            });
                        }
                        need_arg = true;
                    }
                    ")" => {
                        if need_arg && saw_comma {
                            let idx = out.len();
                            out.push(PortConn {
                                port_name: None,
                                arg_index: idx,
                                expr: None,
                                implicit_named: false,
                                wildcard: false,
                                scope_prefix: scope_prefix.clone(),
                                gen_consts: gen_consts.clone(),
                                loc: inst_loc,
                            });
                        }
                        need_arg = false;
                    }
                    _ => {}
                },
                sv_syntax::Child::Node(n) if t.kind(n) == Arg => {
                    need_arg = false;
                    let a = NodeRef { tree: al.tree, node: n };
                    let idx = out.len();
                    let own = b.own_tokens(a);
                    let expr = b.children(a).into_iter().find(|x| b.kind(*x) != Attribute).map(|x| (x.tree, x.node));
                    let loc = self.loc_of(a);
                    if own.starts_with(&[".", "*"]) {
                        out.push(PortConn {
                            port_name: None,
                            arg_index: idx,
                            expr: None,
                            implicit_named: false,
                            wildcard: true,
                            scope_prefix: scope_prefix.clone(),
                            gen_consts: gen_consts.clone(),
                            loc,
                        });
                    } else if own.first() == Some(&".") {
                        let pname = own.get(1).map(|s| s.strip_prefix('\\').unwrap_or(s).to_string());
                        let has_parens = own.contains(&"(");
                        out.push(PortConn {
                            port_name: pname,
                            arg_index: idx,
                            expr,
                            implicit_named: !has_parens && expr.is_none(),
                            wildcard: false,
                            scope_prefix: scope_prefix.clone(),
                            gen_consts: gen_consts.clone(),
                            loc,
                        });
                    } else {
                        out.push(PortConn {
                            port_name: None,
                            arg_index: idx,
                            expr,
                            implicit_named: false,
                            wildcard: false,
                            scope_prefix: scope_prefix.clone(),
                            gen_consts: gen_consts.clone(),
                            loc,
                        });
                    }
                }
                _ => {}
            }
        }
        out
    }

    /// `m #(...) a(...), b[0:1](...);`
    fn instantiation(&mut self, c: NodeRef, path: &str, scope: usize, vals: &Vals, depth: usize) {
        if self.uninst > 0 {
            return;
        }
        let b = self.b;
        let Some(dt) = b.child(c, DataType) else { return };
        let def_lookup: String = b.toks_of(dt).into_iter().take_while(|&t| t != "#" && t != "(").collect();
        if def_lookup.is_empty() {
            return;
        }
        if self.design.udps.contains_key(&def_lookup) {
            self.instantiate_udp(c, &def_lookup, vals);
            return;
        }
        // IEEE 1800 23.3.2: only gate and UDP instances may have no name.
        for inst in b.children(c) {
            if b.kind(inst) == Instance && b.name_of(inst).is_none() && self.checked.insert(inst) {
                self.diags.push(crate::names::Diag {
                    tree: inst.tree,
                    node: inst.node,
                    message: format!(
                        "instance of '{def_lookup}' has no instance name; only gate and UDP instances may omit it"
                    ),
                });
            }
        }
        if let Some((chk_key, chk_decl, chk_scope)) = self.resolve_checker(&def_lookup, scope) {
            self.instantiate_checker(c, &chk_key, chk_decl, chk_scope, path, scope, vals, depth);
            return;
        }
        let (def, cell_def_opt, _) = self.resolve_configured_def(path, "", &def_lookup);
        let Some(d) = cell_def_opt.or_else(|| self.defs.get(&def).cloned()) else {
            if self.black_box_modules.contains(&def_lookup) || self.black_box_modules.contains(&def) {
                self.instantiate_blackbox_stub(c, dt, &def, path, scope, vals);
                return;
            }
            // Nothing is elaborated for the instance, so say so: a design that silently
            // loses an instance is not the design that was read.
            if self.checked.insert(c) {
                self.diags.push(crate::names::Diag {
                    tree: c.tree,
                    node: dt.node,
                    message: format!("unknown module '{def_lookup}'"),
                });
            }
            return;
        };
        let child = d.decl;
        let mut over = Overrides::default();
        let mut types: HashMap<String, Bound> = HashMap::default();
        let shared = vals.clone();
        if let Some(pl) = b.child(dt, ParamList) {
            let args: Vec<NodeRef> = match b.child(pl, ArgList) {
                Some(al) => b.children(al).into_iter().filter(|a| b.kind(*a) == Arg).collect(),
                None => b.children(pl),
            };
            let order = self.param_order(child);
            for (k, a) in args.iter().enumerate() {
                let (name, e) = if b.kind(*a) == Arg {
                    let own = b.own_tokens(*a);
                    let e = b.children(*a).into_iter().find(|x| b.kind(*x) != Attribute);
                    if own.first() == Some(&".") {
                        // An override names a parameter the module has.
                        if let Some(nm) = own.get(1).map(|s| s.strip_prefix('\\').unwrap_or(s)) {
                            if self.uninst == 0 && !order.iter().any(|(n, _)| n == nm) && self.checked.insert(*a) {
                                self.diags.push(crate::names::Diag {
                                    tree: a.tree,
                                    node: a.node,
                                    message: format!("parameter '{nm}' does not exist in '{def}'"),
                                });
                            }
                        }
                        (own.get(1).map(|s| s.to_string()), e)
                    } else {
                        (order.get(k).map(|o| o.0.clone()), e)
                    }
                } else {
                    (order.get(k).map(|o| o.0.clone()), Some(*a))
                };
                let (Some(name), Some(e)) = (name, e) else { continue };
                let is_type = order.iter().any(|(n, t)| *t && *n == name);
                if b.kind(e) == DataType || is_type {
                    if is_type
                        && matches!(
                            b.kind(e),
                            Literal
                                | BinaryExpr
                                | PrefixExpr
                                | PostfixExpr
                                | CondExpr
                                | ConcatExpr
                                | AssignPattern
                                | CallExpr
                        )
                    {
                        if self.checked.insert(e) {
                            self.diags.push(crate::names::Diag {
                                tree: e.tree,
                                node: e.node,
                                message: format!("argument for type parameter '{name}' must be a data type"),
                            });
                        }
                        continue;
                    }
                    types.insert(name, Bound { node: e, scope, env: self.env(), vals: Some(shared.clone()) });
                    continue;
                }
                let val = self.eval(e, scope, vals);
                over.insert(
                    name,
                    Over {
                        val,
                        node: e,
                        scope,
                        vals: shared.clone(),
                        env: self.env(),
                        cli_raw: None,
                        cli_indices: Vec::new(),
                    },
                );
            }
        }
        for inst in b.children(c) {
            if b.kind(inst) != Instance {
                continue;
            }
            let Some((name, _)) = b.name_of(inst) else { continue };
            let dims: Vec<NodeRef> = b.children(inst).into_iter().filter(|k| b.kind(*k) == Dim).collect();
            let mut entries: Vec<(String, u32)> = vec![(name.clone(), 0)];
            for dim in dims {
                *b.inst.borrow_mut() = vals.clone();
                let Some((l, r)) = b.dim_range(dim, scope, &self.env()) else { return };
                if l.abs_diff(r) > MAX_ITER as u128 {
                    if self.checked.insert(dim) {
                        self.diags.push(crate::names::Diag {
                            tree: dim.tree,
                            node: dim.node,
                            message: format!("instance array '{name}' exceeds maximum size"),
                        });
                    }
                    return;
                }
                let dim_len = (l.abs_diff(r) + 1) as u32;
                let idx: Vec<i128> = if l >= r { (r..=l).collect() } else { (l..=r).collect() };
                entries = entries
                    .iter()
                    .flat_map(|(n, prev_pos)| {
                        idx.iter().map(move |&i| {
                            // IEEE §23.3.3.5: rightmost index `r` gets LSB slice (pos_from_right = 0).
                            let pos_in_dim = if l >= r { (i - r) as u32 } else { (r - i) as u32 };
                            (format!("{n}[{i}]"), prev_pos * dim_len + pos_in_dim)
                        })
                    })
                    .collect();
            }
            let array_len = entries.len();
            let port_conns = self.extract_port_conns(inst, vals);
            let loc = self.loc_of(inst);
            let cur_gen = self.cur_gen_prefix();
            for (n, pos_from_right) in entries {
                if self.bound > 0 {
                    if let Some(&pid) = self.design_stack.last() {
                        let pinst = &self.design.instances[pid.0 as usize];
                        let dup = pinst.sym_by_rel.contains_key(&n)
                            || pinst.children.iter().any(|&cid| self.design.instances[cid.0 as usize].rel_path == n);
                        if dup && self.checked.insert(inst) {
                            self.diags.push(crate::names::Diag {
                                tree: inst.tree,
                                node: inst.node,
                                message: format!("redefinition of '{n}' via bind in '{path}'"),
                            });
                            continue;
                        }
                    }
                }
                let env = Rc::new(types.clone());
                let child_path = format!("{path}.{n}");
                let (actual_def, resolved_def, child_liblist) =
                    self.resolve_configured_def(path, &child_path, &def_lookup);
                self.out.push(format!("{path} instance {n} : {actual_def}"));
                let mut over = over.clone();
                let mut pend = Vec::new();
                for (segs, v) in self.defparams.last().into_iter().flatten() {
                    let matched_rest = if segs.first() == Some(&n) {
                        Some(&segs[1..])
                    } else if !cur_gen.is_empty() {
                        let gen_segs: Vec<&str> = cur_gen.split('.').collect();
                        if segs.len() > gen_segs.len()
                            && segs.iter().zip(&gen_segs).all(|(a, b)| a == b)
                            && segs.get(gen_segs.len()) == Some(&n)
                        {
                            Some(&segs[gen_segs.len() + 1..])
                        } else {
                            None
                        }
                    } else {
                        None
                    };
                    if let Some(after) = matched_rest {
                        match after {
                            [p] => {
                                let mut next = v.clone();
                                if let Some(prev) = over.remove(p) {
                                    next.cli_indices.extend(prev.cli_indices);
                                }
                                over.insert(p.clone(), next);
                            }
                            rest if !rest.is_empty() => pend.push((rest.to_vec(), v.clone())),
                            _ => {}
                        }
                    }
                }
                if let Some(ll) = child_liblist.as_ref() {
                    self.liblist_stack.push(ll.clone());
                }
                self.instance_with_def(
                    &actual_def,
                    resolved_def,
                    &n,
                    &child_path,
                    &over,
                    pend,
                    env,
                    port_conns.clone(),
                    loc,
                    depth + 1,
                );
                if child_liblist.is_some() {
                    self.liblist_stack.pop();
                }
                self.check_port_names(inst, &actual_def, &child_path, &port_conns);
                let arr_meta = (array_len > 1).then_some((pos_from_right, array_len));
                self.validate_port_connections(inst, &child_path, &port_conns, arr_meta);
            }
        }
    }

    fn instantiate_blackbox_stub(&mut self, c: NodeRef, dt: NodeRef, def: &str, path: &str, scope: usize, vals: &Vals) {
        let b = self.b;
        for inst in b.children(c) {
            if b.kind(inst) != Instance {
                continue;
            }
            let Some((name, _)) = b.name_of(inst) else { continue };
            let dims: Vec<NodeRef> = b.children(inst).into_iter().filter(|k| b.kind(*k) == Dim).collect();
            let mut names = vec![name.clone()];
            for dim in dims {
                *b.inst.borrow_mut() = vals.clone();
                let Some((l, r)) = b.dim_range(dim, scope, &self.env()) else { return };
                if l.abs_diff(r) > MAX_ITER as u128 {
                    if self.checked.insert(dim) {
                        self.diags.push(crate::names::Diag {
                            tree: dim.tree,
                            node: dim.node,
                            message: format!("instance array '{name}' exceeds maximum size"),
                        });
                    }
                    return;
                }
                let idx: Vec<i128> = if l >= r { (r..=l).collect() } else { (l..=r).collect() };
                names = names.iter().flat_map(|n| idx.iter().map(move |i| format!("{n}[{i}]"))).collect();
            }
            let port_conns = self.extract_port_conns(inst, vals);
            let loc = self.loc_of(inst);
            for n in names {
                let child_path = format!("{path}.{n}");
                let actual_def = self.resolve_configured_instance(&child_path, def);
                self.out.push(format!("{path} instance {n} : {actual_def}"));
                if self.uninst == 0 {
                    let parent = self.design_stack.last().copied();
                    let rel_path = match parent {
                        Some(pid) => {
                            let ppath = &self.design.instances[pid.0 as usize].path;
                            child_path.strip_prefix(&format!("{ppath}.")).unwrap_or(&n).to_string()
                        }
                        None => n.clone(),
                    };
                    let inst_id = InstanceId(self.design.instances.len() as u32);
                    self.design.instances.push(DesignInstance {
                        id: inst_id,
                        parent,
                        name: n.clone(),
                        rel_path,
                        path: child_path.clone(),
                        definition: actual_def,
                        library: "work".to_string(),
                        is_cell: false,
                        is_interface: false,
                        is_checker: false,
                        is_bound: self.bound > 0,
                        is_blackbox_stub: true,
                        checker_events: Vec::new(),
                        checker_untyped: Vec::new(),
                        def_node: (c.tree, dt.node),
                        timescale: None,
                        params: Vec::new(),
                        type_params: Vec::new(),
                        typedefs: Vec::new(),
                        imports: Vec::new(),
                        ports: Vec::new(),
                        port_conns: port_conns.clone(),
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
                    self.design.inst_by_path.insert(child_path, inst_id);
                    match parent {
                        Some(pid) => self.design.instances[pid.0 as usize].children.push(inst_id),
                        None => self.design.tops.push(inst_id),
                    }
                }
            }
        }
    }

    /// A named connection (`.p(x)`, `.p`) names a port the module has.
    fn check_port_names(&mut self, inst_node: NodeRef, def: &str, child_path: &str, conns: &[PortConn]) {
        if self.uninst > 0 {
            return;
        }
        let Some(&cid) = self.design.inst_by_path.get(child_path) else { return };
        let ports: HashSet<&str> = self.design.instances[cid.0 as usize]
            .ports
            .iter()
            .map(|sid| self.design.symbols[sid.0 as usize].name.as_str())
            .collect();
        let b = self.b;
        let Some(al) = b.child(inst_node, ArgList) else { return };
        let args: Vec<NodeRef> = b.children(al).into_iter().filter(|a| b.kind(*a) == Arg).collect();
        let mut found = Vec::new();
        for c in conns {
            let (Some(name), Some(&arg)) = (&c.port_name, args.get(c.arg_index)) else { continue };
            if !ports.contains(name.as_str()) && self.checked.insert(arg) {
                found.push((arg, format!("port '{name}' does not exist in '{def}'")));
            }
        }
        for (arg, message) in found {
            self.diags.push(crate::names::Diag { tree: arg.tree, node: arg.node, message });
        }
    }

    /// Validates IEEE 1800-2023 §23.3 port connection rules (`inout` collapsing, `ref` aliasing,
    /// `.name`/`.*` implicit bindings, and §23.3.3.5 instance-array port slicing/fanout) and
    /// records [`PortBinding`] metadata on [`ElaboratedDesign::port_bindings`].
    fn validate_port_connections(
        &mut self,
        inst_node: NodeRef,
        child_path: &str,
        conns: &[PortConn],
        array_meta: Option<(u32, usize)>,
    ) {
        if self.uninst > 0 {
            return;
        }
        let Some(&cid) = self.design.inst_by_path.get(child_path) else { return };
        let Some(pid) = self.design.instances[cid.0 as usize].parent else { return };
        let child_ports: Vec<SymbolId> = self.design.instances[cid.0 as usize].ports.clone();
        if child_ports.is_empty() {
            return;
        }
        let b = self.b;
        let args: Vec<NodeRef> = b
            .child(inst_node, ArgList)
            .map(|al| b.children(al).into_iter().filter(|a| b.kind(*a) == Arg).collect())
            .unwrap_or_default();
        let mut bindings = Vec::with_capacity(child_ports.len());
        let mut new_diags: Vec<(NodeRef, String)> = Vec::new();
        for (port_idx, port_sid) in child_ports.into_iter().enumerate() {
            let psym = &self.design.symbols[port_sid.0 as usize];
            let SymbolKind::Port { dir, .. } = psym.kind else { continue };
            let port_name = psym.name.clone();
            let port_ty = psym.ty.clone();
            let conn_opt = conns
                .iter()
                .find(|c| c.port_name.as_deref() == Some(port_name.as_str()))
                .or_else(|| conns.iter().find(|c| c.port_name.is_none() && !c.wildcard && c.arg_index == port_idx))
                .or_else(|| conns.iter().find(|c| c.wildcard));
            let Some(conn) = conn_opt else { continue };
            let diag_node = args.get(conn.arg_index).copied().unwrap_or(inst_node);
            let is_implicit = conn.implicit_named || conn.wildcard;
            let parent_inst = &self.design.instances[pid.0 as usize];
            let mut parent_sym: Option<SymbolId> = None;
            let mut expr_node: Option<NodeRef> = None;
            if is_implicit {
                parent_sym = parent_inst.resolve_lexical(&conn.scope_prefix, &port_name);
                if conn.implicit_named && parent_sym.is_none() {
                    // Check if it is an interface instance in parent before diagnosing.
                    let is_iface_child = parent_inst.children.iter().any(|&ch| {
                        let ch_i = &self.design.instances[ch.0 as usize];
                        ch_i.is_interface && (ch_i.name == port_name || ch_i.rel_path == port_name)
                    });
                    if !is_iface_child && self.checked.insert(diag_node) {
                        new_diags.push((
                            diag_node,
                            format!("undeclared identifier '{port_name}' in implicit port connection"),
                        ));
                    }
                }
            } else if let Some((tr, nd)) = conn.expr {
                let nr = NodeRef { tree: tr, node: nd };
                expr_node = Some(nr);
                if b.kind(nr) == NameExpr {
                    let raw = b.tree(nr).bare_text(nr.node);
                    let clean = raw.trim().strip_prefix('\\').unwrap_or(raw.trim());
                    parent_sym = parent_inst.resolve_lexical(&conn.scope_prefix, clean);
                }
            }
            let is_non_lvalue_expr = expr_node.is_some_and(|nr| {
                matches!(
                    b.kind(nr),
                    Literal | BinaryExpr | PrefixExpr | PostfixExpr | CondExpr | CallExpr | AssignPattern
                )
            });
            let mut is_collapsed_inout = false;
            let mut is_ref_alias = false;
            match dir {
                PortDir::Inout => {
                    if is_non_lvalue_expr {
                        if self.checked.insert(diag_node) {
                            new_diags.push((
                                diag_node,
                                format!("inout port '{port_name}' cannot be connected to a non-lvalue expression"),
                            ));
                        }
                    } else if let Some(psid) = parent_sym {
                        let p = &self.design.symbols[psid.0 as usize];
                        let p_is_net = matches!(p.kind, SymbolKind::Net { .. } | SymbolKind::Port { is_net: true, .. });
                        if p_is_net {
                            is_collapsed_inout = true;
                        } else if matches!(
                            p.kind,
                            SymbolKind::Var | SymbolKind::Port { is_net: false, dir: PortDir::Input | PortDir::Output }
                        ) && p.ty.is_packed()
                            && self.checked.insert(diag_node)
                        {
                            new_diags.push((
                                diag_node,
                                format!("inout port '{port_name}' must connect to a net, not variable '{}'", p.name),
                            ));
                        }
                    }
                }
                PortDir::Ref => {
                    if is_non_lvalue_expr {
                        if self.checked.insert(diag_node) {
                            new_diags.push((
                                diag_node,
                                format!("ref port '{port_name}' must connect to a variable, not an expression"),
                            ));
                        }
                    } else if let Some(psid) = parent_sym {
                        let p = &self.design.symbols[psid.0 as usize];
                        let p_is_net = matches!(p.kind, SymbolKind::Net { .. } | SymbolKind::Port { is_net: true, .. });
                        if p_is_net {
                            if self.checked.insert(diag_node) {
                                new_diags.push((
                                    diag_node,
                                    format!("ref port '{port_name}' cannot connect to net '{}'", p.name),
                                ));
                            }
                        } else {
                            is_ref_alias = true;
                            if array_meta.is_none() {
                                if let (Some((pw, ps, _)), Some((aw, a_s, _))) =
                                    (port_ty.integral_shape(), p.ty.integral_shape())
                                {
                                    if (pw != aw || ps != a_s) && self.checked.insert(diag_node) {
                                        new_diags.push((
                                            diag_node,
                                            format!(
                                                "ref port '{port_name}' requires an equivalent data type to actual '{}'",
                                                p.name
                                            ),
                                        ));
                                    }
                                }
                            }
                        }
                    }
                }
                _ => {}
            }
            let mut array_slice = None;
            if let (Some((pos_from_right, array_len)), Some(psid)) = (array_meta, parent_sym) {
                let p = &self.design.symbols[psid.0 as usize];
                let elem_index = array_len.saturating_sub(1).saturating_sub(pos_from_right as usize);
                if let RtlType::UnpackedArray { dims, .. } = &p.ty {
                    if let Some(&(l, r)) = dims.first() {
                        let ulen = (l.abs_diff(r) + 1) as usize;
                        if ulen == array_len {
                            array_slice = Some(ArrayPortSlice {
                                elem_index,
                                array_len,
                                mode: ArrayPortMode::UnpackedElement { index: elem_index },
                            });
                        }
                    }
                } else if let (Some(pw), Some(aw)) = (port_ty.bit_width(), p.ty.bit_width()) {
                    if pw > 0 && aw > 0 {
                        if aw == pw {
                            array_slice =
                                Some(ArrayPortSlice { elem_index, array_len, mode: ArrayPortMode::ScalarFanout });
                        } else if aw == (array_len as u32).saturating_mul(pw) {
                            array_slice = Some(ArrayPortSlice {
                                elem_index,
                                array_len,
                                mode: ArrayPortMode::Slice { lsb: pos_from_right * pw, width: pw },
                            });
                        } else if self.checked.insert(diag_node) {
                            new_diags.push((
                                diag_node,
                                format!(
                                    "port '{port_name}' width ({pw}) is incompatible with connection width ({aw}) on {array_len}-element instance array"
                                ),
                            ));
                        }
                    }
                }
            }
            bindings.push(PortBinding {
                child_port: port_sid,
                parent_sym,
                dir,
                is_collapsed_inout,
                is_ref_alias,
                is_implicit,
                array_slice,
            });
        }
        if !bindings.is_empty() {
            self.design.port_bindings.insert(cid, bindings);
        }
        for (node, message) in new_diags {
            self.diags.push(crate::names::Diag { tree: node.tree, node: node.node, message });
        }
    }

    fn check_selects(&mut self, decl: NodeRef, scope: usize, vals: &Vals) {
        let b = self.b;
        let mut stack = b.children(decl);
        while let Some(n) = stack.pop() {
            match b.kind(n) {
                FunctionDecl | TaskDecl | ClassDecl | GenerateBlock | LoopGenerate | IfGenerate | CaseGenerate
                | ModuleDecl | InterfaceDecl | ProgramDecl | CovergroupDecl => continue,
                SelectExpr if !self.checked.contains(&n) => {
                    let own = b.own_tokens(n);
                    if own.iter().any(|t| matches!(*t, "+:" | "-:")) {
                        if let Some(&w) = b.children(n).last() {
                            if let Some(v) = self.eval(w, scope, vals) {
                                let bad = !v.known() || v.v.is_zero() || (v.s && v.v.is_neg());
                                if bad {
                                    self.checked.insert(n);
                                    self.diags.push(crate::names::Diag {
                                        tree: n.tree,
                                        node: w.node,
                                        message: format!(
                                            "indexed part-select width must be positive, not {}",
                                            v.show()
                                        ),
                                    });
                                }
                            }
                        }
                    }
                }
                _ => {}
            }
            stack.extend(b.children(n));
        }
    }

    fn eval_bind_path(&self, e: NodeRef, scope: usize, vals: &Vals) -> String {
        let b = self.b;
        match b.kind(e) {
            MemberExpr => {
                let kids = b.children(e);
                let own = b.own_tokens(e);
                if let (Some(&base), Some(&field)) = (kids.first(), own.get(1)) {
                    return format!("{}.{field}", self.eval_bind_path(base, scope, vals));
                }
                b.toks_of(e).concat()
            }
            SelectExpr => {
                let kids = b.children(e);
                if kids.len() == 2 {
                    let base = self.eval_bind_path(kids[0], scope, vals);
                    let idx_s = self
                        .eval(kids[1], scope, vals)
                        .map(|cv| cv.i().to_string())
                        .unwrap_or_else(|| b.toks_of(kids[1]).concat());
                    return format!("{base}[{idx_s}]");
                }
                b.toks_of(e).concat()
            }
            _ => b.toks_of(e).concat(),
        }
    }

    fn record_active_bind(&mut self, c: NodeRef, scope: usize, vals: &Vals) {
        let b = self.b;
        let container = self.design_stack.last().map(|&id| {
            let inst = &self.design.instances[id.0 as usize];
            NodeRef { tree: inst.def_node.0, node: inst.def_node.1 }
        });
        let kids: Vec<NodeRef> = b.children(c).into_iter().filter(|k| b.kind(*k) != Attribute).collect();
        let Some(&target_node) = kids.first() else { return };
        if b.kind(target_node) == DataType {
            return;
        }
        let target = self.eval_bind_path(target_node, scope, vals);
        let list = b.own_tokens(c).contains(&":").then(|| {
            kids.iter()
                .skip(1)
                .take_while(|k| b.kind(**k) != DataType)
                .map(|k| self.eval_bind_path(*k, scope, vals))
                .collect()
        });
        self.discovered_binds.push(BindEntry {
            target,
            list,
            node: c,
            container,
            gen_prefix: self.cur_gen_prefix(),
            vals: Some(vals.clone()),
        });
    }

    fn defparams_of(
        &mut self,
        body: &[NodeRef],
        path: &str,
        scope: usize,
        over: &mut Overrides,
        body_params: bool,
        vals: &Vals,
    ) {
        let b = self.b;
        let mut items = Vec::new();
        let mut stack: Vec<NodeRef> = body.iter().rev().copied().collect();
        while let Some(x) = stack.pop() {
            match b.kind(x) {
                GenerateRegion => stack.extend(b.children(x).into_iter().rev()),
                ParamDecl => items.push(x),
                _ => {}
            }
        }
        if !items.iter().any(|p| b.own_tokens(*p).contains(&"defparam")) {
            return;
        }
        let mut v = vals.child();
        let saved = std::mem::take(&mut self.out);
        for &p in &items {
            let own = b.own_tokens(p);
            if !own.contains(&"defparam") && !own.contains(&"type") {
                let overridable = body_params && own.contains(&"parameter");
                self.params(p, b.child(p, DataType), overridable, "", scope, over, &mut v);
            }
        }
        self.out = saved;
        for &p in &items {
            if b.own_tokens(p).contains(&"defparam") {
                self.defparam(p, path, scope, over, &v);
            }
        }
    }

    fn defparam(&mut self, c: NodeRef, cur_path: &str, scope: usize, cur_over: &mut Overrides, vals: &Vals) {
        let b = self.b;
        let kids: Vec<NodeRef> = b.children(c).into_iter().filter(|k| b.kind(*k) != Attribute).collect();
        let cur_gen = self.cur_gen_prefix();
        for pair in kids.chunks_exact(2) {
            let (target, e) = (pair[0], pair[1]);
            let eval_target = self.eval_bind_path(target, scope, vals);
            let segs: Vec<String> = eval_target.split('.').map(str::to_string).collect();
            if segs.len() < 2 {
                continue;
            }
            let val = self.eval(e, scope, vals);
            let o = Over {
                val,
                node: e,
                scope,
                vals: vals.clone(),
                env: self.env(),
                cli_raw: None,
                cli_indices: Vec::new(),
            };
            // Check upward / self module-name or instance-path `defparam` (`top.a = 1`, `o.bar = 1`):
            let mut matched_upward = false;
            if segs.len() == 2 {
                for &anc_id in self.design_stack.iter().rev() {
                    let anc = &self.design.instances[anc_id.0 as usize];
                    if anc.definition == segs[0] || anc.rel_path == segs[0] || anc.path == segs[0] {
                        let anc_path = anc.path.clone();
                        let pname = segs[1].clone();
                        if anc_path == cur_path {
                            cur_over.insert(pname.clone(), o.clone());
                        }
                        self.upward_defparams.insert((anc_path, pname), o.clone());
                        matched_upward = true;
                        break;
                    }
                }
            }
            if matched_upward {
                continue;
            }
            // Search from `cur_gen` outward through enclosing generate scopes to module scope
            // for an already-elaborated target instance (handling `defparam u_lane.BASE = 7`
            // placed inside a nested child generate block after `u_lane` in an enclosing block).
            let inst_target = segs[..segs.len() - 1].join(".");
            let pname = segs[segs.len() - 1].clone();
            let mut resolved_existing = false;
            if let Some(&pid) = self.design_stack.last() {
                let ppath = self.design.instances[pid.0 as usize].path.clone();
                let mut gp = cur_gen.as_str();
                loop {
                    let cand = if gp.is_empty() {
                        format!("{ppath}.{inst_target}")
                    } else {
                        format!("{ppath}.{gp}.{inst_target}")
                    };
                    if self.design.inst_by_path.contains_key(&cand) {
                        self.upward_defparams.insert((cand, pname.clone()), o.clone());
                        resolved_existing = true;
                        break;
                    }
                    if gp.is_empty() {
                        break;
                    }
                    gp = match gp.rfind('.') {
                        Some(i) => &gp[..i],
                        None => "",
                    };
                }
            }
            if !resolved_existing && self.design.inst_by_path.contains_key(&inst_target) {
                self.upward_defparams.insert((inst_target.clone(), pname.clone()), o.clone());
                resolved_existing = true;
            }
            if resolved_existing {
                continue;
            }
            // For targets elaborated later, enqueue relative to enclosing generate scopes
            // (outermost first, innermost last so the nearest scope wins).
            let mut candidates: Vec<Vec<String>> = Vec::new();
            if !cur_gen.is_empty() && !eval_target.starts_with(&format!("{cur_gen}.")) {
                let mut gp = cur_gen.as_str();
                loop {
                    if gp.is_empty() {
                        candidates.push(segs.clone());
                        break;
                    }
                    let mut prefixed: Vec<String> = gp.split('.').map(str::to_string).collect();
                    prefixed.extend(segs.iter().cloned());
                    candidates.push(prefixed);
                    gp = match gp.rfind('.') {
                        Some(i) => &gp[..i],
                        None => "",
                    };
                }
                candidates.reverse();
            } else {
                candidates.push(segs);
            }
            if let Some(d) = self.defparams.last_mut() {
                for cand in candidates {
                    d.push((cand, o.clone()));
                }
            }
        }
    }

    fn param_order(&self, decl: NodeRef) -> Vec<(String, bool)> {
        let b = self.b;
        let mut out = Vec::new();
        let header = b.child(decl, Header).and_then(|h| b.child(h, ParamList));
        let decls: Vec<NodeRef> = match header {
            Some(pl) => b.children(pl),
            None => {
                let mut v = Vec::new();
                let mut stack = b.children(decl);
                stack.reverse();
                while let Some(x) = stack.pop() {
                    match b.kind(x) {
                        GenerateRegion => {
                            let mut k = b.children(x);
                            k.reverse();
                            stack.extend(k);
                        }
                        ParamDecl if b.own_tokens(x).contains(&"parameter") => v.push(x),
                        _ => {}
                    }
                }
                v
            }
        };
        let (mut local, mut ty) = (false, false);
        for p in decls {
            if b.kind(p) != ParamDecl {
                continue;
            }
            let own = b.own_tokens(p);
            if own.contains(&"localparam") {
                local = true;
            } else if own.contains(&"parameter") {
                local = false;
            }
            if own.contains(&"type") {
                ty = true;
            } else if own.iter().any(|t| matches!(*t, "parameter" | "localparam")) || b.child(p, DataType).is_some() {
                ty = false;
            }
            if local {
                continue;
            }
            if let Some(n) = b.child(p, Name) {
                if let Some(s) = b.own_tokens(n).last() {
                    out.push((s.to_string(), ty));
                }
            }
            for d in b.children(p) {
                if b.kind(d) == Declarator {
                    if let Some((n, _)) = b.name_of(d) {
                        out.push((n, ty));
                    }
                }
            }
        }
        out
    }

    // ---- IEEE 1800-2023 Ch. 33 Configurations (`config ... endconfig`) ----

    fn parse_config_decl(b: &Builder<'t>, cfg_node: NodeRef) -> Option<ConfigSpec> {
        let (name, _) = b.name_of(cfg_node)?;
        let mut spec = ConfigSpec {
            name,
            decl: cfg_node,
            design_tops: Vec::new(),
            default_liblist: Vec::new(),
            inst_uses: HashMap::default(),
            inst_liblists: HashMap::default(),
            cell_uses: HashMap::default(),
            cell_liblists: HashMap::default(),
        };
        for r in b.children(cfg_node) {
            if b.kind(r) != ConfigRule {
                continue;
            }
            let toks: Vec<&str> = b.toks_of(r).into_iter().filter(|&t| t != ";").collect();
            match toks.first().copied() {
                Some("design") => {
                    let mut i = 1;
                    while i < toks.len() {
                        if i + 2 < toks.len() && toks[i + 1] == "." {
                            spec.design_tops.push((Some(toks[i].to_string()), toks[i + 2].to_string(), r));
                            i += 3;
                        } else {
                            spec.design_tops.push((None, toks[i].to_string(), r));
                            i += 1;
                        }
                    }
                }
                Some("default") => {
                    if let Some(ll_pos) = toks.iter().position(|&t| t == "liblist") {
                        spec.default_liblist = toks[ll_pos + 1..].iter().map(|s| (*s).to_string()).collect();
                    }
                }
                Some("instance") => {
                    if let Some(use_pos) = toks.iter().position(|&t| t == "use") {
                        let inst_path = toks[1..use_pos].concat();
                        if let Some((lib_opt, bound_cell)) = Self::extract_config_use_target(&toks[use_pos + 1..]) {
                            spec.inst_uses.insert(inst_path, (lib_opt, bound_cell, r));
                        }
                    } else if let Some(ll_pos) = toks.iter().position(|&t| t == "liblist") {
                        let inst_path = toks[1..ll_pos].concat();
                        let libs: Vec<String> = toks[ll_pos + 1..].iter().map(|s| (*s).to_string()).collect();
                        spec.inst_liblists.insert(inst_path, (libs, r));
                    }
                }
                Some("cell") => {
                    if let Some(use_pos) = toks.iter().position(|&t| t == "use") {
                        let cell_toks = &toks[1..use_pos];
                        if let Some((src_lib, src_cell)) = Self::extract_config_lib_cell(cell_toks) {
                            if let Some((lib_opt, bound_cell)) = Self::extract_config_use_target(&toks[use_pos + 1..]) {
                                spec.cell_uses.insert((src_lib, src_cell), (lib_opt, bound_cell, r));
                            }
                        }
                    } else if let Some(ll_pos) = toks.iter().position(|&t| t == "liblist") {
                        let cell_toks = &toks[1..ll_pos];
                        if let Some((src_lib, src_cell)) = Self::extract_config_lib_cell(cell_toks) {
                            let libs: Vec<String> = toks[ll_pos + 1..].iter().map(|s| (*s).to_string()).collect();
                            spec.cell_liblists.insert((src_lib, src_cell), (libs, r));
                        }
                    }
                }
                _ => {}
            }
        }
        Some(spec)
    }

    fn extract_config_lib_cell(slice: &[&str]) -> Option<(Option<String>, String)> {
        match slice {
            [cell] => Some((None, (*cell).to_string())),
            [lib, ".", cell] => Some((Some((*lib).to_string()), (*cell).to_string())),
            _ => None,
        }
    }

    fn extract_config_use_target(after_use: &[&str]) -> Option<(Option<String>, String)> {
        let end = after_use.iter().position(|&t| matches!(t, ":" | "#")).unwrap_or(after_use.len());
        Self::extract_config_lib_cell(&after_use[..end])
    }

    fn lookup_def(&self, lib: Option<&str>, cell: &str) -> Option<&Def> {
        if let Some(l) = lib {
            if let Some(d) = self.lib_defs.get(&(l.to_string(), cell.to_string())) {
                return Some(d);
            }
            if l == "work" {
                return self.defs.get(cell);
            }
            return None;
        }
        if let Some(ll) = self.liblist_stack.last() {
            for l in ll {
                if let Some(d) = self.lib_defs.get(&(l.clone(), cell.to_string())) {
                    return Some(d);
                }
            }
        }
        self.defs.get(cell)
    }

    fn validate_configs(&mut self) {
        let cfgs: Vec<ConfigSpec> = self.configs.values().cloned().collect();
        for cfg in cfgs {
            if cfg.design_tops.is_empty() && self.checked.insert(cfg.decl) {
                self.diags.push(crate::names::Diag {
                    tree: cfg.decl.tree,
                    node: cfg.decl.node,
                    message: format!("config '{}' is missing a 'design' statement", cfg.name),
                });
            }
            for (lib_opt, cell, r) in &cfg.design_tops {
                let exists = match lib_opt {
                    Some(l) => {
                        self.lib_defs.contains_key(&(l.clone(), cell.clone()))
                            || (l == "work" && self.defs.contains_key(cell))
                    }
                    None => self.defs.contains_key(cell),
                };
                if !exists && self.checked.insert(*r) {
                    self.diags.push(crate::names::Diag {
                        tree: r.tree,
                        node: r.node,
                        message: format!("unknown design unit '{cell}' in config '{}'", cfg.name),
                    });
                }
            }
            for (ipath, (lib_opt, bound_cell, r)) in &cfg.inst_uses {
                let exists = match lib_opt {
                    Some(l) => {
                        self.lib_defs.contains_key(&(l.clone(), bound_cell.clone()))
                            || (l == "work" && self.defs.contains_key(bound_cell))
                    }
                    None => self.defs.contains_key(bound_cell),
                };
                if !exists && self.checked.insert(*r) {
                    self.diags.push(crate::names::Diag {
                        tree: r.tree,
                        node: r.node,
                        message: format!("unknown cell '{bound_cell}' in config '{}'", cfg.name),
                    });
                    continue;
                }
                if !cfg.design_tops.is_empty() {
                    let root = ipath.split('.').next().unwrap_or("");
                    if !cfg.design_tops.iter().any(|(_, c, _)| c == root) && self.checked.insert(*r) {
                        self.diags.push(crate::names::Diag {
                            tree: r.tree,
                            node: r.node,
                            message: format!(
                                "instance path '{ipath}' in config '{}' does not start at a configured design top",
                                cfg.name
                            ),
                        });
                    }
                }
            }
            for (lib_opt, bound_cell, r) in cfg.cell_uses.values() {
                let exists = match lib_opt {
                    Some(l) => {
                        self.lib_defs.contains_key(&(l.clone(), bound_cell.clone()))
                            || (l == "work" && self.defs.contains_key(bound_cell))
                    }
                    None => self.defs.contains_key(bound_cell),
                };
                if !exists && self.checked.insert(*r) {
                    self.diags.push(crate::names::Diag {
                        tree: r.tree,
                        node: r.node,
                        message: format!("unknown cell '{bound_cell}' in config '{}'", cfg.name),
                    });
                }
            }
        }
    }

    fn active_config_for(&self, root_path: &str) -> Option<&ConfigSpec> {
        let top_root = root_path.split('.').next().unwrap_or(root_path);
        for t in &self.top {
            if let Some(cfg) = self.configs.get(t) {
                if cfg.design_tops.iter().any(|(_, c, _)| c == top_root) {
                    return Some(cfg);
                }
            }
        }
        if self.top.is_empty() && self.configs.len() == 1 {
            let cfg = self.configs.values().next()?;
            if cfg.design_tops.iter().any(|(_, c, _)| c == top_root) {
                return Some(cfg);
            }
        }
        None
    }

    /// Resolves `(actual_cell_name, resolved_def, optional_child_liblist)` according to
    /// IEEE 1800-2023 §33.4 precedence: `instance use` > `instance liblist` > `cell use`
    /// > `cell liblist` > inherited/default `liblist` > default `"work"`.
    fn resolve_configured_def(
        &self,
        parent_path: &str,
        child_path: &str,
        cell: &str,
    ) -> (String, Option<Def>, Option<Vec<String>>) {
        let lookup_in_liblist = |libs: &[String], target_cell: &str| -> Option<Def> {
            for l in libs {
                if let Some(d) = self.lib_defs.get(&(l.clone(), target_cell.to_string())) {
                    return Some(d.clone());
                }
            }
            None
        };
        let root_ref = if child_path.is_empty() { parent_path } else { child_path };
        if let Some(cfg) = self.active_config_for(root_ref) {
            if !child_path.is_empty() {
                if let Some((lib_opt, bound_cell, _)) = cfg.inst_uses.get(child_path) {
                    if let Some(d) = self.lookup_def(lib_opt.as_deref(), bound_cell) {
                        return (bound_cell.clone(), Some(d.clone()), None);
                    }
                }
                if let Some((libs, _)) = cfg.inst_liblists.get(child_path) {
                    if let Some(d) = lookup_in_liblist(libs, cell) {
                        return (cell.to_string(), Some(d), Some(libs.clone()));
                    }
                    return (cell.to_string(), self.defs.get(cell).cloned(), Some(libs.clone()));
                }
            }
            if let Some((lib_opt, bound_cell, _)) = cfg.cell_uses.get(&(None, cell.to_string())) {
                if let Some(d) = self.lookup_def(lib_opt.as_deref(), bound_cell) {
                    return (bound_cell.clone(), Some(d.clone()), None);
                }
            }
            if let Some((libs, _)) = cfg.cell_liblists.get(&(None, cell.to_string())) {
                if let Some(d) = lookup_in_liblist(libs, cell) {
                    return (cell.to_string(), Some(d), None);
                }
            }
            // Also check library-qualified `cell lib.cell use/liblist` matching default/active liblist.
            if let Some(active_ll) = self.liblist_stack.last() {
                for l in active_ll {
                    if let Some((lib_opt, bound_cell, _)) = cfg.cell_uses.get(&(Some(l.clone()), cell.to_string())) {
                        if let Some(d) = self.lookup_def(lib_opt.as_deref(), bound_cell) {
                            return (bound_cell.clone(), Some(d.clone()), None);
                        }
                    }
                    if let Some((libs, _)) = cfg.cell_liblists.get(&(Some(l.clone()), cell.to_string())) {
                        if let Some(d) = lookup_in_liblist(libs, cell) {
                            return (cell.to_string(), Some(d), None);
                        }
                    }
                }
            }
        }
        if let Some(active_ll) = self.liblist_stack.last() {
            if let Some(d) = lookup_in_liblist(active_ll, cell) {
                return (cell.to_string(), Some(d), None);
            }
        }
        (cell.to_string(), self.defs.get(cell).cloned(), None)
    }

    fn resolve_configured_instance(&self, child_path: &str, default_def: &str) -> String {
        if let Some(cfg) = self.active_config_for(child_path) {
            if let Some((_, bound, _)) = cfg.inst_uses.get(child_path) {
                return bound.clone();
            }
        }
        default_def.to_string()
    }

    // ---- IEEE 1800-2023 Ch. 29 User-Defined Primitives (`primitive ... endprimitive`) ----

    fn collect_udps(&mut self) {
        for (ti, t) in self.b.trees.iter().enumerate() {
            for n in t.preorder() {
                if t.kind(n) != UdpDecl {
                    continue;
                }
                let r = NodeRef { tree: ti, node: n };
                let Some((name, _)) = self.b.name_of(r) else { continue };
                let loc = self.loc_of(r);
                if let Some(udp) = Self::parse_udp_def(t, n, name.clone(), loc) {
                    self.design.udps.entry(name).or_insert(udp);
                }
            }
        }
    }

    fn parse_udp_def(t: &Tree, n: NodeId, name: String, loc: crate::Loc) -> Option<UdpDef> {
        let toks_of =
            |nd: NodeId| -> Vec<&str> { t.token_range(nd).into_iter().map(|i| &*t.tokens[i as usize].text).collect() };
        let header = t.child(n, ParenList).map(toks_of).unwrap_or_default();
        let ansi = header.iter().any(|&x| matches!(x, "input" | "output"));
        let mut ports: Vec<String> = Vec::new();
        let mut is_sequential = false;
        let mut init: Option<u8> = None;
        let parse_init_lit = |s: &str| -> Option<u8> {
            match s.trim().to_ascii_lowercase().as_str() {
                "0" | "1'b0" | "'b0" | "1'h0" | "'0" => Some(b'0'),
                "1" | "1'b1" | "'b1" | "1'h1" | "'1" => Some(b'1'),
                "1'bx" | "'bx" | "1'hx" | "'x" | "x" => Some(b'x'),
                _ => None,
            }
        };
        if ansi {
            let mut in_val = false;
            let mut val_buf = String::new();
            let mut cur_out = false;
            for &x in &header {
                if in_val {
                    if matches!(x, "," | ")") {
                        if cur_out {
                            init = parse_init_lit(&val_buf);
                        }
                        val_buf.clear();
                        in_val = false;
                    } else {
                        val_buf.push_str(x);
                        continue;
                    }
                }
                match x {
                    "(" | ")" | "," => {}
                    "output" => cur_out = true,
                    "input" => cur_out = false,
                    "reg" => {
                        if cur_out {
                            is_sequential = true;
                        }
                    }
                    "=" => {
                        in_val = true;
                        val_buf.clear();
                    }
                    ident if ident.starts_with(|c: char| c.is_ascii_alphabetic() || c == '_' || c == '\\') => {
                        ports.push(ident.strip_prefix('\\').unwrap_or(ident).to_string());
                    }
                    _ => {}
                }
            }
        } else {
            for &x in &header {
                if !matches!(x, "(" | ")" | "," | "." | "*" | ".*") {
                    ports.push(x.strip_prefix('\\').unwrap_or(x).to_string());
                }
            }
        }
        let header_had_ports = !ports.is_empty();
        let mut table_node = None;
        for c in t.children(n) {
            match t.kind(c) {
                UdpPortDecl => {
                    let tk = toks_of(c);
                    if tk.contains(&"reg") {
                        is_sequential = true;
                    }
                    if tk.contains(&"output") && tk.contains(&"=") {
                        let rhs: String =
                            tk.iter().copied().skip_while(|&x| x != "=").skip(1).take_while(|&x| x != ";").collect();
                        init = parse_init_lit(&rhs);
                    }
                    if !header_had_ports {
                        let mut after_eq = false;
                        for &x in &tk {
                            match x {
                                "input" | "output" | "reg" | ";" => {}
                                "," => after_eq = false,
                                "=" => after_eq = true,
                                nm if !after_eq && nm.starts_with(|ch: char| ch.is_ascii_alphabetic() || ch == '_') => {
                                    let clean = nm.strip_prefix('\\').unwrap_or(nm).to_string();
                                    if !ports.contains(&clean) {
                                        ports.push(clean);
                                    }
                                }
                                _ => {}
                            }
                        }
                    }
                }
                UdpInitial => {
                    let tk = toks_of(c);
                    let rhs: String =
                        tk.iter().copied().skip_while(|&x| x != "=").skip(1).take_while(|&x| x != ";").collect();
                    init = parse_init_lit(&rhs);
                }
                UdpTable => table_node = Some(c),
                _ => {}
            }
        }
        if ports.len() < 2 {
            return None;
        }
        let num_inputs = ports.len() - 1;
        let mut rows = Vec::new();
        if let Some(tb) = table_node {
            let body: String = toks_of(tb).into_iter().filter(|&x| x != "table" && x != "endtable").collect();
            for row_str in body.trim().split(';').filter(|r| !r.is_empty()) {
                let parts: Vec<&str> = row_str.split(':').collect();
                let want = if is_sequential { 3 } else { 2 };
                if parts.len() != want {
                    continue;
                }
                let Some(inputs) = Self::parse_udp_row_inputs(parts[0], num_inputs) else { continue };
                let state = if is_sequential {
                    let sb = parts[1].as_bytes();
                    if sb.len() != 1 {
                        continue;
                    }
                    Some(Self::parse_udp_single_sym(sb[0])?)
                } else {
                    None
                };
                let ob = parts[want - 1].as_bytes();
                if ob.len() != 1 {
                    continue;
                }
                let output = match ob[0].to_ascii_lowercase() {
                    b'0' => UdpOutSym::Zero,
                    b'1' => UdpOutSym::One,
                    b'x' => UdpOutSym::X,
                    b'-' if is_sequential => UdpOutSym::NoChange,
                    _ => continue,
                };
                rows.push(UdpRow { inputs, state, output });
            }
        }
        Some(UdpDef { name, ports, is_sequential, init, rows, loc })
    }

    fn parse_udp_single_sym(c: u8) -> Option<UdpInputSym> {
        Some(match c.to_ascii_lowercase() {
            b'0' => UdpInputSym::Level0,
            b'1' => UdpInputSym::Level1,
            b'x' => UdpInputSym::LevelX,
            b'?' => UdpInputSym::LevelAny,
            b'b' => UdpInputSym::LevelBit,
            b'r' => UdpInputSym::Edge(b'0', b'1'),
            b'f' => UdpInputSym::Edge(b'1', b'0'),
            b'p' => UdpInputSym::EdgePotPos,
            b'n' => UdpInputSym::EdgePotNeg,
            b'*' => UdpInputSym::EdgeAny,
            _ => return None,
        })
    }

    fn parse_udp_row_inputs(s: &str, expected: usize) -> Option<Vec<UdpInputSym>> {
        let b = s.as_bytes();
        let mut out = Vec::with_capacity(expected);
        let mut i = 0;
        while i < b.len() {
            if b[i] == b'(' {
                let (&a, &d, &b')') = (b.get(i + 1)?, b.get(i + 2)?, b.get(i + 3)?) else { return None };
                out.push(UdpInputSym::Edge(a.to_ascii_lowercase(), d.to_ascii_lowercase()));
                i += 4;
            } else {
                out.push(Self::parse_udp_single_sym(b[i])?);
                i += 1;
            }
        }
        (out.len() == expected).then_some(out)
    }

    fn instantiate_udp(&mut self, c: NodeRef, udp_name: &str, vals: &Vals) {
        let Some(udp_ports) = self.design.udps.get(udp_name).map(|u| u.ports.clone()) else { return };
        let b = self.b;
        for inst in b.children(c) {
            if b.kind(inst) != Instance {
                continue;
            }
            let conns = self.extract_port_conns(inst, vals);
            let any_named = conns.iter().any(|cn| cn.port_name.is_some() || cn.wildcard);
            if any_named {
                for cn in &conns {
                    if let Some(pn) = &cn.port_name {
                        if !udp_ports.iter().any(|p| p == pn) && self.checked.insert(inst) {
                            self.diags.push(crate::names::Diag {
                                tree: inst.tree,
                                node: inst.node,
                                message: format!("port '{pn}' does not exist in primitive '{udp_name}'"),
                            });
                        }
                    }
                }
            } else if conns.len() != udp_ports.len() && self.checked.insert(inst) {
                self.diags.push(crate::names::Diag {
                    tree: inst.tree,
                    node: inst.node,
                    message: format!(
                        "wrong number of port connections for primitive '{udp_name}' ({} given, expected {})",
                        conns.len(),
                        udp_ports.len()
                    ),
                });
                continue;
            } else {
                // Input ports (`1..`) cannot be left blank on a UDP instance; output port (`0`) may be blank `(, clk, d)`.
                for cn in conns.iter().skip(1) {
                    if cn.expr.is_none() && self.checked.insert(inst) {
                        self.diags.push(crate::names::Diag {
                            tree: inst.tree,
                            node: inst.node,
                            message: format!("input port of primitive '{udp_name}' cannot be unconnected"),
                        });
                        break;
                    }
                }
            }
        }
        self.push_item(ElabItemKind::UdpInst, c, vals);
    }

    // ---- IEEE 1800-2023 Ch. 17 Checkers (`checker ... endchecker`) ----

    fn resolve_checker(&self, def_lookup: &str, scope: usize) -> Option<(String, NodeRef, usize)> {
        if let Some(d) = self.checkers.get(def_lookup) {
            return Some((def_lookup.to_string(), d.decl, d.scope));
        }
        if !def_lookup.contains("::") {
            let mut cur = Some(scope);
            while let Some(sc) = cur {
                for (pkg, item) in &self.b.scopes[sc].imports {
                    if item.as_deref() == Some(def_lookup) || item.is_none() {
                        let key = format!("{pkg}::{def_lookup}");
                        if let Some(d) = self.checkers.get(&key) {
                            return Some((key, d.decl, d.scope));
                        }
                    }
                }
                cur = self.b.scopes[sc].parent;
            }
        }
        None
    }

    fn elaborate_procedural_checkers(
        &mut self,
        proc_node: NodeRef,
        path: &str,
        scope: usize,
        vals: &Vals,
        depth: usize,
    ) {
        if self.uninst > 0 {
            return;
        }
        let t = &self.b.trees[proc_node.tree];
        // Find outermost procedural clock (`always_ff @(posedge clk) ...`) if present.
        let mut proc_tc: Option<(usize, NodeId)> = None;
        for ch in t.children(proc_node.node) {
            if t.kind(ch) == TimedStmt {
                if let Some(tc) = t.child(ch, TimingControl) {
                    proc_tc = Some((proc_node.tree, tc));
                }
            }
        }
        let saved_tc = self.proc_clock_ctx;
        if proc_tc.is_some() {
            self.proc_clock_ctx = proc_tc;
        }
        let mut stack: Vec<NodeId> = t.children(proc_node.node).collect();
        stack.reverse();
        while let Some(n) = stack.pop() {
            if t.kind(n) == Instantiation {
                let ir = NodeRef { tree: proc_node.tree, node: n };
                if let Some(dt) = self.b.child(ir, DataType) {
                    let def_lookup: String = self.b.toks_of(dt).into_iter().take_while(|&tk| tk != "#").collect();
                    if let Some((chk_key, chk_decl, chk_scope)) = self.resolve_checker(&def_lookup, scope) {
                        self.instantiate_checker(ir, &chk_key, chk_decl, chk_scope, path, scope, vals, depth);
                    }
                }
                continue;
            }
            let mut kids: Vec<NodeId> = t.children(n).collect();
            kids.reverse();
            stack.extend(kids);
        }
        self.proc_clock_ctx = saved_tc;
    }

    #[allow(clippy::too_many_arguments)]
    fn instantiate_checker(
        &mut self,
        c: NodeRef,
        chk_key: &str,
        chk_decl: NodeRef,
        chk_scope: usize,
        path: &str,
        scope: usize,
        vals: &Vals,
        depth: usize,
    ) {
        if depth > MAX_DEPTH {
            if self.checked.insert(chk_decl) {
                self.diags.push(crate::names::Diag {
                    tree: chk_decl.tree,
                    node: chk_decl.node,
                    message: format!("maximum checker elaboration depth ({MAX_DEPTH}) exceeded in '{chk_key}'"),
                });
            }
            return;
        }
        let b = self.b;
        let def_short = chk_key.rsplit("::").next().unwrap_or(chk_key);
        for inst in b.children(c) {
            if b.kind(inst) != Instance {
                continue;
            }
            let Some((name, _)) = b.name_of(inst) else { continue };
            let dims: Vec<NodeRef> = b.children(inst).into_iter().filter(|k| b.kind(*k) == Dim).collect();
            let mut names = vec![name.clone()];
            for dim in dims {
                *b.inst.borrow_mut() = vals.clone();
                let Some((l, r)) = b.dim_range(dim, scope, &self.env()) else { return };
                if l.abs_diff(r) > MAX_ITER as u128 {
                    if self.checked.insert(dim) {
                        self.diags.push(crate::names::Diag {
                            tree: dim.tree,
                            node: dim.node,
                            message: format!("instance array '{name}' exceeds maximum size"),
                        });
                    }
                    return;
                }
                let idx: Vec<i128> = if l >= r { (r..=l).collect() } else { (l..=r).collect() };
                names = names.iter().flat_map(|n| idx.iter().map(move |i| format!("{n}[{i}]"))).collect();
            }
            let port_conns = self.extract_port_conns(inst, vals);
            let loc = self.loc_of(inst);
            for n in names {
                let child_path = format!("{path}.{n}");
                self.checker_instance_body(
                    def_short,
                    chk_decl,
                    chk_scope,
                    &n,
                    &child_path,
                    port_conns.clone(),
                    loc,
                    depth + 1,
                );
                self.check_port_names(inst, def_short, &child_path, &port_conns);
            }
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn checker_instance_body(
        &mut self,
        def: &str,
        decl: NodeRef,
        scope: usize,
        leaf_name: &str,
        path: &str,
        port_conns: Vec<PortConn>,
        loc: crate::Loc,
        depth: usize,
    ) {
        self.reached.insert(decl);
        let parent = self.design_stack.last().copied();
        let rel_path = match parent {
            Some(pid) => {
                let ppath = &self.design.instances[pid.0 as usize].path;
                path.strip_prefix(&format!("{ppath}.")).unwrap_or(leaf_name).to_string()
            }
            None => leaf_name.to_string(),
        };
        let mut chk_imports = Vec::new();
        {
            let dt = &self.b.trees[decl.tree];
            if let Some((first, _)) = dt.token_bounds(decl.node) {
                for p in dt.children(dt.root).filter(|&c| dt.kind(c) == PackageDecl) {
                    if dt.token_bounds(p).is_some_and(|(lo, hi)| lo <= first && first <= hi) {
                        if let Some(nm) = dt.child(p, Name) {
                            chk_imports.push((String::new(), dt.bare_text(nm).trim().to_string(), None));
                        }
                    }
                }
            }
        }
        let inst_id = InstanceId(self.design.instances.len() as u32);
        let timescale = self.resolve_design_timescale(decl);
        self.design.instances.push(DesignInstance {
            id: inst_id,
            parent,
            name: leaf_name.to_string(),
            rel_path,
            path: path.to_string(),
            definition: def.to_string(),
            library: self.b.trees[decl.tree].library_name.clone().unwrap_or_else(|| "work".to_string()),
            is_cell: self.b.trees[decl.tree].is_in_celldefine(decl.node),
            is_interface: false,
            is_checker: true,
            is_bound: self.bound > 0,
            is_blackbox_stub: false,
            checker_events: Vec::new(),
            checker_untyped: Vec::new(),
            def_node: (decl.tree, decl.node),
            timescale,
            params: Vec::new(),
            type_params: Vec::new(),
            typedefs: Vec::new(),
            imports: chk_imports,
            ports: Vec::new(),
            port_conns: port_conns.clone(),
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

        let mut vals = Vals::default();
        if let Some(pid) = parent {
            self.collect_checker_ports(decl, scope, &vals, pid, inst_id, &port_conns);
        }
        let body: Vec<NodeRef> = self.b.children(decl);
        let empty_over = Overrides::default();
        let saved_out = std::mem::take(&mut self.out);
        self.items(&body, path, scope, &empty_over, false, &mut vals, depth);
        self.out = saved_out;
        self.check_selects(decl, scope, &vals);
        self.check_variable_drivers();

        self.non_ansi_stack.pop();
        self.gen_stack.pop();
        self.design_stack.pop();
        self.b.sig_scopes.borrow_mut().pop();
    }

    fn find_parent_inferred_clock(&self, parent_id: InstanceId) -> Option<(usize, NodeId, bool)> {
        if let Some((tr, tc)) = self.proc_clock_ctx {
            return Some((tr, tc, true));
        }
        let pinst = &self.design.instances[parent_id.0 as usize];
        for item in &pinst.items {
            if item.kind == ElabItemKind::ClockingDecl {
                let t = &self.b.trees[item.tree];
                let own: Vec<&str> = t
                    .node(item.node)
                    .children
                    .iter()
                    .filter_map(|c| match *c {
                        sv_syntax::Child::Token(i) => Some(&*t.tokens[i as usize].text),
                        _ => None,
                    })
                    .collect();
                if own.contains(&"default") {
                    if let Some(tc) = t.child(item.node, TimingControl) {
                        return Some((item.tree, tc, true));
                    }
                }
            }
        }
        None
    }

    fn find_parent_inferred_disable(&self, parent_id: InstanceId) -> Option<(usize, NodeId)> {
        let pinst = &self.design.instances[parent_id.0 as usize];
        for item in &pinst.items {
            if item.kind == ElabItemKind::DefaultDisable {
                let t = &self.b.trees[item.tree];
                if let Some(e) = t.children(item.node).find(|&c| t.kind(c) != Attribute) {
                    return Some((item.tree, e));
                }
            }
        }
        None
    }

    fn collect_checker_ports(
        &mut self,
        decl: NodeRef,
        scope: usize,
        vals: &Vals,
        parent_id: InstanceId,
        inst_id: InstanceId,
        conns: &[PortConn],
    ) {
        let b = self.b;
        let Some(pl) = b.child(decl, Header).and_then(|h| b.child(h, PortList)) else { return };
        let ports: Vec<NodeRef> = b.children(pl).into_iter().filter(|p| b.kind(*p) == Port).collect();
        let env = self.env();
        let mut dir = PortDir::Input;
        let mut cur_dt: Option<NodeRef> = None;
        let mut cur_special: Option<&str> = None; // "event" | "untyped" | "sequence" | "property"
        for (port_idx, p) in ports.into_iter().enumerate() {
            self.record_enums_in(p, scope, vals, None);
            let own = b.own_tokens(p);
            let dt = b.child(p, DataType);
            let Some(d) = b.child(p, Declarator) else { continue };
            let Some((pname, _)) = b.name_of(d) else { continue };

            let new_dir = own.iter().find_map(|&t| parse_port_dir(t));
            let special_kw =
                own.iter().copied().find(|&t| matches!(t, "untyped" | "sequence" | "property" | "event")).or_else(
                    || {
                        dt.and_then(|dn| b.own_tokens(dn).first().copied())
                            .filter(|&t| matches!(t, "untyped" | "sequence" | "property" | "event"))
                    },
                );
            let bare_untyped =
                new_dir.is_none() && dt.is_none() && special_kw.is_none() && cur_dt.is_none() && cur_special.is_none();
            if new_dir.is_some() || dt.is_some() || special_kw.is_some() {
                if let Some(nd) = new_dir {
                    dir = nd;
                }
                cur_dt = dt;
                cur_special = special_kw;
            } else if bare_untyped {
                cur_special = Some("untyped");
            }

            let init = b.children(d).into_iter().find(|c| !matches!(b.kind(*c), Name | Dim));
            let conn_opt = conns
                .iter()
                .find(|c| c.port_name.as_deref() == Some(pname.as_str()))
                .or_else(|| conns.iter().find(|c| c.port_name.is_none() && !c.wildcard && c.arg_index == port_idx))
                .or_else(|| conns.iter().find(|c| c.wildcard))
                .cloned();
            let call_scope_prefix = conn_opt.as_ref().map(|c| c.scope_prefix.clone()).unwrap_or_default();
            let call_gen_consts = conn_opt.as_ref().map(|c| c.gen_consts.clone()).unwrap_or_default();

            if cur_special == Some("event") {
                if let Some(sid) = self.add_symbol(
                    &pname,
                    "",
                    SymbolKind::Port { dir: PortDir::Input, is_net: false },
                    RtlType::Event,
                    None,
                    d,
                    init,
                    None,
                ) {
                    self.design.instances[inst_id.0 as usize].ports.push(sid);
                }
                let ev_target = if let Some(conn) = &conn_opt {
                    if let Some((tr, nd)) = conn.expr {
                        let txt = b.trees[tr].bare_text(nd);
                        if txt.trim() == "$inferred_clock" {
                            self.find_parent_inferred_clock(parent_id).map(|(itr, ind, itc)| CheckerEventBinding {
                                parent_inst: parent_id,
                                scope_prefix: call_scope_prefix.clone(),
                                gen_consts: call_gen_consts.clone(),
                                tree: itr,
                                node: ind,
                                is_timing_control: itc,
                            })
                        } else {
                            Some(CheckerEventBinding {
                                parent_inst: parent_id,
                                scope_prefix: call_scope_prefix.clone(),
                                gen_consts: call_gen_consts.clone(),
                                tree: tr,
                                node: nd,
                                is_timing_control: false,
                            })
                        }
                    } else {
                        None
                    }
                } else if let Some(iv) = init {
                    let txt = b.trees[iv.tree].bare_text(iv.node);
                    if txt.trim() == "$inferred_clock" {
                        self.find_parent_inferred_clock(parent_id).map(|(itr, ind, itc)| CheckerEventBinding {
                            parent_inst: parent_id,
                            scope_prefix: call_scope_prefix.clone(),
                            gen_consts: call_gen_consts.clone(),
                            tree: itr,
                            node: ind,
                            is_timing_control: itc,
                        })
                    } else {
                        Some(CheckerEventBinding {
                            parent_inst: inst_id,
                            scope_prefix: String::new(),
                            gen_consts: Vec::new(),
                            tree: iv.tree,
                            node: iv.node,
                            is_timing_control: false,
                        })
                    }
                } else {
                    None
                };
                if let Some(eb) = ev_target {
                    self.design.instances[inst_id.0 as usize].checker_events.push((pname, eb));
                }
                continue;
            }

            if matches!(cur_special, Some("untyped" | "sequence" | "property")) {
                if let Some(sid) = self.add_symbol(
                    &pname,
                    "",
                    SymbolKind::Port { dir: PortDir::Input, is_net: false },
                    RtlType::Event,
                    None,
                    d,
                    init,
                    None,
                ) {
                    self.design.instances[inst_id.0 as usize].ports.push(sid);
                }
                let actual = if let Some(conn) = &conn_opt {
                    if let Some((tr, nd)) = conn.expr {
                        Some(CheckerUntypedBinding {
                            parent_inst: parent_id,
                            scope_prefix: call_scope_prefix,
                            gen_consts: call_gen_consts,
                            tree: tr,
                            node: nd,
                        })
                    } else if conn.implicit_named || conn.wildcard {
                        Some(CheckerUntypedBinding {
                            parent_inst: parent_id,
                            scope_prefix: call_scope_prefix,
                            gen_consts: call_gen_consts,
                            tree: d.tree,
                            node: b.child(d, Name).unwrap_or(d).node,
                        })
                    } else {
                        init.map(|iv| CheckerUntypedBinding {
                            parent_inst: inst_id,
                            scope_prefix: String::new(),
                            gen_consts: Vec::new(),
                            tree: iv.tree,
                            node: iv.node,
                        })
                    }
                } else {
                    init.map(|iv| CheckerUntypedBinding {
                        parent_inst: inst_id,
                        scope_prefix: String::new(),
                        gen_consts: Vec::new(),
                        tree: iv.tree,
                        node: iv.node,
                    })
                };
                if let Some(ub) = actual {
                    self.design.instances[inst_id.0 as usize].checker_untyped.push((pname, ub));
                }
                continue;
            }

            *b.inst.borrow_mut() = vals.clone();
            let ty = b.rtl_type(cur_dt, Some(d), scope, &env, 0);
            let pbounds = b.packed_1d_bounds(cur_dt, scope, &env, 0);
            *b.inst.borrow_mut() = Vals::default();
            let mut eff_init = init;
            let mut eff_cval = init.and_then(|iv| self.eval_init(iv, cur_dt, &ty, scope, vals));
            if let Some(iv) = init {
                if b.trees[iv.tree].bare_text(iv.node).trim() == "$inferred_disable" {
                    if let Some((dtr, dnd)) = self.find_parent_inferred_disable(parent_id) {
                        eff_init = Some(NodeRef { tree: dtr, node: dnd });
                        eff_cval = None;
                    } else {
                        eff_init = None;
                        eff_cval = Some(CVal::new(1, false, 0));
                    }
                }
            }
            if let Some(sid) =
                self.add_symbol(&pname, "", SymbolKind::Port { dir, is_net: false }, ty, pbounds, d, eff_init, eff_cval)
            {
                self.design.instances[inst_id.0 as usize].ports.push(sid);
            }
        }
    }

    fn extract_strengths_from_toks(own: &[&str]) -> (Option<DriveStrengthPair>, Option<ChargeStrength>) {
        let mut drive: Option<DriveStrengthPair> = None;
        let mut charge: Option<ChargeStrength> = None;
        let mut i = 0;
        while i < own.len() {
            if own[i] == "(" {
                if let Some(first) = own.get(i + 1) {
                    if let Some(cs) = ChargeStrength::from_kw(first) {
                        if own.get(i + 2) == Some(&")") {
                            charge = Some(cs);
                            i += 3;
                            continue;
                        }
                    }
                    if let Some(d1) = DriveStrength::from_kw(first) {
                        let mut pair = DriveStrengthPair::default();
                        if d1.is_strength0() {
                            pair.strength0 = Some(d1);
                        } else {
                            pair.strength1 = Some(d1);
                        }
                        if own.get(i + 2) == Some(&",") {
                            if let Some(d2) = own.get(i + 3).and_then(|s| DriveStrength::from_kw(s)) {
                                if d2.is_strength0() {
                                    pair.strength0 = Some(d2);
                                } else {
                                    pair.strength1 = Some(d2);
                                }
                                drive = Some(pair);
                                i += 5;
                                continue;
                            }
                        } else if own.get(i + 2) == Some(&")") {
                            drive = Some(pair);
                            i += 3;
                            continue;
                        }
                    }
                }
            }
            i += 1;
        }
        (drive, charge)
    }

    fn record_gate_inst(&mut self, c: NodeRef) {
        if self.uninst > 0 {
            return;
        }
        let Some(&inst_id) = self.design_stack.last() else { return };
        let b = self.b;
        let own = b.own_tokens(c);
        let Some(kind) = own.first().copied().and_then(GateKind::from_kw) else { return };
        let (strength, _) = Self::extract_strengths_from_toks(&own);
        let t = b.tree(c);
        for inst_node in b.children(c).into_iter().filter(|k| b.kind(*k) == Instance) {
            let instance_name = b.name_of(inst_node).map(|(n, _)| n);
            let terminal_count = t
                .child(inst_node.node, ArgList)
                .map(|al| t.children(al).filter(|&a| t.kind(a) != Attribute).count())
                .unwrap_or(0);
            let loc = self.loc_of(inst_node);
            self.design.instances[inst_id.0 as usize].gate_insts.push(GateInstInfo {
                kind,
                strength,
                instance_name,
                terminal_count,
                loc,
            });
        }
    }

    fn record_net_alias(&mut self, c: NodeRef) {
        if self.uninst > 0 {
            return;
        }
        let Some(&inst_id) = self.design_stack.last() else { return };
        let b = self.b;
        let t = b.tree(c);
        let nets: Vec<String> = b
            .children(c)
            .into_iter()
            .filter(|k| b.kind(*k) != Attribute)
            .map(|k| t.bare_text(k.node).trim().to_string())
            .collect();
        let loc = self.loc_of(c);
        self.design.instances[inst_id.0 as usize].net_aliases.push(NetAliasInfo { nets, loc });
    }

    fn record_specify_block(&mut self, c: NodeRef, scope: usize, vals: &Vals) {
        if self.uninst > 0 {
            return;
        }
        let Some(&inst_id) = self.design_stack.last() else { return };
        let b = self.b;
        let t = b.tree(c);
        let env = self.env();
        let mut blk = SpecifyBlockInfo {
            specparams: Vec::new(),
            paths: Vec::new(),
            pulse_styles: Vec::new(),
            timing_checks: Vec::new(),
            loc: self.loc_of(c),
        };
        for item in b.children(c) {
            match b.kind(item) {
                SpecparamDecl => {
                    for decl in b.children(item).into_iter().filter(|d| b.kind(*d) == Declarator) {
                        let Some((name, _)) = b.name_of(decl) else { continue };
                        let is_pathpulse = name.starts_with("PATHPULSE$");
                        let raw_decl = t.bare_text(decl.node);
                        let value_text =
                            raw_decl.split_once('=').map(|(_, r)| r.trim().to_string()).unwrap_or_default();
                        let val_node = b.children(decl).into_iter().find(|k| !matches!(b.kind(*k), Name | Dim));
                        let cval = if !is_pathpulse {
                            *b.inst.borrow_mut() = vals.clone();
                            let v = val_node.and_then(|vn| b.eval(vn, scope, &env, 0));
                            *b.inst.borrow_mut() = Vals::default();
                            v
                        } else {
                            None
                        };
                        blk.specparams.push(SpecparamInfo {
                            name,
                            is_pathpulse,
                            value_text,
                            cval,
                            loc: self.loc_of(decl),
                        });
                    }
                }
                PathDecl => {
                    let own = b.own_tokens(item);
                    let is_ifnone = own.first() == Some(&"ifnone");
                    let condition = if own.first() == Some(&"if") {
                        b.children(item)
                            .into_iter()
                            .find(|k| !matches!(b.kind(*k), PathSpec | PathDelays | Attribute))
                            .map(|k| t.bare_text(k.node).trim().to_string())
                    } else {
                        None
                    };
                    let mut kind = SpecifyPathKind::Parallel;
                    let mut edge = SpecifyEdge::None;
                    let mut sources = Vec::new();
                    let mut dests = Vec::new();
                    let mut polarity: Option<String> = None;
                    if let Some(ps) = b.child(item, PathSpec) {
                        let ps_own = b.own_tokens(ps);
                        if ps_own.contains(&"*>") {
                            kind = SpecifyPathKind::Full;
                        }
                        if ps_own.contains(&"posedge") {
                            edge = SpecifyEdge::Posedge;
                        } else if ps_own.contains(&"negedge") {
                            edge = SpecifyEdge::Negedge;
                        } else if ps_own.contains(&"edge") {
                            edge = SpecifyEdge::Edge;
                        }
                        let mut seen_arrow = false;
                        let mut seen_pol = false;
                        for ch in &t.node(ps.node).children {
                            match *ch {
                                sv_syntax::Child::Token(ti) => {
                                    let txt = &*t.tokens[ti as usize].text;
                                    if matches!(txt, "=>" | "*>" | ">") {
                                        seen_arrow = true;
                                    } else if seen_arrow && matches!(txt, "+:" | "-:" | ":") {
                                        seen_pol = true;
                                        polarity = Some(txt.to_string());
                                    }
                                }
                                sv_syntax::Child::Node(cn) if t.kind(cn) != Attribute => {
                                    let txt = t.bare_text(cn).trim().to_string();
                                    if !seen_arrow {
                                        sources.push(txt);
                                    } else if seen_pol {
                                        if let Some(p) = polarity.as_mut() {
                                            p.push(' ');
                                            p.push_str(&txt);
                                        }
                                    } else {
                                        dests.push(txt);
                                    }
                                }
                                _ => {}
                            }
                        }
                    }
                    let delays_text =
                        b.child(item, PathDelays).map(|d| t.bare_text(d.node).trim().to_string()).unwrap_or_default();
                    blk.paths.push(SpecifyPathInfo {
                        kind,
                        edge,
                        condition,
                        is_ifnone,
                        sources,
                        dests,
                        polarity,
                        delays_text,
                        loc: self.loc_of(item),
                    });
                }
                SpecifyOther => {
                    let toks = b.toks_of(item);
                    let pk = match toks.first().copied() {
                        Some("pulsestyle_onevent") => Some(PulseStyleKind::Onevent),
                        Some("pulsestyle_ondetect") => Some(PulseStyleKind::Ondetect),
                        Some("showcancelled") => Some(PulseStyleKind::Showcancelled),
                        Some("noshowcancelled") => Some(PulseStyleKind::Noshowcancelled),
                        _ => None,
                    };
                    if let Some(kind) = pk {
                        let outputs: Vec<String> = toks
                            .iter()
                            .skip(1)
                            .copied()
                            .filter(|&tk| !matches!(tk, "," | ";"))
                            .map(String::from)
                            .collect();
                        blk.pulse_styles.push(PulseStyleInfo { kind, outputs, loc: self.loc_of(item) });
                    }
                }
                TimingCheck => {
                    let own = b.own_tokens(item);
                    let Some(kind) = own.first().copied().and_then(TimingCheckKind::from_kw) else {
                        continue;
                    };
                    let args_text: Vec<String> = b
                        .children(item)
                        .into_iter()
                        .filter(|k| b.kind(*k) == TimingCheckArg)
                        .map(|k| t.bare_text(k.node).trim().to_string())
                        .collect();
                    let notifier_idx = match kind {
                        TimingCheckKind::Period => Some(2usize),
                        TimingCheckKind::Setup
                        | TimingCheckKind::Hold
                        | TimingCheckKind::Recovery
                        | TimingCheckKind::Removal
                        | TimingCheckKind::Width
                        | TimingCheckKind::Skew
                        | TimingCheckKind::Timeskew => Some(3usize),
                        TimingCheckKind::Setuphold | TimingCheckKind::Recrem | TimingCheckKind::Fullskew => {
                            Some(4usize)
                        }
                        TimingCheckKind::Nochange => Some(4usize),
                    };
                    let notifier = notifier_idx
                        .and_then(|idx| args_text.get(idx))
                        .map(|s| s.trim().to_string())
                        .filter(|s| !s.is_empty());
                    let limit_indices: &[usize] = match kind {
                        TimingCheckKind::Period => &[1],
                        TimingCheckKind::Width => &[1, 2],
                        TimingCheckKind::Setup
                        | TimingCheckKind::Hold
                        | TimingCheckKind::Recovery
                        | TimingCheckKind::Removal
                        | TimingCheckKind::Skew
                        | TimingCheckKind::Timeskew => &[2],
                        TimingCheckKind::Setuphold
                        | TimingCheckKind::Recrem
                        | TimingCheckKind::Fullskew
                        | TimingCheckKind::Nochange => &[2, 3],
                    };
                    let has_negative_limit = limit_indices
                        .iter()
                        .filter_map(|&idx| args_text.get(idx))
                        .any(|s| s.trim_start().starts_with('-'));
                    blk.timing_checks.push(TimingCheckInfo {
                        kind,
                        args_text,
                        notifier,
                        has_negative_limit,
                        loc: self.loc_of(item),
                    });
                }
                _ => {}
            }
        }
        self.design.instances[inst_id.0 as usize].specify_blocks.push(blk);
    }
}

fn parse_port_dir(tok: &str) -> Option<PortDir> {
    match tok {
        "input" => Some(PortDir::Input),
        "output" => Some(PortDir::Output),
        "inout" => Some(PortDir::Inout),
        "ref" => Some(PortDir::Ref),
        _ => None,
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
