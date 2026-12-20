# CLI Reference (`svlang`)

`svlang` is a single native binary (`crates/svlang-cli`) providing compiler checks, static linting, language server protocol support, hierarchy/UVM inspection, formal lowering, and test impact analysis.

```text
svlang <command> [options] <compile arguments>
```

## Subcommands

| Command | Summary |
| :--- | :--- |
| `check` | Report all preprocessor, syntax, elaboration, and IEEE 1800 semantic diagnostics. Exits `1` on errors. |
| `lint` | Run static analysis (478 rules) and auto-fix for SystemVerilog, RTL, SVA, and UVM. |
| `lsp` | Run the Language Server Protocol (LSP) server over stdio (or `--index DIR...`). |
| `filelist` | Validate and normalize VCS/Xcelium `-f`/`-F` filelists (`--dialect`, `--json`, `--args`, `--load`). |
| `map` | Print a UVM testbench component and TLM connection tree as text or JSON (`--json`, `--bench N`, `--include-library`). |
| `preprocess` | Print preprocessed source after macro expansion, `` `include ``, and `` `ifdef `` conditionals. |
| `hier` | Print the elaborated module instance hierarchy and resolved parameter values. |
| `cst` | Dump the lossless Concrete Syntax Tree of every input file. |
| `netlist` | Lower elaborated RTL (and optional SVA) to a word-level netlist and print it. |
| `btor2` | Export the lowered design as a Btor2 transition system. |
| `aiger` | Export the lowered design bit-blasted as AIGER (binary `.aig` or `--ascii` `.aag`). |
| `yosys` | Export the lowered design as a word-level Yosys JSON netlist (`read_json`). |
| `stages` | Run parse → elaborate → lower → Btor2 sequentially and print per-stage JSON timings and stop reasons. |
| `tia` | Two-Level Test Impact Analysis (Btor2 semantic early cutoff + elaborated COI). |
| `help` | Print top-level usage text. |
| `version` | Print the `svlang` version string. |

!!! tip "Symlink Dispatch"
    Invoking the binary through a symlink named `svlang-lint` dispatches directly to `svlang lint`.

## Shared Compile Arguments

All compile-aware commands accept standard simulator flags:

| Flag | Description |
| :--- | :--- |
| `FILE...` | Source files compiled in order. |
| `-f LIST` | Simulator filelist (relative paths resolved from the working directory). |
| `-F LIST` | Simulator filelist (relative paths resolved relative to `LIST`). |
| `+incdir+DIR`, `-I DIR` | Include search directory (repeatable). |
| `+define+NAME[=VALUE]`, `-D NAME[=VALUE]` | Preprocessor macro definition (repeatable). |
| `-y DIR`, `-v FILE` | Library directory or file (`+libext+.sv+.v`). |
| `-top MODULE` | Top-level module for elaboration (repeatable). |
| `-G NAME=VALUE` | Top-level parameter override. |
| `--single-unit` | Compile all files as one compilation unit. |
| `--separate-units` | Compile each file as an isolated IEEE 1800-2023 §3.12.1 unit. |

## `svlang check`

```bash
svlang check [--json] <compile arguments>
```

- `--json`: Emit compiler diagnostics as a JSON array instead of text.

## `svlang lint`

```bash
svlang lint [options] <compile arguments>
```

### Rule Selection

| Flag | Description |
| :--- | :--- |
| `--preset NAME` | Select a preset: `default` (soundness, methodology, performance, security), `soundness`, `methodology`, `performance`, `security`, `style`, `smells`, `advisory`, `reuse`, `guide`, `formal-ready`, `uvm-1800.2`, or `all`. |
| `--rule SELECTOR` | Run only matching rule IDs or prefixes (e.g. `RTL-*,SVA-*`; repeatable or comma-separated). |
| `--guideline IDS` | Run only rules enforcing the listed UVM Methodology Guide IDs (e.g. `MG-4`, `MG-3.1,MG-4.1`). |
| `--conformance` | Append per-guideline pass/fail tallies (and `conformance` array in `--json`). |
| `--experimental` | Include experimental rules. |
| `--python-rules PATH` | Load custom Python rules from a `.py` file or directory. |
| `--history` | Enable git-history rules (`SVL-MNT-027`, `SVL-MNT-028`). |
| `--list-rules` | Print all rules (supports `--json [FILE]`). |
| `--list-guidelines` | Print methodology guidelines and their rules (supports `--json [FILE]`). |
| `--list` | Print rule IDs and names only. |
| `--explain RULE` | Show a rule's description, options, and `bad.sv` / `good.sv` example. |

### Project, Library, and Baseline Options

| Flag | Description |
| :--- | :--- |
| `--init` | Auto-discover project sources/UVM and write `.svlang-lint/config.py` + baseline. |
| `--dump-config FILE` | Write a commented starter Python config template to `FILE`. |
| `--config FILE` | Load an explicit project config file. |
| `--no-config` | Ignore discovered repository configs. |
| `--compat-profile NAME` | Filelist dialect: `vcs`, `xcelium`, `questa`, `jasper`, `verilator`, `any`, or `none`. |
| `--library GLOB` | Compile matching files without reporting findings in them (repeatable). |
| `--exclude GLOB` | Exclude matching files from reporting (repeatable). |
| `--skip-libraries` | Suppress findings in `-v`/`-y` library files. |
| `--report-library` | Report findings inside the UVM library as well. |
| `--in-context` | Lint a header inside the file that includes it. |
| `--waivers FILE` | Explicit waivers JSON file. |
| `--baseline FILE` | Report only findings absent from `FILE`. |
| `--update-baseline FILE` | Write current findings as the baseline snapshot. |
| `--changed-since REF` | Report only findings on lines modified since git ref `REF`. |
| `--strict-new-files` | With `--changed-since`, report all findings in files added since `REF`. |

