# Changelog

What changed in each release of the svlang crates (`svlang`, `sv-*`,
`svlang-model`, `svlang-lint`, `svlang-lsp`, `svlang-cli`), `pysvlang`, and the
`svlang.svlang` VS Code / Open VSX extension. They share one version number.

## 0.11.0 (2026-12-30)

- **Parameterized class visibility, `scope_segments` & preprocessor parity (`sv-semantic`, `sv-preprocessor`, `sdk/`)** — Enforced IEEE 1800-2023 §8.18 specialization-aware `local`/`protected` member visibility (zero false positives on unmodified UVM 1800.2-2020), preserved per-segment parameterized class-scope arguments on `DataType::scope_segments`, fixed module-before-package indexing order, and hardened §22.5.1 macro token-pasting (` `` `) and stringification (`` `" ... `" ``) parity across Rust and C++ with cumulative step/byte/expansion-count DoS budgets and UTF-8 boundary safety.
- **Expression, select, DPI-C & diagnostic waivability (`sv-ir`, `sv-expr`, `sv-netlist`, `svlang-cli`, `sdk/`)** — Preserved declared packed parameter range bounds (`module`, `package`, `$unit`, `let`), enforced IEEE 1800-2023 §11.5.1 signed vs. unsigned constant selects, fixed partial-OOB indexed part-selects and shift context sizing, added explicit DPI-C import unsupported diagnostics in RTL/formal lowering, fixed `svlang check --json --dialect`, and added 3-layer diagnostic waivability (`W3023`, TOML waivers, inline pragmas) plus SVA Table 16-1 precedence and const-func budgets in the C++23 SDK.
- **Formal netlist & Btor2 upgrades (`sv-netlist`, `sv-btor2`)** — Added bit-budgeted memory blasting and named exclusions, stride-`S` multi-clock compression and `FreeAsync` CDC clock mode, transparent same-step async reset, exhaustive 2-state `case`/`casez` dead-default pruning, `$past()` reset-cycle propagation, tri-state `IsUnknownMode::SvaTwoStateKnown`, and stateful SVA local counters / multiclock `s_eventually` NFA lowering.
- **VS Code / Open VSX extension (`svlang.svlang`)** — Rewrote Marketplace listing around technical use cases, LSP and 478-rule domain matrices, `0.11.0` release highlights, and configuration reference (removing legacy screenshots).
- **Packages** — The Rust crates, CLI, Python distributions (`pysvlang`, `svlang-lint`, `svlang-sdk`), C++23 SDK, and VS Code / Open VSX extension share version `0.11.0`.

## 0.10.5 (2026-12-21)

- **IEEE 1735 & preprocessor security hardening (`sv-preprocessor`, `sv-netlist`, `svlang-cli`)** — Closed nested `` `pragma protect `` decryption loops, propagated protected-region tags through `MacroPaste` and `MacroQuote` using disjoint `token_spans` and cross-file persistent rights registries, redacted locked IP in `sv_netlist::lower_trees` and `svlang preprocess`, rejected pragma injection characters in `encrypt_protect_envelope`, added raw-line boundary scanning for `ProtectEncoding::Raw`, and enforced cumulative `max_expanded_tokens` budgets across `expand_inner`, `substitute`, `object_text`, `MacroQuote`, and `MacroPaste`.
- **4-state netlist & mixed-direction unpacked array semantics (`sv-netlist`)** — Implemented IEEE 1800-2023 §12.5.1 symmetric 4-state `casez`/`casex` wildcards, preserved pre-case/FF-hold paths on 4-state `case` selectors without spurious combinational loops, fixed blocking/compound memory writes in `always_ff` and 4-state `same_addr`, clamped 2-state packed slices/array reads under `dual_rail`, fixed partial-OOB constant+dynamic LHS writes, canonicalized shift `Z -> X`, and aligned mixed-direction unpacked array copies, `inout` ports, muxes, local initializers, and subroutine formals per IEEE 1800-2023 §7.6 / §23.3.3.6.
- **`svmeta/v1` ID-space & taint precision (`sv-netlist`)** — Separated 0-based netlist JSON output (`"id_space": "netlist"`) from fail-closed `to_json_with_btor_map()` (`"id_space": "btor2"`), expanded X-source taint seeding across undriven/X-const inputs and uninitialized 4-state memories, tightened `generate` slot symmetry checks, and matched signal roles on leaf names.
- **Packages** — The Rust crates, CLI, Python distributions (`pysvlang`, `svlang-lint`, `svlang-sdk`), C++23 SDK, and VS Code / Open VSX extension share version `0.10.5`.

## 0.10.4 (2026-12-18)

- **IEEE 1800-2023 completeness (`svlang`, `sv-ir`, `sv-netlist`, `sdk/`)** — Closed built-in `std::process`, SVA local variables/match items/multi-clock `kClocked`, gate/switch/UDP/strength/alias, specify/PATHPULSE$/pulsestyle/all 12 timing checks, wide >64-bit `/`/`%`/`**`, descending unpacked array patterns, and dynamic array slice NBA; aligned 4-state `==`/`!=` in `CVal` and `lower_dual_rail` to exact IEEE 1800-2023 §11.4.5 known-mismatch semantics.
- **Direct `svmeta/v1` RTL semantic metadata extraction (`sv-netlist`)** — Added zero-dependency `extract_svmeta(&Netlist) -> SvMeta` and deterministic JSON serialization extracting signal roles, control/datapath partitions, relational comparator predicates, indexed `generate` slot symmetries, monotone phase registers, and `XSourceManifest` taint cones.
- **C++23 SDK `sv::valsem` oracle & formal safety (`sdk/`, `crates/`)** — Added `sv/base/valsem_oracle.hpp` under `-ffp-contract=off`, fixed GCC 13 `-Werror=null-dereference` stream reads, verified unmodified Accellera UVM 1800.2-2020.3.1 elaboration across both Pure-Rust and C++23 SDK, and added 12 Kani Rust proofs plus `sv-netlist` SEC translation validation.
- **Packages** — The Rust crates, CLI, Python distributions (`pysvlang`, `svlang-lint`, `svlang-sdk`), C++23 SDK, and VS Code / Open VSX extension share version `0.10.4`.

## 0.10.3 (2026-12-17)

- **Static X-optimism lint rules (`svlang-lint`)** — Added `RTL-DAT-007` (4-state to 2-state assignment masking unknown values in RTL), `RTL-DAT-008` (non-constant `casez`/`casex` item expressions allowing runtime `X`/`Z` wildcards), and `RTL-DAT-009` (2-state port types on RTL modules), bringing the catalog to 478 rules with paired `bad.sv`/`good.sv` test fixtures.
- **Word-level 4-state netlist & dual-rail lowering (`sv-netlist`, `sv-btor2`)** — Added `DecisionModifier`, `BranchXMode`, `BranchMux`, `XSourceManifest`, and opt-in `lower_dual_rail` `(val, xz)` netlist transformation with Btor2 emission support for formal X-propagation workflows.
- **C++23 SDK 4-state X-propagation & edge primitives (`sv::base`, `sv::syntax`)** — Added `Logic4::TMerge`, `UnknownBitCount`, `MatchesKnownBits`, unified `sv::EdgeKind`, `MatchesEdge`, and `IsAmbiguousEdge` following IEEE 1800-2023 §9.4.2.
- **Packages** — The Rust crates, CLI, Python distributions (`pysvlang`, `svlang-lint`, `svlang-sdk`), C++23 SDK, and VS Code / Open VSX extension share version `0.10.3`.

## 0.10.2 (2026-12-16)

- **VS Code and Open VSX** — [Trace a signal across two RTL files](examples/try-svlang/README.md), find a UVM configuration mismatch and check formal assumptions with the [editor examples](editors/vscode/README.md). The status bar shows when lint runs. Quick Fix offers a rule explanation before waiver actions.
- **Project diagnostics** — Resolve closed child modules in small inferred RTL projects without a filelist. Keep sibling testbenches separate and report missing filelists and unavailable targets. Lint Triage counts all checked files, identifies stale results and offers a rerun.
- **Setup and baselines** — Try a preset once without saving settings. Review existing destinations before replacing project files. Baseline refresh covers all targets and asks for confirmation in VS Code. For these actions, use the bundled server or update your custom server.
- **Packages** — The Rust crates, CLI, Python distributions and editor packages share version `0.10.2`. The Python bindings and C++ SDK APIs are unchanged.

## 0.10.0 (2026-12-12)

### Pluggable IEEE 1800-2005..2023 `EditionPolicy`, C++23 SDK `sv::analysis` & C11 ABI v1.2

- **Table-Driven IEEE 1364 / 1800-2005..2023 `EditionPolicy` & Compile-Time Retirement (`sv-lexer`, `sv-preprocessor`, `sv-syntax`, `svlang`, `sdk/`):**
  - Introduced declarative `EditionDescriptor` tables, 64-bit `LrmFeature` capability masks, composable IEEE 1800 §22.14 keyword delta groups, and runtime `EditionPolicy` (`MinEdition`, `Only`, `Sv2023Only`, `Disable`, `DisableFeature`) across both pure-Rust crates and the C++23 SDK.
  - Added compile-time edition retirement: additive Cargo features (`edition-1364`, `edition-2005`, `edition-2009`, `edition-2012`, `edition-2017`) in Rust and `-DSVLANG_MIN_IEEE_EDITION=1364|2005|2009|2012|2017|2023` in CMake.
  - Fixed pure-Rust keyword isolation under `` `begin_keywords `` in `sv-syntax` and added IEEE 1800-2012 §8.26 `interface class` member/inheritance legality diagnostics in `sv-checks`.
- **C++23 `svlang-sdk` Upgrades (C11 ABI v1.2, `sv::analysis`, Lossless Rewriter & IEEE 2005–2023 Completeness):**
  - Added `sv::WorkPool`, AST/token compaction (`Token` 80B, `Expr` 144B, `ModuleItem` 288B), Flyweight `CanonicalInstanceBody` elaboration cache, Layer 1.5 `sv::analysis` (LSP multi-driver, CFG latches/uninit reads, 4-state case DAG, SVA clock inference), lossless `Rewriter`, C11 ABI v1.2 + synced C++/Python/Rust/TypeScript bindings, and full IEEE 1800-2005..2023 frontend/sema conformance (`alias`, `extern module`, `default_nettype none`, `local`/`protected` access checks, `std` package, `package export`, `interface class` conformance, `weak_reference#(T)`, `array::map`, semantic `type(x)==type(y)`, restricted type params, elaboration severity tasks, `$typename`, bit-query const-eval).
  - Hardened zero-warning hygiene across all 22 CMake targets (`LINKER:-fatal_warnings`, `clang-tidy` 89/89 TUs clean).

## 0.9.2 (2026-12-11)

### Unified `.svlang/` Multi-Target Engine, SystemRDL / IP-XACT / SDC / UPF LSP, Base64 SVG Register Hovers & Macro Expansion (`svlang-lint`, `svlang-lsp`, `svlang-model`, `editors/vscode`)

- **Unified `.svlang/` Project Layout, Locked Pre-Configured Mode & Multi-Testbench Target Partitioning (`svlang-lint`, `svlang-lsp`):**
  - Unified project configuration and generated collaterals under `.svlang/` (`.svlang/project.json`, `.svlang/waivers.json`, `.svlang/baseline.json`, `.svlang/generated/<target>.f`, `.svlang/generated/scan.json`) with seamless fallback to legacy `.svlang-lint/*`.
  - Pre-configured `.svlang/project.json` defaults `"auto_discover": false` — strictly disabling heuristic directory scanning and never auto-generating `.svlang/generated/*` files unless `svlang lint --init-json` or `svlang/initProject` is invoked.
  - Multi-target partitioning (`rtl`, `dv:<tb_name>`, `fpv`) automatically isolates multiple separate testbenches in the same repository (preventing duplicate `module tb_top` and per-TB `+incdir+` header collisions), routes per-file checks to their owning target, suppresses `UVM-*` rules on pure `rtl` targets, and exposes `--target <NAME>` + VS Code `svlang.selectTarget` / `svlang.target`.
- **Multi-Domain Collateral LSP & Inline Base64 SVG Register Bit-Field Strips (`svlang-lsp`, `svlang-model`):**
  - Live `svlang-lsp` diagnostics (`RDL-*`, `IPX-*`, `SDC-*`, `UPF-*`), `DocumentSymbol` outlines, SDC MHz clock hovers, and cross-domain Go-to-Definition (`SystemRDL / IP-XACT <-> UVM uvm_reg / uvm_reg_field`, `SDC / UPF -> RTL` clocks, ports, and hierarchy instances) across `.rdl`, `.ipxact` / `<ipxact:`/`<spirit:` `.xml`, `.sdc`, and `.upf`/`.cpf`.
  - Added WaveDrom-style color-coded inline Base64 SVG `[msb:lsb]` register bit-field lane diagrams (`render_reg_bitfield_svg_img`), Codicon headers, and clickable `command:` hover action footers (`Open Full Expansion`, `Trace Drivers & Loads`, `Jump to Spec`) on `.rdl`, IP-XACT, and linked `uvm_reg` hovers.
- **Full Macro Expansion Side-Editor (`svlang/expandMacro`) & `bind` / Hierarchical XMR Navigation (`svlang-lsp`, `editors/vscode`):**
  - Added untruncated recursive macro expansion (`svlang/expandMacro` + `svlang-macro:` read-only SystemVerilog virtual documents) alongside hover previews, `K::BindDirective` target-to-checker CodeLens (`Bound: <chk> (<inst>)`) and internal target-signal resolution, and `$root` / `clocking` / `modport` / `generate`-block / `uvm_hdl_*("tb_top.u_dut...")` XMR Go-to-Definition.
  - Upgraded TextMate grammars for SystemRDL 2.0, IEEE 1685 IP-XACT XML (with automatic `.xml` `<ipxact:`/`<spirit:` language promotion), SDC 2.1, and IEEE 1801 UPF 3.1 / Si2 CPF 2.0, plus trusted hover middleware and `Targets` / `Hardware Collaterals` Explorer tree groups.

## 0.9.1 (2026-12-11)

### DVT / Verissimo-Class Zero-Step `AutoProject`, Cross-File Hyperlinks, Pure-Rust Materializers & Explorer Triage (`svlang-lsp`, `svlang-lint`, `editors/vscode`)

- **Zero-Step `AutoProject` & Header-in-Owner Compilation (`svlang-lint`, `svlang-lsp`):**
  - Unified automatic workspace discovery (`init::discover` + `svlang::source::owners::IncludeIndex`) across both `svlang-lsp` and `svlang_lint::Workspace`: unconfigured repositories automatically infer `+incdir+` roots, topologically order `package` dependencies (`package_cone_for_files`), read `.f` / `.dvt/default.build` / `.slang/server.json` hints, and compile/lint opened `.svh` headers inside their owning `package` / root compilation unit.
  - Added pure-Rust zero-Python project materializers (`svlang lint --init-json` and LSP `svlang/initProject`) writing `.svlang-lint/config.json`, simulator-compatible `svlang.f`, and FNV-1a v2.0 `.svlang-lint/baseline.json`.
- **Click-Everything Cross-File Navigation & First-Class `.f` Filelist LSP (`svlang-lsp`):**
  - Added `textDocument/documentLink` + `definition` on `` `include "..." `` directives and `.f`/`.F`/`.vc` simulator filelists (`$ENV_VAR` expansion, `-C <dir>` tracking, hover expansion, and live `FL-PATH-001` missing-path diagnostics).
  - Added Go-to-Definition on named instantiation port connections (`.port(sig)`), parameter overrides (`#(.PARAM(val))`), named subroutine arguments, `cls::type_id::create(...)` -> `cls::new`, `uvm_config_db::set` <-> `get` key pairs, and UVM factory / `run_test("...")` type strings.
  - Added owning-package scope inheritance for included `.svh` headers (`Workspace::owning_packages`) and declaration `textDocument/codeLens` pills (`Included in package ...`, `N instances`, `Top module`, `M subclasses`, cross-file `base: ...`).
- **VS Code / Open VSX Extension (`svlang.svlang 0.9.1`):**
  - Added dual status bar pills (`Project & Auto-Discovery` + `Linter Control`), a 2-step guided Quick Linter Setup wizard, 3 new Explorer sidebar views (`Project & Compile Order`, `UVM Hierarchy`, and `Lint Triage` grouped by Domain -> Rule -> File), and 1-click surgical external waiver Code Actions (`Waive <RULE> on line / file in .svlang-lint/waivers.json`) + inline rule documentation (`Explain <RULE>`).

## 0.9.0 (2026-12-11)

### 100% EDA-Lean Multi-Standard Conformance, Pure-Rust RDL/SDC/Overlay & Formal Lowering Fixes

- **IEEE 1800-2023 Conformance & Parity (`sv-checks`, `sv-expr`, `sv-netlist`, `sv-btor2`, `svlang-lint`, `svlang-sdk`):**
  - Added IEEE 1800-2023 §6.21 implicitly static procedural variable initializer diagnostics across pure-Rust `sv-checks`, C++23 `sv::sema`, and `svlang-lint` (`CMP-ERR-001`), plus full C++23 negative conformance parity (`6/6` shared negative suites, `38/38` positive suites, `rust_only_fail = 0` on netlist diff gate).
  - Implemented IEEE 1800-2023 §20.9 `$countbits` binding, deduplicated 4-state constant folding, and word-level netlist lowering (`lower_countbits`) across `sv-expr`, `sv-semantic`, and `sv-netlist`.
  - Fixed `sv-netlist` to lower explicit `static` procedural locals inside `always_ff` as persistent initialized `State` registers instead of per-activation temporaries.
  - Fixed `sv-btor2` computed-clock and multi-clock `async_reset` semantics so active asynchronous resets override held register values even when a gated/divided clock has no active edge.
- **Pure-Rust SystemRDL 2.0, IP-XACT XML, SDC 2.1 Multi-Mode & `DesignGraph` Overlays (`svlang-model`):**
  - Added `svlang_model::{rdl, sdc, overlay}` with native SystemRDL 2.0 parsing, field bit-slice overlap & register offset collision diagnostics (`validate_rdl_addrmap`), IEEE 1685 IP-XACT XML canonical parity, multi-mode (`func`/`scan`/`mbist`) SDC 2.1 parsing, and unified multi-domain `DesignGraph` provenance.
- **C++23 `svlang-sdk` (`sv::ir_power`, `sv::ir_rdl`, `sv::ir_sdc`, `sv::sema`):**
  - Added Si2 CPF 2.0 import (`ParseCpf`/`ParseCpfFile`), UPF 3.1 PST validation (`LP-PST-001..005`), level-shifter diagnostics (`LP-LS-001..003`), SystemRDL/IP-XACT overlap & collision validation (`ValidateRdlAddrMap`), and `mbist` SDC mode overlays across C11 ABI and MCP.

## 0.8.1 (2026-12-08)

### `pysvlang` Python Bindings Parity (`crates/svlang`, `crates/svlang-py`)

- **Driver & Preprocessor Parity:** Added `Driver::vcs_compat` (`=?=`/`!?=`) and `Driver::record_unknown_macro_uses` in `svlang`, and exposed `vcs_compat`, `record_unknown_macro_uses`, and `black_box_modules` keyword arguments on `pysvlang.Compilation(...)`.
- **`SourceSpan` & Preprocessor Metadata:** Added `SourceSpan` (`SyntaxNode.span`), `MacroDef` (`SyntaxTree.macro_defs`), `MacroUse` (`SyntaxTree.macro_uses`), `SkippedRange` (`SyntaxTree.skipped_ranges`), and `IncludeEdge` (`SyntaxTree.includes`).
- **OOP Semantic `Design` Model:** Added `Compilation.design()` returning `Design`, `Package`, `Class` (including `interface class`, `extra_base_names`, `implements`, `imports`, `lineage`, `span`), `Property`, `Method`, and `MethodArgument`, plus `format_type()` and `format_scoped_call()` helpers and full `.pyi` type stubs.

## 0.8.0 (2026-12-07)

### SDK Limitations Closure, `SourceSpan`, Multi-Unit Workspace & `sv::sema` OOP Layer

- **`svlang-sdk` (`sv::syntax`, `sv::query`, `sv::sema`) Wave 1–3 upgrades:**
  - $O(1)$ incremental `Scanner::MakeLoc` + lossless leading UTF-8 BOM trivia, `SourceManager` `+incdir+` directory-listing cache + normalized path dedup + `VfsSnapshot` + `ResolveCallSiteLoc`, gated `LexOptions::vcs_compat_ops` (`=?=`/`!?=`), `ParseTokensRecovering()`, standalone `begin [: label] ... end` & labeled generate blocks + `int`/`integer` genvars, 6 IEEE 1800 UVM/CRV grammar additions, preserved `ClassDecl::{is_interface_class, extra_bases, implements_list, imports}`, raised `PreprocessOptions` budgets (`2'000'000` expansions / `256 MiB`) + opt-in `record_metadata` (`MacroDef`, `MacroRef`, `InactiveRange`), and fixed `Preprocessor::ProcessFile` vector-reallocation UAF.
  - Added AST `SourceSpan` (`start`, `end`, `start_offset`, `end_offset`) on declarations, statements, and expressions; Layer-0 `sv::query::FilelistParser` (`-f`, `-F`, `-C`, `+incdir+`, `+define+`, `-v`, `-y`, `+libext+`, `-timescale`, `-uvm`, `-top`, `-G`, `$VAR`/`${VAR}`, `VfsSnapshot`) & `CompilationGraph`; Layer-1 `sv::syntax::WorkspaceDriver` memoized on `AnalysisHost`.
  - Added `sv::sema` OOP/package/type/call layer (`type_format`, `design_index`, `type_resolver`) supporting `FormatDataType`, `FormatScopedCall`, multi-unit package/class-body imports, `interface class`/`implements`/override resolution, `extern` method linking, `TypeOf`, and `BindCall`.
- **Pure-Rust `svlang` (`sv-ir`, `sv-lexer`, `sv-preprocessor`, `sv-source`, `sv-syntax`, `sv-semantic`, `svlang-model`, `svlang-lint`, `svlang-lsp`):**
  - Added leading UTF-8 BOM trivia & optional `vcs_compat` `=?=`/`!?=`, per-`+incdir+` `read_dir` cache, structured `MacroUse::{call_end_origin, args, defined}` (+ `record_unknown_macro_uses`), `-C`/`-timescale`/`+libext+` in `FileList`, workspace include/`skipped` wiring in `svlang-lsp`, `SourceSpan` + `SemanticModel`/`format_type` parity across `sv-semantic`/`svlang-model`/`svlang-lint`, and class-body `import` + `interface class` lookup/hierarchy fixes.
- **SV-RNM & `nettype` Frontend Parity:** Added `nettype ... with <resolve_fn>`, `interconnect`, `wreal`, `shortreal`, and real math constant folding in `svlang-sdk`.

## 0.7.1 (2026-12-04)

### IEEE 1800-2023 Conformance Closure (Rust `svlang` + C++23 `svlang-sdk`)

- **7-construct parity across both Rust and C++23 frontends:** Unpacked `typedef struct` member default initializers (rejecting packed struct & union defaults per §7.2.2/§7.3), multidimensional & sparse `foreach` in both statements and constraints + RTL netlist unrolling (§12.7.3/§18.5.8.1), `function` declarations (`CrossQueueType`/`CrossValType`) and ternary/expression bin selects inside `cross` blocks (§19.6.1.2), single- and multi-token typecasts inside packed ranges (`int'(W)`, `unsigned'(W)`, `8'(W)`, `int unsigned'(W)`, `logic [7:0]'(W)`, `pkg::t'(W)`) with lossless AST cloning (§6.24.1), `wire`/`tri`/`uwire`/`triand`/`trior`/`trireg` package-scoped & parameterized class types (`wire pkg::type name`, `wire pkg::C#(8)::vec_t`) in bodies and ANSI ports (§6.7/§23.2.2.2), typed & size-casted assignment patterns (`T'{...}`, `pkg::T'{...}`, `4'{...}`, `localparam` consteval) and parenthesized assignment expressions `(a = b)` (§10.9/§11.3.6), and parameterized SVA cycle delays & repetitions (`##D`, `##(expr)`, `##pkg::D`, `##[MIN:MAX]`, `##[MIN:$]`, `[*D]`, `[->1:M]`, `[=D]`, `$` formal pass-through, §16.7/§16.8.1/§16.9.2).
- **Tier-1 C++23 SDK conformance (`32/32` conformance suite, `668/668` `sv-tests`):** Added triple-quoted strings `"""..."""`, predefined §20.14 `SV_COV_*` macros & §22.6 boolean `` `ifdef `` expressions, drive strengths, multi-value gate/net delays, pull/switch primitives, `specify`/`config`/`defparam`, nested design elements, bare generate `case`, `timeunit`/`timeprecision`, positional type-parameter overrides, modport expression ports, `wait_order ... else`, `restrict property`, `cover sequence`, multi-clocked properties, `#-#`/`#=#`/`implies`/`iff`/`nexttime`/`s_nexttime`/`s_always`, `:initial`/`:extends`/`:final`, `dist default`, `solve q.size() before`, `covergroup extends`, typed type parameters, `type(expr)` declarations, `const'(expr)`, `double`/`$` `ConstValue`, and non-ANSI module-body `parameter` override forwarding.
- **Tier-2 semantic negative checks (both Rust `svlang` and C++23 `svlang-sdk`):** Added diagnostics for nonblocking `<=` to `const` (§6.20.6), 2-state built-in nets (`wire int`, §6.7.1), duplicate & write-to `foreach` loop variables (§12.7.3), undeclared `default clocking <name>;` (§14.12), unbounded `$` on `s_always` & weak `eventually` (§16.12.11/§16.12.13), plus `interconnect` in subroutines (§6.6.8) and conservative `always_ff` sibling-process multi-driver checks (§9.2.2.4) in Rust `svlang`.
- **Formal lowering & performance:** Added bounded ROBDD cofactor false-combinational-loop breaking (`sv-netlist`), configurable `--x-zero` Btor2 X/Z lowering (`sv-btor2`), and 128-bit inline SBO + word-level fast paths in C++23 `sv::Logic4`.

## 0.7.0 (2026-11-30)

### Linter & IEEE 1800-2023 Conformance Fixes (`svlang-lint`, `sv-semantic`, `sv-checks`)

- **`UVM-CFG-001` / `UVM-CFG-005` specialization typing:** `uvm_config_db#(T)::set`/`get` now keys on canonicalized specialization parameter `T` (`bit[0:0]` == `bit`, `logic[0:0]` == `logic`) per IEEE 1800.2-2020 §C.4.2, eliminating false mismatches on literal values (`1'b1`, `1`, `'1`, `8`) and removing the synthetic `'uvm_config_db::T'` rewrite.
- **`UVM-TLM-001` parent `connect_phase` tracking:** Upgraded to `Check::Mixed` so `mon.ap.connect(scb.ap_imp)` in a parent `uvm_env`/`uvm_agent` (single-file or multi-file) resolves child ports with class-type disambiguation.
- **`UVM-OBJ-003` comment-trivia immunity:** Objection call detection now inspects only non-trivia `Identifier` tokens, preventing comments mentioning `drop_objection` from fabricating phantom objection calls.
- **`SVL-DED-005` (`UnreadClassProperty`) precision:** Fixed unary operators (`!`, `~`, `-`, `&`, `|`) being misclassified as write-only `++`/`--`, fixed RHS indexed/associative-array reads (`arr[k]`) and LHS index expressions (`arr[idx] = v`), added cross-file `.prop` read tracking for public properties, and skipped UVM child component/TLM handles.
- **Quiet optional `$UVM_HOME` in config `library_paths`:** Unset `$UVM_HOME` in `.svlang-lint/config.py` is silently skipped when UVM is already supplied via `-I` or auto-detected, while explicit CLI `--library '$UVM_HOME'` and custom unset env vars still warn.
- **Comma-chained ANSI interface ports (`sv-semantic`):** `module child(input logic clk, my_if b1, b2);` now carries the interface port type cleanly to `b2` instead of leaking `input logic`.
- **Strict IEEE 1800-2023 §8.7 `new` placement (`sv-checks`):** `new(...)` outside a variable declaration initializer or blocking assignment RHS (`return new(x);`, `f(new(42));`) is now diagnosed cleanly.

### Pure-C++23 `svlang-sdk` (`sdk/`, `libsvlang_sdk_c` ABI v1.1)

- Shipped the layered zero-dependency C++23 Hardware/EDA SDK (`sv::base`, `sv::query`, `sv::spine`, `sv::refactor`, `sv::plugin`, `sv::syntax`, `sv::sema`, `sv::ir_rtl`, `sv::ir_power`, `sv::ir_sc`, `sv::ir_sdc`, `sv::ir_rdl`, `sv::db` `.svdb` v2, `sv::views`, `sv::lint` 428/428 parity, `sv::lsp`, `sv::mcp` 2026-07-28, `sv::dap_wcp`), frozen C11 ABI (`libsvlang_sdk_c`), Apache Arrow C Data Interface, and official C++23, Python (PyCapsule), Safe Rust, and TypeScript (`@svlang/sdk`) bindings.

### VS Code / Open VSX Extension (`svlang.svlang` 0.7.0)

- Bundles `svlang 0.7.0` with all compiler and lint precision fixes above.
- Adds syntax highlighting and language configuration for IEEE 1801-2024 **UPF** (`.upf`), Synopsys **SDC** (`.sdc`), and **SystemRDL 2.0** (`.rdl`).
- Adds `svlang.mcp.sdkBinaryPath` and `svlang: Copy MCP Server Config (svlang-cpp mcp)` for one-click AI agent setup with `svlang-sdk`.

## 0.6.2 (2026-11-26)

### Netlist: bit-level combinational-loop check (`sv-netlist`)

Found by proving ChiBench designs equal to their Manticore-vectorized versions with
InFormal miters: 23 vectorized files were refused with "combinational loop detected"
although no bit depends on itself.

- A read of some bits of an `&`, `|`, `^`, `~^` or `~` now depends only on those bits of
  each operand. Vectorized code ORs shifted copies of a vector into one wider value
  (`{g, 1'b0} | {1'b0, g0}`), which no longer looks like a loop.
- A vector built from its own lower bits through an alias (`T = {A[63:0], n}` with
  `A = T`, as in Quartus `lpm_divide`) is followed bit by bit to what drives it. A bit
  that leads back to itself is still a loop.

### Btor2: zero start state option (`sv-btor2`)

- `Options::zero_init`: registers and latches with no known initial value start at 0,
  as Verilator's `--x-initial 0` does, so two designs compared without a reset start
  from the same state. Off by default; `SVLANG_BTOR2_ZERO_INIT=1` turns it on for tools
  that use `Options::default()`.

### Tests

- The LSP test `navigation_and_completion` turns off UVM discovery (`useUvmHome: false`):
  with a UVM copy in `$UVM_HOME` or `~/.cache/svlang` (the pre-push gate fetches one
  there) the real `uvm_sequence_item` answered before the test's stub library, so the
  test failed on any machine that had run the gate once.

## 0.6.1 (2026-11-24)

### Language Server & VS Code / Open VSX Extension Hotfix (`svlang-lsp`, `svlang.svlang`)

- **Eliminated Multi-Repo Cursor / VS Code Freeze Loop**:
  - Refactored `svlang/rtlHierarchy` (`crates/svlang-lsp/src/rtl_trace.rs`, `editors/vscode/src/extension.ts`) to lazy 1-level-at-a-time loading (`TreeItemCollapsibleState.Collapsed`, fetched only when the `RTL Hierarchy` TreeView is visible, and scoped to the active file's git/project root), reducing multi-repo payloads from `72.6 MB` to `< 1 KB`.
  - Made `svlang-lsp` workspace indexing non-blocking (`Arc<RwLock<Workspace>>`) with smart multi-repo parent detection (on-demand subproject warming on file open/navigation) and expanded `SKIP_DIRS` (`references`, `corpus`, `third_party`, `vendor`, `venv`, `build`, `build-*`, `cmake-build-*`, `obj_dir`, `csrc`, `simv.daidir`, `xcelium.d`, `work`, `informal_work`).
  - Optimized `textDocument/semanticTokens/full` from `O(tokens × visible_symbols)` (`~335 ms`) to `O(tokens)` (`< 1 ms` on `uvm_driver.svh`) via precomputed per-scope lookup tables, and preserved indexed file/symbol counts across lint status updates.
- **Fixed `class A extends B` & Package `` `include `` Navigation (`crates/svlang-lsp/src/{index.rs, workspace.rs}`)**:
  - Indexed `type` parameters (`#(type B = base_c)` and `parameter type B = ...`) and `ParamList`-qualified base types (`C #(P)::T`).
  - Linked `` `include "b.svh" `` directives inside `package` scopes to their included header files so `extends pkg::B`, `import pkg::*;`, and `pkg::` completion resolve classes/typedefs declared in `.svh` package headers.
  - Added `extends`/`implements` type-clause filtering (preventing non-type members or same-named wrapper classes `class B extends pkg::B` from shadowing base types) and 5-tier path/git-repo proximity ranking (with `~/.cache/svlang/uvm-core-*/src` fallback when GUI editors lack shell `$UVM_HOME`).

## 0.6.0 (2026-11-23)

### Breaking: Strict 2-Tier `DOM-GRP-NNN` (`3-3-3`) Lint Rule Taxonomy (`svlang-lint`)

- **Standardized 475 Rule & Sub-Rule Signatures (`^(CMP|RTL|SVL|SVA|UVM)-[A-Z]{3}-[0-9]{3}$`)**: Consolidated 105 fragmented prefixes into **5 domains** (`CMP`, `RTL`, `SVL`, `SVA`, `UVM`) and **34 `DOM-GRP` prefixes** with zero legacy aliases:
  - `CMP-ERR-001..002`: Compiler error & warning diagnostics (`Compiler`).
  - `RTL-{CDC,DAT,FSM,SYN}-*`: Synthesizable RTL structure, FSM reachability/deadlocks, CDC, and X-optimism/width rules (`RTL`).
  - `SVL-{CON,COR,COV,DED,DEP,DPI,MNT,NAM,OOP,PRF,PRT,RND,SEC,STY,TYP,WVR}-*`: Core SystemVerilog correctness, types, OOP, concurrency, randomization, coverage, performance, dead code, maintainability, portability, security, deprecated constructs, style, naming, and waivers.
  - `SVA-{FPV,PRP}-*`: Concurrent/immediate SVA assertions and formal-readiness checks (`SVA`).
  - `UVM-{CFG,CMP,DEP,FAC,NAM,OBJ,PHS,PRT,RAL,SEQ,TLM}-*`: IEEE 1800.2 UVM factory, phases, objections, `uvm_config_db`, sequences, TLM/scoreboards, component roles, RAL register models, portability, deprecated APIs, and UVM naming.
- **Orthogonal Category Cleanup & Catalog Completeness**: Replaced overloaded/ad-hoc categories (`Advisory`, `RTL_TB_Bridge`) with 18 deterministic prefix-mapped categories, registered `SVL-WVR-002` (`UnusedWaiver`) in the rule catalog, and added string option metadata extraction (`options::get_str`) for `svlang lint --explain` and `catalog.json`.
- **Prefix Wildcard Selectors (`DOM-*`, `DOM-GRP-*`)**: Added `svlang_lint::rule_selector_matches` supporting trailing `*` prefix wildcards (`RTL-*`, `SVL-CON-*`, `SVA-*`, `UVM-NAM-*`) across CLI `--rule` / `--fix-rule`, `.svlang-lint/config.{py,json}`, `waivers.json`, inline/block waivers (`// svlang-lint:waive`, `// svlang-lint:off`), and VS Code `svlang.lint.select` / `svlang.lint.ignore`.

### Documentation, Storefront & Verification Tooling

- **Catalog & Documentation Overhaul**: Regenerated `docs/rules/README.md` with **Domains (`DOM-*`)** and **Prefix & Category Matrix (`DOM-GRP-*`)** tables, updated `README.md`, `CONTRIBUTING.md`, `docs/`, `crates/svlang-lint/README.md`, and overhauled the `svlang.svlang` VS Code Marketplace / Open VSX storefront page (`editors/vscode/README.md`).
- **3-Tier Verification & Gate Cleanup**: Wired `regex_gate.py` against `configurable_naming_engine.rs` into `tools/gates/prepush.sh --oracles` and removed retired C++ / `dv-*` path references across `tools/`, `python/tests/`, and `third_party/slang/`.

## 0.5.2 (2026-11-23)

### Editor & Language Server (`svlang-lsp`, `svlang.svlang`)

- **Mode 1 Out-of-the-Box Default**: `svlang.lint.trigger` now defaults to `"off"` with new `svlang.diagnostics.syntaxAndSemantics: true`. Code browsing, semantic highlighting, `` `ifdef `` dimming, RTL/signal tracing, and live IEEE 1800-2023 syntax & semantic compiler checks (`SV-CMP-001`, `"source": "svlang"`) run automatically, while static lint rules run on demand via `svlang: Lint Current File / Project Now` or when `lint.trigger` is set to `"onSave"` / `"onType"`.
- **Standalone Compiler Cascade Filtering**: Unconfigured editor buffers suppress missing-include and unresolved external `import` symbol cascades while keeping syntax errors and local semantic diagnostics.

### Lint Rule Precision & Presets (`svlang-lint`)

- **IEEE 1800-2023, AscentLint/RTL, & UVM Fixes (19 Rules)**:
  - `SV-BAN-001`: Flags only legacy `reg` declarations; never flags active IEEE 1800 `wire` nets.
  - `SV-DEP-003`: Exempts `#delay` clock generators (`always #5ns clk = ~clk;`) and multi-wait behavioral processes.
  - `SV-TIM-002`: Flags only unitless nonzero `#delay` controls; never flags `always_ff @(posedge clk)`, `assert #0`, `#1step`, or explicit time literals (`#10ns`).
  - `SV-ASC-001`: Uses IEEE 1800-2023 §7.8.6 default-return semantics, excludes fixed-size unpacked arrays, and recognizes `.exists(...)` guards.
  - `SV-FSM-002` / `SV-FSM-003`: Requires a clocked `<=` state register with at least one transition edge so combinational enum decoders are never misclassified as deadlocked FSMs.
  - `SV-TYP-001` & `SV-TYP-008`: Fixed swapped signed/unsigned message arguments, skipped `<error>` types, and exempted `$bits`, `$clog2`, `$countones`, `$size`, `.size()`/`.num()`/`.len()`, and non-negative `localparam`s.
  - Refined `SV-PRF-010`, `SV-COR-005`, `SV-COR-020`, `SV-CON-011`, `UVM-CFG-006`, `SV-STR-001`, `SVA-RST-001`, `SV-ENC-001`, `SV-OOP-008`, `SV-OOP-012`, `SEC-LOG-001`, and `SV-MOD-001` (standalone `.svh`/`.vh` headers).
- **Preset Reclassification**: Moved house-style/naming rules (`SV-STY-009`, `SV-NAM-001..003`, `SVA-ACT-001`, `SVA-LBL-001`, `SV-TYP-013`, `SV-PKG-001`) to `style` and opinionated checks (`SV-ASC-001`, `SV-PRF-006`, `SVA-CYC-001`, `SVA-RST-001`, `SV-STR-001`, `SV-ENC-001`, `SV-OOP-009`, `SV-RCE-001`) to `advisory`.

### Elaboration Fixes (`sv-semantic`)

Found while settling the last differences between `svcc`'s SystemC output and
Verilator on open-source RTL (fpnew in cvfpu and cv32e40p).

- **Power operator in a sized parameter** (11.6.1, Table 11-21):
  `localparam logic [51:0] P = 2**51` was evaluated at the 32-bit width of the
  literal `2` and held 0. The base of `**` is now context-determined, like the
  left operand of a shift.
- **Type argument sized with the wrong parameters** (6.20.3, 23.10): for
  `child #(.T(out_t))` where `out_t` is a typedef of the parent that depends on
  the parent's parameters, the child's ports were sized with the parent's
  *default* parameter values. Type arguments now carry the parameter values of
  the instance they were written in.

## 0.5.1 (2026-11-22)

### Elaboration Fixes (`sv-semantic`, `sv-expr`, `sv-ir`)

Found by converting 2,184 modules of open-source RTL with `svcc` and comparing
the result against a simulator. Each one changed the elaborated design, and so
the netlist, without a diagnostic.

- **Generate condition with a reduction operator** (27.5, 11.4.9):
  `if (|P) ... else ...` elaborated neither branch, because the elaboration-time
  evaluator had no `&`, `|`, `^` (and negated) prefix operators. It now takes
  the branch the value selects.
- **Fill literal as the default of a sized parameter** (5.7.1, 6.20.2):
  `parameter logic [W-1:0] P = '1` had the value 1 in the elaborated design
  (the printed hierarchy was already right). `'0`, `'1`, `'x` and `'z` now set
  every bit of the context they are sized by, also inside `?:` and operators.
- **Select on a packed struct member with its own range** (7.2.1, 11.5.1): for
  `logic [23:16] m`, `s.m[22:16]` was indexed against `[7:0]` and lowered as
  out of range (x). `PackedField` gains `bounds`, the member's declared range,
  and selects use it. This adds a public field to `sv_ir::PackedField`.

## 0.5.0 (2026-11-22)

### Compiler Front-End Fixes (`sv-lexer`, `sv-syntax`, `sv-semantic`)

Found by running `svlang check` and an event-driven simulator's front end over
the same 1,102 SystemVerilog test files and reading IEEE 1800-2023 for every
disagreement.

- **Legal code that was rejected, now accepted**: UDP instances with no
  instance name, including the drive-strength and delay forms (29.8);
  transition bins with a repetition and no `=>`, such as `(5 [*2])` (19.5.2);
  a constraint expression that starts with a concatenation,
  `{a, b} == {c, d};` (18.5); a based literal whose digits follow a newline
  (5.7.1); `default clocking <name>;` naming an existing block, previously a
  redefinition error (14.12); implicit generate block names such as
  `genblk2[0].genblk1[0]` (27.6); and a later standard's keyword used as a
  plain name under `` `begin_keywords "1364-2005" `` (22.14).
- **Illegal code that was accepted, now reported**: a module instance with no
  instance name (23.3.2); `import p::x;` of a name package `p` does not
  declare (26.3); and an assignment to a `const` variable outside a class
  (6.20.6).

### Workspace Layout (`sv-*` crates)

- **Seven crates extracted from `sv-semantic`**: `sv-bigint` (arbitrary-width
  integer), `sv-fxhash` (hasher), `sv-scopes` (scopes and name checks),
  `sv-ir` (elaborated-design types, constant values, source positions),
  `sv-checks` (syntax-level legality checks), `sv-expr` (typed expression
  binder), and `sv-sva` (property and sequence binder). `sv-semantic`
  re-exports every item at its previous path, so code that uses `svlang` or
  `sv_semantic` needs no change. `sv-semantic` itself is now the elaboration
  core (32.6K -> 14.7K lines).
- **Internal items made reachable across the new crate lines**: 14 helper
  functions and constants and 4 struct fields are now `pub` with
  `#[doc(hidden)]`. They are not part of the supported API.
- **Internal crates declared once** in the root `[workspace.dependencies]`;
  `tools/release/publish_crates.sh --dry-run` now fails when an internal
  dependency's version does not match the workspace version.

## 0.4.0 (2026-11-21)

### IDE / LSP Highlighting, Code Tracing & Control Center (`svlang-lsp` + `svlang.svlang`)

- **Semantic Highlighting & Inactive `` `ifdef `` Dimming**: implemented
  `textDocument/semanticTokens/full` (`namespace`, `class`, `interface`, `type`,
  `enumMember`, `parameter`, `variable`, `property`, `function`, `method`,
  `macro` + `declaration`, `readonly`, `static`, `modification` modifiers) and
  `svlang/inactiveRanges` dimming untaken `` `ifdef `` / `` `ifndef `` /
  `` `elsif `` / `` `else `` regions (`svlang.inactiveRegions.*`), updating live
  when `svlang.compile.defines` changes.
- **RTL Hierarchy, Signal Driver/Load Tracing & Type/Call Hierarchies**:
  implemented `svlang/rtlHierarchy` (workspace module/interface instantiation
  tree), `svlang/traceSignal` (separating procedural, continuous, and
  output-port **Drivers / Writes** from **Loads / Reads**),
  `textDocument/prepareTypeHierarchy` (`supertypes` / `subtypes`), and
  `textDocument/prepareCallHierarchy` (`incomingCalls` / `outgoingCalls`), plus
  Explorer `RTL Hierarchy` and `Signal Trace` sidebar views.
- **Status Bar Control Center & 3-Layer Configuration**: added a context-aware
  clickable `svlang` status bar item + Quick Pick control menu, dynamic
  live-reconfiguration (`svlang/setLintOptions`, `svlang/lintNow`,
  `svlang.lint.trigger`: `onType` / `onSave` / `off`), `EditorOptions`
  (`svlang_lint::EditorOptions`: `requireConfig`, `configPath`,
  `configPreference` `filesystemFirst` vs `editorFirst`, `select`, `ignore`,
  `filelists`, `defines`, `includeDirs`), `source.fixAll.svlang` on-save
  autofix, `.f`/`.vc` filelist syntax support, one-click `Ignore <RULE>` code
  actions, and Atom-Material-inspired die-corner `.sv`/`.v` file icons.

### Linter Precision Fixes (`svlang-lint`)

- **`SV-OOP-011` (`DowncastWithoutDynamicCast`)**: eliminated false positives on
  uncompiled UVM integral/enum typedef casts (such as `uvm_bitstream_t'(1)`) by
  consulting the embedded UVM class API pack (`uvm_api`), excluding value/enum
  typedef suffixes (`_t`, `_e`, `_enum`, `_s`, `_u`), and skipping arithmetic /
  literal / concatenation operands.
- **`SV-DED-006`, `UVM-BAN-001/002`, `SV-DED-001`, `SEC-LOG-001`**: recognized
  mutating queue/collection/IPC method calls (`push_back`, `insert`, `delete`,
  `pop_front`, `put`, …) and indexed LHS roots as property writes in
  `SV-DED-006`; switched `UVM-BAN-001/002` to lexer `Directive` tokens so
  comments and strings never trigger; added syntactic identifier fallback in
  `SV-DED-001` when external imports are uncompiled; and trimmed trivia +
  excluded generic `.key` struct lookups in `SEC-LOG-001`.

## 0.3.0 (2026-11-20)

### Unified `svlang` CLI & `svlang-*` Crate Family

- **Single unified `svlang` binary (`svlang-cli`)**: consolidated all native
  tools (`svlang`, `svlang-lint` / `dv-lint`, `dv-lsp`, `dv-build`,
  `dv-filelist`, `dv-map`) into one zero-async-bloat pure-Rust binary:
  - `svlang check` (with oracle/gate inspection flags replacing `dv-build`)
  - `svlang lint` (static SV/UVM/FPV linter & `--fix`, plus `argv[0]`
    auto-dispatch when symlinked as `svlang-lint`)
  - `svlang lsp` (in-process Language Server Protocol server replacing `dv-lsp`)
  - `svlang filelist` (VCS/Xcelium filelist doctor & normalizer replacing `dv-filelist`)
  - `svlang map` (UVM testbench component hierarchy replacing `dv-map`)
  - plus `preprocess`, `hier`, `cst`, `netlist`, `btor2`, `aiger`, `yosys`, `stages`
- **Retired `dv-*` crate names & made all 14 pure-Rust crates publishable**:
  renamed `dv-model` -> **`svlang-model`**, `dv-lint` -> **`svlang-lint`**,
  `dv-lsp` -> **`svlang-lsp`**, removed `dv-build`/`dv-filelist`/`dv-map`,
  inverted the internal `sv-slang` oracle dependency so zero publishable crates
  reference unpublished C++ bindings, and embedded `crates/svlang-lint/data/`
  directly inside `svlang-lint`.
- **Deliverables**: release archives ship as `svlang-<target>.tar.gz` (one
  `bin/svlang[.exe]` binary + Python SDK); VS Code / Open VSX `svlang.svlang`
  `0.3.0` `.vsix` packages bundle `svlang[.exe]` and launch `svlang lsp` with
  automatic backwards-compatibility for existing `"dv-lsp"` user settings.
- **Retired legacy C++20 linter (`cpp/` + `crates/sv-slang/`)**: deleted the
  51k-LOC C++ linter engine, C ABI FFI bridge, and C++ CI/release jobs;
  migrated end-to-end Python suites (`tests/test_*.py`) and nightly precision
  monitoring directly onto Rust `svlang lint`. Retained only the tiny (~880 LOC)
  opt-in Slang compiler differential dumpers (`tools/oracles/`, `cmake --preset oracles`)
  for IEEE 1800 conformance gates.

## 0.2.0 (2026-11-19)

### New crates and tools

- **`sv-aiger`**: the netlist bit-blasted to an and-inverter graph and
  written as AIGER 1.9, binary or text, with names in the symbol table.
  Assertions are bad states, assumptions are constraints, and liveness
  obligations are justice properties with fairness constraints.
- **`sv-yosys`**: the netlist as a Yosys JSON netlist built from Yosys's own
  word-level cells, for synthesis, equivalence checking and SymbiYosys. The
  tests have Yosys prove the output equivalent to its own reading of the same
  SystemVerilog.
- **`svlang-cli`**: the `svlang` command: `check` (text or JSON), `preprocess`,
  `hier`, `cst`, `netlist`, `btor2`, `aiger`, `yosys` and `stages`, over the
  compile arguments a simulator takes.
- **`svlang-lint` 0.2.0**: unified native SystemVerilog and UVM linter, language
  server (`dv-lsp`), and Python configuration/rule SDK (`svlang_lint`) with
  thread-safe `dv_lint::Session`, Preprocessor Event Table + `TreeLayout`,
  scoped block waivers, and 441 rules (469 catalog entries).
- **`svlang-wasm`** (in the repository, not published): svlang as a 2.5 MB
  WebAssembly module with a playground page.

### Formal

- Concurrent properties are compiled into checks
  (`Netlist::compile_properties`): bounded and unbounded sequences (`[->m:n]`,
  `[=m:n]`, `##[m:$]`, `[*m:$]`), `|->` and `|=>`, `#-#` and `#=#` followed-by,
  property negation `not`, `accept_on` / `reject_on` / `sync_accept_on` /
  `sync_reject_on` aborts, `disable iff`, `until` and `s_until`, `strong(...)`,
  `nexttime`, `eventually`, `always`, and `s_eventually` liveness obligations
  via Glushkov/Thompson NFAs and ROBDD DFAs. Properties can also be bound from
  text after lowering, with optional `:precondition` vacuity and `:witness`
  covers (`PropertyOptions::{precondition_covers, witness_covers}`) and
  `$anyseq` / `$anyconst` / `$allseq` / `$allconst` formal free values.
- The Btor2 writer takes designs it used to refuse: latches, both edges of
  a clock, several declared clocks, clocks computed in the design, and a
  reset held for the first steps. Covers can be written as reachable bad
  states.
- Opt-in lowering switches for two-state tools: `skip_initial_checks` and
  `isunknown_is_false`.
- The Btor2 writer declares an initial value before its state, which the
  reference parser of btor2tools requires.

### Front end

- IEEE 1800-2023 elaboration and lowering across Clause 17 `checker`s (with
  free `rand` variables), Clauses 28–31 `primitive`/UDP + tri-state/pull/array
  gates + `specify` path/timing checks, Clause 33 `config` blocks, Clause 6.6.7/
  6.6.8 `nettype` & `interconnect`, `bind` directives (including `genvar`
  scopes), and Clause 11.4.14 `{<<}` / `{>>}` streaming concatenations.
- IEEE 1800-2023 OOP and semantic checks: `:final` classes, `:initial` /
  `:extends` / `:final` methods and constraints, `extends Base(default)` and
  `super.new(default)` constructor forwarding, `weak_reference`, `covergroup
  extends`, restricted type parameters (`parameter type struct/enum/class`),
  soft packed unions (`union soft packed`), triple-quoted string literals,
  opt-in per-file macro isolation (`Driver::separate_units` /
  `--separate-units`), and unified `ExprBinder` static typing (`0` mismatches
  across 99,712 expressions on `expr_gate.py`).
- A variable with more than one driver is an error (IEEE 1800 6.5).
- A `-top` that names no module is an error; it used to give an empty design.
- An `` `include `` named by a macro no longer loses the token after it, and
  macro text that splits a string literal is an error (22.5.1).
- Three ways the parser or type printer could loop forever or panic on text
  that is not SystemVerilog are fixed, along with mutual parameter/function
  return-dimension cycles.
- Many constructs found by the census of open RTL now lower: check-only
  `initial` blocks, end labels, parameter tables, type parameters in casts,
  package tables, wide structs, streaming concatenation of packed values,
  powers of two, labelled and two-armed asynchronous reset blocks, time
  literals in parameters, `$bits` on unpacked structs/arrays, and more.
  Unknown module instances are errors, not silent holes.
- Enum `next()` and `prev()`, and a variable in scope in its own initializer
  (`e_t t = t.first()` in a `for` loop).
- A part-select written against the declared direction (`a[0:3]` of
  `logic [3:0] a`) is an error (11.5.1); it used to be read as `a[3:0]`.
- A connection to a port the module does not have, and an override of a
  parameter it does not have, are errors; both used to be ignored.
- A member label in an assignment pattern is not a use before declaration.
- A macro may be used inside its own argument.
- An attribute written through a macro (`` `define KEEP (* keep *) ``) is
  recognised.

### Python (`pysvlang`)

- `Netlist.to_aiger()` and `Netlist.to_yosys_json()`; `to_btor2()` gains
  `covers`, `both_edges` and `clocks`.
- `Compilation(..., separate_units=True)` and
  `lower_netlist(compile_properties=True, skip_cycles=N, precondition_covers=True, witness_covers=True, skip_initial_checks=True, isunknown_is_false=True)`.
- The netlist and the design as objects: `Netlist.value()`, `registers`,
  `memories`, `checks`, `liveness`, and `Compilation.scope_tree()`.

### Measured

- [sv-tests](docs/reference/sv-tests.md): all 1,024 tests svlang can judge
  pass.
- [Front-end census](docs/reference/census.md): how much of 15 open designs
  lowers to a netlist, and what blocks the rest.
- [Lowering speed](docs/benchmarks/lowering.md): stage times, memory and
  netlist size for the 1,081 census tops that lower, and `svlang check`
  against slang on the same input.
- `tools/quality/mutate_smoke.py`: tens of thousands of damaged source files,
  none of which may crash or hang the front end.

## 0.1.1 (2026-11-14)

- **`sv-btor2`**: the netlist as a Btor2 transition system for word-level
  model checkers; `svlang::btor2` and `Netlist.to_btor2()` in Python.
- The repository front page describes the svlang library.

## 0.1.0 (2026-11-14)

- First release on crates.io (`svlang`, `sv-source`, `sv-lexer`,
  `sv-preprocessor`, `sv-syntax`, `sv-semantic`, `sv-netlist`) and of
  `pysvlang` on PyPI, with wheels for Linux, macOS and Windows.
