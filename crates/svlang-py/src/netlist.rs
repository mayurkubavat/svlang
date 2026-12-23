//! Word-level RTL netlist handles and exporters for `pysvlang`.
//!
//! Exposes [`Netlist`] and its graph-inspection handle types ([`Value`],
//! [`Register`], [`Memory`], [`MemoryWrite`], [`Check`], [`Liveness`],
//! [`Signal`], and [`NetlistDiagnostic`]), plus Btor2, AIGER 1.9, and Yosys
//! JSON exporters. Every handle holds an `Arc<svlang::Netlist>` and a compact
//! index so traversing the value DAG copies nothing.

use std::sync::Arc;

use pyo3::exceptions::{PyIndexError, PyKeyError, PyValueError};
use pyo3::prelude::*;
use pyo3::types::{PyBytes, PyDict, PyInt, PyString};

use crate::diagnostics::Location;
use crate::{kinds, SvlangError};

/// The kinds a [`Value`] can have, as `Value.kind` returns them.
pub const VALUE_KINDS: &[&str] = &["Input", "Const", "StateOut", "Op", "MemRead", "Sampled", "Undriven", "ClockEdge"];

/// Why a design could not be lowered to a [`Netlist`].
#[pyclass(frozen, get_all, module = "pysvlang")]
#[derive(Clone)]
pub struct NetlistDiagnostic {
    /// Source file path associated with the diagnostic.
    pub file: String,
    /// 1-based line number (`0` when unknown).
    pub line: u32,
    /// 1-based byte column (`0` when unknown).
    pub column: u32,
    /// Human-readable lowering error or unsupported-construct message.
    pub message: String,
    /// True when the construct is legal SystemVerilog the netlist does not cover.
    pub unsupported: bool,
}

impl From<svlang::NetlistDiag> for NetlistDiagnostic {
    fn from(d: svlang::NetlistDiag) -> Self {
        Self { file: d.file, line: d.loc.line, column: d.loc.column, message: d.message, unsupported: d.unsupported }
    }
}

#[pymethods]
impl NetlistDiagnostic {
    /// Formats the diagnostic as `file:line:column: message`.
    fn __str__(&self) -> String {
        format!("{}:{}:{}: {}", self.file, self.line, self.column, self.message)
    }

    /// Returns a debugging representation of the netlist diagnostic.
    fn __repr__(&self) -> String {
        format!("NetlistDiagnostic({:?})", self.__str__())
    }
}

/// A top-level port or a register summary entry of a [`Netlist`].
#[pyclass(frozen, get_all, module = "pysvlang")]
#[derive(Clone)]
pub struct Signal {
    /// Port name or hierarchical register name.
    pub name: String,
    /// Bit width of the signal.
    pub width: u32,
    /// Whether the signal has signed arithmetic semantics.
    pub signed: bool,
}

#[pymethods]
impl Signal {
    /// Returns a debugging representation of the signal.
    fn __repr__(&self) -> String {
        format!("Signal({:?}, width={}{})", self.name, self.width, if self.signed { ", signed" } else { "" })
    }
}

/// A word-level RTL netlist: a topologically sorted value DAG with primary
/// inputs, outputs, registers and lowered SVA properties.
#[pyclass(frozen, module = "pysvlang")]
pub struct Netlist {
    /// Shared lowered netlist IR.
    inner: Arc<svlang::Netlist>,
}

impl Netlist {
    /// Wraps an owned [`svlang::Netlist`] in a Python [`Netlist`] handle.
    pub(crate) fn from_inner(nl: svlang::Netlist) -> Self {
        Self { inner: Arc::new(nl) }
    }
}

#[pymethods]
impl Netlist {
    /// The top module name.
    #[getter]
    fn top(&self) -> String {
        self.inner.top.clone()
    }

    /// Primary inputs.
    #[getter]
    fn inputs(&self) -> Vec<Signal> {
        self.inner.inputs.iter().map(|p| Signal { name: p.name.clone(), width: p.width, signed: p.signed }).collect()
    }

    /// Primary outputs.
    #[getter]
    fn outputs(&self) -> Vec<Signal> {
        self.inner.outputs.iter().map(|p| Signal { name: p.name.clone(), width: p.width, signed: p.signed }).collect()
    }

    /// Flip-flops and latches.
    #[getter]
    fn states(&self) -> Vec<Signal> {
        self.inner.states.iter().map(|s| Signal { name: s.name.clone(), width: s.width, signed: s.signed }).collect()
    }

    /// Number of nodes in the value DAG.
    #[getter]
    fn num_values(&self) -> usize {
        self.inner.values.len()
    }

