# Changelog

All notable changes to `svlang-sdk` (`sdk/`) are documented in this file.

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and `svlang-sdk` adheres to semantic versioning for CMake packages (`svlang-sdk`, `svlang`) and the frozen C11 ABI (`SVSDK_ABI_VERSION_MAJOR.MINOR`).

## [0.10.0] — 2026-12-12

- **Table-Driven `EditionPolicy` & Compile-Time Retirement (`sv::syntax`, `sv::sema`):** Added `sv/syntax/edition.hpp` (`EditionDescriptor`, `LrmFeature`, `EditionPolicy`, `-DSVLANG_MIN_IEEE_EDITION=1364..2023`), per-edition `` `begin_keywords `` keyword delta tables, and clause-indexed diagnostics `E3017`–`E3022`.
- **IEEE 1800-2005 through 1800-2023 Completeness (`sv::syntax`, `sv::sema`):** Added net `alias`, `extern module/interface/program`, `local`/`protected` access control (`E3020`), built-in `std` package, `` `default_nettype none `` (`E3018`), transitive `package export`, `unique0 if`, `default disable iff`, SVA `sequence`/`property`/`local`/default formals, `$inferred_clock`/`$inferred_disable`, full `interface class`/`implements` conformance (`E3019`), `weak_reference#(T)`, `array::map` + `*_index`, semantic `type(x)==type(y)` & `type(expr)`, restricted type parameters (`E3021`), active-branch elaboration severity tasks (`E3022`), `$typename`, and bit-query const-eval (`$countones`/`$countbits`/`$onehot`/`$onehot0`/`$isunknown`).
- **Concurrency, Memory, `sv::analysis`, Rewriter & C11 ABI v1.2:** Added `sv::WorkPool`, AST compaction, Flyweight `CanonicalInstanceBody`, Layer 1.5 `sv::analysis`, lossless `Rewriter`, 33-mutation differential incremental soundness verification, 10 new C11 ABI v1.2 functions with C++/Python/Rust/TypeScript bindings, and strict zero-warning hygiene (`LINKER:-fatal_warnings`, `clang-tidy` `WarningsAsErrors='*'`).

## [0.9.2] — 2026-12-11

- Version sync with `svlang` `0.9.2` ecosystem release (zero C++23 SDK / C11 ABI v1.1 changes).

## [0.9.1] — 2026-12-11

- Version sync with `svlang` `0.9.1` ecosystem release (zero C++23 SDK / C11 ABI v1.1 changes).

## [0.9.0] — 2026-12-11

- **Full IEEE 1800-2023 Negative Conformance & Netlist Parity (`sv::syntax`, `sv::sema`, `sv_lint`):** Implemented `elab_conformance` closing all 27 missing negative SV diagnostics + §6.21 implicitly static procedural variable initializer checks (`6/6` shared negative suites, `38/38` positive suites, `428/428` lint parity, `rust_only_fail = 0`).
- **UPF 3.1 / Si2 CPF 2.0 (`sv::ir_power`):** Added `LP-PST-001..005` PST validation, `LP-LS-001..003` level-shifter validation, multi-`-state` parsing fix, and native Si2 CPF 2.0 import (`ParseCpf`/`ParseCpfFile`).
- **SystemRDL 2.0 / IP-XACT / SDC Multi-Mode (`sv::ir_rdl`, `sv::ir_sdc`, `sv::c_api`, `sv::mcp`):** Added `ValidateRdlAddrMap` field overlap & register address collision diagnostics and `mbist` SDC overlay mode across C11 ABI and MCP.

## [0.8.0] — 2026-12-07

- **Wave 1A (`sv::syntax`):** O(1) incremental `Scanner::MakeLoc`, lossless UTF-8 BOM trivia, `SourceManager` `+incdir+` dir-listing cache + path dedup + `VfsSnapshot` + `ResolveCallSiteLoc`, gated `=?=`/`!?=` VCS ops, `ParseTokensRecovering()`, standalone/labeled `begin ... end` generate blocks + `int`/`integer` genvars, 6 IEEE 1800 UVM/CRV grammar forms, `ClassDecl::{is_interface_class, extra_bases, implements_list, imports}`, raised `PreprocessOptions` budgets + `record_metadata` (`MacroDef`, `MacroRef`, `InactiveRange`), and `ProcessFile` buffer stability fix.
- **Wave 2A (`sv::base`, `sv::query`, `sv::syntax`):** AST `SourceSpan` across decls/stmts/exprs; Layer-0 `FilelistParser` + `CompilationGraph`; Layer-1 `WorkspaceDriver` memoized on `AnalysisHost`.
- **Wave 3A (`sv::sema`):** Canonical `FormatDataType`/`FormatScopedCall`, multi-unit `DesignIndex` (`import`s, `interface class`/`implements`, overrides, `extern` linking), and `TypeResolver` (`ResolveDataType`, `TypeOf`, `BindCall`).
- **SV-RNM (`sv::syntax`, `sv::sema`):** `nettype ... with <resolve_fn>`, `interconnect`, `wreal`, `shortreal`, and real math folding.

