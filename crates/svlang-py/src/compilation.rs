//! Compilation driver and shared locator cache for `pysvlang`.
//!
//! Exposes [`Compilation`], the main entry point for parsing SystemVerilog
//! sources from disk, in-memory strings, or simulator-style command lines,
//! inspecting diagnostics and elaborated scopes, extracting the OOP semantic
//! model, and lowering designs to word-level RTL netlists.
//!
//! Internally, [`SharedCompilation`] pairs the owned [`svlang::Compilation`]
//! with a `Mutex<Locator>` so repeated `.location` and `.span` queries across
//! trees, nodes, and tokens reuse resolved file tables.

use std::fmt::Write as _;
use std::sync::{Arc, Mutex};

use pyo3::exceptions::PyValueError;
use pyo3::prelude::*;
use pyo3::types::{PyDict, PyList};
use svlang::{Driver, Locator, NodeId};

use crate::diagnostics::{locate_with, Diagnostic, Location};
use crate::model;
use crate::netlist::{Netlist, NetlistDiagnostic};
use crate::prep::{node_span_with, SourceSpan};
use crate::scope::Scope;
use crate::syntax::SyntaxTree;
use crate::{sv_err, LowerError};

/// Shared handle pairing a compiled [`svlang::Compilation`] with a cached
/// [`Locator`] so `.location` and `.span` queries reuse resolved file paths.
pub(crate) struct SharedCompilation {
    /// Compiled syntax trees and elaboration driver state.
    pub(crate) comp: svlang::Compilation,
    /// Cached locator shared across all syntax handles derived from `comp`.
    locator: Mutex<Locator>,
}

impl SharedCompilation {
    /// Wraps a compiled [`svlang::Compilation`] with a fresh cached [`Locator`].
    pub(crate) fn new(comp: svlang::Compilation) -> Arc<Self> {
        Arc::new(Self { comp, locator: Mutex::new(Locator::default()) })
    }

    /// Resolves token `tok` in tree `tree_ix` using the cached [`Locator`].
    pub(crate) fn locate(&self, tree_ix: usize, tok: u32) -> Option<Location> {
        let tree = &self.comp.trees()[tree_ix];
        let mut loc = self.locator.lock().unwrap_or_else(|e| e.into_inner());
        locate_with(&mut loc, tree_ix, tree, tok)
    }

    /// Resolves a batch of tokens in tree `tree_ix` under a single locator lock.
    pub(crate) fn locate_many(&self, tree_ix: usize, toks: impl IntoIterator<Item = u32>) -> Vec<Option<Location>> {
        let tree = &self.comp.trees()[tree_ix];
        let mut loc = self.locator.lock().unwrap_or_else(|e| e.into_inner());
        toks.into_iter().map(|tok| locate_with(&mut loc, tree_ix, tree, tok)).collect()
    }

    /// Resolves the [`SourceSpan`] of syntax node `id` in tree `tree_ix` using the cached [`Locator`].
    pub(crate) fn node_span(&self, tree_ix: usize, id: NodeId) -> Option<SourceSpan> {
        let tree = &self.comp.trees()[tree_ix];
        let mut loc = self.locator.lock().unwrap_or_else(|e| e.into_inner());
        node_span_with(&mut loc, tree_ix, tree, id)
    }
}

/// Converts an optional Python `dict` into `(key, Option<str(value)>)` pairs.
fn str_pairs(d: Option<&Bound<'_, PyDict>>) -> PyResult<Vec<(String, Option<String>)>> {
    let mut out = Vec::new();
    if let Some(d) = d {
        for (k, v) in d.iter() {
            let v = if v.is_none() { None } else { Some(v.str()?.to_string()) };
            out.push((k.extract::<String>()?, v));
        }
    }
    Ok(out)
}

