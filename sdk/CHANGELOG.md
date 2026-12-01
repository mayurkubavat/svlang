# Changelog

All notable changes to `svlang-sdk` (`sdk/`) are documented in this file.

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/), and `svlang-sdk` adheres to semantic versioning for CMake packages (`svlang-sdk`, `svlang`) and the frozen C11 ABI (`SVSDK_ABI_VERSION_MAJOR.MINOR`).

## [0.7.0] — Unreleased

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

## [0.6.x] — Pure-C++23 Compiler Spine Parity

### Added
- **Layer 0 (`sv::base`):** Dense `StrongId<Tag>`, `Result<T>`/`Error`, `Arena`, O(1) epoch-reset `SideTable`, `Context`, 4-state `Logic4`, `VfsOverlay`/`VfsSnapshot`, `CancellationToken`, `sv::Format`, and human/JSON/SARIF diagnostics.
- **Layer 1 (`sv::syntax`, `sv::sema`, `sv::ir_power`):** Full IEEE 1800-2023 SystemVerilog frontend with lossless trivia, constant/const-function evaluation, packed layout resolution, `generate` unrolling, class specialization, and IEEE 1801-2024 (UPF 3.1) parser + low-power checker.
- **Layer 2 (`sv::ir_rtl`, `sv::kdb`):** Topologically ordered word-level SSA `Netlist`, C++23 concept-based `PassManager` (`ConstantFoldPass`, `BlastMemoriesPass`, `DeadCodeElimPass`, `VerifyTopologyPass`), BTOR2/AIGER/Yosys emitters, `.svkdb` v1 persistence, `informal` compiled formal bundles, and BTOR2 counterexample replay testbench generation.
- **Layer 4 (`sv::lint`, `sv::lsp`, `svlang-cpp`):** Static SystemVerilog/UVM linter reaching 100% fixture parity (428/428) and `--fix` rewrite parity (44 rules), zero-dependency LSP 3.17 JSON-RPC server, and `svlang-cpp` standalone CLI.