## [0.7.1] — 2026-12-04

- **IEEE 1800-2023 Full Conformance (`32/32` conformance + `668/668` `sv-tests`):** Added unpacked `typedef struct` member default initializers (rejecting packed struct/union defaults), multidim/sparse `foreach` in constraints and `ir_rtl` unrolling, `function` inside `cross` blocks, packed-range typecasts + full `CloneExprSimple`, `wire pkg::type` / `uwire`/`triand`/`trior`/`trireg` + `pkg::C#(W)::t`, typed/sized assignment patterns + `(a = b)` `AssignExpr`, parameterized SVA cycle delays/repetitions, 4-state `enum` member evaluation, Tier-1 LRM/corpus constructs (`"""..."""`, `SV_COV_*`, `timeunit`, `type(expr)`, `:initial`/`:extends`/`:final`, `parameter type enum|struct|union|class`, bare generate `case`, `specify`/`config`/`defparam`, `#-#`/`#=#`/`implies`/`iff`/`nexttime`/`s_always`/`restrict`/`cover sequence`, `double`/`$` `ConstValue`), non-ANSI body `parameter` override forwarding, and Tier-2 semantic negative checks.
- **`sv::Logic4` 128-Bit Inline SBO:** Upgraded `sv::Logic4` to 128-bit inline SBO (`kInlineWords = 4`) with word-level `Resize`/`Shl`/`Shr` and zero-copy same-width operators.

## [0.7.0] — 2026-12-01

