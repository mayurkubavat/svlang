/// @file
/// @brief Unified Native Pure-C++23 MCP 2026-07-28 Server SDK
///
///
/// Zero-dependency, `-fno-exceptions -fno-rtti` Model Context Protocol (MCP)
/// server engine speaking newline-delimited JSON-RPC 2.0 over stdio or in-process
/// (`HandleLine`):
///   1. Opaque high-entropy UUID handles (`workspace_id`, `graph_id`, `change_id`,
///      `task_id`) with zero direct filesystem I/O.
///   2. Architectural read-only snapshot enforcement: `read_only == true` tools
///      receive only an immutable `const query::AnalysisSnapshot*` (`host == nullptr`),
///      while mutating tools explicitly declare `read_only == false`.
///   3. Two-phase transactional refactoring (`refactor_preview` -> `refactor_apply`)
///      backed by `sv::refactor::AtomicChange` with overlap, macro-drop, and
///      speculative SystemVerilog re-parse verification.
///   4. Bounded `budget_bytes` slicing & pagination on hierarchy, cones, and lint.
///   5. Deterministic sorted `tools/list` for LLM prompt-cache stability.
///   6. Extensible `RegisterTool` SPI so downstream tools (`svpp`, `informal`,
///      `svcc`, `sv_db`, `sv_ir_sc`, user apps) plug into one unified MCP server.
///   7. `2026-07-28` `io.modelcontextprotocol/tasks` durable `TaskStore` wired to
///      `tasks/get`, `tasks/cancel`, `tasks/list`, and `notifications/cancelled`.

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <iosfwd>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

#include "sv/base/cancel.hpp"
#include "sv/base/error.hpp"
#include "sv/base/ids.hpp"
#include "sv/mcp/task_store.hpp"
#include "sv/plugin/registry.hpp"
#include "sv/query/host.hpp"
#include "sv/refactor/atomic_change.hpp"
#include "sv/spine/design_graph.hpp"

namespace sv::mcp {

/// Declarative specification for a built-in or extension MCP tool.
struct ToolSpec {
  /// Identifier name.
  std::string name;
  /// Human-readable description.
  std::string description;
  std::string input_schema_json;  ///< Strict JSON Schema 2020-12 (`"additionalProperties": false`).
  std::string output_schema_json;  ///< Structured output JSON Schema.
  bool read_only = true;           ///< Architectural contract: read-only snapshot vs mutating host.
  /// Supports async task.
  bool supports_async_task = false;
};

/// Result returned by a built-in or custom MCP tool handler.
struct ToolCallResult {
  /// True when representing an error outcome.
  bool is_error = false;
  std::string structured_json;         ///< Emitted in `structuredContent` + stringified fallback.
  std::string text_summary;            ///< Optional human summary override for `content[0].text`.
  std::optional<std::string> task_id;  ///< Present when upgraded to a 2026-07-28 MCP Task.

  /// Ok.
  [[nodiscard]] static ToolCallResult Ok(std::string json, std::string summary = {});
  /// Error.
  [[nodiscard]] static ToolCallResult Error(std::string_view code, std::string_view message);
};

/// Host context passed to `CustomToolHandler` invocations.
///
/// Architectural read-only contract:
///   - When `ToolSpec::read_only == true`, `host` and `mutable_plugins` are ALWAYS
///     `nullptr`; the handler receives only an immutable pinned `snapshot` and
///     read-only `plugins`.
///   - When `ToolSpec::read_only == false`, `host` and `mutable_plugins` expose
///     mutable access to the active `AnalysisHost` and `PluginRegistry`.
struct WorkspaceContext {
  /// Workspace id.
  std::string workspace_id;
  /// Read only.
  bool read_only = true;
  /// Snapshot.
  const query::AnalysisSnapshot* snapshot = nullptr;
  /// Host.
  query::AnalysisHost* host = nullptr;
  /// Plugins.
  const plugin::PluginRegistry* plugins = nullptr;
  /// Mutable plugins.
  plugin::PluginRegistry* mutable_plugins = nullptr;
  /// Default budget bytes.
  size_t default_budget_bytes = 65536;
};

/// Extension callback registered via `McpServer::RegisterTool`.
using CustomToolHandler = std::function<ToolCallResult(
    std::string_view args_json, WorkspaceContext& ctx, const CancellationToken& cancel)>;

/// Unified pure-C++23 native MCP 2026-07-28 server SDK engine.
class McpServer {
 public:
  /// Constructs a `McpServer` instance.
  explicit McpServer(size_t default_budget_bytes = 65536);
  ~McpServer() = default;

