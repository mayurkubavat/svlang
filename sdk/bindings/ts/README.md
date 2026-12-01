# `@svlang/sdk` — Zero-Dependency TypeScript / Node.js SDK

Pure ESM (`.mjs`) Node.js & TypeScript SDK for the native `svlang-cpp mcp` **MCP 2026-07-28** server and **Waveform Control Protocol (WCP)** clients (Surfer, `SV++.app`, `sv::dap_wcp::WcpAdapter`). Ships with **zero external npm dependencies** (`"dependencies": {}`) and strict TypeScript declarations (`src/index.d.ts`) so it runs directly in Node.js (`>=20`) without `npm install`.

## Binary Discovery

`McpClient` resolves `svlang-cpp` automatically in priority order:

1. `options.binPath` passed to `new McpClient({ binPath })` / `McpClient.connect({ binPath })`
2. `SVLANG_CPP_BIN` environment variable
3. Sibling repository builds (`sdk/build/release/apps/cli/svlang-cpp`, `sdk/build/dev/apps/cli/svlang-cpp`)
4. `svlang-cpp` on `PATH`

## Quick Start

```ts
import { McpClient, WcpClient } from "@svlang/sdk";

await using client = await McpClient.connect();

const ws = await client.openWorkspace();
await client.setFile(
  ws.workspace_id,
  "rtl/top.sv",
  "module top(input logic [7:0] din, output logic [7:0] dout); assign dout = ~din; endmodule\n",
  "low",
);
await client.setFile(
  ws.workspace_id,
  "pwr/top.upf",
  "upf_version 3.1\ncreate_power_domain PD_TOP -include_scope\n",
  "medium",
);

const graph = await client.buildGraph(ws.workspace_id, "top");
const page = await client.listEntities(ws.workspace_id, graph.graph_id, { limit: 25 });
const cone = await client.faninCone(graph.graph_id, "/top/dout", { maxDepth: 8 });
const crossings = await client.powerCrossings(graph.graph_id);

// Cross-probe the structural fanin cone directly into Surfer / SV++.app via WCP:
const wcp = new WcpClient({ delimiter: "\0" });
const frame = wcp.encode(wcp.highlightConeFromSlice(cone, { direction: "fanin", color: "#ff9900" }));
```

## Public API

### `McpClient` / `SvlangMcpClient` (`@svlang/sdk/mcp`)

- **Lifecycle & Raw RPC:** `McpClient.connect(opts?)`, `initialize()`, `ping()`, `listTools()`, `callTool(name, args?, opts?)`, `request(method, params?, opts?)`, `notify(method, params?)`, `close()`, `[Symbol.asyncDispose]()`
- **Cooperative Cancellation:** Every request/helper accepts `{ signal?: AbortSignal }`, emitting `notifications/cancelled` with the in-flight `requestId` and rejecting with `McpRpcError` (`code: -32800`, `aborted: true`) without tearing down the stdio session
- **DB-Free Workspace & DesignGraph:** `openWorkspace()`, `setFile(wsId, path, content, durability?)`, `removeFile(wsId, path)`, `workspaceStatus(wsId)`, `closeWorkspace(wsId)`, `buildGraph(wsId, topModule?)`, `listEntities(wsId, graphId, opts?)` / `listEntities(graphId, opts?)`
- **Structural, Overlay, Power & Lint Analysis:** `faninCone(graphId, target, opts?)`, `fanoutCone(graphId, target, opts?)`, `explainOverlay(graphId, target, schema, property)`, `powerCrossings(graphId, opts?)`, `lintFile(wsId, path, opts?)`, `listPlugins(capability?)`
- **Two-Phase Transactional Refactoring:** `refactorPreview(wsId, opts)` / `previewRefactor(wsId, opts)` -> `refactorApply(wsId, changeId)` / `applyRefactor(wsId, changeId)`
- **MCP 2026-07-28 Tasks (`io.modelcontextprotocol/tasks`):** `getTask(taskId)`, `cancelTask(taskId, reason?)`, `listTasks()`, `sendCancelled(taskOrRequestId, reason?)`
- **Error Classes:** `McpRpcError` (JSON-RPC 2.0 protocol/schema errors, e.g. `-32602`, and cooperative cancellation `-32800`), `McpToolError` (`isError: true` execution errors with structured `.code`)

### `WcpClient` / `WcpCodec` (`@svlang/sdk/wcp`)

- **Command Builders:** `greeting()`, `getItemList()`, `getItemInfo(ids)`, `addVariables(vars)`, `addScope(scope, recursive?)`, `removeItems(ids)`, `setViewportTo(ts)`, `setViewportRange(start, end)`, `setCursor(ts)`, `highlightCone(root, signals, opts?)`, `highlightConeFromSlice(cone, opts?)`, `addMarkers(markers)`, `focusItem(id)`, `setItemColor(id, color)`, `load(source)`, `clear()`, `shutdown()`
- **Framing & Parsing:** `encode(msg, delimiter?)`, `parseMessage(raw)`, `parseResponse(raw)`, `feed(chunk)` (supports both `\0` and `\n` wire delimiters), `WcpProtocolError`

## Running Tests

```bash
node --test sdk/bindings/ts/tests/ts_sdk.test.mjs
```

If TypeScript (`tsc`) is installed:

```bash
tsc -p sdk/bindings/ts/tsconfig.json --noEmit
```
