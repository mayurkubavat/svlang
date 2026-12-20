//! Pure-Rust IEEE 1800-2023 SystemVerilog and IEEE 1800.2 UVM static linter,
//! built over [`svlang_model::Design`] and `sv-syntax` concrete syntax trees.
//!
//! Model rules read the elaborated [`svlang_model::Design`]; syntax rules (see
//! [`syntax`]) walk concrete syntax trees; mixed rules combine both.
//!
//! # How a run works
//!
//! [`rules()`] lists every rule as a [`Rule`]: an id, a name and a [`Check`]
//! saying what it reads (the model, one tree, or the model and every tree).
//! [`lint_all`] filters them, runs them and returns the findings sorted by
//! position and rule, with inline waivers applied (`waivers`) and nothing
//! reported in the test UVM mock.
//!
//! Rules run on `SVLANG_JOBS` threads (the machine's cores by default):
//! each thread takes the next rule, slowest first. Work several rules need
//! (expression types, sv-semantic's checks, elaboration, specialization counts)
//! is built once per compile in `shared` and waited for by the others; with
//! many rules those caches are warmed first. Findings are put back in the
//! serial order (model, then syntax, then mixed rules, each as registered),
//! so the output does not depend on the thread count. `SVLANG_PROFILE=1`
//! prints what each rule cost.
//!
//! # Where the rules are
//!
//! One file per rule, under `rules/<family>/`, named after the rule
//! (`rules/uvm/blocking_in_observer.rs` is UVM-TLM-009, BlockingInObserver).
//! Each file opens with the rule's id, name and what it flags, and holds the
//! helpers only that rule uses. `rules/<family>/mod.rs` registers the family's
//! rules and `rules/mod.rs` collects every family.
//!
//! Helpers several rules share live in `support/`, one module per topic
//! (`support::class_index`, `support::statements`, and so on). Beside them:
//! [`syntax::Cst`] (a tree with parents, per-kind node lists and locations),
//! [`expr_types`] (expression type inference), `shared` (work several rules
//! need, built once per compile), `uvm_api` (the UVM API packs) and `waivers`
//! (inline waivers).

#![warn(missing_docs)]

use svlang_model::{Class, ClassId, Design, Loc, Method, Property};

// `app` (the command line) names this crate as its users do.
extern crate self as svlang_lint;

pub mod app;

pub mod expr_types;
pub mod frames;
mod rules;
mod support;

pub(crate) mod shared;

pub use crate::support::history::set_history;

mod uvm_api;

mod waivers;

pub mod catalog;
pub mod expansions;
mod guidelines;
pub mod library;
mod sem;

pub mod json;
pub mod options;
pub mod pattern;

/// A `naming.<target>.pattern` the native naming engine can check, and
/// whether the target is one it knows.
pub fn naming_pattern_supported(target: &str, pattern: &str) -> bool {
    rules::naming_pattern_supported(target, pattern)
}

/// Why the native style engine cannot use a `style.file_header_pattern`
/// (None when it can).
pub fn header_pattern_error(p: &str) -> Option<String> {
    pattern::Pattern::new(p, true).err()
}
pub mod cache;
pub mod changed;
pub mod cli;
pub mod explain;
pub mod fix;
pub mod help;
pub mod init;
pub mod plugins;
pub mod project;
pub mod report;
mod session;
pub use session::Session;
pub mod suppress;
pub mod tbgraph;
pub mod tbmap;
mod workspace;
pub use workspace::{Checked, EditorOptions, Workspace};

/// How many findings inline waiver comments have dropped so far in the process session.
pub fn inline_waived() -> usize {
    session::with(|s| s.waiver_state.lock().map_or(0, |st| st.inline_waived))
}

/// Sets the count [`inline_waived`] reports (a run replayed from the cache).
pub fn set_inline_waived(n: usize) {
    session::with(|s| {
        if let Ok(mut st) = s.waiver_state.lock() {
            st.inline_waived = n;
        }
    });
}

/// A SVL-WVR-002 error for a waiver comment whose pattern does not compile:
/// reported whatever the config, waivers and `--changed-since` keep, as
/// svlang-lint adds these after them.
pub fn is_bad_waiver_pattern(f: &Finding) -> bool {
    waivers::is_bad_pattern(f)
}

/// Drops the findings inline waiver comments waive (findings made outside
/// the rules, such as Python rules'), counting them in [`inline_waived`].
pub fn apply_inline_waivers(found: &mut Vec<Finding>, files: &[String]) {
    waivers::apply(found, files);
}

/// The profiles that run when no preset is named (RuleProfile bits):
/// soundness, methodology, performance and security. A first run on an
/// existing testbench should show bugs and methodology problems, not
/// thousands of layout findings; style, smells and advisory are opt-in.
pub const DEFAULT_PROFILES: u32 = 1 | (1 << 1) | (1 << 2) | (1 << 4);