/// Parsed SystemVerilog sources, ready for diagnostics, elaboration and
/// netlist lowering.
///
/// ``Compilation(files=(), *, include_dirs=(), defines=None, top=(),
/// params=None, sources=None, single_unit=False, separate_units=False,
/// vcs_compat=False, record_unknown_macro_uses=False, black_box_modules=())``
/// parses files from disk and optional in-memory sources.
///
/// - ``defines`` maps macro names to values (``None`` for a bare ``+define+NAME``).
/// - ``params`` maps top-level parameter names to ``-G`` override values.
/// - ``sources`` maps virtual file names to in-memory source text compiled after ``files``.
/// - ``single_unit`` compiles all files in one shared compilation unit.
/// - ``separate_units`` isolates each file in its own compilation unit so macros do not leak.
/// - ``vcs_compat`` enables compatibility parsing for legacy syntax extensions (such as ``=?=``).
/// - ``record_unknown_macro_uses`` retains undefined macro invocations in ``SyntaxTree.macro_uses``.
/// - ``black_box_modules`` names modules treated as black boxes during elaboration.
#[pyclass(frozen, module = "pysvlang")]
pub struct Compilation {
    /// Shared compilation state and cached locator.
    shared: Arc<SharedCompilation>,
}

#[pymethods]
impl Compilation {
    /// Parses SystemVerilog files and optional in-memory sources with the given driver options.
    #[new]
    #[pyo3(signature = (files = Vec::new(), *, include_dirs = Vec::new(), defines = None, top = Vec::new(), params = None, sources = None, single_unit = false, separate_units = false, vcs_compat = false, record_unknown_macro_uses = false, black_box_modules = Vec::new()))]
    #[allow(clippy::too_many_arguments)]
    fn new(
        py: Python<'_>,
        files: Vec<std::path::PathBuf>,
        include_dirs: Vec<std::path::PathBuf>,
        defines: Option<&Bound<'_, PyDict>>,
        top: Vec<String>,
        params: Option<&Bound<'_, PyDict>>,
        sources: Option<&Bound<'_, PyDict>>,
        single_unit: bool,
        separate_units: bool,
        vcs_compat: bool,
        record_unknown_macro_uses: bool,
        black_box_modules: Vec<String>,
    ) -> PyResult<Self> {
        let mut d = Driver::new()
            .single_unit(single_unit)
            .separate_units(separate_units)
            .vcs_compat(vcs_compat)
            .record_unknown_macro_uses(record_unknown_macro_uses)
            .black_box_modules(black_box_modules);
        for f in files {
            d = d.add_file(f);
        }
        for i in include_dirs {
            d = d.include_dir(i);
        }
        for (n, v) in str_pairs(defines)? {
            d = d.define(n, v);
        }
        for t in top {
            d = d.top(t);
        }
        for (n, v) in str_pairs(params)? {
            let v = v.ok_or_else(|| PyValueError::new_err(format!("parameter {n} needs a value")))?;
            d = d.param(n, v);
        }
        for (n, v) in str_pairs(sources)? {
            d = d.add_source(n, v.unwrap_or_default());
        }
        let comp = py.detach(move || d.compile()).map_err(sv_err)?;
        Ok(Self { shared: SharedCompilation::new(comp) })
    }

    /// Parses one in-memory source string.
    #[staticmethod]
    #[pyo3(signature = (text, name = "source.sv"))]
    fn from_source(py: Python<'_>, text: String, name: &str) -> Self {
        let name = name.to_owned();
        let comp = py.detach(move || svlang::Compilation::from_source(&name, &text));
        Self { shared: SharedCompilation::new(comp) }
    }

    /// Compiles simulator-style arguments: files, ``+incdir+``, ``+define+``,
    /// ``-f``/``-F`` filelists, ``-v``/``-y`` libraries, ``-top`` and ``-G``.
    #[staticmethod]
    fn from_args(py: Python<'_>, args: Vec<String>) -> PyResult<Self> {
        let comp = py.detach(move || svlang::Compilation::from_args(args)).map_err(sv_err)?;
        Ok(Self { shared: SharedCompilation::new(comp) })
    }

