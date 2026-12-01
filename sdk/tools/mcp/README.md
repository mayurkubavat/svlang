# `sv::mcp` — Unified Native Pure-C++23 MCP 2026-07-28 Server SDK

Zero-dependency Model Context Protocol (`2026-07-28`) JSON-RPC 2.0 server library compiled under `-std=c++23 -fno-exceptions -fno-rtti`. Speaks newline-delimited JSON-RPC 2.0 over stdio (`RunStdio`) or in-process (`HandleLine`) with zero direct filesystem I/O, zero HTTP/socket dependencies, and zero external process spawning.

## CMake Target & Dependencies

- **Target:** `sv::mcp` (`sv_mcp`, static library, `EXPORT_NAME mcp`)
- **Public dependencies:** `sv::base`, `sv::query`, `sv::syntax`, `sv::sema`, `sv::ir_rtl`, `sv::ir_power`, `sv::spine`, `sv::lint`, `sv::refactor`, `sv::plugin`
- **Public headers:**
  - `include/sv/mcp/task_store.hpp`
  - `include/sv/mcp/server.hpp`

External domain tools (`svpp`, `informal`, `svcc`, `sv_db`, `sv_ir_sc`, user apps) plug directly into one unified server via `McpServer::RegisterTool(...)` without creating circular SDK dependencies.

## Key Types (`namespace sv::mcp`)

- **`TaskStatus` / `TaskRecord` / `TaskStore` (`task_store.hpp`):**
  - Thread-safe durable `2026-07-28` `io.modelcontextprotocol/tasks` state store (`working`, `input_required`, `completed`, `failed`, `cancelled`).
  - Each task owns an `sv::CancellationSource`; `CancelTask` (invoked by `tasks/cancel` or `notifications/cancelled`) immediately signals the task's `sv::CancellationToken` with `CancelReason::kUserRequested`.
- **`ToolSpec` / `ToolCallResult` / `WorkspaceContext` / `McpServer` (`server.hpp`):**
  - **Architectural read-only snapshot enforcement:** `read_only == true` tools receive only an immutable `const query::AnalysisSnapshot*` (`host == nullptr`, `mutable_plugins == nullptr`); mutating tools explicitly declare `read_only = false`.
  - **Deterministic prompt-cache stability:** `tools/list` emits all built-in and extension tools strictly sorted by `name` with JSON Schema 2020-12 (`"additionalProperties": false`) and `annotations.readOnlyHint`.
  - **Bounded `budget_bytes` slicing & pagination:** `design_entities`, `design_fanin_cone`, `design_fanout_cone`, `power_crossings`, `lint_file`, `workspace_status`, and `refactor_preview` cap response payload size cleanly while preserving valid RFC 8259 JSON.
  - **Two-phase transactional refactoring:** `refactor_preview` (`read_only = true`) validates edits via `sv::refactor::AtomicChange` (overlaps, macro-call drops, speculative SystemVerilog re-parse) and returns an opaque `change_id`; `refactor_apply` (`read_only = false`) commits atomically to `AnalysisHost` only when `ok == true` and the workspace revision is unchanged.

## Protocol Methods & Built-In Tools

- **Protocol:** `initialize` (`2026-07-28`), `notifications/initialized`, `ping`, `tools/list`, `tools/call`, `notifications/cancelled`, `tasks/get`, `tasks/cancel`, `tasks/list`.
- **Built-in SDK tools (15):** `workspace_open`, `workspace_set_file`, `workspace_remove_file`, `workspace_status`, `workspace_close`, `design_build_graph`, `design_entities`, `design_fanin_cone`, `design_fanout_cone`, `overlay_explain`, `power_crossings`, `lint_file`, `refactor_preview`, `refactor_apply`, `plugins_list`.

## Usage

```cpp
#include <iostream>
#include "sv/mcp/server.hpp"

sv::mcp::McpServer server;
(void)server.RegisterTool(
    sv::mcp::ToolSpec{
        .name = "custom_ping",
        .description = "Example read-only extension tool.",
        .input_schema_json = R"({"type":"object","properties":{},"additionalProperties":false})",
        .output_schema_json = R"({"type":"object"})",
        .read_only = true,
    },
    [](std::string_view /*args*/, sv::mcp::WorkspaceContext& ctx,
       const sv::CancellationToken& /*cancel*/) {
      return sv::mcp::ToolCallResult::Ok(
          ctx.read_only ? R"({"ok":true,"mode":"ro"})" : R"({"ok":true,"mode":"rw"})");
    });

// In-process dispatch or stdio loop:
// return server.RunStdio(std::cin, std::cout);
```

## Tests

- [`tests/mcp_test.cpp`](../../tests/mcp_test.cpp) (`sv_mcp_test`)