    /// The concurrent properties of the design as ``(name, kind, compiled)``:
    /// the full hierarchical name, ``"assert"``, ``"assume"``, ``"cover"`` or
    /// ``"restrict"``, and whether ``compile_properties`` made a check for it.
    #[getter]
    fn properties(&self) -> Vec<(String, &'static str, bool)> {
        let nl = &self.inner;
        nl.properties
            .iter()
            .enumerate()
            .map(|(i, p)| {
                let kind = match p.kind {
                    svlang::PropKind::Assert => "assert",
                    svlang::PropKind::Assume => "assume",
                    svlang::PropKind::Cover => "cover",
                    svlang::PropKind::Restrict => "restrict",
                };
                let name = nl.property_names.get(i).cloned().unwrap_or_default();
                let made = nl.property_checks.get(i).copied().flatten().is_some()
                    || nl.property_liveness.get(i).copied().flatten().is_some();
                (name, kind, made)
            })
            .collect()
    }

    /// The value with index ``id`` (0 to ``num_values - 1``). Raises ``IndexError`` past
    /// the end.
    fn value(&self, id: usize) -> PyResult<Value> {
        if id >= self.inner.values.len() {
            return Err(PyIndexError::new_err(format!(
                "value {id} of a netlist with {} values",
                self.inner.values.len()
            )));
        }
        Ok(Value { nl: self.inner.clone(), id: svlang::netlist::ValueId(id as u32) })
    }

    /// Every value, in order: each one comes after the values it is computed from.
    fn values(&self) -> Vec<Value> {
        (0..self.inner.values.len() as u32)
            .map(|i| Value { nl: self.inner.clone(), id: svlang::netlist::ValueId(i) })
            .collect()
    }

    /// The values with operator ``op`` (one of ``NET_OPS``). Raises ``ValueError`` for a
    /// name that is not an operator.
    fn find_ops(&self, op: &str) -> PyResult<Vec<Value>> {
        if !kinds::NET_OPS.contains(&op) {
            return Err(PyValueError::new_err(format!("unknown operator {op:?} (see pysvlang.NET_OPS)")));
        }
        Ok(self.values().into_iter().filter(|v| v.op().as_deref() == Some(op)).collect())
    }

    /// The value of the top-level input ``name``. Raises ``KeyError`` when there is none.
    fn input(&self, name: &str) -> PyResult<Value> {
        match self.inner.inputs.iter().find(|p| p.name == name) {
            Some(p) => Ok(Value { nl: self.inner.clone(), id: p.value }),
            None => Err(PyKeyError::new_err(format!("no input {name:?}"))),
        }
    }

    /// The value that drives the top-level output ``name``. Raises ``KeyError`` when
    /// there is none.
    fn output(&self, name: &str) -> PyResult<Value> {
        match self.inner.outputs.iter().find(|p| p.name == name) {
            Some(p) => Ok(Value { nl: self.inner.clone(), id: p.value }),
            None => Err(PyKeyError::new_err(format!("no output {name:?}"))),
        }
    }

    /// The value of the named signal ``path`` (``"top.u0.sum"``), when the netlist has it
    /// under that name. Raises ``KeyError`` otherwise.
    fn signal(&self, path: &str) -> PyResult<Value> {
        match self.inner.traces.iter().find(|t| t.name == path) {
            Some(t) => Ok(Value { nl: self.inner.clone(), id: t.value }),
            None => Err(PyKeyError::new_err(format!("no signal {path:?}"))),
        }
    }

    /// The flip-flops and latches, as objects (``states`` gives their names and widths).
    fn registers(&self) -> Vec<Register> {
        (0..self.inner.states.len()).map(|ix| Register { nl: self.inner.clone(), ix }).collect()
    }

    /// The memories that were kept as arrays.
    fn memories(&self) -> Vec<Memory> {
        (0..self.inner.memories.len()).map(|ix| Memory { nl: self.inner.clone(), ix }).collect()
    }

    /// The checks: immediate assertions, assumptions and covers, and the concurrent
    /// properties that ``compile_properties`` compiled.
    fn checks(&self) -> Vec<Check> {
        self.inner
            .checks
            .iter()
            .map(|c| {
                let (clock, edge) = clock_pair(&self.inner, c.clock);
                Check {
                    kind: c.kind.as_str(),
                    label: c.label.clone(),
                    immediate: c.immediate,
                    enable: Value { nl: self.inner.clone(), id: c.enable },
                    expr: Value { nl: self.inner.clone(), id: c.expr },
                    clock,
                    edge,
                    location: netlist_location(&self.inner, c.loc),
                }
            })
            .collect()
    }

    /// The liveness obligations that ``compile_properties`` made.
    fn liveness(&self) -> Vec<Liveness> {
        self.inner
            .liveness
            .iter()
            .map(|l| Liveness {
                label: l.label.clone(),
                assume: l.assume,
                signal: Value { nl: self.inner.clone(), id: l.signal },
                clock: Value { nl: self.inner.clone(), id: l.clock.signal },
                edge: edge_name(l.clock.edge),
                location: netlist_location(&self.inner, l.loc),
            })
            .collect()
    }

