# `apps/` — Standalone Pure-C++23 CLI Applications

Layer 4 executable frontends built directly over the `svlang-sdk` C++23 libraries.

## `svlang-cpp` (`apps/cli/`)

Standalone pure-C++23 parity CLI executable (`apps/cli/main.cpp`), controlled by CMake option `SVLANG_BUILD_CLI` (enabled by default for top-level builds). Maps `sv::ErrorCode` deterministically to semantic CLI exit codes `0..5`.

### Subcommands

| Subcommand | Description |
| --- | --- |
| `check` | Parse, elaborate, and optionally lower to a word-level RTL netlist (`--netlist`) |
| `hier` | Print elaborated module hierarchy with signal and port counts |
| `lex` | Lex input files and optionally verify lossless trivia round-trip (`--trivia`) |
| `netlist` | Lower elaborated design to word-level SSA `Netlist` and print canonical dump |
| `btor2` | Emit BTOR2 word-level formal verification model |
| `aiger` | Emit bit-blasted ASCII AIGER (`.aag`) model |
| `yosys` | Emit Yosys-compatible JSON netlist |
| `upf-check` | Parse and validate IEEE 1801-2024 UPF power intent against elaborated RTL |
| `kdb-save` / `kdb-info` | Serialize or inspect `.svkdb` v1 knowledge database snapshots |
| `formal-bundle` | Emit zero-FFI formal artifact bundles (`EmitInformalBundle`) |
| `cex-replay` | Parse BTOR2 counterexample witness and emit SV replay testbench |
| `lint` | Run static SV/UVM linter with rule filtering, waivers, JSON output, and `--fix` |
| `lsp` | Start stdio LSP 3.17 JSON-RPC 2.0 language server |
| `mcp` | Start stdio MCP 2026-07-28 server with SystemC, SDC, and RDL plugins registered |

### Key Options

- `-I <dir>`, `-D NAME[=VAL]`, `-G NAME=VAL`, `--top <mod>`, `--allow-no-modules`
- `--netlist`, `--blast-memories <N>`, `--allow-four-state-ops`, `--skip-initial-checks`, `--isunknown-is-false`
- `--diag-format=human|json|sarif`
- `--fix`, `--fix-dry-run`, `--json` (for `lint`)

## Build & Run

```bash
cd sdk
cmake --preset dev
cmake --build build/dev --target svlang-cpp -j 4
./build/dev/apps/cli/svlang-cpp --help
```
