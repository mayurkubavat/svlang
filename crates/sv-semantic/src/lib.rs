//! The native IEEE 1800-2023 semantic layer: everything above the syntax tree
//! that a SystemVerilog compiler or static analyzer needs. It reads `sv-syntax`
//! trees and provides five core capabilities:
//!
//! - **The class model.** [`load`] takes compile options (`-f`, `+incdir+`,
//!   `+define+`, files, `--single-unit`) and returns a [`model::Design`]:
//!   packages, `$unit`, nested and parameterized classes (with the
//!   specializations the design names), typedefs, imports, base classes,
//!   properties, methods with their bodies (calls, assignments, timing
//!   controls, `super.new`), arguments, locals, constraints, and resolved type
//!   strings. [`load_with_trees`] also returns the parsed trees.
//! - **RTL elaboration and instance IR.** [`elaborate_full`] and
//!   [`elaborate_with_params`] unroll the module and interface hierarchy from
//!   top modules and populate [`elab_ir::ElaboratedDesign`], giving each
//!   elaborated [`Instance`] its own [`Symbol`]s, parameter values, active
//!   generate-block items, and [`ScopeNode`] browser hierarchy.
//! - **Typed RTL expression binding.** [`expr`] ([`ExprBinder`] and
//!   [`ExprArena`]) binds SystemVerilog expressions against an
//!   [`ElaboratedDesign`] with IEEE 1800 §11.6 context-determined sizing,
//!   signedness propagation, 4-state [`CVal`] constant folding, and `let` /
//!   constant-function expansion.
//! - **SVA property and sequence binding.** [`sva_ir`] ([`SvaBinder`] and
//!   [`BoundProperty`]) resolves concurrent assertions, named `sequence` and
//!   `property` declarations, clocking events, and `disable iff` conditions
//!   into typed temporal IR.
//! - **Semantic checks.** [`SemaChecks`] runs compiler validation passes
//!   (the `check` function of each public module below) and
//!   [`semantic_diags`] merges them with elaboration diagnostics.
//!
//! Rules that need more than the model read it here too: [`oracle`] gives
//! the declared type of any name for expression typing, [`SpecModel`] and
//! [`spec_counts`] answer per-specialization questions, and [`Locator`]
//! turns token positions into the model's [`Loc`]s.
//!
//! Inside, a `Builder` collects every declaration into scopes
//! ([`scopes`]), resolves names with constant evaluation (`consteval`,
//! `packed`, [`bigint`]) and fills the model (`types` for type strings,
//! `body` for method bodies); `elab` elaborates on the same builder.

use crate::fx::{FxMap as HashMap, FxSet as HashSet};
use std::path::PathBuf;
use std::rc::Rc;
use std::time::Instant;
use sv_source::{Dialect, FileList, ProcessEnv};

pub use crate::bigint::Int;
pub use crate::elab_ir::{
    ArrayPortMode, ArrayPortSlice, ChargeStrength, DriveStrength, DriveStrengthPair, ElabItem, ElabItemKind,
    ElaboratedDesign, FieldDefault, GateInstInfo, GateKind, Instance, InstanceId, NetAliasInfo, PackageScope,
    PackedField, PortBinding, PortConn, PortDir, PulseStyleInfo, PulseStyleKind, RtlType, ScopeNode, ScopeSignal,
    SpecifyBlockInfo, SpecifyEdge, SpecifyPathInfo, SpecifyPathKind, SpecparamInfo, Symbol, SymbolId, SymbolKind,
    Timescale, TimingCheckInfo, TimingCheckKind, UdpDef, UdpInputSym, UdpOutSym, UdpRow,
};
pub use crate::expr::{
    BinaryOp, BoundExpr, ExprArena, ExprBinder, ExprDiag, ExprId, ExprKind, InsideItem, LocalBinding, LocalId,
    SampledKind, SysFunc, UnaryOp,
};
pub use crate::library::{
    AnalyzedUnitRecord, LibMap, LibMapDecl, LibraryDepKind, LibraryDependencyEdge, LogicalLibraryStore,
    LOGICAL_LIBRARY_STORE_VERSION,
};
pub use crate::model::{
    format_scoped_call, format_scoped_chain, format_type, Argument, Assignment, Call, Class, ClassId, Constraint,
    Design, Direction, Error, Loc, Local, MacroUse, Method, Package, Property, RootKind, SemanticModel, SourceSpan,
    Timings, TypeShape, Typedef, Visibility,
};
pub use crate::sva_ir::{
    BoundProperty, CycleBound, CycleRange, PropExpr, PropKind, RepeatKind, SeqExpr, SvaBinder, SvaClock, SvaEdge,
    SvaMatchCall,
};
pub use crate::types::{BitState, CVal};
use sv_syntax::{NodeId, Options, SyntaxKind, Tree};