/// Which rules run without `--rule`: `preset` (`--preset`: default,
/// soundness, methodology, performance, style, security, smells, advisory,
/// reuse, guide, uvm-1800.2, all) and `experimental` (`--experimental`).
/// With no preset, or `default`, the rules that find bugs and methodology
/// problems run ([`DEFAULT_PROFILES`]): soundness, methodology, performance
/// and security. Style, smells and advisory rules are asked for by name, or
/// with `all`. Err for
/// an unknown preset.
/// Rules selected by `--preset formal-ready` or `--guideline formal-ready`:
/// pre-FPV static checks for assumption soundness, X-propagation control hazards,
/// reset disable qualification, arithmetic/memory state-space blow-up, FSMs, and CDC.
pub const FORMAL_READY_RULES: &[&str] = &[
    "SVA-FPV-001",
    "SVA-FPV-002",
    "SVA-FPV-003",
    "SVA-FPV-004",
    "SVA-FPV-005",
    "SVA-PRP-001",
    "SVA-PRP-002",
    "SVA-PRP-003",
    "SVA-PRP-004",
    "SVA-PRP-005",
    "SVA-PRP-007",
    "SVA-PRP-011",
    "SVA-PRP-015",
    "RTL-CDC-001",
    "RTL-FSM-002",
    "RTL-FSM-003",
    "RTL-SYN-001",
    "RTL-SYN-002",
    "RTL-SYN-003",
    "RTL-SYN-004",
    "RTL-SYN-005",
    "RTL-DAT-007",
    "RTL-DAT-008",
    "RTL-DAT-009",
];

/// Returns `true` when `id` belongs to the `formal-ready` pre-FPV rule pack.
pub fn is_formal_ready_rule(id: &str) -> bool {
    FORMAL_READY_RULES.contains(&id)
}

/// Returns `true` when `selector` matches rule `id` or `name`.
/// Supports exact rule IDs (`"RTL-FSM-002"`), rule names (`"FsmUnreachableState"`),
/// `"*"`, and domain/group prefix wildcards (`"RTL-*"`, `"SVL-CON-*"`, `"UVM-RAL-*"`).
pub fn rule_selector_matches(selector: &str, id: &str, name: &str) -> bool {
    let sel = selector.trim();
    if sel.is_empty() {
        return false;
    }
    if sel == "*" || sel == id || (!name.is_empty() && sel == name) {
        return true;
    }
    if let Some(prefix) = sel.strip_suffix('*') {
        return id.starts_with(prefix) || (!name.is_empty() && name.starts_with(prefix));
    }
    false
}

/// Builds a rule-ID predicate for `--preset` (e.g. `"default"`, `"all"`,
/// `"soundness"`, `"methodology"`, `"rtl"`, `"uvm"`, `"formal-ready"`),
/// optionally including experimental rules.
pub fn rule_selection(preset: Option<&str>, experimental: bool) -> Result<impl Fn(&str) -> bool, String> {
    const ALL: u32 = u32::MAX;
    const ADVISORY: u32 = 1 << 6;
    // Soundness, methodology, performance, security.
    const DEFAULT: u32 = DEFAULT_PROFILES;
    enum Sel {
        Profiles(u32),
        Category(&'static str),
        Guidelines(Vec<&'static str>),
        AnyGuideline,
        FormalReady,
    }
    let sel = match preset.map(str::to_ascii_lowercase).as_deref() {
        None | Some("default") => Sel::Profiles(DEFAULT),
        Some("all") => Sel::Profiles(ALL),
        Some("soundness") => Sel::Profiles(1),
        Some("methodology") => Sel::Profiles(1 << 1),
        Some("performance" | "perf") => Sel::Profiles(1 << 2),
        Some("style") => Sel::Profiles(1 << 3),
        Some("security") => Sel::Profiles(1 << 4),
        Some("smells" | "smell" | "maintainability") => Sel::Profiles(1 << 5),
        Some("advisory") => Sel::Profiles(ADVISORY),
        Some("uvm-1800.2" | "migration") => Sel::Category("Deprecated"),
        Some("reuse") => Sel::Guidelines(vec!["MG-1", "MG-2", "MG-3", "MG-4", "MG-5"]),
        Some("guide") => Sel::AnyGuideline,
        Some("formal-ready" | "formal") => Sel::FormalReady,
        Some(p) => return Err(format!("unknown preset '{p}'")),
    };
    // "MG-4" selects MG-4.1, MG-4.2 ... but not MG-40.1.
    let matches = |s: &str, g: &str| g == s || (g.len() > s.len() && g.starts_with(s) && g.as_bytes()[s.len()] == b'.');
    let known: std::collections::HashMap<&'static str, Rule> = rules().into_iter().map(|r| (r.id, r)).collect();
    Ok(move |id: &str| {
        // Not a built-in rule (a Python rule): it runs.
        let Some(Rule { category, profiles, guidelines: guides, experimental: exp, .. }) = known.get(id) else {
            return true;
        };
        if *exp && !experimental {
            return false;
        }
        match &sel {
            Sel::Profiles(m) => profiles & m != 0,
            Sel::Category(c) => category == c,
            Sel::Guidelines(gs) => guides.iter().any(|g| gs.iter().any(|s| matches(s, g))),
            Sel::AnyGuideline => !guides.is_empty(),
            Sel::FormalReady => is_formal_ready_rule(id),
        }
    })
}

pub mod syntax;

/// How serious a finding is, ordered from least to most.
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord)]
pub enum Severity {
    /// Informational (metrics, suggestions).
    Info,
    /// A style or naming convention.
    Style,
    /// Worth fixing: a likely bug or methodology problem.
    Warning,
    /// Should be fixed.
    Error,
}

