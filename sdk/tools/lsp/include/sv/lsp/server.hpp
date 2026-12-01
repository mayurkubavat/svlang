// =============================================================================
// sv/lsp/server.hpp — Pure-C++23 LSP 3.17 Language Server over `sv::syntax`/`sv::lint`
// =============================================================================
// Zero third-party dependencies (`-std=c++23 -fno-exceptions -fno-rtti`).
// Provides an incremental per-URI document cache, live diagnostics publishing,
// `textDocument/documentSymbol`, `textDocument/definition`, `textDocument/hover`,
// `textDocument/codeAction` (safe `--fix`), and `svlang/status`.
// =============================================================================

#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "sv/lint/linter.hpp"

namespace sv::lsp {

struct IndexedSymbol {
  std::string name;
  std::string detail;      ///< e.g. "module", "class extends uvm_component", "function"
  uint32_t lsp_kind = 13;  ///< LSP SymbolKind (2=Module, 5=Class, 12=Function, 13=Variable).
  std::string uri;
  uint32_t line = 0;    ///< 0-based LSP line.
  uint32_t column = 0;  ///< 0-based LSP column.
};

struct DocumentEntry {
  std::string uri;
  std::string text;
  int32_t version = 0;
  std::vector<IndexedSymbol> symbols;
  lint::LintResult lint_result;
};

/// Stateful LSP 3.17 server engine testable in-process (`HandleJsonRpc`) or over stdio
/// (`RunStdio`).
class LspServer {
 public:
  LspServer() = default;

  /// Processes a single JSON-RPC 2.0 request/notification payload and returns zero or more
  /// outbound JSON-RPC messages (responses + `textDocument/publishDiagnostics` notifications).
  [[nodiscard]] std::vector<std::string> HandleJsonRpc(std::string_view message_json);

  /// Runs the standard `Content-Length` framed JSON-RPC stdio loop until `exit` or EOF.
  int RunStdio(std::FILE* in = stdin, std::FILE* out = stdout);

  [[nodiscard]] bool ShouldExit() const noexcept { return exit_requested_; }
  [[nodiscard]] size_t OpenDocumentCount() const noexcept { return docs_.size(); }

 private:
  void IndexDocument(DocumentEntry& doc);
  [[nodiscard]] std::string BuildPublishDiagnostics(const DocumentEntry& doc) const;
  [[nodiscard]] std::string WordAtPosition(std::string_view text, uint32_t line0,
                                           uint32_t char0) const;

  std::unordered_map<std::string, DocumentEntry> docs_;
  lint::LintOptions lint_opts_;
  bool shutdown_requested_ = false;
  bool exit_requested_ = false;
};

}  // namespace sv::lsp
