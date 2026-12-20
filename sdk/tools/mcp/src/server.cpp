/// @file
/// @brief Native MCP 2026-07-28 JSON-RPC 2.0 server transport, tool registry, and dispatcher.

#include "sv/mcp/server.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <istream>
#include <memory>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mcp_internal.hpp"
#include "sv/base/cancel.hpp"
#include "sv/base/error.hpp"
#include "sv/base/format.hpp"
#include "sv/base/json.hpp"
#include "sv/mcp/task_store.hpp"
#include "sv/plugin/registry.hpp"
#include "sv/query/host.hpp"

namespace sv::mcp {

namespace {

constexpr std::string_view kProtocolVersion = "2026-07-28";
constexpr std::string_view kServerName = "svlang-sdk";
constexpr std::string_view kServerVersion = "0.8.0";
constexpr int32_t kJsonRpcParseError = -32700;
constexpr int32_t kJsonRpcInvalidRequest = -32600;
constexpr int32_t kJsonRpcMethodNotFound = -32601;
constexpr int32_t kJsonRpcInvalidParams = -32602;

using sv::base::EscapeJson;
using sv::base::JsonValue;
using sv::base::ParseJson;

bool IsBlankLine(std::string_view s) noexcept {
  for (const char ch : s) {
    if (std::isspace(static_cast<unsigned char>(ch)) == 0) {
      return false;
    }
  }
  return true;
}

std::string MakeJsonRpcResult(std::string_view id_json, std::string_view result_json) {
  return sv::Format(R"({"jsonrpc":"2.0","id":{},"result":{}})", id_json, result_json);
}

std::string MakeJsonRpcError(std::string_view id_json, int32_t code, std::string_view message) {
  return sv::Format(R"({"jsonrpc":"2.0","id":{},"error":{"code":{},"message":{}}})", id_json, code,
                    EscapeJson(message));
}

bool LooksLikeJsonObjectOrValue(std::string_view s) noexcept {
  size_t i = 0;
  while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i])) != 0) {
    ++i;
  }
  if (i >= s.size()) {
    return false;
  }
  const char c = s[i];
  return c == '{' || c == '[' || c == '"' || c == '-' || (c >= '0' && c <= '9') ||
         s.substr(i).starts_with("true") || s.substr(i).starts_with("false") ||
         s.substr(i).starts_with("null");
}

std::optional<std::string> CheckRequiredFromSchema(std::string_view schema_json,
                                                   const JsonValue& args) {
  if (schema_json.empty()) {
    return std::nullopt;
  }
  const auto parsed = ParseJson(schema_json);
  if (!parsed.has_value() || !parsed->IsObject()) {
    return std::nullopt;
  }
  const auto req = parsed->GetStringArray("required");
  if (!req.has_value()) {
    return std::nullopt;
  }
  for (const std::string& field : *req) {
    const JsonValue* val = args.Find(field);
    if (val == nullptr || val->IsNull()) {
      return sv::Format("missing required argument '{}'", field);
    }
  }
  return std::nullopt;
}

std::string SerializeToolCallResult(const ToolCallResult& res, const TaskStore& tasks) {
  const std::string structured =
      LooksLikeJsonObjectOrValue(res.structured_json) ? res.structured_json : "{}";
  const std::string& text = res.text_summary.empty() ? structured : res.text_summary;

  std::string out;
  out.reserve(structured.size() + text.size() + 128);
  out.append("{\"isError\":");
  out.append(res.is_error ? "true" : "false");
  out.append(R"(,"content":[{"type":"text","text":)");
  out.append(EscapeJson(text));
  out.append("}],\"structuredContent\":");
  out.append(structured);
  if (res.task_id.has_value()) {
    if (const auto rec = tasks.GetTask(*res.task_id); rec.has_value()) {
      out.append(",\"task\":");
      out.append(TaskStore::DumpTaskJson(*rec));
    } else {
      out.append(",\"taskId\":");
      out.append(EscapeJson(*res.task_id));
    }
  }
  out.push_back('}');
  return out;
}

}  // namespace

