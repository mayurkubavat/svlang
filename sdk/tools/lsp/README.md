# `sv::lsp` — Pure-C++23 LSP 3.17 Language Server

Zero-dependency Language Server Protocol 3.17 JSON-RPC 2.0 engine layered over `sv::syntax`, `sv::sema`, and `sv::lint`. Maintains an incremental per-URI document cache and supports both in-process JSON-RPC dispatch (`HandleJsonRpc`) for embedding/testing and `Content-Length` framed stdio transport (`RunStdio`).

## CMake Target & Dependencies

- **Target:** `sv::lsp` (`sv_lsp`, static library)
- **Public dependencies:** `sv::lint`, `sv::sema`, `sv::syntax`, `sv::base`
- **Public header:** `include/sv/lsp/server.hpp`

## Key Types & Functions (`namespace sv::lsp`)

- **`IndexedSymbol`:** `name`, `detail`, `lsp_kind`, `uri`, `line`, `column` (0-based LSP coordinates)
- **`DocumentEntry`:** `uri`, `text`, `version`, `symbols`, `lint_result`
- **`LspServer`:**
  - `HandleJsonRpc(message_json)` — handles `initialize`, `shutdown`, `exit`, `textDocument/didOpen`, `didChange`, `didClose`, `documentSymbol`, `definition`, `hover`, `codeAction` (safe `--fix`), and `svlang/status`; returns outbound responses + `textDocument/publishDiagnostics` notifications
  - `RunStdio(in, out)` — runs the framed stdio JSON-RPC loop until `exit` or EOF
  - `ShouldExit()`, `OpenDocumentCount()`

## Usage

```cpp
#include "sv/lsp/server.hpp"

sv::lsp::LspServer server;
auto responses = server.HandleJsonRpc(
    R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
// Or run over stdio:
// return server.RunStdio();
(void)responses;
```

## Tests

- [`tests/test_lint_lsp.cpp`](../../tests/test_lint_lsp.cpp) (`sv_lint_lsp_test`)
