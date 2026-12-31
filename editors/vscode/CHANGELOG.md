# Changelog

## 0.11.0 (2026-12-30)

- Bundles `svlang 0.11.0` with specialization-aware parameterized class `local`/`protected` visibility (IEEE 1800-2023 §8.18), per-segment `DataType::scope_segments`, hardened §22.5.1 macro token-pasting and stringification parity with DoS budgets, packed parameter bounds and §11.5.1 signed/unsigned constant selects, exhaustive 2-state `case`/`casez` dead-default pruning, transparent async reset, bit-budgeted memory blasting, stride-`S` clock compression / `FreeAsync` CDC lowering, explicit DPI-C formal diagnostics, and 3-layer diagnostic waivability.
- Replaced the Marketplace / Open VSX extension README with a concise technical specification covering engineering use cases, LSP and 478-rule domain capability matrices, `0.11.0` release highlights, and configuration reference (removed legacy basic screenshots).

## 0.10.5 (2026-12-21)

- Bundles `svlang 0.10.5` with hardened IEEE 1735 zero-leak preprocessing and diagnostics, cumulative macro expansion DoS budgets, exact IEEE 1800-2023 §12.5.1 4-state `casez`/`casex` and §7.6/§23.3.3.6 mixed-direction unpacked array netlist lowering, and `svmeta/v1` ID-space/taint fixes.

## 0.10.4 (2026-12-18)

- Bundles `svlang 0.10.4` with IEEE 1800-2023 `std::process`, SVA local variables and multi-clocking, gate/switch/specify elaboration, exact §11.4.5 4-state logical equality in `sv-ir`/`sv-netlist`, direct `svmeta/v1` RTL metadata extraction, and unmodified UVM 1800.2-2020.3.1 elaboration support.

## 0.10.3 (2026-12-17)

- Bundles `svlang 0.10.3` with static X-optimism lint rules (`RTL-DAT-007` 4-state to 2-state RTL assignments, `RTL-DAT-008` non-constant `casez`/`casex` items, and `RTL-DAT-009` 2-state RTL module ports), plus word-level dual-rail netlist lowering in `sv-netlist` and `sv-btor2`.

## 0.10.2 (2026-12-16)

