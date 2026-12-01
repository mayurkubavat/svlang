# Deep-Dive Examples (Roadmap)

This directory is reserved for Phase 2/3 production-pattern examples that go beyond the minimal C11 getting-started smoke tests.

> **Status**: No runnable standalone binaries are checked into `examples/deep_dives/` yet. All planned entries below are roadmap items; the underlying SDK APIs they exercise are already implemented, tested in `sdk/tests/`, and documented in [`../../skills/svlang-sdk/references/`](../../skills/svlang-sdk/references/).

## Planned Deep-Dive Examples

| Planned Example | Target Phase | SDK Capabilities Covered | Available Reference Today |
| :--- | :---: | :--- | :--- |
| `cpp23_raii_session/` | Phase 2 | Header-only `<svsdk/session.hpp>` (`sv::sdk_cpp`), `svsdk::Host`, `svsdk::Snapshot`, `svsdk::Graph`, `svsdk::ArrowTable`, `-fno-exceptions -fno-rtti` `std::expected` error handling | [`references/c_abi.md`](../../skills/svlang-sdk/references/c_abi.md) & `tests/c_api_test.cpp` |
| `arrow_pyarrow_zero_copy/` | Phase 2 | Python `ctypes` + `pyarrow.Array._import_from_c` zero-copy import of `svsdk_graph_export_entities_arrow` into DuckDB / Polars / PyArrow tables | [`references/arrow_data_plane.md`](../../skills/svlang-sdk/references/arrow_data_plane.md) |
| `power_crossing_overlays/` | Phase 2 | Multi-domain `DesignGraph` over [`sample_alu.sv`](../resources/sample_alu.sv) + [`sample_power.upf`](../resources/sample_power.upf), `LayerPrecedence` overrides, `ExplainValueSource`, `FindPowerCrossings`, and bounded `FaninCone` | [`references/overlays_and_spine.md`](../../skills/svlang-sdk/references/overlays_and_spine.md) & `tests/spine_plugin_test.cpp` |
| `macro_safe_refactor/` | Phase 2 | Two-phase `AtomicChange::Preview` -> `ApplyToVfs` / `svsdk_change_apply_to_host`, macro-drop rejection (`drops_macro_call`), speculative re-parse verification, and unified diff emission | [`references/refactoring_and_query.md`](../../skills/svlang-sdk/references/refactoring_and_query.md) & `tests/refactor_test.cpp` |
| `incremental_query_host/` | Phase 3 | `sv::query::AnalysisHost` durability tiers (`kLow`/`kMedium`/`kHigh`), `Memoize` early cutoff + `changed_at` backdating, `CancelReason::kPendingWrite`, and `EpochArena` slab reclamation | [`references/refactoring_and_query.md`](../../skills/svlang-sdk/references/refactoring_and_query.md) & `tests/query_test.cpp` |
| `host_dynamic_plugin_loader/` | Phase 3 | Parsing JSON `PluginManifest` files (`ParsePluginManifestJson`) and loading out-of-tree C11 plugins via a host-supplied `DynamicLoaderFn` (`dlopen` outside core libraries) | [`references/plugins.md`](../../skills/svlang-sdk/references/plugins.md) |

## Runnable Alternatives Today

- For compiling and running external consumer code today, start with [`../getting_started/README.md`](../getting_started/README.md) (`c_abi_smoke` and `c_plugin`).
- For full C++23 usage patterns of every API listed above, see the SDK's self-contained unit test suites under `sdk/tests/`:
  - `tests/c_api_test.cpp` (C ABI, `svsdk/session.hpp`, Arrow export, C plugins)
  - `tests/spine_plugin_test.cpp` (`DesignGraph`, `OverlayRegistry`, `PluginRegistry`)
  - `tests/query_test.cpp` (`AnalysisHost`, `Memoize`, cancellation, `EpochArena`)
  - `tests/refactor_test.cpp` (`AtomicChange`, macro guards, speculative parse)