    /// The netlist in svlang's readable text form.
    fn dump(&self) -> String {
        self.inner.dump()
    }

    /// The netlist as a Btor2 transition system, for model checkers such as
    /// rIC3, Pono, AVR and BtorMC. Returns ``(text, notes)``; the notes say
    /// what was left out, such as concurrent assertions.
    ///
    /// One step is one clock edge, so the design must have a single clock.
    /// Immediate assertions become ``bad`` lines named by their label and
    /// immediate assumptions become ``constraint`` lines. Raises
    /// ``SvlangError`` when the netlist cannot be modelled exactly.
    ///
    /// With ``trace_outputs``, the model is followed by ``trace_marker`` and
    /// one ``output`` line per named combinational net. ``name_prefix``
    /// prefixes the names of invented inputs and history registers. With
    /// ``covers``, each cover is a ``bad`` line that is reached when the
    /// cover is hit. With ``both_edges``, a design on both edges of its one
    /// clock is written with two model steps per clock cycle, not rejected.
    /// ``clocks`` declares the clocks of a design with several, each as
    /// ``(input, half_period, phase)``: a top-level input, the model steps it
    /// stays at one level, and the steps its wave is moved later.
    #[allow(clippy::too_many_arguments)]
    #[pyo3(signature = (*, trace_outputs = false, trace_marker = None, name_prefix = None, covers = false, both_edges = false, clocks = Vec::new()))]
    fn to_btor2(
        &self,
        py: Python<'_>,
        trace_outputs: bool,
        trace_marker: Option<String>,
        name_prefix: Option<String>,
        covers: bool,
        both_edges: bool,
        clocks: Vec<(String, u32, u32)>,
    ) -> PyResult<(String, Vec<String>)> {
        let mut opts = svlang::btor2::Options::default();
        opts.trace_outputs = trace_outputs;
        opts.covers = covers;
        opts.both_edges = both_edges;
        opts.clocks = clocks
            .into_iter()
            .map(|(input, half_period, phase)| svlang::btor2::Clock { input, half_period, phase })
            .collect();
        if let Some(m) = trace_marker {
            opts.trace_marker = m;
        }
        if let Some(p) = name_prefix {
            opts.name_prefix = p;
        }
        let nl = self.inner.clone();
        let model =
            py.detach(move || svlang::btor2::write(&nl, &opts)).map_err(|e| SvlangError::new_err(e.to_string()))?;
        Ok((model.btor2, model.notes))
    }

    /// The netlist bit-blasted to an and-inverter graph in AIGER 1.9, for
    /// bit-level model checkers and logic tools such as rIC3, ABC and nuXmv.
    /// Returns ``(data, notes)``: ``data`` is ``bytes`` in the binary form
    /// (``.aig``) or, with ``binary=False``, ``str`` in the ASCII form
    /// (``.aag``). Inputs, latches and bad states carry their names in the
    /// symbol table.
    ///
    /// The model is the one ``to_btor2`` writes, with the same ``covers``,
    /// ``both_edges``, ``clocks`` and ``name_prefix`` options: assertions are
    /// bad states and assumptions are constraints.
    /// Memories must be expanded first (``lower_netlist(blast_memories_up_to=N)``).
    /// Raises ``SvlangError`` when the netlist cannot be modelled exactly.
    #[pyo3(signature = (*, binary = true, name_prefix = None, covers = false, both_edges = false, clocks = Vec::new()))]
    fn to_aiger(
        &self,
        py: Python<'_>,
        binary: bool,
        name_prefix: Option<String>,
        covers: bool,
        both_edges: bool,
        clocks: Vec<(String, u32, u32)>,
    ) -> PyResult<(Py<PyAny>, Vec<String>)> {
        let mut opts = svlang::aiger::Options::default();
        opts.covers = covers;
        opts.both_edges = both_edges;
        opts.clocks = clocks
            .into_iter()
            .map(|(input, half_period, phase)| svlang::aiger::Clock { input, half_period, phase })
            .collect();
        if let Some(p) = name_prefix {
            opts.name_prefix = p;
        }
        let nl = self.inner.clone();
        let model =
            py.detach(move || svlang::aiger::lower(&nl, &opts)).map_err(|e| SvlangError::new_err(e.to_string()))?;
        let data = if binary {
            PyBytes::new(py, &model.aig.to_binary()).into_any().unbind()
        } else {
            PyString::new(py, &model.aig.to_ascii()).into_any().unbind()
        };
        Ok((data, model.notes))
    }