// Modules split out into crates of their own, at their old paths.
pub use sv_bigint as bigint;
pub use sv_checks::{bind, calls, checks, classes, hier, iclass, order, sva, udp};
pub use sv_expr::{expr, expr_types};
pub use sv_fxhash as fx;
pub use sv_ir::Locator;
pub use sv_scopes::{names, scopes};
pub use sv_sva::sva_ir;

mod body;
mod builder;
mod consteval;
mod elab;
pub mod elab_ir;
pub mod library;
pub mod model;
pub mod oracle;
mod packed;
pub mod typed;
mod types;

pub(crate) use builder::*;
use SyntaxKind::*;

/// Loads and models a design from compile options, as `Design::load` does.
pub fn load<S: AsRef<str>>(args: &[S]) -> Result<Design, Error> {
    load_with_trees(args).map(|(d, _)| d)
}

/// [`load`], also giving back the parsed trees (for syntax-level tools).
pub fn load_with_trees<S: AsRef<str>>(args: &[S]) -> Result<(Design, Vec<Tree>), Error> {
    let (trees, parse_ms) = parse_args(args)?;
    let design = design_of(&trees, parse_ms);
    Ok((design, trees))
}

/// The parse half of [`load_with_trees`]: the trees, and the time taken (ms).
pub fn parse_args<S: AsRef<str>>(args: &[S]) -> Result<(Vec<Tree>, f64), Error> {
    // The options are read as a compiler reads them: -f/-F file lists,
    // $VAR/${VAR} from the environment, +incdir+, +define+, -I, -D.
    // `--single-unit` reads every file into one compilation unit and tree.
    let single = args.iter().any(|a| a.as_ref() == "--single-unit");
    let separate = args.iter().any(|a| a.as_ref() == "--separate-units");
    let mut dialect = Dialect::Any;
    let mut filtered: Vec<&str> = Vec::with_capacity(args.len());
    let mut i = 0;
    while i < args.len() {
        let a = args[i].as_ref();
        if a == "--single-unit" || a == "--separate-units" {
            i += 1;
            continue;
        }
        if let Some(p) = a.strip_prefix("--compat-profile=") {
            dialect = parse_dialect(p)?;
            i += 1;
            continue;
        }
        if a == "--compat-profile" {
            let Some(next) = args.get(i + 1).map(AsRef::as_ref) else {
                return Err(Error("--compat-profile needs a value".into()));
            };
            dialect = parse_dialect(next)?;
            i += 2;
            continue;
        }
        filtered.push(a);
        i += 1;
    }
    let cwd = std::env::current_dir().unwrap_or_else(|_| ".".into());
    let list = FileList::read_args(filtered, &cwd, dialect, &ProcessEnv);
    let mut opts = Options {
        include_dirs: list.include_dirs.iter().map(|d| d.value.clone()).collect(),
        defines: list
            .effective_defines()
            .into_iter()
            .map(|(n, v)| match v {
                Some(v) => format!("{n}={v}"),
                None => n,
            })
            .collect(),
        ..Options::default()
    };
    // Simulator options (`-l log`, `+acc`) are ignored, as with svlang-lint's
    // filelist dialect; a `--name` option nothing knows is a mistake.
    if let Some(o) = list.ignored.iter().find(|o| o.value.starts_with("--")) {
        return Err(Error(format!("unknown command line argument '{}'", o.value)));
    }
    // Forward any file-list error diagnostic from `sv-source`. Allow an unsaved
    // editor buffer registered in `sv_syntax::overlay` to satisfy a source path,
    // and match slang by ignoring missing `+incdir+` directories.
    if let Some(d) = list.diagnostics.iter().find(|d| {
        if d.severity != sv_source::Severity::Error {
            return false;
        }
        if d.message.starts_with("include directory not found:") {
            return false;
        }
        if let Some(p) = d.message.strip_prefix("source file not found: ") {
            if sv_syntax::overlay::get(std::path::Path::new(p)).is_some() {
                return false;
            }
        }
        true
    }) {
        return Err(Error(d.message.clone()));
    }
    let mut files: Vec<PathBuf> = list.sources.iter().map(|s| s.value.clone()).collect();
    if list.uvm.requested {
        let home = list
            .uvm
            .home_or_version
            .as_deref()
            .map(PathBuf::from)
            .filter(|p| p.is_dir())
            .or_else(|| std::env::var_os("UVM_HOME").map(PathBuf::from).filter(|p| p.is_dir()));
        let uvm_src = home.and_then(|h| {
            let src = h.join("src");
            if src.join("uvm_pkg.sv").is_file() {
                Some(src)
            } else if h.join("uvm_pkg.sv").is_file() {
                Some(h)
            } else {
                None
            }
        });
        let Some(uvm_src) = uvm_src else {
            return Err(Error(
                "UVM requested (-uvm / -ntb_opts uvm) but UVM_HOME is unset or uvm_pkg.sv was not found".into(),
            ));
        };
        if !opts.include_dirs.contains(&uvm_src) {
            opts.include_dirs.insert(0, uvm_src.clone());
        }
        let pkg = uvm_src.join("uvm_pkg.sv");
        if !files.iter().any(|f| f.file_name().is_some_and(|n| n == "uvm_pkg.sv")) {
            files.insert(0, pkg);
        }
    }
    if files.is_empty() {
        return Err(Error("no sources given".into()));
    }
    let t0 = Instant::now();
    // A source that is missing or cannot be read stops the run (exit 2 in
    // svlang-lint), rather than becoming a finding.
    for f in &files {
        // An editor buffer stands in for its file, saved yet or not.
        if sv_syntax::overlay::get(f).is_some() {
            continue;
        }
        let regular = std::fs::metadata(f).is_ok_and(|m| m.is_file());
        if !regular || std::fs::File::open(f).is_err() {
            return Err(Error(format!("could not read the sources: {}", f.display())));
        }
    }
    let mut trees = if single {
        vec![sv_syntax::parse_unit(&files, opts.clone())]
    } else if separate {
        sv_syntax::parse_files_isolated(&files, opts.clone())
    } else {
        sv_syntax::parse_files(&files, opts.clone())
    };
    // -libmap files map sources and additional library files to logical libraries.
    library::apply_lib_maps(&mut trees, &list, &opts);
    // -v files and -y directories resolve what the sources instantiate.
    library::add_library_trees(&mut trees, &list, &opts);
    let parse_ms = t0.elapsed().as_secs_f64() * 1e3;
    Ok((trees, parse_ms))
}

