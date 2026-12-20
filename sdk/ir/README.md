# `ir/` — Word-Level RTL Netlist IR & Compiled Knowledge Database

Layer 1/2 intermediate representations and binary persistence for synthesis, formal verification, and simulation handoff. All four libraries compile with `-std=c++23 -fno-exceptions -fno-rtti` and zero third-party dependencies.

## Components

| Directory | CMake Target | Dependencies | Responsibility |
| --- | --- | --- | --- |
| [`rtl/`](rtl/README.md) | `sv::ir_rtl` | `sv::base`, `sv::syntax`, `sv::sema` | Topologically ordered word-level SSA `Netlist`, `LowerToNetlist`, C++23 concept-based `PassManager`, and deterministic emitters (`DumpNetlist`, `EmitBtor2`, `EmitAigerAscii`, `EmitYosysJson`). |
| [`svdb/`](svdb/README.md) | `sv::db` | `sv::base`, `sv::spine`, `sv::ir_rtl`, `sv::ir_power` | Opt-in immutable, content-addressed `.svdb` v2 binary snapshot (`SvdbSnapshot`) storing `DesignGraph` + overlays + RTL/UPF + native `CausalTrace` + out-of-band `SidecarLink` manifests. |
| [`views/`](views/README.md) | `sv::views` | `sv::base`, `sv::spine`, `sv::db` | Hydra 2.0 lazy `MergingViewIndex`, host-agnostic `UiBridge`/`HeadlessUiBridge` with HITL `UiDecision` lifecycle, and DICE-style thread-safe `ArtifactCache`. |
| [`kdb/`](kdb/README.md) | `sv::kdb` | `sv::base`, `sv::ir_rtl`, `sv::ir_power` | Legacy `.svkdb` v1 binary persistence (`KdbSnapshot`), zero-FFI `informal` formal artifact bundles (`EmitInformalBundle`), and BTOR2 counterexample witness parsing + SV replay testbench generation. |

## Verification

```bash
ctest --preset dev -R "sv_(ir_rtl|power_kdb|db|views_dap_wcp)_test" --output-on-failure
```