    /// The parsed syntax trees, one per compilation unit (library trees included).
    #[getter]
    fn trees(&self) -> Vec<SyntaxTree> {
        (0..self.shared.comp.trees().len()).map(|ix| SyntaxTree { shared: self.shared.clone(), ix }).collect()
    }

    /// Explicit top module names, empty when the tops are inferred.
    #[getter]
    fn tops(&self) -> Vec<String> {
        self.shared.comp.tops().to_vec()
    }

    /// True when any tree has preprocessor or syntax errors.
    #[getter]
    fn has_syntax_errors(&self) -> bool {
        self.shared.comp.has_syntax_errors()
    }

    /// Every filelist, preprocessor, parser, semantic and elaboration diagnostic.
    fn diagnostics(&self, py: Python<'_>) -> Vec<Diagnostic> {
        let shared = self.shared.clone();
        py.detach(move || shared.comp.diagnostics()).into_iter().map(Diagnostic::from).collect()
    }

    /// The elaborated design as a tree of scopes, one root for each top module: instances
    /// and generate blocks with the signals declared in them.
    fn scope_tree(&self, py: Python<'_>) -> Vec<Scope> {
        let shared = self.shared.clone();
        py.detach(move || shared.comp.elaborate().design.scope_tree()).iter().map(Scope::of).collect()
    }

    /// The elaborated instance hierarchy and parameter values, one line each.
    fn hierarchy(&self, py: Python<'_>) -> Vec<String> {
        let shared = self.shared.clone();
        py.detach(move || shared.comp.elaborate().hierarchy)
    }

    /// Owned IEEE 1800 OOP class and package semantic model across all trees.
    fn design(&self, py: Python<'_>) -> model::Design {
        let shared = self.shared.clone();
        let d = py.detach(move || shared.comp.design());
        model::Design::from_inner(d)
    }

    /// Elaborates and lowers the design to a word-level RTL netlist.
    ///
    /// ``black_box_modules`` names modules and ``black_box_instances`` names
    /// instance paths whose bodies are not lowered: their ports stay and their
    /// outputs become free values.
    ///
    /// With ``compile_properties``, each concurrent property in the design
    /// (``assert property``, ``assume property``, ``cover property``) that
    /// is over bounded sequences becomes a check, which ``to_btor2`` then writes;
    /// ``skip_cycles`` leaves out attempts that start in the first clock
    /// ticks. ``Netlist.properties`` says what happened to each.
    ///
    /// Raises ``LowerError`` when the design has errors or uses constructs
    /// outside the synthesizable/formal subset.
    #[allow(clippy::too_many_arguments)]
    #[pyo3(signature = (*, top = None, max_loop_iters = 65_536, blast_memories_up_to = None, allow_four_state_ops = false, cut_points = Vec::new(), black_box_modules = Vec::new(), black_box_instances = Vec::new(), skip_initial_checks = false, isunknown_is_false = false, compile_properties = false, skip_cycles = 0, precondition_covers = false, witness_covers = false))]
    fn lower_netlist(
        &self,
        py: Python<'_>,
        top: Option<String>,
        max_loop_iters: usize,
        blast_memories_up_to: Option<usize>,
        allow_four_state_ops: bool,
        cut_points: Vec<String>,
        black_box_modules: Vec<String>,
        black_box_instances: Vec<String>,
        skip_initial_checks: bool,
        isunknown_is_false: bool,
        compile_properties: bool,
        skip_cycles: u32,
        precondition_covers: bool,
        witness_covers: bool,
    ) -> PyResult<Netlist> {
        // `..Default::default()` keeps this building when svlang adds a LowerConfig option.
        #[allow(clippy::needless_update)]
        let cfg = svlang::LowerConfig {
            top,
            max_loop_iters,
            blast_memories_up_to,
            allow_four_state_ops,
            cut_points,
            black_box_modules,
            black_box_instances,
            skip_initial_checks,
            isunknown_is_false,
            ..Default::default()
        };
        let shared = self.shared.clone();
        let outcome = py.detach(move || {
            let mut outcome = shared.comp.lower_netlist(&cfg);
            if let (svlang::LowerOutcome::Lowered(nl), true) = (&mut outcome, compile_properties) {
                let mut opts = svlang::netlist::PropertyOptions::default();
                opts.skip_cycles = skip_cycles;
                opts.precondition_covers = precondition_covers;
                opts.witness_covers = witness_covers;
                nl.compile_properties(&opts);
            }
            outcome
        });
        let (diags, unsupported) = match outcome {
            svlang::LowerOutcome::Lowered(nl) => return Ok(Netlist::from_inner(nl)),
            svlang::LowerOutcome::Unsupported(d) => (d, true),
            svlang::LowerOutcome::Error(d) => (d, false),
        };
        let mut msg = String::from(if unsupported { "unsupported construct" } else { "lowering failed" });
        for d in &diags {
            let _ = write!(msg, "\n  {d}");
        }
        let list: Vec<NetlistDiagnostic> = diags.into_iter().map(NetlistDiagnostic::from).collect();
        let err = LowerError::new_err(msg);
        let value = err.value(py);
        value.setattr("diagnostics", PyList::new(py, list)?)?;
        value.setattr("unsupported", unsupported)?;
        Err(err)
    }