impl Severity {
    /// The name svlang-lint prints (`"WARNING"`).
    pub fn as_str(self) -> &'static str {
        match self {
            Severity::Info => "INFO",
            Severity::Style => "STYLE",
            Severity::Warning => "WARNING",
            Severity::Error => "ERROR",
        }
    }
}

/// One finding of one rule.
#[derive(Clone, Debug)]
pub struct Finding {
    /// Rule id (`"SVL-OOP-003"`).
    pub rule: &'static str,
    /// Rule name (`"MissingSuperNew"`).
    pub name: &'static str,
    /// Severity, as the C++ rule reports it.
    pub severity: Severity,
    /// The message, word for word as svlang-lint prints it.
    pub message: String,
    /// Where it is (see [`Finding::position`] for where it is reported).
    pub loc: Loc,
    /// Secondary locations ("non-virtual method in 'base'").
    pub related: Vec<(Loc, String)>,
    /// Rewrites that fix it (see [`fix`]).
    pub fixes: Vec<fix::Fix>,
}

impl Finding {
    /// File, line and column as svlang-lint reports them: for code from a macro,
    /// the line of the outermost expansion with column 0.
    pub fn position<'d>(&self, d: &'d Design) -> (&'d str, u32, u32) {
        self.position_in(d.files())
    }

    /// [`Self::position`] with a file table (index 0 "no file").
    pub fn position_in<'f>(&self, files: &'f [String]) -> (&'f str, u32, u32) {
        let name = |f: u32| files.get(f as usize).map(String::as_str).unwrap_or("");
        match self.loc.expansion {
            Some((file, line)) => (name(file), line, 0),
            None => (name(self.loc.file), self.loc.line, self.loc.column),
        }
    }
}

/// Collects findings as rules emit them.
#[derive(Default)]
pub struct Sink {
    /// Findings in the order rules emitted them.
    pub findings: Vec<Finding>,
}

impl Sink {
    pub(crate) fn add(
        &mut self,
        rule: &'static str,
        name: &'static str,
        severity: Severity,
        message: String,
        loc: Loc,
    ) -> &mut Finding {
        self.findings.push(Finding { rule, name, severity, message, loc, related: Vec::new(), fixes: Vec::new() });
        self.findings.last_mut().unwrap()
    }
}

/// A rule that reads only the class model.
pub type RuleFn = fn(&Design, &mut Sink);

/// A rule that reads both the elaborated class model and the concrete syntax
/// trees: it receives every tree at once, numbered as the design numbers files.
pub type MixedFn = fn(&Design, &[syntax::Cst], &mut Sink);

/// What a rule reads.
#[derive(Clone, Copy)]
pub enum Check {
    /// Reads only the class model: runs once per compile.
    Model(RuleFn),
    /// Reads one syntax tree: runs once per tree.
    Syntax(syntax::SyntaxFn),
    /// Reads the model and every tree: runs once per compile.
    Mixed(MixedFn),
}

/// Profile bits: the kinds of problem a rule looks for. A preset selects
/// rules by them (`--preset soundness`).
pub mod profile {
    /// Bugs: code that does not do what it says.
    pub const SOUNDNESS: u32 = 1;
    /// UVM and testbench methodology.
    pub const METHODOLOGY: u32 = 1 << 1;
    /// Simulation speed and memory.
    pub const PERFORMANCE: u32 = 1 << 2;
    /// Layout and naming.
    pub const STYLE: u32 = 1 << 3;
    /// What leaks or can be abused.
    pub const SECURITY: u32 = 1 << 4;
    /// Maintainability smells.
    pub const SMELLS: u32 = 1 << 5;
    /// Advice, asked for by name.
    pub const ADVISORY: u32 = 1 << 6;
    /// The profile names, in bit order, as the catalog prints them.
    pub const NAMES: [&str; 7] = ["soundness", "methodology", "performance", "style", "security", "smells", "advisory"];
}

