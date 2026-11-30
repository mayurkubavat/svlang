# `svlang/c++` — Pure C++23 Shared SystemVerilog Compiler & EDA Spine

Side-by-side C++23 implementation (`-std=c++23 -fno-exceptions -fno-rtti`, zero third-party runtime dependencies across `sv::base`, `sv::syntax`, and `sv::sema`) living alongside the shipping Rust `crates/` workspace on `svlang`'s `main` branch.

## Targets (Tiered Acyclic Spine)

- **`sv::base`** (Stage 0 — live): Contiguous bump-pointer `Arena`, dense 32-bit `StrongId<Tag>`, zero-exception `Result<T>` / `Error` / `SV_TRY` / `SV_CHECK`, `Format`, O(1) epoch-reset `SideTable<Id, Value>`, `Context`, multi-diagnostic engine (human / JSON / SARIF v2.1.0), and planar IEEE 1800-2023 4-state `Logic4`.
- **`sv::syntax`** (Stage 1 — live): `SourceManager`, IEEE 1800-2023 §5 lexical scanner with optional lossless token trivia (`LexOptions::capture_trivia` + `ReconstructSource`), §22 preprocessor (`define`/`include`/`ifdef`/`timescale` + macro expansion stacks), AST, and recursive-descent + Pratt parser (`ParseTokens` / `ParseSourceString`).
- **`sv::sema`** (Stage 1 — live): Compile-time constant evaluator, constant-function evaluator, packed struct/union/enum layout resolver, `generate` unroller, class specialization & hierarchy elaborator (`Elaborate` → `ElaboratedDesign`).
- **`svlang-cpp`** (CLI): Lightweight parity & inspection driver (`check`, `hier`, `lex --trivia`).

## Build, Test & Install

```bash
cd c++
./scripts/gate.sh                              # format, DAG, dev + header sets, clang-tidy, ASan/UBSan, TSan, release, find_package smoke test

# Install as a standalone release package:
cmake --preset release
cmake --build --preset release
cmake --install build/release --prefix /usr/local
```

## Consuming via `find_package(svlang CONFIG)`

```cmake
find_package(svlang 0.6 CONFIG REQUIRED)
target_link_libraries(my_tool PRIVATE sv::sema sv::syntax sv::base)
```