ToolCallResult ToolCallResult::Ok(std::string json, std::string summary) {
  return ToolCallResult{
      .is_error = false,
      .structured_json = std::move(json),
      .text_summary = std::move(summary),
      .task_id = std::nullopt,
  };
}

ToolCallResult ToolCallResult::Error(std::string_view code, std::string_view message) {
  const std::string json =
      sv::Format(R"({"error":{"code":{},"message":{}}})", EscapeJson(code), EscapeJson(message));
  return ToolCallResult{
      .is_error = true,
      .structured_json = json,
      .text_summary = sv::Format("{}: {}", code, message),
      .task_id = std::nullopt,
  };
}

McpServer::McpServer(size_t default_budget_bytes)
    : default_budget_bytes_(std::max(default_budget_bytes, detail::kMinEffectiveBudget)) {
  (void)plugins_.RegisterCoreBuiltins();
  RegisterBuiltinTools();
}

Status McpServer::RegisterTool(ToolSpec spec, CustomToolHandler handler) {
  if (spec.name.empty()) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, "MCP tool name must not be empty"));
  }
  if (!handler) {
    return std::unexpected(Error::Make(ErrorCode::kInvalidOption,
                                       sv::Format("MCP tool '{}' has null handler", spec.name)));
  }
  if (tools_.contains(spec.name)) {
    return std::unexpected(
        Error::Make(ErrorCode::kInvalidOption, sv::Format("duplicate MCP tool '{}'", spec.name)));
  }
  std::string key = spec.name;
  tools_.emplace(std::move(key), RegisteredTool{
                                     .spec = std::move(spec),
                                     .handler = std::move(handler),
                                     .is_builtin = false,
                                 });
  return OkStatus();
}

void McpServer::AddBuiltinTool(ToolSpec spec, CustomToolHandler handler) {
  std::string key = spec.name;
  tools_.emplace(std::move(key), RegisteredTool{
                                     .spec = std::move(spec),
                                     .handler = std::move(handler),
                                     .is_builtin = true,
                                 });
}

McpServer::WorkspaceEntry* McpServer::FindWorkspace(std::string_view workspace_id) {
  const auto it = workspaces_.find(std::string(workspace_id));
  if (it == workspaces_.end()) {
    return nullptr;
  }
  return &it->second;
}

const McpServer::WorkspaceEntry* McpServer::FindWorkspace(std::string_view workspace_id) const {
  const auto it = workspaces_.find(std::string(workspace_id));
  if (it == workspaces_.end()) {
    return nullptr;
  }
  return &it->second;
}

const McpServer::CachedGraphEntry* McpServer::FindGraph(std::string_view graph_id) const {
  const auto it = graphs_.find(std::string(graph_id));
  if (it == graphs_.end()) {
    return nullptr;
  }
  return &it->second;
}

std::string McpServer::ResolveDefaultWorkspaceId() const {
  if (!last_workspace_id_.empty() && workspaces_.contains(last_workspace_id_)) {
    return last_workspace_id_;
  }
  if (!workspaces_.empty()) {
    return workspaces_.begin()->first;
  }
  return {};
}

void McpServer::RegisterBuiltinTools() {
  RegisterWorkspaceTools();
  RegisterDesignTools();
}

