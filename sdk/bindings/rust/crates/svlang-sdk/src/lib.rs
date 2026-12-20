//! Safe, zero-dependency Rust bindings over the frozen `svlang-sdk` C11 ABI v1.2.
//!
//! Organized into cohesive submodules and re-exported at the crate root:
//! - `error`: [`SdkError`] and [`Result`]
//! - `host`: incremental VFS [`Host`] (include dirs, defines, `-f`/`-F` filelists),
//!   immutable cancellable [`Snapshot`]s, [`Durability`], and [`analysis_flags`]
//! - `graph`: multi-domain [`Graph`] (SystemVerilog + RTL netlist + IEEE 1801 UPF/CPF +
//!   SDC + SystemRDL 2.0 / IEEE 1685 IP-XACT + IEEE 1666 SystemC), borrowed plugin
//!   [`GraphView`], overlays, fan-in cones, power crossings, validation, and
//!   [`inspect_svdb_json`]
//! - `change`: macro-aware transactional [`AtomicChange`]
//! - `registry`: microkernel plugin [`Registry`], C11 ABI v1 [`PluginDescriptor`], and
//!   [`capabilities`]
//! - `arrow`: zero-copy Apache Arrow C Data Interface [`ArrowEntityTable`] and
//!   [`ArrowEntityRow`]

#![warn(missing_docs)]

pub use svlang_sdk_sys as sys;

mod arrow;
mod change;
mod error;
mod graph;
mod host;
mod registry;

pub use arrow::{ArrowEntityRow, ArrowEntityTable};
pub use change::AtomicChange;
pub use error::{Result, SdkError};
pub use graph::{inspect_svdb_json, Graph, GraphView};
pub use host::{analysis_flags, Durability, Host, Snapshot};
pub use registry::{capabilities, PluginDescriptor, Registry};

/// Returns the runtime `(major, minor)` version of the linked `libsvlang_sdk_c` C ABI.
pub fn abi_version() -> (u32, u32) {
    let mut major = 0u32;
    let mut minor = 0u32;
    // SAFETY: `major` and `minor` are valid, initialized, non-overlapping stack pointers.
    unsafe { sys::svsdk_abi_version(&mut major, &mut minor) };
    (major, minor)
}