    /// The netlist as a Yosys JSON netlist (``yosys -p 'read_json top.json'``),
    /// built from Yosys's word-level cells, for synthesis, equivalence
    /// checking, drawing and SymbiYosys. Returns ``(text, notes)``.
    ///
    /// Registers, latches, asynchronous resets, ``$past``, free values and
    /// checks all have their Yosys cell. ``checks=False`` leaves the
    /// ``$assert``/``$assume``/``$cover`` cells out and ``src_attributes=False``
    /// the source locations. Memories must be expanded first
    /// (``lower_netlist(blast_memories_up_to=N)``). Raises ``SvlangError`` when
    /// something has no exact Yosys form.
    #[pyo3(signature = (*, checks = true, src_attributes = true))]
    fn to_yosys_json(&self, py: Python<'_>, checks: bool, src_attributes: bool) -> PyResult<(String, Vec<String>)> {
        let mut opts = svlang::yosys::Options::default();
        opts.checks = checks;
        opts.src_attributes = src_attributes;
        let nl = self.inner.clone();
        let model =
            py.detach(move || svlang::yosys::write(&nl, &opts)).map_err(|e| SvlangError::new_err(e.to_string()))?;
        Ok((model.json, model.notes))
    }

    /// Returns a debugging representation of the netlist.
    fn __repr__(&self) -> String {
        let n = &self.inner;
        format!(
            "Netlist({:?}, inputs={}, outputs={}, states={}, values={})",
            n.top,
            n.inputs.len(),
            n.outputs.len(),
            n.states.len(),
            n.values.len()
        )
    }
}

/// Formats a constant as a string of `width` bits, most significant first: `0`, `1`, `x`, or `z`.
fn bits_of(c: &svlang::semantic::CVal, width: u32) -> String {
    use svlang::semantic::BitState;
    (0..width)
        .rev()
        .map(|i| match c.bit_state(i) {
            BitState::Zero => '0',
            BitState::One => '1',
            BitState::X => 'x',
            BitState::Z => 'z',
        })
        .collect()
}

/// Validates a constant bit string before base-2 integer conversion.
///
/// Returns `None` for empty (0-width) bit strings or any string containing 4-state `x`/`z` bits.
fn two_state_bits_for_int(bits: &str) -> Option<&str> {
    if bits.is_empty() || bits.contains(['x', 'z']) {
        None
    } else {
        Some(bits)
    }
}

/// Converts a netlist [`svlang::netlist::Edge`] into `"posedge"`, `"negedge"`, or `"edge"`.
fn edge_name(e: svlang::netlist::Edge) -> &'static str {
    match e {
        svlang::netlist::Edge::Posedge => "posedge",
        svlang::netlist::Edge::Negedge => "negedge",
        svlang::netlist::Edge::AnyEdge => "edge",
    }
}

/// Resolves a netlist [`svlang::semantic::Loc`] through `nl.files` into a [`Location`].
fn netlist_location(nl: &svlang::Netlist, loc: svlang::semantic::Loc) -> Option<Location> {
    let file = nl.files.get(loc.file as usize).filter(|f| !f.is_empty())?;
    let (expansion_file, expansion_line) = match loc.expansion {
        Some((f, l)) => (nl.files.get(f as usize).cloned(), Some(l)),
        None => (None, None),
    };
    Some(Location { file: file.clone(), line: loc.line, column: loc.column, expansion_file, expansion_line })
}

/// One node of a netlist's value graph: an input, a constant, a register's output, an
/// operator over other values, a memory read, a sampled-value function or an undriven bit
/// range. A handle: it stays valid for as long as anything refers to it.
#[pyclass(frozen, module = "pysvlang")]
#[derive(Clone)]
pub struct Value {
    /// Shared owning netlist.
    nl: Arc<svlang::Netlist>,
    /// Index of this node in `nl.values`.
    id: svlang::netlist::ValueId,
}

impl Value {
    /// Returns the underlying [`svlang::netlist::ValueNode`].
    fn node(&self) -> &svlang::netlist::ValueNode {
        self.nl.value(self.id)
    }

    /// Creates a handle for another value inside the same netlist.
    fn at(&self, id: svlang::netlist::ValueId) -> Value {
        Value { nl: self.nl.clone(), id }
    }
}

#[pymethods]
impl Value {
    /// The value's index in the netlist (`Netlist.value(id)`). Operands have smaller ids.
    #[getter]
    fn id(&self) -> u32 {
        self.id.0
    }

    /// Bit width of this value.
    #[getter]
    fn width(&self) -> u32 {
        self.node().width
    }

    /// True when this value has signed two's-complement arithmetic semantics.
    #[getter]
    fn signed(&self) -> bool {
        self.node().signed
    }

    /// True when the value can carry x or z.
    #[getter]
    fn four_state(&self) -> bool {
        self.node().four_state
    }

