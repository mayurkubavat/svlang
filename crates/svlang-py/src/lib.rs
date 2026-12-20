//! Python bindings for `svlang`, shipped on PyPI as `pysvlang`.
//!
//! The exposed Python objects are lightweight handles backed by shared `Arc`
//! state:
//! - `Compilation` (`compilation`) owns the parsed syntax trees and a cached
//!   [`svlang::Locator`], releasing the GIL during parsing, diagnostics,
//!   elaboration, semantic model extraction, and netlist lowering.
//! - `SyntaxTree`, `SyntaxNode`, and `Token` (`syntax`) share that `Arc` plus a
//!   compact index, so tree walks copy nothing.
//! - `Netlist` (`netlist`) and its value/register/memory/check handles inspect
//!   lowered word-level RTL netlists and export Btor2, AIGER 1.9, and Yosys JSON.
//! - `Scope` (`scope`) exposes the elaborated instance and generate hierarchy.
//! - `Design` (`model`) exposes the read-only IEEE 1800 OOP class/package model.
//! - `SourceSpan` and preprocessor metadata types (`prep`) expose resolved spans,
//!   macros, skipped branches, and include edges.

#![warn(missing_docs)]

use pyo3::create_exception;
use pyo3::exceptions::PyException;
use pyo3::prelude::*;

mod compilation;
mod diagnostics;
/// Generated syntax kind, token kind, and netlist operator name lists from `build.rs`.
#[allow(missing_docs)]
mod kinds {
    include!(concat!(env!("OUT_DIR"), "/kinds.rs"));
}
mod model;
mod netlist;
mod prep;
mod scope;
mod syntax;

create_exception!(pysvlang, SvlangError, PyException, "Raised when svlang cannot read or compile its inputs.");
create_exception!(
    pysvlang,
    LowerError,
    SvlangError,
    "Raised when a design cannot be lowered to a netlist. `diagnostics` holds the reasons and \
     `unsupported` is True when the design is legal but uses a construct the netlist does not cover."
);

/// Converts a top-level [`svlang::Error`] into a Python [`SvlangError`].
pub(crate) fn sv_err(e: svlang::Error) -> PyErr {
    SvlangError::new_err(e.to_string())
}

/// Registers the `_pysvlang` native extension module with PyO3.
#[pymodule]
fn _pysvlang(m: &Bound<'_, PyModule>) -> PyResult<()> {
    m.add("__version__", env!("CARGO_PKG_VERSION"))?;
    m.add("SYNTAX_KINDS", kinds::SYNTAX_KINDS.to_vec())?;
    m.add("TOKEN_KINDS", kinds::TOKEN_KINDS.to_vec())?;
    m.add("NET_OPS", kinds::NET_OPS.to_vec())?;
    m.add("VALUE_KINDS", netlist::VALUE_KINDS.to_vec())?;
    m.add("SvlangError", m.py().get_type::<SvlangError>())?;
    m.add("LowerError", m.py().get_type::<LowerError>())?;
    m.add_class::<compilation::Compilation>()?;
    m.add_class::<syntax::SyntaxTree>()?;
    m.add_class::<syntax::SyntaxNode>()?;
    m.add_class::<syntax::Token>()?;
    m.add_class::<syntax::SyntaxError>()?;
    m.add_class::<diagnostics::Diagnostic>()?;
    m.add_class::<diagnostics::Location>()?;
    m.add_class::<prep::SourceSpan>()?;
    m.add_class::<prep::MacroDef>()?;
    m.add_class::<prep::MacroUse>()?;
    m.add_class::<prep::SkippedRange>()?;
    m.add_class::<prep::IncludeEdge>()?;
    m.add_class::<model::Design>()?;
    m.add_class::<model::Package>()?;
    m.add_class::<model::Class>()?;
    m.add_class::<model::Property>()?;
    m.add_class::<model::Method>()?;
    m.add_class::<model::MethodArgument>()?;
    m.add_function(wrap_pyfunction!(model::format_type, m)?)?;
    m.add_function(wrap_pyfunction!(model::format_scoped_call, m)?)?;
    m.add_class::<netlist::Netlist>()?;
    m.add_class::<netlist::NetlistDiagnostic>()?;
    m.add_class::<netlist::Signal>()?;
    m.add_class::<netlist::Value>()?;
    m.add_class::<netlist::Register>()?;
    m.add_class::<netlist::Memory>()?;
    m.add_class::<netlist::MemoryWrite>()?;
    m.add_class::<netlist::Check>()?;
    m.add_class::<netlist::Liveness>()?;
    m.add_class::<scope::Scope>()?;
    m.add_class::<scope::ScopeSignal>()?;
    Ok(())
}
