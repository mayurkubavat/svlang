//! Pure-Rust SystemRDL 2.0 and IEEE 1685 IP-XACT XML register-map front end
//! and structural legality validator.
//!
//! # Architecture
//! - `ir`: Canonical register-map IR ([`RdlAddrMap`], [`RdlReg`],
//!   [`RdlField`], [`RdlLineMap`], [`RdlDiag`], [`RdlDiagKind`]) and integer
//!   literal helpers shared by both front ends.
//! - `validate`: Structural legality checks ([`validate_rdl_addrmap`]) and
//!   source-line attribution.
//! - `rdl_parser`: Native SystemRDL 2.0 lexer and recursive-descent parser
//!   ([`parse_system_rdl`], [`parse_system_rdl_with_lines`],
//!   [`parse_system_rdl_all_diags`]).
//! - `ipxact_parser`: Zero-dependency IEEE 1685 IP-XACT XML parser
//!   ([`parse_ipxact_xml`], [`parse_ipxact_xml_with_lines`],
//!   [`parse_ipxact_xml_all_diags`]) lowering into the exact same [`RdlAddrMap`].
//! - `json`: Deterministic RFC 8259 JSON export ([`dump_rdl_json`]).

mod ipxact_parser;
mod ir;
mod json;
mod rdl_parser;
mod validate;

pub use ipxact_parser::{parse_ipxact_xml, parse_ipxact_xml_all_diags, parse_ipxact_xml_with_lines};
pub use ir::{RdlAddrMap, RdlDiag, RdlDiagKind, RdlField, RdlLineMap, RdlReg, RdlRegister};
pub use json::dump_rdl_json;
pub(crate) use json::escape_json_str;
pub use rdl_parser::{parse_system_rdl, parse_system_rdl_all_diags, parse_system_rdl_with_lines};
pub use validate::validate_rdl_addrmap;
