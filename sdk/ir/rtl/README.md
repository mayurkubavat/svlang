# `sv::ir_rtl` — Format-Neutral Word-Level RTL Netlist IR

Word-level SSA RTL netlist representation, elaborator-to-netlist lowering, C++23 concept-based optimization pass pipeline, and deterministic formal/synthesis emitters. Every `ValueNode` in `Netlist::values` is topologically ordered so every operand `ValueId` precedes its consumer, and dense 32-bit strong IDs integrate directly with `sv::SideTable`.

## CMake Target & Dependencies

- **Target:** `sv::ir_rtl` (`sv_ir_rtl`, static library)
- **Public dependencies:** `sv::sema`, `sv::syntax`, `sv::base`
- **Acyclic invariant:** must not depend on `sv::ir_power`, `sv::spine`, `sv::kdb`, `sv::lint`, `sv::refactor`, `sv::plugin`, or `sv::lsp`
- **Public headers (`include/sv/ir_rtl/`):** `netlist.hpp`, `lower.hpp`, `pass_manager.hpp`, `emit.hpp`

## Key Types & Functions (`namespace sv::ir_rtl`)

- **Core IR (`netlist.hpp`):** `ValueId`, `StateId`, `MemId`, `CheckId`, `Edge` (`kPosedge`, `kNegedge`), `ClockSpec`, `AsyncReset`, `NetOp`, `ValueKind` (`kConst`, `kInput`, `kState`, `kOp`, `kMemRead`, `kAnySeq`, `kAnyConst`), `ValueNode`, `State`, `MemWritePort`, `Memory`, `TopPort`, `Netlist` (`VerifyTopology()`)
- **Lowering (`lower.hpp`):** `LowerOptions` (`blast_memories`, `allow_four_state_ops`, `skip_initial_checks`, `isunknown_is_false`, `tristate_checks`, `max_loop_iters`, `run_opt_passes`), `LowerToNetlist(design, options, diags)`
- **Passes (`pass_manager.hpp`):** `PreservedAnalyses`, `IRPass` concept, `ConstantFoldPass`, `BlastMemoriesPass`, `DeadCodeElimPass`, `VerifyTopologyPass`, `PassManager` (`RunPass`, `RunPipeline`, `ExecutedPasses`)
- **Emitters (`emit.hpp`):** `DumpNetlist(nl)`, `EmitBtor2(nl)`, `EmitAigerAscii(nl)`, `EmitYosysJson(nl)`

## Usage

```cpp
#include "sv/ir_rtl/emit.hpp"
#include "sv/ir_rtl/lower.hpp"
#include "sv/ir_rtl/pass_manager.hpp"

auto nl = sv::ir_rtl::LowerToNetlist(elab, {.blast_memories = 64, .run_opt_passes = false});
if (nl.has_value()) {
  sv::ir_rtl::PassManager pm(/*verify_each=*/true);
  (void)pm.RunPipeline(*nl, sv::ir_rtl::ConstantFoldPass{}, sv::ir_rtl::DeadCodeElimPass{},
                       sv::ir_rtl::VerifyTopologyPass{});
  auto btor2 = sv::ir_rtl::EmitBtor2(*nl);
  (void)btor2;
}
```

## Tests

- [`tests/ir_rtl_test.cpp`](../../tests/ir_rtl_test.cpp) (`sv_ir_rtl_test`)