fn parse_dialect(profile: &str) -> Result<Dialect, Error> {
    match profile.to_ascii_lowercase().as_str() {
        "vcs" => Ok(Dialect::Vcs),
        "xcelium" => Ok(Dialect::Xcelium),
        "questa" | "jasper" | "verilator" | "any" | "none" => Ok(Dialect::Any),
        other => Err(Error(format!(
            "unknown compat profile '{other}' (expected vcs, xcelium, questa, jasper, verilator, any or none)"
        ))),
    }
}

/// The model half of [`load_with_trees`]: the design of parsed trees.
pub fn design_of(trees: &[Tree], parse_ms: f64) -> Design {
    let errors = trees.iter().map(|t| t.errors.len() + t.pp_diagnostics.len()).sum::<usize>() as u32;
    let t1 = Instant::now();
    let design = build(trees);
    let model_ms = t1.elapsed().as_secs_f64() * 1e3;
    let counts = design.specialization_counts().to_vec();
    let pkgs = design.packages().to_vec();
    let (files, classes, _, _, _) = design.into_parts();
    let mut design =
        Design::from_parts(files, classes, errors, Timings { parse_ms, elaborate_ms: 0.0, model_ms, copy_ms: 0.0 });
    design.set_specializations(counts);
    design.set_packages(pkgs);
    design
}

/// The type of each value and typedef of the scopes (`None` for other
/// symbols), as slang prints it: builder phase N2.
pub fn symbol_types(trees: &[Tree], s: &scopes::Scopes) -> Vec<Option<String>> {
    symbol_info(trees, s).0
}

/// The elaborated design as `svlang_sym_dump --hier` prints it (phase
/// N4): instances, taken generate blocks and parameter values by path.
pub fn hierarchy(trees: &[Tree]) -> Vec<String> {
    elaborate(trees).0
}

/// The hierarchy (as [`hierarchy`]) and the errors elaboration finds.
pub fn elaborate(trees: &[Tree]) -> (Vec<String>, Vec<names::Diag>) {
    elaborate_tops(trees, &[])
}

/// [`elaborate`] from the given top modules (`-top`); none: every module
/// nothing instantiates.
pub fn elaborate_tops(trees: &[Tree], tops: &[String]) -> (Vec<String>, Vec<names::Diag>) {
    let e = elaborate_full(trees, tops);
    (e.hierarchy, e.diags)
}

