# `tools/` — Developer Tooling, Protocol Servers & Static Analysis Libraries

Layer 4 developer-tooling libraries built on top of `sv::syntax`, `sv::sema`, `sv::ir_rtl`, `sv::spine`, and `sv::views`. All four libraries compile with `-std=c++23 -fno-exceptions -fno-rtti`, have zero third-party dependencies, and are thread-safe per session.

## Components

| Directory | CMake Target | Dependencies | Responsibility |
| --- | --- | --- | --- |
| [`lint/`](lint/README.md) | `sv::lint` | `sv::base`, `sv::syntax`, `sv::sema`, `sv::ir_rtl` | Static SystemVerilog/UVM linter (`DOM-GRP-NNN` taxonomy, wildcard selectors, inline/block waivers, macro-safe `--fix` engine, fixed-point rewriter, JSON output). |
| [`lsp/`](lsp/README.md) | `sv::lsp` | `sv::base`, `sv::syntax`, `sv::sema`, `sv::lint` | Zero-dependency LSP 3.17 JSON-RPC 2.0 server (`LspServer`) supporting live diagnostics, symbols, definition, hover, code actions (`--fix`), and `svlang/status`. |
| [`mcp/`](mcp/README.md) | `sv::mcp` | `sv::base`, `sv::query`, `sv::spine`, `sv::lint`, `sv::refactor`, `sv::plugin` | Extensible native MCP 2026-07-28 stdio JSON-RPC 2.0 server (`McpServer`, `TaskStore`) with 15 DB-free tools, opaque handles, `budget_bytes`, read-only snapshot enforcement vs two-phase `AtomicChange`, and `io.modelcontextprotocol/tasks`. |
| [`dap_wcp/`](dap_wcp/README.md) | `sv::dap_wcp` | `sv::base`, `sv::spine`, `sv::db`, `sv::views` | DAP v1.71 interactive trace debugger (`DapServer` over sim/formal `CausalTrace`) and Surfer-compatible Waveform Control Protocol server (`WcpServer` driving `UiBridge`). |

## Verification

```bash
ctest --preset dev -R "sv_(lint_lsp|mcp|views_dap_wcp)_test" --output-on-failure
```