/// A rule: what it is called, how it is selected and documented, and its
/// check. Declared once, in its category's `rules/<category>/mod.rs`; the
/// catalog (`--list-rules`, docs/rules/) is generated from these.
pub struct Rule {
    /// Rule id (`"SVL-OOP-003"`).
    pub id: &'static str,
    /// Rule name (`"MissingSuperNew"`).
    pub name: &'static str,
    /// Catalog category (`"OOP"`), one of [`catalog::CATEGORIES`].
    pub category: &'static str,
    /// The severity the rule reports at by default.
    pub severity: Severity,
    /// [`profile`] bits.
    pub profiles: u32,
    /// The methodology guidelines the rule enforces (`"MG-4.3"`).
    pub guidelines: &'static [&'static str],
    /// Runs only with `--experimental`.
    pub experimental: bool,
    /// Semantic-analysis rule introduced directly in the Rust engine.
    pub native: bool,
    /// What the rule flags and why, for the catalog and `--explain`.
    pub about: &'static str,
    /// What the rule reads and the function that runs it.
    pub check: Check,
}

/// A finding id a rule reports besides its own: the naming and style
/// engines report each convention under its own id.
pub struct Sub {
    /// Finding id (`"SVL-STY-101"`).
    pub id: &'static str,
    /// Catalog name (`"NoTabs"`).
    pub name: &'static str,
    /// The name findings carry (`"TabCharactersProhibited"`); often `name`.
    pub finding_name: &'static str,
    /// The severity it is reported at by default.
    pub severity: Severity,
    /// What it flags.
    pub about: &'static str,
}

impl Rule {
    /// True for rules that read concrete syntax trees (`Syntax` and `Mixed`).
    pub fn is_syntax(&self) -> bool {
        matches!(self.check, Check::Syntax(_) | Check::Mixed(_))
    }
}

/// Adds top modules (`-top`) to the process's session: elaboration starts
/// from them only.
pub fn add_tops(tops: &[String]) {
    session::change_process(|s| s.tops.extend(tops.iter().cloned()));
}

/// Reports nothing in library files (`-v`, `-y`): they are read only to
/// resolve instances. Off by default, as svlang-lint reports in them. Sets the
/// process's session.
pub fn set_skip_libraries(on: bool) {
    session::change_process(|s| s.skip_libraries = on);
}

/// The tops `-top` named (empty: every module nothing instantiates).
pub(crate) fn tops() -> Vec<String> {
    session::with(|s| s.tops.clone())
}

/// Ids a rule reports under besides its own (a rule engine's sub-rules).
pub fn sub_rules(id: &str) -> &'static [Sub] {
    match id {
        "SVL-STY-100" => crate::support::style_config::STYLE_SUBS,
        "SVL-NAM-100" => crate::support::style_config::NAMING_SUBS,
        "CMP-ERR-001" => crate::support::style_config::COMPILER_SUBS,
        "SVL-WVR-001" => crate::support::style_config::WAIVER_SUBS,
        _ => &[],
    }
}

/// Every ported rule, in the order svlang-lint registers them (by id).
pub fn rules() -> Vec<Rule> {
    let mut v = rules::all();
    v.sort_by_key(|r| r.id);
    v
}

/// Runs the rules whose ids pass `keep` and returns their findings in a stable
/// order (file, line, column, rule). As in svlang-lint's DiagnosticEngine, nothing
/// is reported in the test UVM mock (`uvm_mock.svh`).
/// Only model rules run here; see [`lint_all`] for syntax rules too.
pub fn lint(design: &Design, keep: impl Fn(&str) -> bool) -> Vec<Finding> {
    lint_all(design, &[], keep).1
}

/// Runs model rules on `design` and syntax rules on `trees` (the trees the
/// design was built from, or none), returning the file table the findings'
/// locations index (the design's, plus files only syntax rules reached).
pub fn lint_all(
    design: &Design,
    trees: &[svlang::syntax::Tree],
    keep: impl Fn(&str) -> bool,
) -> (Vec<String>, Vec<Finding>) {
    lint_from(session::process(), Source::Ready(design), trees, keep).1
}