/// What elaboration finds: the hierarchy lines, the arena-backed [`ElaboratedDesign`]
/// object model, errors, and the nodes no instance elaborates (whose name errors
/// slang does not report).
pub struct Elaborated {
    /// Instances, taken generate blocks and parameter values, one line each, in
    /// the form `svlang_sym_dump --hier` prints.
    pub hierarchy: Vec<String>,
    /// Arena-backed elaborated design object model (per-instance [`Instance`] and [`Symbol`]s).
    pub design: elab_ir::ElaboratedDesign,
    /// Errors only elaboration finds (they depend on parameter values or on
    /// how an instance is connected).
    pub diags: Vec<names::Diag>,
    /// Definition bodies no instance elaborates, by (tree, node).
    pub skipped: Vec<(usize, sv_syntax::NodeId)>,
    /// Copies of each definition body and generate item (by tree and
    /// node): all of them, and those instantiated (see `Elab::copies`).
    pub copies: HashMap<(usize, sv_syntax::NodeId), (usize, usize)>,
}

/// Every semantic error the native front end finds in a compile (what
/// `svlang check` reports after the syntax errors), with the hierarchy it
/// elaborated.
pub fn semantic_diags(trees: &[Tree], tops: &[String]) -> (Vec<names::Diag>, Elaborated) {
    semantic_diags_with_params(trees, tops, &[])
}

/// Like [`semantic_diags`], also applying CLI `-G name=val` parameter overrides.
pub fn semantic_diags_with_params(
    trees: &[Tree],
    tops: &[String],
    params: &[(String, String)],
) -> (Vec<names::Diag>, Elaborated) {
    semantic_diags_with_options(trees, tops, params, &[])
}

/// Like [`semantic_diags_with_params`], also allowing modules named in
/// `black_box_modules` to elaborate as source-less black-box stubs when their
/// definitions are absent from `trees`.
pub fn semantic_diags_with_options(
    trees: &[Tree],
    tops: &[String],
    params: &[(String, String)],
    black_box_modules: &[String],
) -> (Vec<names::Diag>, Elaborated) {
    let parts = SemaChecks::new(trees);
    let elab = elaborate_with_options(trees, tops, params, black_box_modules);
    (parts.diags(trees, &elab), elab)
}

/// The semantic checks of a compile, each on its own, so that callers
/// that need some of them (and elaboration separately) compute them once.
pub struct SemaChecks {
    /// What [`names::check`] found.
    pub names: Vec<names::Diag>,
    /// What [`checks::check`] found.
    pub checks: Vec<names::Diag>,
    /// What [`bind::check`] found.
    pub bind: Vec<names::Diag>,
    /// What [`iclass::check`] found.
    pub iclass: Vec<names::Diag>,
    /// What [`udp::check`] found.
    pub udp: Vec<names::Diag>,
    /// What [`sva::check`] found.
    pub sva: Vec<names::Diag>,
    /// What [`calls::check`] found.
    pub calls: Vec<names::Diag>,
    /// What [`order::check`] found.
    pub order: Vec<names::Diag>,
    /// What [`classes::check`] found.
    pub classes: Vec<names::Diag>,
    /// What [`typed::check`] found.
    pub typed: Vec<names::Diag>,
}

impl SemaChecks {
    /// Builds the scopes once and runs every check on them, the slowest on
    /// threads of their own.
    pub fn new(trees: &[Tree]) -> SemaChecks {
        let scopes = scopes::build(trees);
        // WebAssembly has no threads: one after the other, on the caller's stack.
        #[cfg(target_arch = "wasm32")]
        {
            let scopes = &scopes;
            SemaChecks {
                names: names::check(trees, scopes),
                checks: checks::check(trees, scopes),
                bind: bind::check(trees),
                iclass: iclass::check(trees),
                udp: udp::check(trees),
                sva: sva::check(trees),
                calls: calls::check(trees),
                order: order::check(trees, scopes),
                classes: classes::check(trees),
                typed: typed::check(trees, scopes),
            }
        }
        // The checks are independent: the slowest run on threads of their own.
        #[cfg(not(target_arch = "wasm32"))]
        std::thread::scope(|s| {
            let big = || std::thread::Builder::new().stack_size(256 << 20);
            let scopes = &scopes;
            let typed = big().spawn_scoped(s, move || typed::check(trees, scopes)).expect("spawn a check thread");
            let rest = big()
                .spawn_scoped(s, move || (classes::check(trees), bind::check(trees), order::check(trees, scopes)))
                .expect("spawn a check thread");
            let names = names::check(trees, scopes);
            let checks = checks::check(trees, scopes);
            let iclass = iclass::check(trees);
            let udp = udp::check(trees);
            let sva = sva::check(trees);
            let calls = calls::check(trees);
            let (classes, bind, order) = rest.join().unwrap_or_else(|e| std::panic::resume_unwind(e));
            let typed = typed.join().unwrap_or_else(|e| std::panic::resume_unwind(e));
            SemaChecks { names, checks, bind, iclass, udp, sva, calls, order, classes, typed }
        })
    }