### Reports, Fixes, Waiver Hygiene & Cache

| Flag | Description |
| :--- | :--- |
| `--json FILE` | Write JSON report (`-` for stdout). |
| `--sarif FILE` | Write SARIF 2.1.0 report. |
| `--html FILE` | Write self-contained interactive HTML report. |
| `--map FILE` | Export UVM testbench map alongside lint output. |
| `--frames`, `--no-frames` | Toggle source context frames under each finding. |
| `--time` | Print per-stage timing breakdown. |
| `--fix` | Apply safe auto-fixes in place. |
| `--fix-dry-run` | Print fix diffs without modifying files. |
| `--unsafe-fixes` | Also apply fixes that may change simulation behavior. |
| `--fix-rule LIST` | Limit fixes to comma-separated rule IDs or prefixes. |
| `--waiver-report` | Print matched, unused, and expired waiver counts. |
| `--report-unused-waivers` | Emit `SVL-WVR-002` warnings for unused or expired waivers. |
| `--strict-waivers` | Exit `4` if any unused, expired, or stale waiver remains. |
| `--no-cache` | Disable incremental `.svlang_lint_cache/` lookup. |
| `--cache-dir DIR` | Override cache directory path. |
| `--clear-cache` | Delete the cache before running. |

## Formal Lowering Options (`netlist`, `btor2`, `aiger`, `yosys`)

| Flag | Commands | Description |
| :--- | :--- | :--- |
| `-o, --output FILE` | `preprocess`, `netlist`, `btor2`, `aiger`, `yosys` | Write output to `FILE` instead of stdout. |
| `--properties` | `netlist`, `btor2`, `aiger`, `yosys` | Compile concurrent SVA (`assert`/`assume`/`cover property`) into netlist checks. |
| `--skip-cycles N` | with `--properties` | Suppress property attempts launched in the first `N` clock ticks. |
| `--covers` | `btor2`, `aiger` | Emit `cover` objectives as reachable bad states. |
| `--trace-outputs` | `btor2` | Include combinational net names for trace reconstruction. |
| `--ascii` | `aiger` | Emit ASCII AIGER (`.aag`) instead of binary `.aig`. |
| `--clock NAME[:HALF[:PHASE]]` | `btor2`, `aiger` | Declare multi-clock schedule parameters (repeatable). |
| `--both-edges` | `btor2`, `aiger` | Model both clock edges for a single clock. |
| `--blast-memories N` | `netlist`, `btor2`, `aiger`, `yosys` | Expand memories of depth `<= N` into registers. |
| `--four-state` | `netlist`, `btor2`, `aiger`, `yosys` | Preserve 4-state `===`, `!==`, and `$isunknown` semantics. |
| `--x-zero` | `btor2`, `aiger` | Lower `X`/`Z` constant bits as `0` instead of free inputs. |
| `--skip-initial-checks` | `netlist`, `btor2`, `aiger`, `yosys` | Omit `initial`-block assertions over signals. |
| `--isunknown-is-false` | `netlist`, `btor2`, `aiger`, `yosys` | Lower `$isunknown` as constant `0` (two-state mode). |
| `--tristate-checks` | `netlist`, `btor2`, `aiger`, `yosys` | Synthesize contention and floating-bus formal assertions. |
| `--cut PATH` | `netlist`, `btor2`, `aiger`, `yosys` | Cut internal signal at `PATH` into a fresh primary input (repeatable). |
| `--black-box MODULE` | `netlist`, `btor2`, `aiger`, `yosys` | Black-box module `MODULE` (repeatable). |
| `--black-box-instance PATH` | `netlist`, `btor2`, `aiger`, `yosys` | Black-box one instance at `PATH` (repeatable). |

## `svlang tia`

```bash
svlang tia --changed FILE [--changed FILE ...] [--base-file OLD:NEW ...]
           [--base-dir DIR] [--json] [--] <compile arguments>
```

Runs two-level Test Impact Analysis: compares Btor2 semantic hashes for early cutoff and computes the elaborated cone of influence for modified RTL files.

## `svlang lsp`

```bash
svlang lsp                 # serve LSP over stdin/stdout
svlang lsp --index DIR...  # index workspace directories and print summary
```

## Exit Status & Environment Variables

- **Exit codes**: `0` success, `1` compiler or lint `ERROR` findings, `2` usage/config/load error, `4` stale waivers under `--strict-waivers`.
- **`SVLANG_JOBS`** (or `DV_LINT_JOBS`): Worker thread count (default: all CPU cores).
- **`SVLANG_LINT_PYTHON`**: Python interpreter for `.svlang/config.py`, `.svlang-lint/config.py`, and `--python-rules`.
- **`SVLANG_LINT_PYTHON_SDK`**: Directory containing the `svlang_lint` Python package if not installed.
- **`SVLANG_PROFILE=1`**: Print per-rule lint execution timings.