/// [`lint_all`] for a design that `build` makes from `trees`: with several
/// threads, the caches the rules share start building on them while this
/// thread builds the design. Returns the design too.
pub fn lint_built(
    build: impl FnOnce() -> Design,
    trees: &[svlang::syntax::Tree],
    keep: impl Fn(&str) -> bool,
) -> (Design, (Vec<String>, Vec<Finding>)) {
    let (d, out) = lint_from(session::process(), Source::Build(Box::new(build)), trees, keep);
    (d.expect("a built design"), out)
}

/// The design rules run on: one given, or one to build.
pub(crate) enum Source<'d> {
    Ready(&'d Design),
    Build(Box<dyn FnOnce() -> Design + 'd>),
}

pub(crate) fn lint_from(
    settings: std::sync::Arc<session::Settings>,
    design: Source<'_>,
    trees: &[svlang::syntax::Tree],
    keep: impl Fn(&str) -> bool,
) -> (Option<Design>, (Vec<String>, Vec<Finding>)) {
    let all: Vec<Rule> = rules().into_iter().filter(|r| keep(r.id)).collect();
    let skip_libs = settings.skip_libraries;
    let waiver_state = settings.waiver_state.clone();
    let guard = shared::begin_guard(settings);
    let gen = guard.gen();
    let jobs = jobs().min(all.len());
    let built = std::sync::OnceLock::new();
    let given = match &design {
        Source::Ready(d) => Some(*d),
        Source::Build(_) => None,
    };
    let out = if jobs > 1 {
        let out = lint_parallel(design, &built, trees, &all, jobs, gen);
        let design = given.unwrap_or_else(|| built.get().expect("the design, once the rules ran"));
        out.unwrap_or_else(|| lint_serial(design, trees, &all))
    } else {
        let design = match design {
            Source::Ready(d) => d,
            Source::Build(b) => built.get_or_init(b),
        };
        lint_serial(design, trees, &all)
    };
    drop(guard);
    let (files, mut f) = out;
    // Nothing is reported in the test UVM mock, nor in library files (-v,
    // -y) after `--skip-libraries`; svlang-lint reports in libraries.
    let library: std::collections::HashSet<String> = trees
        .iter()
        .filter(|t| skip_libs && t.library)
        .flat_map(|t| t.files.iter().map(|p| p.display().to_string()))
        .collect();
    f.retain(|x| {
        let file = x.position_in(&files).0;
        !file.contains("uvm_mock.svh") && !library.contains(file)
    });
    dedup(&mut f, &files);
    waivers::apply_into(&mut f, &files, &waiver_state);
    f.sort_by(|a, b| (a.position_in(&files), a.rule).cmp(&(b.position_in(&files), b.rule)));
    (built.into_inner(), (files, f))
}

/// One finding per rule, position and message. A rule that walks the
/// elaborated design meets the same line once per module instance and class
/// specialization; the copies say nothing new, and their number depends on
/// how often (and in what order) the design is elaborated. svlang-lint merges
/// them the same way. The first copy, with its related locations, is kept.
fn dedup(f: &mut Vec<Finding>, files: &[String]) {
    let mut seen = std::collections::HashSet::new();
    f.retain(|x| seen.insert((x.position_in(files), x.rule, x.message.clone())));
}

/// Threads for the rules: `SVLANG_JOBS` (fallback `DV_LINT_JOBS`), else the machine's cores.
pub(crate) fn jobs() -> usize {
    std::env::var("SVLANG_JOBS")
        .or_else(|_| std::env::var("DV_LINT_JOBS"))
        .ok()
        .and_then(|v| v.parse().ok())
        .unwrap_or_else(|| std::thread::available_parallelism().map_or(1, |n| n.get()))
        .max(1)
}

/// The rules one after another: model rules, then each tree's syntax
/// rules, then the mixed rules over all trees.
pub(crate) fn lint_serial(
    design: &Design,
    trees: &[svlang::syntax::Tree],
    all: &[Rule],
) -> (Vec<String>, Vec<Finding>) {
    let mut sink = Sink::default();
    for r in all {
        if let Check::Model(run) = r.check {
            timed(r.id, || run(design, &mut sink));
        }
    }
    let mut locator = svlang::semantic::Locator::new(design.files().to_vec());
    let mixed = all.iter().any(|r| matches!(r.check, Check::Mixed(_)));
    if all.iter().any(Rule::is_syntax) {
        let mut prior: std::collections::HashSet<std::path::PathBuf> = Default::default();
        for (ix, tree) in trees.iter().enumerate() {
            let mut cst = syntax::Cst::new(tree, ix, locator);
            cst.prior_files = std::rc::Rc::new(prior.clone());
            cst.all = trees;
            prior.extend(tree.files.iter().cloned());
            for r in all {
                if let Check::Syntax(run) = r.check {
                    timed(r.id, || run(&cst, &mut sink));
                }
            }
            if mixed {
                // Number every file of the tree now, so that the trees of
                // the mixed pass below share one file table.
                for f in 0..tree.files.len() as u32 {
                    cst.loc_at(svlang::syntax::Origin { file: f, offset: 0 });
                }
            }
            locator = cst.into_locator();
        }
    }
    let files = locator.into_files();
    if mixed {
        let csts = mixed_csts(trees, &files);
        for r in all {
            if let Check::Mixed(run) = r.check {
                timed(r.id, || run(design, &csts, &mut sink));
            }
        }
    }
    (files, sink.findings)
}

/// Runs `f`, printing its time under `SVLANG_PROFILE` (or `DV_LINT_PROFILE`, serial runs).
pub(crate) fn timed(id: &str, f: impl FnOnce()) {
    if std::env::var_os("SVLANG_PROFILE").is_none() && std::env::var_os("DV_LINT_PROFILE").is_none() {
        return f();
    }
    let t = std::time::Instant::now();
    f();
    eprintln!("profile {id} {:.1}", t.elapsed().as_secs_f64() * 1e3);
}

/// The trees as the mixed rules see them, sharing file table `files`.
pub(crate) fn mixed_csts<'t>(trees: &'t [svlang::syntax::Tree], files: &[String]) -> Vec<syntax::Cst<'t>> {
    trees
        .iter()
        .enumerate()
        .map(|(ix, t)| {
            let mut c = syntax::Cst::new(t, ix, svlang::semantic::Locator::new(files.to_vec()));
            c.all = trees;
            c
        })
        .collect()
}