    /// One of ``VALUE_KINDS``: ``"Input"``, ``"Const"``, ``"StateOut"``, ``"Op"``,
    /// ``"MemRead"``, ``"Sampled"`` or ``"Undriven"``.
    #[getter]
    fn kind(&self) -> &'static str {
        use svlang::netlist::ValueKind::*;
        match self.node().kind {
            Input(_) => "Input",
            Const(_) => "Const",
            StateOut(_) => "StateOut",
            Op { .. } => "Op",
            MemRead { .. } => "MemRead",
            Sampled(_) => "Sampled",
            Undriven(_) => "Undriven",
            ClockEdge(_) => "ClockEdge",
        }
    }

    /// For kind ``"Op"``: the operator, one of ``NET_OPS`` (``"Add"``, ``"Mux"``,
    /// ``"Slice"``, ...). For kind ``"Sampled"``: the function (``"Past"``, ``"Rose"``, ...).
    /// ``None`` otherwise.
    #[getter]
    fn op(&self) -> Option<String> {
        let name = |d: String| d.chars().take_while(|c| c.is_ascii_alphanumeric()).collect::<String>();
        match &self.node().kind {
            svlang::netlist::ValueKind::Op { op, .. } => Some(name(format!("{op:?}"))),
            svlang::netlist::ValueKind::Sampled(i) => Some(name(format!("{:?}", self.nl.sampled[*i].kind))),
            _ => None,
        }
    }

    /// The numbers an operator carries beside its operands: ``{"hi": 7, "lo": 4}`` for
    /// ``"Slice"``, ``{"width": 8}`` for ``"ZeroExt"`` and ``"SignExt"``, ``{"depth": 2}``
    /// for a sampled-value function, ``{"rhs": "1x0"}`` (a bit string) for a wildcard
    /// equality. Empty for the others.
    fn op_params<'py>(&self, py: Python<'py>) -> PyResult<Bound<'py, PyDict>> {
        use svlang::netlist::{NetOp, ValueKind};
        let d = PyDict::new(py);
        match &self.node().kind {
            ValueKind::Op { op, .. } => match op {
                NetOp::Slice { hi, lo } => {
                    d.set_item("hi", hi)?;
                    d.set_item("lo", lo)?;
                }
                NetOp::ZeroExt { width } | NetOp::SignExt { width } => d.set_item("width", width)?,
                NetOp::CastFourState { four_state } => d.set_item("four_state", four_state)?,
                NetOp::WildEq { rhs } | NetOp::WildNeq { rhs } => d.set_item("rhs", bits_of(rhs, rhs.w))?,
                _ => {}
            },
            ValueKind::Sampled(i) => d.set_item("depth", self.nl.sampled[*i].depth)?,
            _ => {}
        }
        Ok(d)
    }

    /// The values this one is computed from, in the operator's order: an operator's
    /// operands, a memory read's address, a sampled-value function's argument (and its
    /// gate, when it has one). Empty for the other kinds.
    fn operands(&self) -> Vec<Value> {
        use svlang::netlist::ValueKind;
        match &self.node().kind {
            ValueKind::Op { args, .. } => args.iter().map(|a| self.at(*a)).collect(),
            ValueKind::MemRead { addr, .. } => vec![self.at(*addr)],
            ValueKind::Sampled(i) => {
                let s = &self.nl.sampled[*i];
                std::iter::once(s.expr).chain(s.gate).map(|v| self.at(v)).collect()
            }
            ValueKind::ClockEdge(c) => std::iter::once(c.signal).chain(c.iff).map(|v| self.at(v)).collect(),
            _ => Vec::new(),
        }
    }

    /// The signal's hierarchical name, when the value is one (``"top.u0.sum"``).
    #[getter]
    fn name(&self) -> Option<String> {
        match &self.node().kind {
            svlang::netlist::ValueKind::Input(i) => Some(format!("{}.{}", self.nl.top, self.nl.inputs[*i].name)),
            _ => self.node().name.clone(),
        }
    }

    /// For kind ``"Const"``: the constant as a string of ``width`` bits, most significant
    /// first, each ``0``, ``1``, ``x`` or ``z``. ``None`` otherwise.
    #[getter]
    fn bits(&self) -> Option<String> {
        match &self.node().kind {
            svlang::netlist::ValueKind::Const(c) => Some(bits_of(c, self.node().width)),
            _ => None,
        }
    }

    /// For kind ``"Const"`` with non-zero width and no x or z bit: the constant as an
    /// unsigned integer. ``None`` otherwise.
    #[getter]
    fn int(&self, py: Python<'_>) -> PyResult<Option<Py<PyAny>>> {
        let Some(bits) = self.bits() else { return Ok(None) };
        let Some(clean) = two_state_bits_for_int(&bits) else { return Ok(None) };
        // Any width: let Python read the bits.
        let int = py.get_type::<PyInt>().call1((clean, 2))?;
        Ok(Some(int.unbind()))
    }

    /// For kind ``"StateOut"``: the register or latch this is the output of.
    #[getter]
    fn register(&self) -> Option<Register> {
        match self.node().kind {
            svlang::netlist::ValueKind::StateOut(s) => Some(Register { nl: self.nl.clone(), ix: s.0 as usize }),
            _ => None,
        }
    }

    /// For kind ``"MemRead"``: the memory that is read.
    #[getter]
    fn memory(&self) -> Option<Memory> {
        match self.node().kind {
            svlang::netlist::ValueKind::MemRead { mem, .. } => Some(Memory { nl: self.nl.clone(), ix: mem.0 as usize }),
            _ => None,
        }
    }

    /// Where the value comes from in the source, when known.
    #[getter]
    fn location(&self) -> Option<Location> {
        netlist_location(&self.nl, self.node().loc)
    }

    /// Handle identity comparison within the same netlist.
    fn __eq__(&self, other: &Self) -> bool {
        Arc::ptr_eq(&self.nl, &other.nl) && self.id == other.id
    }

    /// Hash consistent with [`Value::__eq__`].
    fn __hash__(&self) -> u64 {
        (Arc::as_ptr(&self.nl) as u64) ^ ((self.id.0 as u64) << 3)
    }

    /// Returns a debugging representation of the value node.
    fn __repr__(&self) -> String {
        let what = match (self.op(), self.name()) {
            (Some(op), _) => op,
            (None, Some(name)) => format!("{} {name:?}", self.kind()),
            (None, None) => self.kind().to_string(),
        };
        format!("Value(v{}, {what}, width={})", self.id.0, self.node().width)
    }
}