    /// Every semantic error, in [`semantic_diags`]'s order, given the
    /// compile's elaboration.
    pub fn diags(&self, trees: &[Tree], elab: &Elaborated) -> Vec<names::Diag> {
        let mut out = self.names.clone();
        out.extend(self.checks.iter().cloned());
        out.extend(elab.diags.iter().cloned());
        out.extend(hier::check(trees, &elab.hierarchy));
        // Names in what no instance elaborates are not checked (as in slang).
        let skipped: Vec<(usize, u32, u32)> =
            elab.skipped.iter().filter_map(|&(tr, n)| trees[tr].token_bounds(n).map(|(a, b)| (tr, a, b))).collect();
        out.extend(
            self.bind
                .iter()
                .filter(|d| {
                    let Some((a, _)) = trees[d.tree].token_bounds(d.node) else { return true };
                    !skipped.iter().any(|&(tr, s, e)| tr == d.tree && s <= a && a <= e)
                })
                .cloned(),
        );
        for v in [&self.iclass, &self.udp, &self.sva, &self.calls, &self.order, &self.classes, &self.typed] {
            out.extend(v.iter().cloned());
        }
        out
    }
}

/// Collects every declaration of `trees` and elaborates from `tops` (none:
/// every module nothing instantiates), keeping everything [`Elaborated`] holds.
pub fn elaborate_full(trees: &[Tree], tops: &[String]) -> Elaborated {
    elaborate_with_params(trees, tops, &[])
}

/// Like [`elaborate_full`], also applying CLI `-G name=val` parameter overrides.
pub fn elaborate_with_params(trees: &[Tree], tops: &[String], params: &[(String, String)]) -> Elaborated {
    elaborate_with_options(trees, tops, params, &[])
}

/// Like [`elaborate_with_params`], also allowing modules named in
/// `black_box_modules` to elaborate as source-less black-box stubs when their
/// definitions are absent from `trees`.
pub fn elaborate_with_options(
    trees: &[Tree],
    tops: &[String],
    params: &[(String, String)],
    black_box_modules: &[String],
) -> Elaborated {
    let mut b = Builder::new(trees).with_collect_config(CollectConfig::designs_only());
    b.collect_names();
    b.collect();
    let mut e = elab::Elab::new(&b);
    e.top = tops.to_vec();
    e.cli_params = params.to_vec();
    e.black_box_modules = black_box_modules.iter().cloned().collect();
    e.run();
    let skipped = e.skipped.iter().map(|r| (r.tree, r.node)).collect();
    let copies = e.copies.iter().map(|(r, k)| ((r.tree, r.node), *k)).collect();
    Elaborated { hierarchy: e.out, design: e.design, diags: e.diags, skipped, copies }
}