/// The trees as the syntax rules see them (each knowing the files of the
/// trees before it), sharing file table `files`.
pub(crate) fn syntax_csts<'t>(trees: &'t [svlang::syntax::Tree], files: &[String]) -> Vec<syntax::Cst<'t>> {
    let mut prior: std::collections::HashSet<std::path::PathBuf> = Default::default();
    let mut out = Vec::new();
    for (ix, tree) in trees.iter().enumerate() {
        let mut c = syntax::Cst::new(tree, ix, svlang::semantic::Locator::new(files.to_vec()));
        c.prior_files = std::rc::Rc::new(prior.clone());
        c.all = trees;
        prior.extend(tree.files.iter().cloned());
        out.push(c);
    }
    out
}

/// A unit of parallel work: build a shared cache, or run a rule.
pub(crate) enum Task {
    Warm(fn(&syntax::Cst)),
    Rule(usize),
}

/// Rules that take longest on large designs, started first so that they
/// do not finish last.
pub(crate) const SLOW: &[&str] = &[
    "SVL-STY-008",
    "SVL-COR-008",
    "CMP-ERR-001",
    "RTL-DAT-005",
    "SVL-CON-017",
    "SVL-DED-004",
    "SVL-DED-001",
    "SVL-DED-012",
    "SVL-MNT-039",
    "SVL-PRF-007",
    "SVL-MNT-001",
    "RTL-DAT-004",
    "SVL-MNT-047",
];

