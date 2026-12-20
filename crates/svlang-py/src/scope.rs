//! Elaborated hierarchy scopes and signal declarations for `pysvlang`.
//!
//! Exposes [`Scope`] (module instances, interface instances, and generate
//! blocks) and [`ScopeSignal`] (ports, variables, nets, parameters, and
//! genvars declared within a scope).

use pyo3::prelude::*;

/// A signal, port, parameter, or genvar declared inside a [`Scope`].
#[pyclass(frozen, get_all, module = "pysvlang")]
#[derive(Clone)]
pub struct ScopeSignal {
    /// Unqualified declaration name within the enclosing scope.
    pub name: String,
    /// Full hierarchical path (for example, `"top.u0.q"`).
    pub path: String,
    /// Bit width (`0` for a memory or anything that is not a bit vector).
    pub width: u32,
    /// Whether the signal has signed arithmetic semantics.
    pub signed: bool,
    /// Declaration kind: `"port"`, `"var"`, `"net"`, `"param"`, or `"genvar"`.
    pub kind: &'static str,
    /// Port direction (`"input"`, `"output"`, `"inout"`, or `"ref"`), or `None` for non-ports.
    pub direction: Option<String>,
}

#[pymethods]
impl ScopeSignal {
    /// Returns a debugging representation of the scope signal.
    fn __repr__(&self) -> String {
        format!("ScopeSignal({:?}, {}, width={})", self.path, self.kind, self.width)
    }
}

/// One scope of the elaborated design: a module or interface instance, or a
/// generate block, with its declared signals and child scopes.
#[pyclass(frozen, get_all, module = "pysvlang")]
#[derive(Clone)]
pub struct Scope {
    /// Full hierarchical path (for example, `"top"` or `"top.g[0].u0"`).
    pub path: String,
    /// The scope's own instance or block name (for example, `"u0"`).
    pub name: String,
    /// Instantiated module or interface name, or `"$generate"` for a generate block.
    pub module: String,
    /// Signals, ports, parameters, and genvars declared directly in this scope.
    pub signals: Vec<ScopeSignal>,
    /// Direct child scopes nested inside this scope.
    pub children: Vec<Scope>,
}

impl Scope {
    /// Builds a Python [`Scope`] tree from an elaborated [`svlang::ScopeNode`].
    pub(crate) fn of(n: &svlang::ScopeNode) -> Scope {
        Scope {
            path: n.path.clone(),
            name: n.name.clone(),
            module: n.module.clone(),
            signals: n
                .signals
                .iter()
                .map(|s| ScopeSignal {
                    name: s.name.clone(),
                    path: s.path.clone(),
                    width: s.width,
                    signed: s.signed,
                    kind: s.kind,
                    direction: s.dir.map(|d| d.as_str().to_string()),
                })
                .collect(),
            children: n.children.iter().map(Scope::of).collect(),
        }
    }
}

#[pymethods]
impl Scope {
    /// This scope and every scope below it, in depth-first preorder.
    fn walk(&self) -> Vec<Scope> {
        let mut out = vec![self.clone()];
        for c in &self.children {
            out.extend(c.walk());
        }
        out
    }

    /// Returns a debugging representation of the scope.
    fn __repr__(&self) -> String {
        format!(
            "Scope({:?}, {}, signals={}, children={})",
            self.path,
            self.module,
            self.signals.len(),
            self.children.len()
        )
    }
}