/// Types (as [`symbol_types`]) and the values of parameters, specparams
/// and enum values as slang prints them (phase N3); `None` where a symbol
/// has none or it is not evaluated.
pub fn symbol_info(trees: &[Tree], s: &scopes::Scopes) -> (Vec<Option<String>>, Vec<Option<String>>) {
    use scopes::SymKind as K;
    let mut b = Builder::new(trees).with_collect_config(CollectConfig::designs_only());
    b.collect_names();
    b.collect();
    let empty: Env = Rc::new(HashMap::default());
    // The builder scope of each scope: subroutines read their parent's.
    let mut map = vec![b.unit; s.scopes.len()];
    for (i, sc) in s.scopes.iter().enumerate() {
        let parent = sc.parent.map_or(b.unit, |p| map[p]);
        map[i] = match sc.symbol {
            Some(y) => {
                let y = &s.symbols[y];
                b.node_scope.get(&NodeRef { tree: y.tree, node: y.node }).copied().unwrap_or(parent)
            }
            None => b.unit,
        };
    }
    let mut nettypes: HashMap<String, NodeRef> = HashMap::default();
    for (ti, t) in trees.iter().enumerate() {
        for n in t.preorder() {
            if t.kind(n) == SyntaxKind::NetTypeDecl {
                if let Some(nm) = t.child(n, SyntaxKind::Name) {
                    nettypes.insert(t.bare_text(nm), NodeRef { tree: ti, node: n });
                }
            }
        }
    }
    // A class's members are typed in its default specialization: each
    // type parameter bound to its default.
    let mut envs: HashMap<usize, Env> = HashMap::default();
    for c in &b.classes {
        let mut m = HashMap::default();
        for (name, is_type, default) in &c.params {
            if let (true, Some(d)) = (is_type, default) {
                m.insert(name.clone(), Bound { node: *d, scope: c.parent, env: empty.clone(), vals: None });
            }
        }
        envs.insert(c.scope, Rc::new(m));
    }
    // Not inside a parameterized class (see tools/oracles/sym_dump.cpp).
    let in_generic = |scope: usize| {
        let mut cur = Some(scope);
        while let Some(c) = cur {
            if let ScopeKind::Class(k) = b.scopes[c].kind {
                if b.classes[k].generic {
                    return true;
                }
            }
            cur = b.scopes[c].parent;
        }
        false
    };
    let values = s
        .symbols
        .iter()
        .map(|y| {
            if !matches!(y.kind, K::Parameter | K::Specparam | K::EnumValue) || in_generic(map[y.scope]) {
                return None;
            }
            let scope = map[y.scope];
            let env = envs.get(&scope).cloned().unwrap_or_else(|| empty.clone());
            b.symbol_value(y, scope, &env)
        })
        .collect();
    let oracle = crate::oracle::TypeOracle::new(trees);
    let types = s
        .symbols
        .iter()
        .map(|y| {
            if !matches!(y.kind, K::Net | K::Variable | K::Parameter | K::Argument | K::Typedef) {
                return None;
            }
            let scope = map[y.scope];
            if in_generic(scope) {
                return None;
            }
            let env = envs.get(&scope).cloned().unwrap_or_else(|| empty.clone());
            let r = |n: NodeId| NodeRef { tree: y.tree, node: n };
            if y.kind == K::Typedef {
                return y.item.map(|t| b.typedef_target(r(t), scope, &env));
            }
            let t = &trees[y.tree];
            if y.kind == K::Variable && t.kind(y.node) == SyntaxKind::CovergroupDecl {
                return Some("<unnamed covergroup>".into());
            }
            if y.kind == K::Net {
                let is_ic = t.preorder().into_iter().any(|n| {
                    matches!(t.kind(n), SyntaxKind::DataDecl | SyntaxKind::Port)
                        && b.own_tokens(NodeRef { tree: y.tree, node: n }).contains(&"interconnect")
                        && t.children(n).any(|d| Some(d) == y.item || d == y.node)
                });
                if is_ic {
                    return Some("untyped".into());
                }
            }
            if let Some(dt) = y.dtype {
                if b.own_tokens(r(dt)).first() == Some(&"type") {
                    let ti = oracle.decl_type(y.tree, Some(dt), y.item);
                    if !ti.text.is_empty() && !ti.text.starts_with("type(") {
                        return Some(ti.text);
                    }
                }
            }
            // A net of a user net type has that type's data type.
            if let Some(dt) = y.dtype {
                if let Some(&nt) = nettypes.get(t.bare_text(dt).as_str()) {
                    let ndt = b.child(nt, SyntaxKind::DataType);
                    return Some(b.type_string(ndt, None, scope, &env, true));
                }
            }
            if y.kind == K::Parameter {
                let value = y
                    .item
                    .and_then(|d| t.children(d).find(|&c| !matches!(t.kind(c), SyntaxKind::Name | SyntaxKind::Dim)));
                if value.is_none() && y.dtype.is_none() && matches!(b.scopes[scope].kind, ScopeKind::Class(_)) {
                    // A class parameter with no default: slang's invalid specialization.
                    return Some("<error>".into());
                }
                if y.dtype.is_none() {
                    if let Some(v) = value {
                        return Some(b.value_type(r(v), scope, &env));
                    }
                }
            }
            Some(b.type_string(y.dtype.map(r), y.item.map(r), scope, &env, false))
        })
        .collect();
    (types, values)
}