/// The rules on `jobs` threads, each taking the next rule; the caches in
/// [`shared`] are built once for all of them. Every thread numbers files
/// from one table made up front; `None` (run serially instead) if a thread
/// had to number a file that table lacks.
pub(crate) fn lint_parallel<'d>(
    source: Source<'d>,
    built: &'d std::sync::OnceLock<Design>,
    trees: &[svlang::syntax::Tree],
    all: &[Rule],
    jobs: usize,
    gen: usize,
) -> Option<(Vec<String>, Vec<Finding>)> {
    // The design and the file table, once this thread has them; the
    // workers build shared caches until then.
    // `Some(None)`: building the design failed (its panic is resumed).
    type Ready<'a> = Option<Option<(&'a Design, std::sync::Arc<Vec<String>>)>>;
    let ready: (std::sync::Mutex<Ready>, std::sync::Condvar) = Default::default();
    let wait = || {
        let mut g = ready.0.lock().unwrap_or_else(|e| e.into_inner());
        loop {
            if let Some(r) = &*g {
                return r.clone();
            }
            g = ready.1.wait(g).unwrap_or_else(|e| e.into_inner());
        }
    };
    let publish = |design: &'d Design| {
        let mut locator = svlang::semantic::Locator::new(design.files().to_vec());
        for (ix, tree) in trees.iter().enumerate() {
            let cst = syntax::Cst::new(tree, ix, locator);
            for f in 0..tree.files.len() as u32 {
                cst.loc_at(svlang::syntax::Origin { file: f, offset: 0 });
            }
            locator = cst.into_locator();
        }
        let files = std::sync::Arc::new(locator.into_files());
        *ready.0.lock().unwrap_or_else(|e| e.into_inner()) = Some(Some((design, files.clone())));
        ready.1.notify_all();
        files
    };
    // The work, in order: first the caches most rules wait for (when many
    // rules run), then the slowest rules, then the rest as registered.
    let warm: &[fn(&syntax::Cst)] = if all.len() >= 32 {
        &[
            |c| drop(crate::expr_types::expr_types(c)),
            |c| drop(shared::sema_checks(c)),
            |c| drop(shared::elaboration(c)),
            |c| {
                let _ = c.spec_count(svlang::syntax::NodeId(0));
            },
        ]
    } else {
        &[]
    };
    let mut order: Vec<usize> = (0..all.len()).collect();
    order.sort_by_key(|&i| SLOW.iter().position(|&s| s == all[i].id).unwrap_or(SLOW.len()));
    let tasks: Vec<Task> = warm.iter().map(|&w| Task::Warm(w)).chain(order.into_iter().map(Task::Rule)).collect();
    let next = std::sync::atomic::AtomicUsize::new(0);
    let found: Vec<std::sync::Mutex<Vec<Finding>>> = all.iter().map(|_| Default::default()).collect();
    let same_files = std::sync::atomic::AtomicBool::new(true);
    let profile = std::env::var_os("SVLANG_PROFILE").is_some() || std::env::var_os("DV_LINT_PROFILE").is_some();
    let t0 = std::time::Instant::now();
    let mut spawned = 0usize;
    let files = std::thread::scope(|s| {
        for job in 0..jobs {
            // Try 64 MiB stack first (deep SV recursion), then 32 MiB, then OS default;
            // if spawning fails we simply run with fewer workers (or fall back to serial
            // when zero workers could be spawned).
            let mut ok = false;
            for stack in [Some(64 << 20), Some(32 << 20), None] {
                let (next, found, same_files, tasks, t0, wait) = (&next, &found, &same_files, &tasks, &t0, &wait);
                let mut builder = std::thread::Builder::new();
                if let Some(sz) = stack {
                    builder = builder.stack_size(sz);
                }
                if builder
                    .spawn_scoped(s, move || {
                        shared::enter(gen);
                        let mut syn: Option<Vec<syntax::Cst>> = None;
                        let mut mix: Option<Vec<syntax::Cst>> = None;
                        let mut files: Option<std::sync::Arc<Vec<String>>> = None;
                        let mut design: Option<&Design> = None;
                        loop {
                            let k = next.fetch_add(1, std::sync::atomic::Ordering::Relaxed);
                            let i = match tasks.get(k) {
                                None => break,
                                Some(Task::Warm(w)) => {
                                    let a = t0.elapsed().as_secs_f64() * 1e3;
                                    // The caches do not depend on the file table.
                                    if let Some(t) = trees.first() {
                                        let mut c = syntax::Cst::new(t, 0, svlang::semantic::Locator::default());
                                        c.all = trees;
                                        w(&c);
                                    }
                                    if profile {
                                        eprintln!("ptask warm{k} {job} {a:.0} {:.0}", t0.elapsed().as_secs_f64() * 1e3);
                                    }
                                    continue;
                                }
                                Some(&Task::Rule(i)) => i,
                            };
                            let r = &all[i];
                            let a = t0.elapsed().as_secs_f64() * 1e3;
                            if design.is_none() {
                                let Some((d, f)) = wait() else { break };
                                design = Some(d);
                                files = Some(f);
                            }
                            let (Some(design), Some(files)) = (design, files.as_deref()) else { break };
                            let mut sink = Sink::default();
                            match r.check {
                                Check::Model(run) => run(design, &mut sink),
                                Check::Syntax(run) => {
                                    for c in syn.get_or_insert_with(|| syntax_csts(trees, files)).iter() {
                                        run(c, &mut sink);
                                    }
                                }
                                Check::Mixed(run) => {
                                    run(design, mix.get_or_insert_with(|| mixed_csts(trees, files)), &mut sink)
                                }
                            }
                            if profile {
                                eprintln!("ptask {} {job} {a:.0} {:.0}", r.id, t0.elapsed().as_secs_f64() * 1e3);
                            }
                            if let Ok(mut f) = found[i].lock() {
                                *f = sink.findings;
                            }
                        }
                        let n = files.map_or(0, |f| f.len());
                        for c in syn.into_iter().chain(mix).flatten() {
                            if c.into_locator().into_files().len() != n {
                                same_files.store(false, std::sync::atomic::Ordering::Relaxed);
                            }
                        }
                    })
                    .is_ok()
                {
                    ok = true;
                    break;
                }
            }
            if ok {
                spawned += 1;
            } else {
                break;
            }
        }
        let design = match source {
            Source::Ready(d) => d,
            Source::Build(b) => match std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| built.get_or_init(b))) {
                Ok(d) => d,
                Err(e) => {
                    *ready.0.lock().unwrap_or_else(|e| e.into_inner()) = Some(None);
                    ready.1.notify_all();
                    std::panic::resume_unwind(e)
                }
            },
        };
        publish(design)
    });
    if spawned == 0 {
        return None;
    }
    let files = std::sync::Arc::try_unwrap(files).unwrap_or_else(|f| (*f).clone());
    if !same_files.into_inner() {
        return None;
    }
    // In the serial order: model rules, then syntax, then mixed.
    let mut out = Vec::new();
    let mut found: Vec<Vec<Finding>> = found.into_iter().map(|m| m.into_inner().unwrap_or_default()).collect();
    for group in 0..3 {
        for (i, r) in all.iter().enumerate() {
            let g = match r.check {
                Check::Model(_) => 0,
                Check::Syntax(_) => 1,
                Check::Mixed(_) => 2,
            };
            if g == group {
                out.append(&mut found[i]);
            }
        }
    }
    Some((files, out))
}