  McpServer(const McpServer&) = delete;
  McpServer& operator=(const McpServer&) = delete;
  McpServer(McpServer&&) = delete;
  McpServer& operator=(McpServer&&) = delete;

  /// Registers a custom extension tool into this server.
  /// Rejects empty names, duplicate names, or empty handlers.
  [[nodiscard]] Status RegisterTool(ToolSpec spec, CustomToolHandler handler);

  /// Processes a single newline-delimited JSON-RPC 2.0 line.
  /// Returns `std::nullopt` for JSON-RPC notifications (messages without `"id"`)
  /// or blank lines.
  [[nodiscard]] std::optional<std::string> HandleLine(std::string_view json_rpc_line);

  /// Runs the newline-delimited JSON-RPC 2.0 stdio transport loop until EOF.
  int RunStdio(std::istream& in, std::ostream& out);

  /// Tasks.
  [[nodiscard]] TaskStore& Tasks() noexcept { return tasks_; }
  /// Tasks.
  [[nodiscard]] const TaskStore& Tasks() const noexcept { return tasks_; }

  /// Plugins.
  [[nodiscard]] plugin::PluginRegistry& Plugins() noexcept { return plugins_; }
  /// Plugins.
  [[nodiscard]] const plugin::PluginRegistry& Plugins() const noexcept { return plugins_; }

  /// Default budget bytes.
  [[nodiscard]] size_t DefaultBudgetBytes() const noexcept { return default_budget_bytes_; }
  /// Returns `true` when is initialized.
  [[nodiscard]] bool IsInitialized() const noexcept { return initialized_; }

 private:
  struct WorkspaceEntry {
    std::string id;
    uint32_t ttl_ms = 300000;
    std::unique_ptr<query::AnalysisHost> host;
  };

  struct CachedGraphEntry {
    std::string graph_id;
    std::string workspace_id;
    Revision revision = 0;
    std::shared_ptr<const spine::DesignGraph> graph;
  };

  struct PendingChangeEntry {
    std::string change_id;
    std::string workspace_id;
    Revision base_revision = 0;
    uint64_t base_tree_hash = 0;
    refactor::AtomicChange change;
    refactor::PreviewOptions options;
    bool ok = false;
    bool applied = false;
  };

  struct RegisteredTool {
    ToolSpec spec;
    CustomToolHandler handler;
    bool is_builtin = false;
  };

  void RegisterBuiltinTools();
  void AddBuiltinTool(ToolSpec spec, CustomToolHandler handler);
  void RegisterWorkspaceTools();
  void RegisterDesignTools();
  [[nodiscard]] WorkspaceEntry* FindWorkspace(std::string_view workspace_id);
  [[nodiscard]] const WorkspaceEntry* FindWorkspace(std::string_view workspace_id) const;
  [[nodiscard]] const CachedGraphEntry* FindGraph(std::string_view graph_id) const;
  [[nodiscard]] std::string ResolveDefaultWorkspaceId() const;

  size_t default_budget_bytes_ = 65536;
  bool initialized_ = false;
  std::string last_workspace_id_;
  TaskStore tasks_;
  plugin::PluginRegistry plugins_;
  std::map<std::string, RegisteredTool, std::less<>> tools_;
  std::unordered_map<std::string, WorkspaceEntry> workspaces_;
  std::unordered_map<std::string, CachedGraphEntry> graphs_;
  std::unordered_map<std::string, PendingChangeEntry> pending_changes_;
};

}  // namespace sv::mcp