- Added a [two-file RTL walkthrough](https://github.com/mayurkubavat/svlang/tree/main/examples/try-svlang) with signal tracing, an intentional latch and a one-line repair. The store listing also shows how to trace a UVM configuration mismatch and spot overly restrictive formal assumptions.
- Fixed an unknown-module diagnostic when opening a parent module before its child in a small RTL workspace without a filelist.
- Lint Triage distinguishes files checked from files with findings. It flags stale results and offers a way to rerun project lint.
- The in-memory audit uses the selected preset for one run without saving editor settings, a project manifest or a baseline.
- Saving generated project files prompts before replacing existing files. Baseline refresh asks for confirmation and covers every target even when one target is selected.
- The status bar identifies the automatic lint mode. Diagnostic actions offer rule explanations before suppression options.

## 0.10.1

- Fixed a crash in the bundled analyzer when reading multibyte UTF-8 text in IP-XACT XML. No editor settings changed.

## 0.10.0

- **Bundles `svlang 0.10.0` (IEEE 1800-2005..2023 `EditionPolicy` & Conformance Upgrade):**
  - Bundles `svlang` 0.10.0 with table-driven IEEE 1364 / 1800-2005..2023 `EditionPolicy`, fixed `` `begin_keywords `` keyword isolation across the parser, and IEEE 1800-2012 §8.26 `interface class` member/inheritance legality diagnostics.

## 0.9.2

- **Bundles `svlang 0.9.2` (Unified `.svlang/` Multi-Target Engine, SystemRDL / IP-XACT / SDC / UPF LSP, Inline SVG Register Hovers & Full Macro Expansion):**
  - **Unified `.svlang/` Layout & Multi-Testbench Targets (`rtl`, `dv:<tb>`, `fpv`):** Consolidates project metadata and optional generated filelists under `.svlang/` (`project.json`, `waivers.json`, `baseline.json`, `generated/<target>.f`, `generated/scan.json`) while supporting pre-authored `.svlang/project.json` (`"auto_discover": false`) with zero auto-scanning or file generation. Isolates multiple separate testbenches in the same repo without `tb_top` or `+incdir+` collisions (`svlang: Select Active Project Target`).
  - **SystemRDL 2.0, IP-XACT XML, SDC 2.1 & UPF/CPF Intelligence:** Upgraded syntax highlighting (including auto-detection of `<ipxact:` / `<spirit:` `.xml` files), live diagnostics (`RDL-*`, `IPX-*`, `SDC-*`, `UPF-*`), document outlines, SDC MHz clock period hovers, and cross-domain `F12` Go-to-Definition (`RDL / IP-XACT <-> UVM RAL`, `SDC / UPF -> RTL`).
  - **Inline Base64 SVG Register Bit-Field Diagrams & Interactive Hovers:** Trusted Markdown hovers render WaveDrom-style color-coded `[msb:lsb]` SVG bit-field lane strips on `.rdl`, IP-XACT, and linked `uvm_reg` classes, plus Codicon headers and clickable action links (`Open Full Expansion`, `Trace Drivers & Loads`, `Jump to Spec`).
  - **Full Macro Expansion Preview & `bind` / XMR Jumps:** Added `svlang: Expand Preprocessor Macro` (`svlang-macro:` read-only side-editor preview for full UVM/CSR macro expansions), `Bound: <checker> (<inst>)` CodeLens + target-signal navigation on `bind` directives, and `$root` / `clocking` / `modport` / `generate` / `uvm_hdl_*("...")` hierarchical XMR jumps.

## 0.9.1

- **Bundles `svlang 0.9.1` (project discovery, navigation and waivers)**
  - **Zero-Step `AutoProject` & `.svh` Owner Context:** Automatically infers `+incdir+` roots, topological `package` compile order, `.f` / `.dvt/default.build` / `.slang/server.json` settings, and owning-`package` imports/linting for opened `.svh` headers with zero manual setup.
  - **Pure-Rust 1-Click Project Materialization:** Dual Status Bar (`Project` pill + `Linter` pill) exports pure-Rust `.svlang-lint/config.json` + portable `svlang.f` (or imports VCS/Xcelium commands) with zero Python runtime dependency.
  - **Source links and filelist navigation** Clickable `DocumentLink`s on `` `include "..." `` and `.f`/`.vc` filelists (`FL-PATH-001` missing-file checks & `$ENV_VAR` hover), named `.port(sig)` / `#(.PARAM(val))` jumps, `type_id::create` -> `new()`, `uvm_config_db::set` <-> `get` key jumps, factory/`run_test` strings, and `CodeLens` pills (`N instances`, `M subclasses`, `Included in package ...`).
  - **Explorer views and linter setup** Added `Project & Compile Order`, `UVM Hierarchy`, and `Lint Triage` (Domain -> Rule -> File) alongside `RTL Hierarchy` and `Signal Trace`, plus 1-click `.svlang-lint/waivers.json` Quick Fixes, 1-click `.svlang-lint/baseline.json` legacy baselining, and `Explain <RULE>`.

## 0.9.0

- **Bundles `svlang 0.9.0` (IEEE 1800-2023 diagnostics, Pure-Rust RDL/SDC/Overlay & Formal Fixes):**
  - Added IEEE 1800-2023 §6.21 implicitly static procedural variable initializer diagnostics (`CMP-ERR-001`), §20.9 `$countbits` constant folding & netlist lowering, persistent explicit `static` procedural locals in `sv-netlist`, and computed-clock/multi-clock `async_reset` fixes in `sv-btor2`.
  - Added pure-Rust SystemRDL 2.0, IEEE 1685 IP-XACT XML, multi-mode (`func`/`scan`/`mbist`) SDC 2.1, and unified `DesignGraph` overlay provenance in `svlang-model`.

## 0.8.0

- **Bundles `svlang 0.8.0` (Multi-Unit LSP, OOP Semantics & Scale Hardening):**
  - Added UTF-8 BOM support, `+incdir+` directory-listing caching, structured `MacroUse` call-site spans/args, `-C`/`-timescale`/`+libext+` filelist parsing, and unified workspace/`Output::skipped` `svlang/inactiveRanges` in `svlang lsp`.
  - Added `SourceSpan`, `SemanticModel` (`interface class`, `implements`, multi-`extends`, class-body `import`), canonical `format_type`/`format_scoped_call`, and improved go-to-type-definition / hover / type-hierarchy in `svlang-lsp` and `svlang-lint`.

## 0.7.1

- **Bundles `svlang 0.7.1` (IEEE 1800-2023 Conformance & Semantic Hardening):**
  - Expanded IEEE 1800-2023 parser, constant evaluator, netlist lowering, and SVA coverage across unpacked struct defaults, multidimensional `foreach`, `cross` functions (`CrossValType` + ternary bin selects), multi-token packed-range typecasts, `wire pkg::C#(W)::t` / `wire type(x)`, `localparam` typed & size-casted assignment patterns, and `##pkg::D` / `s($)` parameterized SVA cycle delays.
  - Added Tier-2 IEEE 1800-2023 semantic checks (`const <=`, 2-state built-in nets, duplicate/written `foreach` loop vars, undeclared `default clocking`, unbounded `s_always`/`eventually`, `interconnect` in subroutines, and `always_ff` sibling-process multi-driver).

## 0.7.0

- **Bundles `svlang 0.7.0` (Lint & IEEE 1800-2023 Precision Fixes)**:
  - Fixed `UVM-CFG-001` / `UVM-CFG-005` false positives on `uvm_config_db#(bit)::set(..., 1'b1)` and literal conversions (`bit[0:0]` == `bit`, removed synthetic `'uvm_config_db::T'`).
  - Fixed `UVM-TLM-001` false positives when `mon.ap.connect(scb.ap_imp)` happens in a parent `uvm_env::connect_phase` (single- and multi-file).
  - Fixed `UVM-OBJ-003` comment-trivia false positives when comments mention `drop_objection`.
  - Fixed `SVL-DED-005` (`UnreadClassProperty`) false positives on unary `!`/`~` reads, associative-array/indexed reads, cross-file public `.prop` reads, and UVM child component/TLM handles.
  - Silenced noisy unset `$UVM_HOME` warnings from default `.svlang-lint/config.py` when `-I` or auto-detected UVM is used.
  - Fixed comma-chained ANSI interface ports after directional ports (`input logic clk, my_if b1, b2`) and added IEEE 1800-2023 §8.7 diagnostics for bare `new(...)` in expression contexts.
- **Multi-Domain Hardware Language Support (`UPF`, `SDC`, `SystemRDL`)**:
  - Added syntax highlighting and editor language configurations for IEEE 1801-2024 **UPF** (`.upf`), Synopsys **SDC** (`.sdc`), and **SystemRDL 2.0** (`.rdl`).
- **`svlang-sdk` Native MCP Server Integration Helper**:
  - Added `svlang.mcp.sdkBinaryPath` setting and `svlang: Copy MCP Server Config (svlang-cpp mcp)` command (accessible from the Command Palette and Status Bar Control Menu).

## 0.6.2

- Bundles svlang 0.6.2 (netlist and Btor2 fixes; no extension changes).

## 0.6.1

- **Eliminated Multi-Repo Extension-Host Freeze Loop (`svlang/rtlHierarchy` & Async Indexing)**:
  - Refactored **Explorer → RTL Hierarchy** to lazy 1-level-at-a-time expansion (`Collapsed` by default, fetched only when the RTL Hierarchy view is visible and scoped to the active editor's subproject), cutting multi-repo payload size from `72+ MB` to `< 1 KB`.
  - Made large-workspace LSP indexing non-blocking with automatic subproject on-demand warming, expanded build/vendor/corpus directory exclusions (`references`, `corpus`, `third_party`, `vendor`, `build*`, `obj_dir`, `csrc`, `simv.daidir`, `xcelium.d`, `work`, `informal_work`), and sped up `textDocument/semanticTokens/full` by `> 100x` via precomputed scope symbol tables.
- **Fixed `Go to Definition` on `class A extends B` & Package Headers**:
  - Added git/project-root and directory proximity ranking so multi-repo symbol collisions always resolve to the active project or `$UVM_HOME/src` first (with `~/.cache/svlang/uvm-core-*/src` fallback when GUI editors lack shell `$UVM_HOME`).
  - Indexed `` `include "file.svh" `` headers inside `package` scopes (`extends pkg::B` and `import pkg::*;`), `type` parameters (`class A #(type B = base_c) extends B`), and `extends`/`implements` type-clause filtering so class variables or same-named wrapper classes (`class B extends pkg::B`) never shadow base types.

## 0.6.0

- **Strict 2-Tier `DOM-GRP-NNN` (`3-3-3`) Rule Taxonomy**: Standardized all 475 diagnostics across 5 domains (`CMP-*`, `RTL-*`, `SVL-*`, `SVA-*`, `UVM-*`) and 34 prefixes (`CMP-ERR-001` for live compiler errors, `RTL-FSM-*`, `SVL-CON-*`, `SVA-FPV-*`, `UVM-RAL-*`, etc.).
- **Prefix Wildcard Rule Selection & Ignoring**: `svlang.lint.select`, `svlang.lint.ignore`, and inline/block waiver directives (`// svlang-lint:waive`, `// svlang-lint:off`) now accept domain and group wildcards such as `"RTL-*"`, `"SVL-NAM-*"`, `"UVM-NAM-*"`, and `"SVA-*"`.
- **Redesigned Extension Documentation**: Updated Marketplace / Open VSX overview, operating modes, rule domain matrix, and configuration examples.

## 0.5.2

- **Mode 1 Default (Code Browsing + Live Syntax/Semantics, On-Demand Lint)**: Changed `svlang.lint.trigger` default to `"off"` and added `svlang.diagnostics.syntaxAndSemantics` (default `true`). Code navigation, semantic highlighting, `` `ifdef `` dimming, RTL/signal tracing, and IEEE 1800-2023 syntax/semantic checks work out of the box while the 474 static lint rules stay quiet until `Lint Now` or `onSave`/`onType` is enabled.
- **IEEE 1800, RTL & UVM Rule Precision Overhaul**: Fixed 19 lint rules (including `SV-BAN-001` leaving `wire` nets intact, `SV-TIM-002` unitless `#delay` detection, `SV-FSM-002/003` clocked FSM identification, `SV-ASC-001` associative array checks, `SV-DEP-003`, `SV-TYP-001/008`, `SV-PRF-010`, `SV-COR-005/020`, `SVA-RST-001`, and standalone `.svh` handling) and moved house-style/advisory rules out of default presets.
- **Bundled `svlang` 0.5.2 Elaboration Fixes**: Includes context-determined `**` base sizing in parameters (`localparam logic [51:0] P = 2**51`) and instance-scoped type-parameter sizing (`child #(.T(out_t))`).

## 0.5.1

- **Bundled `svlang` 0.5.1 language server**: picks up three elaboration fixes (generate conditions with a reduction operator, `'1` as a sized parameter default, selects on packed struct members with their own range). No extension settings or commands changed.

## 0.5.0

- **Bundled `svlang` 0.5.0 language server**: picks up the compiler front-end fixes of the 0.5.0 release (unnamed UDP instances, transition-bin repetitions, constraints that start with a concatenation, based literals split across lines, `default clocking <name>;`, implicit `genblk<n>` names, `` `begin_keywords `` names) and three new diagnostics (unnamed module instance, import of a name the package does not declare, assignment to a `const` variable). No extension settings or commands changed.

## 0.4.1

- Added a monochrome svlang status bar icon and indicators for errors, warnings and disabled lint.

## 0.4.0

- **Status Bar Control Center & Configurable Lint Cadence**: Added context-aware clickable `svlang` status bar item + Quick Pick menu (`Lint Now`, `Lint Trigger: onType / onSave / off`, `Switch Preset`, `Set Preprocessor Defines`, `Initialize / Open Project Config`, `Settings`, `Output`, `Restart`).
- **Compiler-Backed Semantic Highlighting & `` `ifdef `` Dimming**: Added `textDocument/semanticTokens/full` and configurable dimming of untaken `` `ifdef `` / `` `ifndef `` / `` `else `` conditional blocks (`svlang.inactiveRegions.*`), updating live with `svlang.compile.defines`.
- **RTL Hierarchy, Signal Driver/Load Tracing & Type/Call Hierarchies**: Added **Explorer → RTL Hierarchy** and **Explorer → Signal Trace** (separating Drivers/Writes from Loads/Reads via right-click `Trace Signal Drivers & Loads`), plus LSP `TypeHierarchy` (UVM/SV class inheritance) and `CallHierarchy`.
- **Rich 3-Layer Configuration & One-Click Rule Ignore**: Added categorized Settings UI (`svlang.lint.{requireConfig, configPath, configPreference, select, ignore}`, `svlang.compile.{filelists, defines, includeDirs}`, `svlang.files.extraExtensions`), `.f`/`.vc` filelist syntax support, `source.fixAll.svlang` on-save autofix, and `Cmd+.` quick actions to ignore rules in Workspace or User settings.
- **Refined Atom-Material File Icons & Rule Precision Fixes**: Updated `.sv`/`.v` file icons to airy die-corner `SV`/`V` icons (`M5`) and eliminated standalone-mode false positives in `SV-OOP-011` (`uvm_bitstream_t`), `SV-DED-006` (queue/collection mutations), `UVM-BAN-001/002` (comments/strings), `SV-DED-001`, and `SEC-LOG-001`.

## 0.3.0

- **Unified `svlang` CLI & LSP**: Consolidated the bundled binary into `svlang` (`svlang lsp`), eliminating multi-binary packaging and retiring the legacy C++ engine.

## 0.2.1

- Refined 256×256 silicon die Marketplace icon and `.sv` / `.v` file tab icons.

## 0.2.0

- Initial public release under `svlang.svlang` across Open VSX and VS Code Marketplace (`linux-x64`, `linux-arm64`, `darwin-arm64`, `darwin-x64`, `win32-x64`).