/// Visits of each generic class's body, one line per class, by the syntax
/// engine and by the model: `<syntax count> <name>@<file>:<line> <model count>`.
pub fn spec_report(design: &Design, trees: &[svlang::syntax::Tree]) -> Vec<String> {
    let mut locator = svlang::semantic::Locator::new(design.files().to_vec());
    let mut rows = Vec::new();
    for (ix, t) in trees.iter().enumerate() {
        let cst = syntax::Cst::new(t, ix, locator);
        for (node, k) in crate::support::specializations::spec_counts(&cst) {
            let Some(nm) = cst.tree.child(svlang::syntax::NodeId(node), svlang::syntax::SyntaxKind::Name) else {
                continue;
            };
            let Some(tok) = cst.first_tok(nm) else {
                continue;
            };
            rows.push((k, cst.tree.bare_text(nm), cst.loc(tok), ix, svlang::syntax::NodeId(node)));
        }
        locator = cst.into_locator();
    }
    let files = locator.into_files();
    let base =
        |f: u32| files.get(f as usize).map(|p| p.rsplit('/').next().unwrap_or("").to_string()).unwrap_or_default();
    let _ = design;
    let model = svlang::semantic::spec_counts(trees);
    let mut out: Vec<String> = rows
        .into_iter()
        .map(|(k, name, l, ix, node)| {
            let m = model.get(&(ix, node)).map(|m| m.to_string()).unwrap_or("-".into());
            // A class from a macro is where the macro is used, as slang says.
            let (f, line) = l.expansion.unwrap_or((l.file, l.line));
            format!("{k} {name}@{}:{line} {m}", base(f))
        })
        .collect();
    out.sort();
    out
}

pub(crate) fn find_method<'a>(c: &'a Class, name: &str) -> Option<&'a Method> {
    c.methods.iter().find(|m| m.name == name)
}

pub(crate) fn find_property<'a>(c: &'a Class, name: &str) -> Option<&'a Property> {
    c.properties.iter().find(|p| p.name == name)
}

pub(crate) fn ancestors(d: &Design, c: &Class) -> Vec<ClassId> {
    d.ancestors(c.id).map(|a| a.id).collect()
}

/// `Model::derivesFrom`: the class or an ancestor is named `name`, or the last
/// resolved class names `name` as its (unresolved) base.
pub(crate) fn derives_from(d: &Design, id: Option<ClassId>, name: &str) -> bool {
    let mut id = id;
    let mut steps = 0;
    while let Some(i) = id {
        if steps > d.classes().len() {
            break;
        }
        steps += 1;
        let c = d.class(i);
        if c.name == name {
            return true;
        }
        if c.base.is_none() {
            return c.base_name == name;
        }
        id = c.base;
    }
    false
}

pub(crate) const FUNCTION_PHASES: &[&str] = &[
    "build_phase",
    "connect_phase",
    "end_of_elaboration_phase",
    "start_of_simulation_phase",
    "extract_phase",
    "check_phase",
    "report_phase",
    "final_phase",
];

pub(crate) const TASK_PHASES: &[&str] = &[
    "run_phase",
    "pre_reset_phase",
    "reset_phase",
    "post_reset_phase",
    "pre_configure_phase",
    "configure_phase",
    "post_configure_phase",
    "pre_main_phase",
    "main_phase",
    "post_main_phase",
    "pre_shutdown_phase",
    "shutdown_phase",
    "post_shutdown_phase",
];

pub(crate) fn is_function_phase(n: &str) -> bool {
    FUNCTION_PHASES.contains(&n)
}

pub(crate) fn is_task_phase(n: &str) -> bool {
    TASK_PHASES.contains(&n)
}
