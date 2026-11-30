# `svlang/c++` — Pure C++23 Shared SystemVerilog Compiler & EDA Spine

Side-by-side C++23 implementation (`-std=c++23 -fno-exceptions -fno-rtti`, zero third-party runtime dependencies across `sv::base`, `sv::syntax`, `sv::sema`, and `sv::ir_rtl`) living alongside the shipping Rust `crates/` workspace on `svlang`'s `main` branch.

## Targets (Tiered Acyclic Spine)

- **`sv::base`** (Stage 0 — live): Contiguous bump-pointer `Arena`, dense 32-bit `StrongId<Tag>`, zero-exception `Result<T>` / `Error` / `SV_TRY` / `SV_CHECK`, `Format`, O(1) epoch-reset `SideTable<Id, Value>`, `Context`, multi-diagnostic engine (human / JSON / SARIF v2.1.0), and planar IEEE 1800-2023 4-state `Logic4`.
- **`sv::syntax`** (Stage 1 — live): `SourceManager`, IEEE 1800-2023 §5 lexical scanner with optional lossless token trivia (`LexOptions::capture_trivia` + `ReconstructSource`), §22 preprocessor (`define`/`include`/`ifdef`/`timescale` + macro expansion stacks), AST, and recursive-descent + Pratt parser (`ParseTokens` / `ParseSourceString`).
- **`sv::sema`** (Stage 1 — live): Compile-time constant & const-function evaluator, packed struct/union/enum layout resolver, `generate` unroller, class specialization & hierarchy elaborator (`Elaborate` → `ElaboratedDesign`).
- **`sv::ir_rtl`** (Stage 2A — live): Format-neutral word-level RTL `Netlist` IR, C++23 concept-based `PassManager` (`ConstantFoldPass`, `BlastMemoriesPass`, `DeadCodeElimPass`, `VerifyTopologyPass`), `LowerToNetlist`, and deterministic emitters (`DumpNetlist`, `EmitBtor2`, `EmitAigerAscii`, `EmitYosysJson`).
- **`svlang-cpp`** (CLI): Standalone parity & inspection driver (`check [--netlist]`, `hier`, `lex --trivia`, `netlist`, `btor2`, `aiger`, `yosys`).

## Build, Test & Install

```bash
cd c++
./scripts/gate.sh                              # format, DAG, dev + header sets, clang-tidy, ASan/UBSan, TSan, release, find_package smoke test
python3 scripts/diff_rust_gate.py              # differential parity gate vs Rust svlang

# Install as a standalone release package:
cmake --preset release
cmake --build --preset release
cmake --install build/release --prefix /usr/local
```

## Consuming via `find_package(svlang CONFIG)`

```cmake
find_package(svlang 0.6 CONFIG REQUIRED)
target_link_libraries(my_tool PRIVATE sv::ir_rtl sv::sema sv::syntax sv::base)
```