/// Emits specialized generic class symbol lines (`--symbols --specs`) matching
/// `tools/oracles/sym_dump.cpp --specs` (with optional `: <type>` and `= <value>`).
pub fn spec_symbol_lines(trees: &[Tree], s: &scopes::Scopes, with_types: bool, with_values: bool) -> Vec<String> {
    use scopes::SymKind as K;
    let mut b = Builder::new(trees).with_collect_config(CollectConfig::designs_only());
    b.collect_names();
    b.collect();
    let mut map = vec![b.unit; s.scopes.len()];
    for (i, sc) in s.scopes.iter().enumerate() {
        let parent = sc.parent.map_or(b.unit, |p| map[p]);
        map[i] = match sc.symbol {
            Some(y) => {
                let y = &s.symbols[y];
                b.node_scope.get(&NodeRef { tree: y.tree, node: y.node }).copied().unwrap_or(parent)
            }
            None => b.unit,
        };
    }
    let mut nettypes: HashMap<String, NodeRef> = HashMap::default();
    for (ti, t) in trees.iter().enumerate() {
        for n in t.preorder() {
            if t.kind(n) == SyntaxKind::NetTypeDecl {
                if let Some(nm) = t.child(n, SyntaxKind::Name) {
                    nettypes.insert(t.bare_text(nm), NodeRef { tree: ti, node: n });
                }
            }
        }
    }
    let nested_generic = |mut sc: usize, root_c: usize| loop {
        if let ScopeKind::Class(k) = b.scopes[sc].kind {
            if k != root_c && b.classes[k].generic {
                return true;
            }
        }
        let Some(p) = b.scopes[sc].parent else { return false };
        sc = p;
    };
    let mut out = Vec::new();
    for (sc_idx, sc) in s.scopes.iter().enumerate() {
        let Some(sym_idx) = sc.symbol else { continue };
        let cls_sym = &s.symbols[sym_idx];
        if cls_sym.kind != K::Class {
            continue;
        }
        let ScopeKind::Class(c) = b.scopes[map[sc_idx]].kind else { continue };
        if !b.classes[c].generic || b.generic_owner(b.classes[c].parent).is_some() {
            continue;
        }
        let Some(specs) = b.named_sets.get(&c) else { continue };
        let parent_path = &s.scopes[cls_sym.scope].path;
        if parent_path == "uvm_pkg" {
            continue;
        }
        let base_prefix = &sc.path;
        let base_dot = format!("{base_prefix}.");
        let mut seen_shown = HashSet::default();
        for (shown, raw_env) in specs.values() {
            if !seen_shown.insert(shown.as_str()) {
                continue;
            }
            // Skip synthetic specializations whose arguments still reference an unspecialized generic parameter.
            let has_unspec_param = b.classes.iter().filter(|gc| gc.generic).any(|gc| {
                gc.params.iter().any(|(pn, is_ty, _)| *is_ty && shown.contains(&format!("{}::{pn}", gc.name)))
            });
            if has_unspec_param {
                continue;
            }
            let spec_path = if parent_path == "$root" { shown.clone() } else { format!("{parent_path}.{shown}") };
            out.push(format!("{parent_path} class {shown}"));
            let env = b.complete_env(c, raw_env);
            for y in &s.symbols {
                let ypath = &s.scopes[y.scope].path;
                let rel_path = if ypath == base_prefix {
                    spec_path.clone()
                } else if let Some(rest) = ypath.strip_prefix(&base_dot) {
                    format!("{spec_path}.{rest}")
                } else {
                    continue;
                };
                let bscope = map[y.scope];
                let in_nested_gen = nested_generic(bscope, c);
                let mut line = format!("{rel_path} {} {}", y.kind.as_str(), y.name);
                if with_types && !in_nested_gen {
                    let r = |n: NodeId| NodeRef { tree: y.tree, node: n };
                    let t = &trees[y.tree];
                    let ty = if !matches!(y.kind, K::Net | K::Variable | K::Parameter | K::Argument | K::Typedef) {
                        None
                    } else if y.kind == K::Typedef {
                        y.item.map(|it| b.typedef_target(r(it), bscope, &env))
                    } else if y.kind == K::Variable && t.kind(y.node) == SyntaxKind::CovergroupDecl {
                        Some("<unnamed covergroup>".into())
                    } else if let Some(dt) = y.dtype.and_then(|dt| nettypes.get(t.bare_text(dt).as_str()).copied()) {
                        Some(b.type_string(b.child(dt, SyntaxKind::DataType), None, bscope, &env, true))
                    } else if y.kind == K::Parameter && y.dtype.is_none() {
                        if y.scope == sc_idx {
                            if let Some(bound) = env.get(&y.name) {
                                Some(b.value_type(bound.node, bound.scope, &bound.env))
                            } else {
                                let v = y.item.and_then(|d| {
                                    t.children(d).find(|&ch| !matches!(t.kind(ch), SyntaxKind::Name | SyntaxKind::Dim))
                                });
                                v.map(|v| b.value_type(r(v), bscope, &env))
                            }
                        } else {
                            let v = y.item.and_then(|d| {
                                t.children(d).find(|&ch| !matches!(t.kind(ch), SyntaxKind::Name | SyntaxKind::Dim))
                            });
                            v.map(|v| b.value_type(r(v), bscope, &env))
                        }
                    } else {
                        Some(b.type_string(y.dtype.map(r), y.item.map(r), bscope, &env, false))
                    };
                    if let Some(ty) = ty {
                        line.push_str(" : ");
                        line.push_str(&ty);
                    }
                }
                if with_values && !in_nested_gen && matches!(y.kind, K::Parameter | K::Specparam | K::EnumValue) {
                    let r = |n: NodeId| NodeRef { tree: y.tree, node: n };
                    let val = if y.kind == K::Parameter
                        && y.scope == sc_idx
                        && b.classes[c].params.iter().any(|(pn, is_ty, _)| pn == &y.name && !*is_ty)
                    {
                        if let Some(bound) = env.get(&y.name) {
                            b.value_text(y.dtype.map(r), bound.node, bound.scope, &bound.env)
                        } else {
                            b.symbol_value(y, bscope, &env)
                        }
                    } else {
                        b.symbol_value(y, bscope, &env)
                    };
                    if let Some(val) = val {
                        line.push_str(" = ");
                        line.push_str(&val);
                    }
                }
                out.push(line);
            }
        }
    }
    out
}