std::optional<std::string> McpServer::HandleLine(std::string_view json_rpc_line) {
  if (IsBlankLine(json_rpc_line)) {
    return std::nullopt;
  }

  const auto parsed = ParseJson(json_rpc_line);
  if (!parsed.has_value()) {
    return MakeJsonRpcError("null", kJsonRpcParseError, parsed.error().message);
  }
  if (!parsed->IsObject()) {
    return MakeJsonRpcError("null", kJsonRpcInvalidRequest,
                            "JSON-RPC message must be a JSON object");
  }

  const JsonValue& req = *parsed;
  const JsonValue* id_val = req.Find("id");
  const bool is_notification = (id_val == nullptr);
  const std::string id_json = is_notification ? std::string{"null"} : id_val->ToJson();

  const auto method_opt = req.GetString("method");
  if (!method_opt.has_value() || method_opt->empty()) {
    if (is_notification) {
      return std::nullopt;
    }
    return MakeJsonRpcError(id_json, kJsonRpcInvalidRequest, "missing required string 'method'");
  }
  const std::string_view method = *method_opt;
  const JsonValue* params = req.Find("params");

  // --- Notifications ---
  if (method == "notifications/initialized" || method == "initialized") {
    initialized_ = true;
    if (is_notification) {
      return std::nullopt;
    }
    return MakeJsonRpcResult(id_json, "{}");
  }

  if (method == "notifications/cancelled") {
    if (params != nullptr && params->IsObject()) {
      const std::string reason(params->GetString("reason").value_or("cancelled by client"));
      if (const auto tid = params->GetString("taskId"); tid.has_value() && !tid->empty()) {
        (void)tasks_.CancelTask(*tid, reason);
      }
      if (const JsonValue* req_id = params->Find("requestId"); req_id != nullptr) {
        if (req_id->IsString() && !req_id->str_val.empty()) {
          (void)tasks_.CancelTask(req_id->str_val, reason);
        } else if (req_id->IsIntLike()) {
          (void)tasks_.CancelTask(req_id->ToJson(), reason);
        }
      }
    }
    if (is_notification) {
      return std::nullopt;
    }
    return MakeJsonRpcResult(id_json, "{}");
  }

  // --- Standard MCP Lifecycle ---
  if (method == "initialize") {
    initialized_ = true;
    const std::string res = sv::Format(
        R"({"protocolVersion":{},"serverInfo":{"name":{},"version":{}},"capabilities":{"tools":{},"experimental":{"io.modelcontextprotocol/tasks":{}}}})",
        EscapeJson(kProtocolVersion), EscapeJson(kServerName), EscapeJson(kServerVersion));
    return MakeJsonRpcResult(id_json, res);
  }

  if (method == "ping") {
    return MakeJsonRpcResult(id_json, "{}");
  }

  // --- Deterministic Sorted Tool Discovery ---
  if (method == "tools/list") {
    std::string out = R"({"tools":[)";
    bool first = true;
    for (const auto& [name, entry] : tools_) {
      if (!first) {
        out.push_back(',');
      }
      first = false;
      out.append("{\"name\":");
      out.append(EscapeJson(entry.spec.name));
      out.append(",\"description\":");
      out.append(EscapeJson(entry.spec.description));
      out.append(",\"inputSchema\":");
      out.append(entry.spec.input_schema_json);
      out.append(",\"outputSchema\":");
      out.append(entry.spec.output_schema_json);
      out.append(R"(,"annotations":{"readOnlyHint":)");
      out.append(entry.spec.read_only ? "true" : "false");
      out.append("}}");
    }
    out.append("]}");
    return MakeJsonRpcResult(id_json, out);
  }

  // --- Tool Invocation ---
  if (method == "tools/call") {
    if (params == nullptr || !params->IsObject()) {
      return MakeJsonRpcError(id_json, kJsonRpcInvalidParams,
                              "tools/call requires a 'params' JSON object");
    }
    const auto tool_name_opt = params->GetString("name");
    if (!tool_name_opt.has_value() || tool_name_opt->empty()) {
      return MakeJsonRpcError(id_json, kJsonRpcInvalidParams,
                              "tools/call requires non-empty string 'params.name'");
    }
    const auto tool_it = tools_.find(*tool_name_opt);
    if (tool_it == tools_.end()) {
      return MakeJsonRpcError(id_json, kJsonRpcInvalidParams,
                              sv::Format("unknown tool '{}'", *tool_name_opt));
    }

    JsonValue empty_args;
    empty_args.kind = JsonValue::Kind::kObject;
    const JsonValue* args_ptr = params->Find("arguments");
    if (args_ptr == nullptr) {
      args_ptr = &empty_args;
    } else if (!args_ptr->IsObject()) {
      return MakeJsonRpcError(id_json, kJsonRpcInvalidParams,
                              "tools/call 'params.arguments' must be a JSON object");
    }

    const RegisteredTool& reg = tool_it->second;
    if (const auto missing = CheckRequiredFromSchema(reg.spec.input_schema_json, *args_ptr);
        missing.has_value()) {
      return MakeJsonRpcError(id_json, kJsonRpcInvalidParams, *missing);
    }

    // Polymorphic required-argument checks for built-ins accepting one-of targets.
    if (reg.is_builtin) {
      if (reg.spec.name == "design_fanin_cone" || reg.spec.name == "design_fanout_cone" ||
          reg.spec.name == "overlay_explain") {
        const bool has_eid = args_ptr->GetUint("entity_id").has_value();
        const auto path_opt = args_ptr->GetString("path");
        const bool has_path = path_opt.has_value() && !path_opt->empty();
        if (!has_eid && !has_path) {
          return MakeJsonRpcError(
              id_json, kJsonRpcInvalidParams,
              sv::Format("tool '{}' requires either 'entity_id' or 'path'", reg.spec.name));
        }
      } else if (reg.spec.name == "refactor_preview") {
        const bool has_edits = args_ptr->Find("edits") != nullptr;
        const auto from_lint = args_ptr->GetString("from_lint_file");
        const bool has_lint = from_lint.has_value() && !from_lint->empty();
        if (!has_edits && !has_lint) {
          return MakeJsonRpcError(
              id_json, kJsonRpcInvalidParams,
              "tool 'refactor_preview' requires either 'edits' or 'from_lint_file'");
        }
      }
    }

    // Build WorkspaceContext with architectural read-only snapshot enforcement.
    WorkspaceContext ctx;
    ctx.read_only = reg.spec.read_only;
    ctx.plugins = &plugins_;
    ctx.mutable_plugins = reg.spec.read_only ? nullptr : &plugins_;
    ctx.default_budget_bytes = default_budget_bytes_;

    std::string target_ws_id;
    if (const auto explicit_ws = args_ptr->GetString("workspace_id");
        explicit_ws.has_value() && !explicit_ws->empty()) {
      target_ws_id = std::string(*explicit_ws);
    } else if (!reg.is_builtin) {
      target_ws_id = ResolveDefaultWorkspaceId();
    }

    std::optional<query::AnalysisSnapshot> pinned_snapshot;
    if (!target_ws_id.empty()) {
      if (WorkspaceEntry* ws = FindWorkspace(target_ws_id); ws != nullptr) {
        ctx.workspace_id = ws->id;
        pinned_snapshot.emplace(ws->host->Snapshot());
        ctx.snapshot = &*pinned_snapshot;
        if (!reg.spec.read_only) {
          ctx.host = ws->host.get();
        }
      }
    }

    // Support 2026-07-28 MCP Task upgrade when `params.task` is provided on async-capable tools.
    const JsonValue* task_param = params->Find("task");
    std::optional<std::string> active_task_id;
    CancellationToken cancel_token = CancellationToken::None();
    if (task_param != nullptr && task_param->IsObject() && reg.spec.supports_async_task) {
      const uint32_t ttl_ms = static_cast<uint32_t>(task_param->GetUint("ttl").value_or(300000u));
      const uint32_t poll_ms =
          static_cast<uint32_t>(task_param->GetUint("pollInterval").value_or(500u));
      auto [tid, tok] = tasks_.CreateTask(reg.spec.name, ttl_ms, poll_ms);
      active_task_id = std::move(tid);
      cancel_token = std::move(tok);
    }

    const std::string args_serialized = args_ptr->ToJson();
    ToolCallResult call_res = reg.handler(args_serialized, ctx, cancel_token);

    if (active_task_id.has_value()) {
      if (call_res.is_error) {
        (void)tasks_.FailTask(*active_task_id, call_res.text_summary.empty()
                                                   ? call_res.structured_json
                                                   : call_res.text_summary);
      } else {
        (void)tasks_.CompleteTask(*active_task_id, call_res.structured_json);
      }
      call_res.task_id = std::move(active_task_id);
    }

    if (is_notification) {
      return std::nullopt;
    }
    return MakeJsonRpcResult(id_json, SerializeToolCallResult(call_res, tasks_));
  }

  // --- 2026-07-28 `io.modelcontextprotocol/tasks` ---
  if (method == "tasks/get") {
    if (params == nullptr || !params->IsObject()) {
      return MakeJsonRpcError(id_json, kJsonRpcInvalidParams,
                              "tasks/get requires a 'params' object with 'taskId'");
    }
    const auto tid = params->GetString("taskId");
    if (!tid.has_value() || tid->empty()) {
      return MakeJsonRpcError(id_json, kJsonRpcInvalidParams,
                              "tasks/get requires non-empty string 'params.taskId'");
    }
    const auto rec = tasks_.GetTask(*tid);
    if (!rec.has_value()) {
      return MakeJsonRpcError(id_json, kJsonRpcInvalidParams,
                              sv::Format("unknown taskId '{}'", *tid));
    }
    return MakeJsonRpcResult(id_json, TaskStore::DumpTaskJson(*rec));
  }

  if (method == "tasks/cancel") {
    if (params == nullptr || !params->IsObject()) {
      return MakeJsonRpcError(id_json, kJsonRpcInvalidParams,
                              "tasks/cancel requires a 'params' object with 'taskId'");
    }
    const auto tid = params->GetString("taskId");
    if (!tid.has_value() || tid->empty()) {
      return MakeJsonRpcError(id_json, kJsonRpcInvalidParams,
                              "tasks/cancel requires non-empty string 'params.taskId'");
    }
    if (!tasks_.GetTask(*tid).has_value()) {
      return MakeJsonRpcError(id_json, kJsonRpcInvalidParams,
                              sv::Format("unknown taskId '{}'", *tid));
    }
    const std::string reason(params->GetString("reason").value_or("cancelled by client"));
    (void)tasks_.CancelTask(*tid, reason);
    const auto updated = tasks_.GetTask(*tid);
    if (!updated.has_value()) {
      return MakeJsonRpcError(id_json, kJsonRpcInvalidParams,
                              sv::Format("unknown taskId '{}'", *tid));
    }
    return MakeJsonRpcResult(id_json, TaskStore::DumpTaskJson(*updated));
  }

  if (method == "tasks/list") {
    const std::vector<TaskRecord> list = tasks_.ListTasks();
    std::string out = R"({"tasks":[)";
    for (size_t i = 0; i < list.size(); ++i) {
      if (i > 0) {
        out.push_back(',');
      }
      out.append(TaskStore::DumpTaskJson(list[i]));
    }
    out.append("]}");
    return MakeJsonRpcResult(id_json, out);
  }

  if (is_notification) {
    return std::nullopt;
  }
  return MakeJsonRpcError(id_json, kJsonRpcMethodNotFound,
                          sv::Format("unknown JSON-RPC method '{}'", method));
}

int McpServer::RunStdio(std::istream& in, std::ostream& out) {
  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }
    if (IsBlankLine(line)) {
      continue;
    }
    const std::optional<std::string> reply = HandleLine(line);
    if (reply.has_value()) {
      out << *reply << '\n';
      out.flush();
    }
  }
  return 0;
}

}  // namespace sv::mcp
