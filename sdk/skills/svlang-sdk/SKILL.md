---
name: svlang-sdk
description: Build EDA tools, custom analysis passes, microkernel plugins, C11/C++23/Python/Rust/TypeScript bindings, SystemVerilog + UPF + SystemC + SDC + SystemRDL/IP-XACT analyzers, Arrow columnar pipelines, macro-safe refactoring tools, and LSP/MCP/DAP/WCP servers on top of svlang-sdk. Use whenever authoring code against sv::* C++23 SDK libraries, svsdk/* C11 ABI headers, or svsdk::* C++23 RAII wrappers.
---

# svlang-sdk Engineering Skill

`svlang-sdk` (v0.7.0) is a zero-dependency, pure-C++23 and frozen-C11-ABI Hardware/EDA compiler SDK covering IEEE 1800-2023 SystemVerilog parsing/elaboration, word-level RTL netlists, IEEE 1801-2024 (UPF 3.1) power intent, IEEE 1666-2023 SystemC 3.0 & TLM-2.0, Synopsys SDC multi-mode timing overlays, SystemRDL 2.0 / IEEE 1685 IP-XACT register maps, opt-in `.svdb` v2 snapshots, Hydra 2.0 `MergingViewIndex` / `UiBridge` / DICE `ArtifactCache`, a multi-domain `DesignGraph` with OpenUSD-style layered overlays, a 6-SPI plugin microkernel, Apache Arrow C Data Interface columnar export, Salsa-style incremental queries, macro-aware transactional refactoring, and native LSP/MCP/DAP/WCP servers.

## Reference Routing Table

Read **only** the reference document(s) needed for your task:

| Task / Question | Reference Document |
| :--- | :--- |
| Choosing CMake targets (`sv::sdk_c`, `sv::sdk_cpp`, `sv::sdk`, or individual `sv::*` libraries), enforcing the 5-layer include DAG, or wiring `find_package` / `pkg-config` | [`references/architecture.md`](references/architecture.md) |
| Calling the frozen v1.0 C11 ABI (`svsdk/c_api.h`), using the header-only C++23 RAII facade (`svsdk/session.hpp`), managing handle ownership, or passing `abi_gate.sh` | [`references/c_abi.md`](references/c_abi.md) |
| Navigating `DesignGraph`, normalizing `CanonicalPath`s, distinguishing `kNet` vs `kVar`, authoring `LayerPrecedence` overlays, explaining provenance, tracing cones, or finding UPF power crossings | [`references/overlays_and_spine.md`](references/overlays_and_spine.md) |
| Building built-in or out-of-tree plugins across the 6 SPIs, writing `PluginManifest` JSON, populating `svsdk_plugin_descriptor_v1`, or injecting a host `DynamicLoaderFn` | [`references/plugins.md`](references/plugins.md) |
| Exporting entity tables zero-copy via `svsdk_graph_export_entities_arrow` (`ARROW_C_DATA_INTERFACE`), implementing safe Arrow `release` ownership, or importing into Python `pyarrow` / DuckDB / Polars | [`references/arrow_data_plane.md`](references/arrow_data_plane.md) |
| Driving `AnalysisHost` / `AnalysisSnapshot`, tuning `Durability` tiers, writing `Memoize` queries with early cutoff & `changed_at` backdating, handling `kPendingWrite` cancellation, or running macro-safe `AtomicChange` edits | [`references/refactoring_and_query.md`](references/refactoring_and_query.md) |

## Golden Rules & Invariants

Violating any of these will fail `scripts/gate.sh` or `scripts/abi_gate.sh`:

1. **`-fno-exceptions -fno-rtti` everywhere**: All core C++23 targets (`svlang_apply_strict_cxx`) and `svsdk/session.hpp` compile with `-fno-exceptions -fno-rtti -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wsign-conversion -Werror`. Return `sv::Result<T>` / `sv::Status` (`std::expected`) internally and `svsdk_status_t` + optional `svsdk_error_t** out_err` across the C ABI.
2. **Zero third-party dependencies**: No Boost, fmt, nlohmann_json, libarrow, or protobuf in `sdk/`. JSON, Arrow C Data Interface structs (`svsdk/arrow_abi.h`), FNV-1a hashing, and strict parsers are self-contained.
3. **Zero direct filesystem I/O or process/dlopen calls in core libraries**:
   - Core query/compiler/spine/refactor layers operate strictly on immutable `sv::VfsSnapshot` buffers, never direct disk I/O.
   - `core/`, `frontends/`, `ir/`, `tools/`, and `abi/` must NEVER call `system`, `popen`, `fork`, `vfork`, `exec*`, `posix_spawn`, or `dlopen`. Dynamic shared-library loading belongs exclusively in an outer host callback (`sv::plugin::DynamicLoaderFn`).
4. **Acyclic 5-layer `#include` DAG**: Never add upward or cross-layer `#include "sv/..."` edges (checked by regex in `scripts/gate.sh` step `[1/7]`). Every public header must also be self-contained (`all_verify_interface_header_sets`).
5. **Opaque C ABI & MLIR-style ownership naming**:
   - External C, Python, Rust, Go, and ABI-stable C++ consumers link `sv::sdk_c` (`libsvlang_sdk_c`) or `sv::sdk_cpp` (`<svsdk/session.hpp>`) — never internal `sv/*` headers.
   - Functions named `*_create`, `*_take`, or returning `out_*` transfer ownership to the caller (free with matching `*_destroy` or `svsdk_string_destroy`). Functions returning `const char*` (e.g. `svsdk_error_message`) return borrowed views tied to the parent handle's lifetime.
   - `libsvlang_sdk_c` must export **only** `svsdk_*` C symbols (zero leaked C++ `_Z*` symbols).
6. **Arrow C Data Interface `release` contract**: Every successful `svsdk_graph_export_entities_arrow` call initializes both `out_schema` and `out_array` with non-null `release` callbacks. Consumers (or PyArrow `_import_from_c`) MUST invoke `array.release(&array)` and `schema.release(&schema)` exactly once, and `release` sets itself to `NULL`.
7. **Macro-safe, two-phase `AtomicChange`**: Never mutate source text directly from lint findings. Always stage edits in `AtomicChange` (or `svsdk_change_t`), validate with `reject_macro_drops = true` and `verify_parse = true`, and commit all-or-nothing.

## Build, Install & Gate Commands

Run from `/path/to/svlang/sdk` (out-of-source builds are enforced; never run `cmake .`):

```bash
# Configure, build, verify self-contained headers, and run CTest (Debug)
cmake --preset dev
cmake --build --preset dev
cmake --build --preset dev --target all_verify_interface_header_sets
ctest --preset dev --output-on-failure

# Sanitizer and optimized presets
cmake --preset asan-ubsan && cmake --build --preset asan-ubsan && ctest --preset asan-ubsan --output-on-failure
cmake --preset tsan       && cmake --build --preset tsan       && ctest --preset tsan --output-on-failure
cmake --preset release    && cmake --build --preset release    && ctest --preset release --output-on-failure

# Install CMake package configs (svlang + svlang-sdk) and pkg-config (svlang-sdk.pc)
cmake --install build/release --prefix /tmp/svlang-sdk-prefix

# C ABI header hygiene (C11 + C++23) & exported-symbol firewall audit
./scripts/abi_gate.sh
./scripts/abi_gate.sh --headers-only        # fast syntax-only check without a built .so/.dylib
./scripts/abi_gate.sh --lib /path/to/libsvlang_sdk_c.dylib

# Full 7-step release verification gate (format, DAG, dev, clang-tidy, ASan/UBSan, TSan, Release, ABI gate, install + C11 examples)
./scripts/gate.sh
```

## Quick Choosing Guide: Which Surface Should I Target?

- **Writing an external tool in C11, Python, Rust, TypeScript/Node.js, or Go (or shipping an ABI-stable C++ plugin/app)**: Link `sv::sdk_c` (`<svsdk/c_api.h>`, `<svsdk/arrow_abi.h>`, `<svsdk/plugin_abi.h>`), header-only `sv::sdk_cpp` (`<svsdk/session.hpp>`), `bindings/python/`, `bindings/rust/`, or `bindings/ts/` (`@svlang/sdk` over `svlang-cpp mcp` / WCP).
- **Writing an in-tree or tightly coupled C++23 compiler/simulator/verifier**: Link `sv::sdk` (umbrella) or minimal per-layer targets (`sv::base`, `sv::query`, `sv::syntax`, `sv::sema`, `sv::ir_rtl`, `sv::ir_power`, `sv::ir_sc`, `sv::ir_sdc`, `sv::ir_rdl`, `sv::spine`, `sv::plugin`, `sv::refactor`, `sv::db`, `sv::views`, `sv::kdb`, `sv::lint`, `sv::lsp`, `sv::mcp`, `sv::dap_wcp`).
