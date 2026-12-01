# `tools/` — Static Linter & Language Server Libraries

Layer 4 developer-tooling libraries built on top of `sv::syntax`, `sv::sema`, and `sv::ir_rtl`. Both libraries compile with `-std=c++23 -fno-exceptions -fno-rtti`, have zero third-party dependencies, and are thread-safe per session.

## Components

| Directory | CMake Target | Dependencies | Responsibility |
| --- | --- | --- | --- |
| [`lint/`](lint/README.md) | `sv::lint` | `sv::base`, `sv::syntax`, `sv::sema`, `sv::ir_rtl` | Static SystemVerilog/UVM linter (`DOM-GRP-NNN` taxonomy, wildcard selectors, inline/block waivers, macro-safe `--fix` engine, fixed-point rewriter, JSON output). |
| [`lsp/`](lsp/README.md) | `sv::lsp` | `sv::base`, `sv::syntax`, `sv::sema`, `sv::lint` | Zero-dependency LSP 3.17 JSON-RPC 2.0 server (`LspServer`) supporting live diagnostics, symbols, definition, hover, code actions (`--fix`), and `svlang/status`. |

## Verification

```bash
ctest --preset dev -R sv_lint_lsp_test --output-on-failure
```