    /// Returns a debugging representation of the compilation.
    fn __repr__(&self) -> String {
        format!("Compilation(trees={})", self.shared.comp.trees().len())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn shared_compilation_caches_locator_across_lookups() {
        let src = "module m(input logic a, output logic y);\n  assign y = a;\nendmodule\n";
        let shared = SharedCompilation::new(svlang::Compilation::from_source("m.sv", src));
        let tree = &shared.comp.trees()[0];
        let loc1 = shared.locate(0, 0).expect("first token location");
        let loc2 = shared.locate(0, 1).expect("second token location");
        assert_eq!(loc1.file, "m.sv");
        assert_eq!((loc1.line, loc1.column), (1, 1));
        assert_eq!(loc2.file, "m.sv");
        assert_eq!(loc2.line, 1);

        let span = shared.node_span(0, tree.root).expect("root node span");
        assert_eq!(span.file, "m.sv");
        assert_eq!(span.start_line, 1);
        assert_eq!(span.end_line, 3);

        // Cached locator holds index 0 ("") and index 1 ("m.sv") without duplicating entries.
        let guard = shared.locator.lock().unwrap();
        assert_eq!(guard.files(), &["", "m.sv"]);
    }

    #[test]
    fn compile_properties_and_unclocked_temporal_rejection() {
        let src = "\
module cp(input logic clk, a, b);
 a_next: assert property (@(posedge clk) a |=> b);
 a_rng: assert property (@(posedge clk) a |-> ##[1:$] b);
 a_until: assert property (@(posedge clk) a until (b |=> a));
 c_ab: cover property (@(posedge clk) a ##1 b);
endmodule
";
        let comp = svlang::Compilation::from_source("cp.sv", src);
        let cfg = svlang::LowerConfig::default();
        let mut nl = comp.lower_netlist(&cfg).unwrap_netlist();
        assert_eq!(nl.properties.len(), 4);
        assert!(nl.property_checks.iter().all(|c| c.is_none()));
        nl.compile_properties(&svlang::netlist::PropertyOptions::default());
        let done: Vec<bool> = (0..nl.properties.len())
            .map(|i| {
                nl.property_checks.get(i).is_some_and(Option::is_some)
                    || nl.property_liveness.get(i).is_some_and(Option::is_some)
            })
            .collect();
        assert_eq!(done, vec![true, true, false, true]);

        let bad_src = "module cp(input logic a, b);\n a_noclk: assert property (a |-> b);\nendmodule\n";
        let bad_comp = svlang::Compilation::from_source("cp.sv", bad_src);
        match bad_comp.lower_netlist(&cfg) {
            svlang::LowerOutcome::Error(diags) => {
                assert!(diags.iter().any(|d| d.message.contains("leading clock")), "diags={diags:?}");
            }
            other => panic!("expected LowerOutcome::Error for unclocked `a |-> b`, got {other:?}"),
        }
    }
}
