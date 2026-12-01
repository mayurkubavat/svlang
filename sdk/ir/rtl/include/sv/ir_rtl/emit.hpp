// =============================================================================
// sv/ir_rtl/emit.hpp — Deterministic Netlist, BTOR2, AIGER & Yosys JSON Emitters
// =============================================================================

#pragma once

#include <string>

#include "sv/base/error.hpp"
#include "sv/ir_rtl/netlist.hpp"

namespace sv::ir_rtl {

/// Emits canonical deterministic text representation (`netlist <top> ... errors 0`).
[[nodiscard]] std::string DumpNetlist(const Netlist& nl);

/// Emits standard word-level BTOR2 (`sort bitvec`, `input`, `state`, `init`, `next`, `bad`, ...).
[[nodiscard]] Result<std::string> EmitBtor2(const Netlist& nl);

/// Emits bit-blasted ASCII AIGER (`aag M I L O A`) for single-clock / combinational netlists.
[[nodiscard]] Result<std::string> EmitAigerAscii(const Netlist& nl);

/// Emits Yosys RTLIL JSON (`creator`, `modules`, `ports`, `cells`, `netnames`).
[[nodiscard]] Result<std::string> EmitYosysJson(const Netlist& nl);

}  // namespace sv::ir_rtl