/// Converts an optional [`svlang::netlist::ClockSpec`] into `(Option<Value>, Option<&'static str>)`.
fn clock_pair(
    nl: &Arc<svlang::Netlist>,
    c: Option<svlang::netlist::ClockSpec>,
) -> (Option<Value>, Option<&'static str>) {
    match c {
        Some(c) => (Some(Value { nl: nl.clone(), id: c.signal }), Some(edge_name(c.edge))),
        None => (None, None),
    }
}

/// A flip-flop or a latch of a netlist. A handle, like [`Value`].
#[pyclass(frozen, module = "pysvlang")]
#[derive(Clone)]
pub struct Register {
    /// Shared owning netlist.
    nl: Arc<svlang::Netlist>,
    /// Index into `nl.states`.
    ix: usize,
}

impl Register {
    /// Returns the underlying [`svlang::netlist::State`].
    fn state(&self) -> &svlang::netlist::State {
        &self.nl.states[self.ix]
    }

    /// Creates a [`Value`] handle inside the same netlist.
    fn at(&self, id: svlang::netlist::ValueId) -> Value {
        Value { nl: self.nl.clone(), id }
    }
}

#[pymethods]
impl Register {
    /// The hierarchical name (``"top.q"``, or ``"top.q[3:0]"`` for part of a signal).
    #[getter]
    fn name(&self) -> String {
        self.state().name.clone()
    }

    /// Bit width of the register or latch.
    #[getter]
    fn width(&self) -> u32 {
        self.state().width
    }

    /// True when the register or latch has signed two's-complement arithmetic semantics.
    #[getter]
    fn signed(&self) -> bool {
        self.state().signed
    }

    /// True for a latch: it has ``latch_enable`` and no clock.
    #[getter]
    fn is_latch(&self) -> bool {
        self.state().latch_enable.is_some()
    }

    /// The clock signal of a flip-flop (``None`` for a latch).
    #[getter]
    fn clock(&self) -> Option<Value> {
        clock_pair(&self.nl, self.state().clock).0
    }

    /// ``"posedge"`` or ``"negedge"`` (``None`` for a latch).
    #[getter]
    fn edge(&self) -> Option<&'static str> {
        clock_pair(&self.nl, self.state().clock).1
    }

    /// The asynchronous reset as ``(signal, active_high, value)``, when there is one:
    /// while ``signal`` is at its active level the register holds ``value``.
    #[getter]
    fn async_reset(&self) -> Option<(Value, bool, Value)> {
        self.state().async_reset.map(|r| (self.at(r.signal), r.active_high, self.at(r.value)))
    }

    /// For a latch: the value that is 1 while the latch is open.
    #[getter]
    fn latch_enable(&self) -> Option<Value> {
        self.state().latch_enable.map(|v| self.at(v))
    }

    /// The initial value as a string of bits (see ``Value.bits``), when the design gives one.
    #[getter]
    fn init(&self) -> Option<String> {
        self.state().init.as_ref().map(|c| bits_of(c, self.state().width))
    }

    /// The value the register takes at its clock edge (a latch: while it is open).
    #[getter]
    fn next(&self) -> Value {
        self.at(self.state().next)
    }

    /// The register's own value, as the logic that reads it sees it.
    #[getter]
    fn out(&self) -> Value {
        self.at(self.state().out)
    }

    /// Source location of the sequential block driving this register or latch, when known.
    #[getter]
    fn location(&self) -> Option<Location> {
        netlist_location(&self.nl, self.state().loc)
    }

    /// Handle identity comparison within the same netlist.
    fn __eq__(&self, other: &Self) -> bool {
        Arc::ptr_eq(&self.nl, &other.nl) && self.ix == other.ix
    }

    /// Hash consistent with [`Register::__eq__`].
    fn __hash__(&self) -> u64 {
        (Arc::as_ptr(&self.nl) as u64) ^ ((self.ix as u64) << 3) ^ 1
    }

    /// Returns a debugging representation of the register or latch.
    fn __repr__(&self) -> String {
        let kind = if self.is_latch() { "latch" } else { "register" };
        format!("Register({:?}, width={}, {kind})", self.state().name, self.state().width)
    }
}

