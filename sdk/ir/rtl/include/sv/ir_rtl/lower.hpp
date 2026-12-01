// =============================================================================
// sv/ir_rtl/lower.hpp — ElaboratedDesign -> Word-Level `sv::ir_rtl::Netlist`
// =============================================================================

#pragma once

#include <cstdint>

#include "sv/base/diagnostic.hpp"
#include "sv/base/error.hpp"
#include "sv/ir_rtl/netlist.hpp"
#include "sv/sema/elab.hpp"

namespace sv::ir_rtl {

/// Configuration flags for RTL netlist lowering (mirrors Rust `svlang check --netlist`).
struct LowerOptions {
  uint32_t blast_memories = 0;        ///< When > 0, blast memories with depth <= limit to FFs.
  bool allow_four_state_ops = false;  ///< Allow `===`/`!==`/`==?`/`!=?` on 4-state nets.
  bool skip_initial_checks = false;   ///< Skip immediate assertions inside `initial` blocks.
  bool isunknown_is_false = false;    ///< Lower `$isunknown(x)` as `1'b0` in 2-state formal mode.
  bool tristate_checks = false;       ///< Emit `_tri_contention` assertions on tri-state nets.
  uint32_t max_loop_iters = 4096;     ///< Unroll cap for static procedural `for` loops.
  bool run_opt_passes = true;         ///< Run `ConstantFoldPass` + `DeadCodeElimPass`.
};

/// Lowers the root instance of an `ElaboratedDesign` into a verified word-level `Netlist`.
[[nodiscard]] Result<Netlist> LowerToNetlist(const sema::ElaboratedDesign& design,
                                             const LowerOptions& options = {},
                                             DiagnosticBag* diags = nullptr);

}  // namespace sv::ir_rtl
