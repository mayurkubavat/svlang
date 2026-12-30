//! The plain data types the svlang semantic passes share, with no pass of
//! their own: [`elab_ir`] is the elaborated design ([`ElaboratedDesign`],
//! its [`Instance`]s, [`Symbol`]s, [`RtlType`]s and [`ScopeNode`] tree),
//! [`cval`] the four-state constant value [`CVal`] with its IEEE 1800
//! operators, [`loc`] source positions ([`Loc`], [`Locator`]) and
//! [`type_info`] the declared type of a name ([`TypeInfo`]).
//!
//! `sv-semantic` fills these in and re-exports every item at its old path
//! (`sv_semantic::elab_ir`, `sv_semantic::CVal`, `sv_semantic::Loc`,
//! `sv_semantic::Locator`, `sv_semantic::oracle::TypeInfo`).

#![warn(missing_docs)]

use sv_bigint as bigint;
use sv_fxhash as fx;

pub mod cval;
pub mod elab_ir;
pub mod loc;
mod pkg_bounds;
pub mod type_info;

pub use cval::{BitState, CVal};
pub use elab_ir::{
    ArrayPortMode, ArrayPortSlice, ChargeStrength, DriveStrength, DriveStrengthPair, ElabItem, ElabItemKind,
    ElaboratedDesign, FieldDefault, GateInstInfo, GateKind, Instance, InstanceId, NetAliasInfo, PackageScope,
    PackedField, PortBinding, PortConn, PortDir, PulseStyleInfo, PulseStyleKind, RtlType, ScopeNode, ScopeSignal,
    SpecifyBlockInfo, SpecifyEdge, SpecifyPathInfo, SpecifyPathKind, SpecparamInfo, Symbol, SymbolId, SymbolKind,
    Timescale, TimingCheckInfo, TimingCheckKind, UdpDef, UdpInputSym, UdpOutSym, UdpRow,
};
pub use loc::{Loc, Locator, SourceSpan};
pub use type_info::TypeInfo;