/// One write port of a [`Memory`].
#[pyclass(frozen, get_all, module = "pysvlang")]
#[derive(Clone)]
pub struct MemoryWrite {
    /// The clock of the write (``None`` for an unclocked one).
    pub clock: Option<Value>,
    /// Clock edge polarity: ``"posedge"`` or ``"negedge"`` (``None`` when unclocked).
    pub edge: Option<&'static str>,
    /// The word that is written, counted from 0 at the memory's lowest index.
    pub addr: Value,
    /// Value written into the addressed memory word.
    pub data: Value,
    /// 1-bit write enable value (`1` when the write happens).
    pub enable: Value,
}

#[pymethods]
impl MemoryWrite {
    /// Returns a debugging representation of the memory write port.
    fn __repr__(&self) -> String {
        format!("MemoryWrite(addr=v{}, data=v{}, enable=v{})", self.addr.id.0, self.data.id.0, self.enable.id.0)
    }
}

/// A memory of a netlist: an unpacked array that was kept as an array (see
/// ``lower_netlist(blast_memories_up_to=N)``). A handle, like [`Value`].
#[pyclass(frozen, module = "pysvlang")]
#[derive(Clone)]
pub struct Memory {
    /// Shared owning netlist.
    nl: Arc<svlang::Netlist>,
    /// Index into `nl.memories`.
    ix: usize,
}

impl Memory {
    /// Returns the underlying [`svlang::netlist::Memory`].
    fn mem(&self) -> &svlang::netlist::Memory {
        &self.nl.memories[self.ix]
    }
}

#[pymethods]
impl Memory {
    /// Hierarchical name of the memory array (for example, ``"top.mem"``).
    #[getter]
    fn name(&self) -> String {
        self.mem().name.clone()
    }

    /// Bits in a word.
    #[getter]
    fn width(&self) -> u32 {
        self.mem().width
    }

    /// Number of words in the memory.
    #[getter]
    fn depth(&self) -> u32 {
        self.mem().depth
    }

    /// The lowest index the array is declared with: word 0 of the memory.
    #[getter]
    fn low_index(&self) -> i64 {
        self.mem().lo_idx as i64
    }

    /// True when each word has signed two's-complement arithmetic semantics.
    #[getter]
    fn signed(&self) -> bool {
        self.mem().signed
    }

    /// The words with an initial value, as ``(word, bits)`` (see ``Value.bits``).
    fn init(&self) -> Vec<(u32, String)> {
        self.mem().init.iter().map(|(i, c)| (*i, bits_of(c, self.mem().width))).collect()
    }

    /// The write ports, in the order of the source: a later one wins over an earlier one
    /// that writes the same word at the same edge.
    fn writes(&self) -> Vec<MemoryWrite> {
        let at = |id| Value { nl: self.nl.clone(), id };
        self.mem()
            .writes
            .iter()
            .map(|w| {
                let (clock, edge) = clock_pair(&self.nl, w.clock);
                MemoryWrite { clock, edge, addr: at(w.addr), data: at(w.data), enable: at(w.enable) }
            })
            .collect()
    }

    /// Handle identity comparison within the same netlist.
    fn __eq__(&self, other: &Self) -> bool {
        Arc::ptr_eq(&self.nl, &other.nl) && self.ix == other.ix
    }

    /// Hash consistent with [`Memory::__eq__`].
    fn __hash__(&self) -> u64 {
        (Arc::as_ptr(&self.nl) as u64) ^ ((self.ix as u64) << 3) ^ 2
    }

    /// Returns a debugging representation of the memory.
    fn __repr__(&self) -> String {
        format!("Memory({:?}, width={}, depth={})", self.mem().name, self.mem().width, self.mem().depth)
    }
}

/// A check of a netlist: an immediate ``assert``, ``assume`` or ``cover``, or a concurrent
/// property that ``compile_properties`` compiled. For an assertion or an assumption,
/// ``expr`` has to hold whenever ``enable`` does; a cover is hit when both hold.
#[pyclass(frozen, get_all, module = "pysvlang")]
#[derive(Clone)]
pub struct Check {
    /// Check kind: ``"assert"``, ``"assume"`` or ``"cover"``.
    pub kind: &'static str,
    /// The statement's label, or a compiled property's full hierarchical name.
    pub label: Option<String>,
    /// False for a check compiled from a concurrent property.
    pub immediate: bool,
    /// 1-bit guard value indicating when the check is active.
    pub enable: Value,
    /// 1-bit checked predicate value.
    pub expr: Value,
    /// The clock the check is made at (``None``: in every step).
    pub clock: Option<Value>,
    /// Clock edge polarity: ``"posedge"`` or ``"negedge"`` (``None`` when unclocked).
    pub edge: Option<&'static str>,
    /// Source location of the assertion, assumption, or cover statement, when known.
    pub location: Option<Location>,
}

