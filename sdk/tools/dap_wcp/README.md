# `sv::dap_wcp` — Waveform Control Protocol (WCP) & Debug Adapter Protocol (DAP v1.71)

Zero-dependency C++23 (`-fno-exceptions -fno-rtti`) protocol adapters driving `sv::views::UiBridge`, `sv::views::MergingViewIndex`, `sv::spine::DesignGraph`, and `sv::db::CausalTrace` with zero HTTP, socket, or external process dependencies.

## CMake Target & Dependencies

- **Target:** `sv::dap_wcp` (`sv_dap_wcp`, static library, `EXPORT_NAME dap_wcp`)
- **Public dependencies:** `sv::base`, `sv::spine`, `sv::db`, `sv::views`
- **Public headers:**
  - `include/sv/dap_wcp/wcp.hpp`
  - `include/sv/dap_wcp/dap.hpp`

## Protocols (`namespace sv::dap_wcp`)

- **Surfer-Compatible Waveform Control Protocol (`WcpServer`):**
  - Pure JSON message handler (`HandleMessage(std::string_view)`) synchronizing a `sv::views::UiBridge` with optional `DesignGraph` path validation.
  - Supports `greeting`, `get_item_list`, `add_variables`, `remove_items`, `set_cursor`, `focus_time`, `highlight_cone`, `add_annotation`, and `get_state` (`UiState::ToJson()`).
- **Debug Adapter Protocol v1.71 (`DapServer`):**
  - Pure JSON-RPC DAP handler (`HandleRequest(std::string_view)`) stepping forward and backward across simulation (`origin == "sim"`) and formal BTOR2/SMT counterexample (`origin == "formal"`) `CausalTrace` witnesses.
  - Resolves live signal values via `sv::views::MergingViewIndex::ResolveValueAtTime`, exposes `"Signals"` and `"Overlays"` variable scopes, supports `driver(<path>)` / `<path>` evaluation, time breakpoints (`setBreakpoints` / `continue`), and automatically updates the attached `UiBridge` cursor and causal cone on every step.
  - Supports `initialize`, `launch`, `configurationDone`, `setBreakpoints`, `threads`, `stackTrace`, `scopes`, `variables`, `next`, `stepIn`, `stepBack`, `continue`, `evaluate`, and `disconnect`.

## Tests

- [`tests/views_dap_wcp_test.cpp`](../../tests/views_dap_wcp_test.cpp)
