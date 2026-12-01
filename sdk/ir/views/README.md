# `sv::views` — Lazy Merging View Index, Content-Addressed Artifact Cache & Host-Agnostic Semantic UI Bridge

Zero-dependency C++23 (`-fno-exceptions -fno-rtti`) view-composition, content-addressed caching, and UI state synchronization library for `svlang-sdk`.

## CMake Target & Dependencies

- **Target:** `sv::views` (`sv_views`, static library, `EXPORT_NAME views`)
- **Public dependencies:** `sv::base`, `sv::spine`, `sv::db`
- **Public headers:**
  - `include/sv/views/ui_bridge.hpp`
  - `include/sv/views/merging_view.hpp`
  - `include/sv/views/artifact_cache.hpp`

## Key Components (`namespace sv::views`)

- **Semantic UI Bridge (`ui_bridge.hpp`):**
  - `UiState` (`"schema":"svsdk.ui_state/1"`): active panel, waveform viewport `[t_start, t_end]` with primary/secondary cursors, watched signals, highlighted causal cone, selected scope, annotations (`UiAnnotation`), human-in-the-loop decision cards (`UiDecision`), and monotonic `revision`.
  - Strongly-typed `UiCommand` `std::variant` (`CmdSetPanel`, `CmdFocusTime`, `CmdAddSignals`, `CmdRemoveSignals`, `CmdSetWatchedSignals`, `CmdHighlightCone`, `CmdSelectScope`, `CmdAddAnnotation`, `CmdClearAnnotations`, `CmdProposeDecision`, `CmdResolveDecision`, `CmdDismissDecision`) with strict RFC 8259 JSON round-trip (`ToJson` / `FromJson`).
  - `UiBridge` abstract interface and thread-safe `HeadlessUiBridge` implementation with zero GUI, HTTP, or socket dependencies.
- **Hydra-2.0-Style Lazy Composition (`merging_view.hpp`):**
  - `MergingViewIndex` lazily fuses a static `const sv::spine::DesignGraph&`, attached `const sv::db::CausalTrace*` sidecars, and an optional `const UiState*` without mutating or copying the underlying design.
  - `ResolveValueAtTime(entity, time)` resolves the latest causal event with `time_or_cycle <= time` in `O(log E)` per entity.
  - `QueryViewport(query, ui, cancel)` returns a glob-filtered, paginated, `budget_bytes`-bounded `MergedViewportPage` fusing static RTL kinds/widths, resolved UPF power domains, applied overlay schemas, live values/drivers, and UI cone highlights.
- **DICE-Style Content-Addressed Artifact Cache (`artifact_cache.hpp`):**
  - `ArtifactKey` (`source_tree_hash`, `dep_files_hash`, `tool_id`, `options_hash`) with deterministic 64-bit FNV-1a `ComputeDigest()` and `ArtifactKeyHash`.
  - Thread-safe `ArtifactCache` (`std::mutex` + LRU eviction) with strict `max_bytes` budget enforcement (`Put`, `Get`, `Contains`, `Clear`, `Stats`, `MaxBytes`).

## Tests

- [`tests/views_dap_wcp_test.cpp`](../../tests/views_dap_wcp_test.cpp)