#[pymethods]
impl Check {
    /// Returns a debugging representation of the check.
    fn __repr__(&self) -> String {
        format!("Check({}, {:?})", self.kind, self.label.as_deref().unwrap_or(""))
    }
}

/// A liveness obligation of a netlist, from a property such as
/// ``req |-> s_eventually gnt``. For an assertion, a trace on which ``signal`` is 1 again
/// and again for ever is a counterexample; for an assumption (``assume`` is True), only
/// such traces count.
#[pyclass(frozen, get_all, module = "pysvlang")]
#[derive(Clone)]
pub struct Liveness {
    /// Hierarchical property label, or `None` if unlabeled.
    pub label: Option<String>,
    /// True for a fairness assumption; false for a liveness assertion obligation.
    pub assume: bool,
    /// 1-bit Büchi acceptance signal sampled at `clock` / `edge`.
    pub signal: Value,
    /// 1-bit clock value governing the liveness obligation.
    pub clock: Value,
    /// Clock edge polarity: ``"posedge"`` or ``"negedge"``.
    pub edge: &'static str,
    /// Source location of the originating concurrent property, when known.
    pub location: Option<Location>,
}

#[pymethods]
impl Liveness {
    /// Returns a debugging representation of the liveness obligation.
    fn __repr__(&self) -> String {
        let kind = if self.assume { "assume" } else { "assert" };
        format!("Liveness({kind}, {:?})", self.label.as_deref().unwrap_or(""))
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn netlist_states_preserves_signedness() {
        let src = "\
module signed_regs(
  input  logic              clk,
  input  logic signed [7:0] d_s,
  input  logic        [7:0] d_u,
  output logic signed [7:0] q_s,
  output logic        [7:0] q_u
);
  always_ff @(posedge clk) begin
    q_s <= d_s;
    q_u <= d_u;
  end
endmodule
";
        let comp = svlang::Compilation::from_source("signed_regs.sv", src);
        let svlang::LowerOutcome::Lowered(inner) = comp.lower_netlist(&svlang::LowerConfig::default()) else {
            panic!("expected signed_regs to lower cleanly");
        };
        let nl = Netlist::from_inner(inner);
        let states = nl.states();
        let regs = nl.registers();
        assert_eq!(states.len(), 2);
        assert_eq!(regs.len(), 2);

        let q_s = states.iter().find(|s| s.name == "signed_regs.q_s").expect("q_s state");
        let q_u = states.iter().find(|s| s.name == "signed_regs.q_u").expect("q_u state");
        assert!(q_s.signed, "signed register must report signed=true in Netlist.states");
        assert!(!q_u.signed, "unsigned register must report signed=false in Netlist.states");

        for (state, reg) in states.iter().zip(regs.iter()) {
            assert_eq!(state.name, reg.name());
            assert_eq!(state.width, reg.width());
            assert_eq!(state.signed, reg.signed());
        }
    }

    #[test]
    fn zero_width_const_guard_returns_none_without_error() {
        assert_eq!(two_state_bits_for_int(""), None);
        assert_eq!(two_state_bits_for_int("1x0"), None);
        assert_eq!(two_state_bits_for_int("1z0"), None);
        assert_eq!(two_state_bits_for_int("0101"), Some("0101"));

        // Build a minimal netlist containing a synthetic 0-width Const node and verify
        // `Value::bits()` and `Value::int()` handle it without raising `ValueError`.
        let comp = svlang::Compilation::from_source(
            "m.sv",
            "module m(input logic a, output logic y); assign y = a; endmodule\n",
        );
        let svlang::LowerOutcome::Lowered(mut inner) = comp.lower_netlist(&svlang::LowerConfig::default()) else {
            panic!("expected trivial module to lower");
        };
        let zero_id = svlang::netlist::ValueId(inner.values.len() as u32);
        inner.values.push(svlang::netlist::ValueNode {
            id: zero_id,
            width: 0,
            signed: false,
            four_state: false,
            kind: svlang::netlist::ValueKind::Const(svlang::semantic::CVal::new(0, false, 0i64)),
            name: None,
            loc: svlang::Loc::default(),
        });
        let val = Value { nl: Arc::new(inner), id: zero_id };
        assert_eq!(val.bits().as_deref(), Some(""));
        assert_eq!(val.bits().as_deref().and_then(two_state_bits_for_int), None);

        Python::initialize();
        Python::attach(|py| {
            let parsed = val.int(py).expect("0-width Const must not raise ValueError");
            assert!(parsed.is_none());
        });
    }
}
