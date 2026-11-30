# `svlang/c++` — Pure C++23 Side-by-Side Shared EDA Spine

`svlang/c++` is the pure-C++23 (`-std=c++23 -fno-exceptions -fno-rtti`, **zero third-party runtime dependencies**) shared SystemVerilog compiler & EDA spine living side-by-side with the Rust `crates/` workspace on `main`, packaged and consumed via **`find_package(svlang 0.6 CONFIG REQUIRED)`**.

## Exported CMake Libraries (`find_package(svlang 0.6 CONFIG REQUIRED)`)
Strict acyclic DAG enforced by `c++/scripts/gate.sh` and `CMAKE_VERIFY_INTERFACE_HEADER_SETS=ON`:

1. **`sv::base`** (`libs/sv_base/`): Strongly-typed IDs, `Result<T>`/`Error`, `Arena`, O(1) epoch-reset `SideTable`, `Context`, `Logic4` arbitrary-width 4-state bit-vectors, `sv::Format`, and zero-dependency RFC 8259 JSON/SARIF diagnostics.
2. **`sv::syntax`** (`libs/sv_syntax/`): `SourceManager`, IEEE §5 `Lexer` with optional lossless token trivia (`LexOptions::capture_trivia` + `ReconstructSource`), §22 `Preprocessor`, AST, and recursive-descent + Pratt `Parser`.
3. **`sv::sema`** (`libs/sv_sema/`): Constant evaluator, const-function evaluator, packed struct/union/enum layout resolver, `generate` unroller, class specialization & hierarchy elaborator (`Elaborate`).
4. **`sv::ir_rtl`** (`libs/sv_ir_rtl/`): Word-level SSA `Netlist`, C++23 concept-based `PassManager` (`ConstantFoldPass`, `BlastMemoriesPass`, `DeadCodeElimPass`, `VerifyTopologyPass`), `LowerToNetlist` (57/57 `netlist_gate.py`), and deterministic `DumpNetlist` / `EmitBtor2` / `EmitAigerAscii` / `EmitYosysJson`.
5. **`sv::ir_power`** (`libs/sv_ir_power/`): IEEE 1801-2024 (UPF 3.1) parser, `PowerIntent` IR, static LP checker (`LP-DOM-001/002`, `LP-SW-001`, `LP-ISO-001/002`, `LP-RET-001`), and deterministic JSON exporter.
6. **`sv::kdb`** (`libs/sv_kdb/`): FNV-1a 64-bit checksummed `.svkdb` v1 binary persistence, zero-FFI `informal` compiled formal bundle emitter (`design.{btor2,aag,svkdb}`, `power_intent.json`, `manifest.json`), and BTOR2 counterexample witness parser + deterministic `sv++` replay testbench generator.
7. **`sv::lint`** (`libs/sv_lint/`): Thread-safe per-session static linter (`DOM-GRP-NNN` taxonomy, prefix wildcard selectors, inline & scoped block waivers, safe `--fix` text-edit engine, and Wave-1 native C++23 rule pack).
8. **`sv::lsp`** (`libs/sv_lsp/`): Zero-dependency LSP 3.17 JSON-RPC 2.0 server (`initialize`, `didOpen`/`didChange`/`didClose`, live `publishDiagnostics`, `documentSymbol`, `definition`, `hover`, `codeAction` quick-fixes, and `svlang/status`).

## CLI (`svlang-cpp`)
```bash
svlang-cpp check [--netlist] [--blast-memories N] [--allow-four-state-ops] [--tristate-checks] <files...>
svlang-cpp hier|lex [--trivia]|netlist|btor2|aiger|yosys <files...>
svlang-cpp upf-check <file.upf>
svlang-cpp kdb-save <file.sv> -o design.svkdb [--upf file.upf]
svlang-cpp kdb-info design.svkdb
svlang-cpp formal-bundle <file.sv> -o bundle_dir [--upf file.upf]
svlang-cpp cex-replay design.svkdb witness.btor2 [-o replay_tb.sv]
svlang-cpp lint [--fix] [--rule SEL] [--ignore SEL] [--json] <files...>
svlang-cpp lsp
```

## Verification
```bash
./c++/scripts/gate.sh                                                      # 6-stage gate (fmt, DAG, dev+headers, clang-tidy, ASan/UBSan, TSan, Release, find_package)
python3 c++/scripts/diff_rust_gate.py                                      # Differential parity vs Rust svlang + lossless trivia check
SVLANG=c++/build/release/apps/svlang_cpp/svlang-cpp python3 tools/gates/netlist_gate.py
```