### Added
- **SDK 5-layer reorganization (`sdk/`):** Reorganized the pure-C++23 compiler spine into `core/`, `frontends/`, `ir/`, `tools/`, `abi/`, `bindings/`, `apps/`, `examples/`, and `skills/`.
- **Frozen v1.0 C11 ABI (`sv::sdk_c` / `libsvlang_sdk_c`, `sv::c_api`):** Added `<svsdk/c_api.h>`, `<svsdk/arrow_abi.h>`, and `<svsdk/plugin_abi.h>` with a linker export firewall (`svsdk_*` only, zero leaked C++ `_Z*` symbols) verified by `scripts/abi_gate.sh`.
- **Zero-copy Apache Arrow C Data Interface (`svsdk_graph_export_entities_arrow`):** Exports 6-column `DesignGraph` entity StructArrays (`entity_id`, `parent_id`, `kind`, `name`, `path`, `width`) directly into PyArrow, DuckDB, Polars, or `arrow-rs`.
- **Header-only C++23 RAII facade (`sv::sdk_cpp`, `<svsdk/session.hpp>`):** `-fno-exceptions -fno-rtti` `std::expected` wrappers (`svsdk::Host`, `Snapshot`, `Graph`, `ArrowTable`, `AtomicChange`, `Registry`) with zero internal `sv/*` header dependencies.
- **Incremental query engine (`sv::query`):** Salsa-style `AnalysisHost`/`AnalysisSnapshot`, `Durability` tiers (`kLow`/`kMedium`/`kHigh`), `Memoize` early cutoff + `changed_at` backdating, `EpochArena` slab rotation, and `CancelReason::kPendingWrite` reader cancellation.
- **Multi-domain design graph & overlays (`sv::spine`):** Universal `EntityId` graph (`DesignGraph`), `CanonicalPath` normalization/globbing, OpenUSD-style layered `OverlayRegistry` + `ExplainValueSource`, bounded fanin/fanout cones, and UPF power-crossing detection.
- **Transactional macro-aware refactoring (`sv::refactor`):** Two-phase `AtomicChange::Preview` -> `ApplyToVfs` with macro-call preservation (`DropsMacroCall`), speculative re-parse verification, and unified diffs.
- **6-SPI plugin microkernel (`sv::plugin`):** Deterministic `PluginRegistry` (`kFrontend`, `kOverlaySchema`, `kPass`, `kBackend`, `kSidecar`, `kProjection`), JSON `PluginManifest` parser, core built-ins, and host-injected `DynamicLoaderFn`.
- **Packaging & standalone examples:** Added `find_package(svlang-sdk 0.7 CONFIG REQUIRED)` alongside `find_package(svlang 0.6 CONFIG REQUIRED)`, `pkg-config` (`svlang-sdk.pc`), umbrella target `sv::sdk`, standalone C11 examples (`c_abi_smoke`, `c_plugin`), co-located component documentation, `llms.txt`, and the `svlang-sdk` agent skill.
- **Phase 2 — Opt-in `.svdb` v2 container (`sv::db`):** Added 64-byte aligned, content-addressed, FNV-1a checksummed `.svdb` v2 binary snapshots preserving `DesignGraph` + `OverlayRegistry` + optional `Netlist`/`PowerIntent` + native `CausalTrace` + out-of-band `SidecarLink` manifests.
- **Phase 2 — SystemC 3.0 & TLM-2.0 frontend (`sv::ir_sc`):** Promoted bidirectional SystemC <-> RTL/UVM emitter/parser into `frontends/systemc/` and added TLM-2.0 socket/hierarchy extraction (`ExtractSystemCHierarchy`, `IngestSystemCToGraph`, `"sc.object"` overlays, `svlang.frontend.systemc` plugin).
- **Phase 2 — Native MCP 2026-07-28 Server SDK (`sv::mcp` + `svlang-cpp mcp`):** Added extensible zero-dep stdio JSON-RPC 2.0 `McpServer` (`RegisterTool`, 15 DB-free tools, opaque handles, `budget_bytes`, read-only snapshot enforcement vs two-phase `AtomicChange`, thread-safe `TaskStore` for `io.modelcontextprotocol/tasks`).
- **Phase 2 — Additive C ABI v1.1 + Official Python & Safe Rust SDKs:** Extended `libsvlang_sdk_c` to ABI v1.1 (`39` `svsdk_*` symbols, 0 leaked `_Z*`: `.svdb` save/load/inspect + SystemC auto-ingestion), and shipped official pure-Python `bindings/python/` (Arrow PyCapsule `__arrow_c_array__`) and zero-external-crate Safe Rust `bindings/rust/` (`svlang-sdk-sys` + `svlang-sdk`).
- **Phase 3 — SDC & SystemRDL/IP-XACT Frontends (`sv::ir_sdc`, `sv::ir_rdl`):** Added Synopsys SDC multi-mode timing constraint parser + OpenUSD-style named overlays (`"sdc.clock:<mode>"`, `"sdc.io_delay:<mode>"`, `"sdc.exception:<mode>"`), SystemRDL 2.0 + IEEE 1685 IP-XACT XML register-map parser (`ParseSystemRdl`, `ParseIpXactXml`, `IngestRdlToGraph`), built-in plugin registrations (`svlang.frontend.sdc`, `svlang.frontend.rdl`), and automatic VFS ingestion in `svsdk_snapshot_build_graph` + `svlang-cpp mcp`.
- **Phase 3 — Views, UI Bridge & DAP/WCP (`sv::views`, `sv::dap_wcp`):** Added Hydra 2.0 lazy `MergingViewIndex`, host-agnostic `UiBridge`/`HeadlessUiBridge` with HITL `UiDecision` lifecycle, DICE-style thread-safe `ArtifactCache`, DAP v1.71 interactive trace stepper (`DapServer`), and Surfer-compatible `WcpServer`.
- **Phase 3 — Official TypeScript/Node.js SDK (`bindings/ts/`, `@svlang/sdk`):** Added zero-external-dep ESM + `.d.ts` TypeScript SDK for MCP 2026-07-28 (`McpClient` with `AbortSignal` & `tasks/get`/`cancel`), `WcpClient`, and `UiBridge` helpers.
- **Naming standardization (Google C++ / Antigravity style):** Renamed `tools/lint/src/rules_wave*.cpp` to domain names (`rules_style_security.cpp`, `rules_types_readability.cpp`, `rules_perf_design.cpp`, `rules_correctness_concurrency.cpp`, `rules_coverage_oop.cpp`, `rules_randomization.cpp`, `rules_methodology.cpp`, `rules_uvm_components.cpp`, `rules_uvm_seq_ral_tlm.cpp`) and all unit test sources to `tests/*_test.cpp`.

## [0.6.x] — Pure-C++23 Compiler Spine Parity

### Added
- **Layer 0 (`sv::base`):** Dense `StrongId<Tag>`, `Result<T>`/`Error`, `Arena`, O(1) epoch-reset `SideTable`, `Context`, 4-state `Logic4`, `VfsOverlay`/`VfsSnapshot`, `CancellationToken`, `sv::Format`, and human/JSON/SARIF diagnostics.
- **Layer 1 (`sv::syntax`, `sv::sema`, `sv::ir_power`):** Full IEEE 1800-2023 SystemVerilog frontend with lossless trivia, constant/const-function evaluation, packed layout resolution, `generate` unrolling, class specialization, and IEEE 1801-2024 (UPF 3.1) parser + low-power checker.
- **Layer 2 (`sv::ir_rtl`, `sv::kdb`):** Topologically ordered word-level SSA `Netlist`, C++23 concept-based `PassManager` (`ConstantFoldPass`, `BlastMemoriesPass`, `DeadCodeElimPass`, `VerifyTopologyPass`), BTOR2/AIGER/Yosys emitters, `.svkdb` v1 persistence, `informal` compiled formal bundles, and BTOR2 counterexample replay testbench generation.
- **Layer 4 (`sv::lint`, `sv::lsp`, `svlang-cpp`):** Static SystemVerilog/UVM linter reaching 100% fixture parity (428/428) and `--fix` rewrite parity (44 rules), zero-dependency LSP 3.17 JSON-RPC server, and `svlang-cpp` standalone CLI.