/// Returns the number of specializations elaborated for each parameterized
/// class, including the default specialization, keyed by `(tree, class_decl_node)`.
/// Classes declared inside modules, interfaces, and programs are included.
pub fn spec_counts(trees: &[Tree]) -> HashMap<(usize, sv_syntax::NodeId), usize> {
    let mut b = Builder::new(trees).with_collect_config(CollectConfig::designs_only());
    b.collect_names();
    b.collect();
    b.spec_counts.iter().map(|(&c, &n)| ((b.classes[c].node.tree, b.classes[c].node.node), n)).collect()
}

/// The specializations slang elaborates (see [`spec_counts`]) with their
/// bindings, for rules that look at what a type names in each of them.
pub struct SpecModel<'t> {
    b: Builder<'t>,
    regions: Vec<ScopeMap>,
}

impl<'t> SpecModel<'t> {
    /// Collects the declarations of `trees` and the specializations of every
    /// generic class.
    pub fn new(trees: &'t [Tree]) -> Self {
        let mut b = Builder::new(trees).with_collect_config(CollectConfig::designs_only());
        b.collect_names();
        b.collect();
        let regions = (0..trees.len()).map(|t| b.scope_map(t)).collect();
        SpecModel { b, regions }
    }

    /// The class declaration (tree, node) a type node names, once per
    /// specialization of the generic class around it (once outside one);
    /// `None` where it names no class.
    pub fn class_per_spec(&self, tree: usize, dt: sv_syntax::NodeId) -> Vec<Option<(usize, sv_syntax::NodeId)>> {
        self.per_spec(tree, dt, false)
    }

    /// Like [`Self::class_per_spec`], over only the specializations the
    /// design names, where slang reports diagnostics.
    pub fn class_per_named_spec(&self, tree: usize, dt: sv_syntax::NodeId) -> Vec<Option<(usize, sv_syntax::NodeId)>> {
        self.per_spec(tree, dt, true)
    }

    fn per_spec(&self, tree: usize, dt: sv_syntax::NodeId, named: bool) -> Vec<Option<(usize, sv_syntax::NodeId)>> {
        let b = &self.b;
        let r = NodeRef { tree, node: dt };
        let Some((first, _)) = b.trees[tree].token_bounds(dt) else {
            return Vec::new();
        };
        let scope = Builder::scope_at(&self.regions[tree], first, b.unit);
        let envs: Vec<Env> = match b.generic_owner(scope) {
            None => vec![Env::default()],
            Some(g) => if named { &b.named_sets } else { &b.spec_sets }
                .get(&g)
                .map(|m| m.values().map(|v| v.1.clone()).collect())
                .unwrap_or_default(),
        };
        envs.iter()
            .map(|env| match b.resolve_env(r, scope, env, 0).resolved {
                Resolved::Class(c) => Some((b.classes[c].node.tree, b.classes[c].node.node)),
                _ => None,
            })
            .collect()
    }

    /// How many specializations the generic class around a node has (1
    /// outside one).
    pub fn visits(&self, tree: usize, n: sv_syntax::NodeId) -> usize {
        let b = &self.b;
        let Some((first, _)) = b.trees[tree].token_bounds(n) else {
            return 1;
        };
        let scope = Builder::scope_at(&self.regions[tree], first, b.unit);
        match b.generic_owner(scope) {
            None => 1,
            Some(g) => b.spec_counts.get(&g).copied().unwrap_or(0),
        }
    }
}

/// The class model of parsed trees, with every file numbered as it is first
/// seen. [`load`] wraps this with option handling, parsing and timings.
pub fn build(trees: &[Tree]) -> Design {
    let mut b = Builder::new(trees);
    b.collect_names();
    b.collect();
    b.finish()
}
