/// @file
/// @brief Built-in MCP workspace, lint, atomic refactoring, and plugin-listing tools.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "mcp_internal.hpp"
#include "sv/base/cancel.hpp"
#include "sv/base/format.hpp"
#include "sv/base/ids.hpp"
#include "sv/base/json.hpp"
#include "sv/base/vfs.hpp"
#include "sv/lint/linter.hpp"
#include "sv/mcp/server.hpp"
#include "sv/plugin/registry.hpp"
#include "sv/query/host.hpp"
#include "sv/refactor/atomic_change.hpp"

namespace sv::mcp {

using sv::base::EscapeJson;
using sv::base::JsonValue;
using sv::base::ParseJson;

namespace detail {

std::string BuildBoundedPreviewJson(std::string_view change_id, std::string_view workspace_id,
                                    Revision base_revision, const refactor::ChangePreview& preview,
                                    size_t budget_bytes) {
  std::string out;
  out.reserve(std::min(budget_bytes, size_t{4096}));
  out.append("{\"change_id\":");
  out.append(EscapeJson(change_id));
  out.append(",\"workspace_id\":");
  out.append(EscapeJson(workspace_id));
  out.append(",\"base_revision\":");
  out.append(std::to_string(base_revision));
  out.append(",\"ok\":");
  out.append(preview.ok ? "true" : "false");
  out.append(",\"title\":");
  out.append(EscapeJson(preview.title));
  out.append(",\"files\":[");

  bool truncated = false;
  for (size_t i = 0; i < preview.files.size(); ++i) {
    const refactor::FileChangePreview& fc = preview.files[i];
    std::string item;
    item.append("{\"path\":");
    item.append(EscapeJson(fc.path));
    item.append(",\"applied_edits\":");
    item.append(std::to_string(fc.applied_edits));
    item.append(",\"syntax_valid_before\":");
    item.append(fc.syntax_valid_before ? "true" : "false");
    item.append(",\"syntax_valid_after\":");
    item.append(fc.syntax_valid_after ? "true" : "false");
    item.append(",\"unified_diff\":");
    // Cap per-file diff to half remaining budget if large.
    std::string_view diff_view = fc.unified_diff;
    const size_t max_diff_chars = budget_bytes / 3u;
    if (diff_view.size() > max_diff_chars) {
      diff_view = diff_view.substr(0, max_diff_chars);
      truncated = true;
    }
    item.append(EscapeJson(diff_view));
    item.push_back('}');

    if (i > 0) {
      out.push_back(',');
    }
    out.append(item);
  }

  out.append("],\"conflicts\":[");
  for (size_t i = 0; i < preview.conflicts.size(); ++i) {
    const refactor::EditConflict& c = preview.conflicts[i];
    if (i > 0) {
      out.push_back(',');
    }
    out.append("{\"path\":");
    out.append(EscapeJson(c.path));
    out.append(",\"reason\":");
    out.append(EscapeJson(c.reason));
    out.append(",\"byte_offset\":");
    out.append(std::to_string(c.byte_offset));
    out.append(",\"byte_length\":");
    out.append(std::to_string(c.byte_length));
    out.append(",\"rule_id\":");
    out.append(EscapeJson(c.rule_id));
    out.push_back('}');
  }

  out.append("],\"combined_unified_diff\":");
  constexpr size_t kTailReserve = 32u;
  std::string_view comb = preview.combined_unified_diff;
  if (out.size() + comb.size() + kTailReserve > budget_bytes) {
    const size_t avail =
        (budget_bytes > out.size() + kTailReserve) ? (budget_bytes - out.size() - kTailReserve) : 0;
    comb = comb.substr(0, std::min(comb.size(), avail / 2u));
    truncated = true;
  }
  out.append(EscapeJson(comb));
  out.append(",\"truncated\":");
  out.append(truncated ? "true" : "false");
  out.push_back('}');
  return out;
}

}  // namespace detail

void McpServer::RegisterWorkspaceTools() {
  using namespace detail;

  // 1. workspace_open
  AddBuiltinTool(
      ToolSpec{
          .name = "workspace_open",
          .description =
              "Open a new in-memory incremental AnalysisHost workspace (zero disk I/O) and return "
              "an opaque workspace_id handle. Session-scoped with configurable TTL (default "
              "300000 ms); release explicitly with workspace_close.",
          .input_schema_json =
              R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","properties":{"ttl_ms":{"type":"integer","minimum":1000},"arena_chunk_bytes":{"type":"integer","minimum":4096}},"additionalProperties":false})",
          .output_schema_json =
              R"({"type":"object","properties":{"workspace_id":{"type":"string"},"revision":{"type":"integer"},"ttl_ms":{"type":"integer"}},"required":["workspace_id","revision","ttl_ms"]})",
          .read_only = false,
          .supports_async_task = false,
      },
      [this](std::string_view args_json, WorkspaceContext& /*ctx*/,
             const CancellationToken& /*cancel*/) -> ToolCallResult {
        const auto args_res = ParseJson(args_json);
        if (!args_res.has_value() || !args_res->IsObject()) {
          return ToolCallResult::Error("E_INVALID_OPTION", "arguments must be a JSON object");
        }
        const uint32_t ttl_ms =
            static_cast<uint32_t>(args_res->GetUint("ttl_ms").value_or(300000u));
        const size_t chunk_bytes = static_cast<size_t>(
            args_res->GetUint("arena_chunk_bytes").value_or(Arena::kDefaultChunkBytes));

        std::string ws_id = GenerateOpaqueId("ws");
        while (workspaces_.contains(ws_id)) {
          ws_id = GenerateOpaqueId("ws");
        }
        WorkspaceEntry entry;
        entry.id = ws_id;
        entry.ttl_ms = ttl_ms;
        entry.host = std::make_unique<query::AnalysisHost>(chunk_bytes);
        const Revision rev = entry.host->CurrentRevision();
        workspaces_.emplace(ws_id, std::move(entry));
        last_workspace_id_ = ws_id;

        return ToolCallResult::Ok(sv::Format(R"({"workspace_id":{},"revision":{},"ttl_ms":{}})",
                                             EscapeJson(ws_id), rev, ttl_ms));
      });

  // 2. workspace_set_file
  AddBuiltinTool(
      ToolSpec{
          .name = "workspace_set_file",
          .description =
              "Insert or update an in-memory source buffer (SV/SVH/V/UPF/etc.) inside an open "
              "workspace with durability tier (low|medium|high). Performs zero disk I/O.",
          .input_schema_json =
              R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","properties":{"workspace_id":{"type":"string"},"path":{"type":"string"},"content":{"type":"string"},"durability":{"type":"string","enum":["low","medium","high"]}},"required":["workspace_id","path","content"],"additionalProperties":false})",
          .output_schema_json =
              R"({"type":"object","properties":{"workspace_id":{"type":"string"},"path":{"type":"string"},"revision":{"type":"integer"},"durability":{"type":"string"},"bytes":{"type":"integer"}},"required":["workspace_id","path","revision","durability","bytes"]})",
          .read_only = false,
          .supports_async_task = false,
      },
      [this](std::string_view args_json, WorkspaceContext& /*ctx*/,
             const CancellationToken& /*cancel*/) -> ToolCallResult {
        const auto args_res = ParseJson(args_json);
        if (!args_res.has_value() || !args_res->IsObject()) {
          return ToolCallResult::Error("E_INVALID_OPTION", "arguments must be a JSON object");
        }
        const std::string_view ws_id = args_res->GetString("workspace_id").value_or("");
        const std::string_view path = args_res->GetString("path").value_or("");
        const std::string_view content = args_res->GetString("content").value_or("");
        const std::string_view dur_str = args_res->GetString("durability").value_or("low");

        WorkspaceEntry* ws = FindWorkspace(ws_id);
        if (ws == nullptr) {
          return ToolCallResult::Error("E_WORKSPACE_NOT_FOUND",
                                       sv::Format("unknown workspace_id '{}'", ws_id));
        }
        const auto dur = ParseDurability(dur_str);
        if (!dur.has_value()) {
          return ToolCallResult::Error(
              "E_INVALID_OPTION",
              sv::Format("invalid durability '{}' (expected low|medium|high)", dur_str));
        }
        const std::string norm_path = NormalizeVfsPath(path);
        const Revision rev = ws->host->SetFile(norm_path, std::string(content), *dur);
        last_workspace_id_ = ws->id;

        return ToolCallResult::Ok(
            sv::Format(R"({"workspace_id":{},"path":{},"revision":{},"durability":{},"bytes":{}})",
                       EscapeJson(ws->id), EscapeJson(norm_path), rev,
                       EscapeJson(DurabilityName(*dur)), content.size()));
      });

  // 3. workspace_remove_file
  AddBuiltinTool(
      ToolSpec{
          .name = "workspace_remove_file",
          .description = "Remove a virtual file from an open workspace's AnalysisHost.",
          .input_schema_json =
              R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","properties":{"workspace_id":{"type":"string"},"path":{"type":"string"}},"required":["workspace_id","path"],"additionalProperties":false})",
          .output_schema_json =
              R"({"type":"object","properties":{"workspace_id":{"type":"string"},"path":{"type":"string"},"removed":{"type":"boolean"},"revision":{"type":"integer"}},"required":["workspace_id","path","removed","revision"]})",
          .read_only = false,
          .supports_async_task = false,
      },
      [this](std::string_view args_json, WorkspaceContext& /*ctx*/,
             const CancellationToken& /*cancel*/) -> ToolCallResult {
        const auto args_res = ParseJson(args_json);
        if (!args_res.has_value() || !args_res->IsObject()) {
          return ToolCallResult::Error("E_INVALID_OPTION", "arguments must be a JSON object");
        }
        const std::string_view ws_id = args_res->GetString("workspace_id").value_or("");
        const std::string_view path = args_res->GetString("path").value_or("");
        WorkspaceEntry* ws = FindWorkspace(ws_id);
        if (ws == nullptr) {
          return ToolCallResult::Error("E_WORKSPACE_NOT_FOUND",
                                       sv::Format("unknown workspace_id '{}'", ws_id));
        }
        const std::string norm_path = NormalizeVfsPath(path);
        const bool existed = ws->host->Snapshot().Vfs().Exists(norm_path);
        const Revision rev = ws->host->RemoveFile(norm_path);
        return ToolCallResult::Ok(
            sv::Format(R"({"workspace_id":{},"path":{},"removed":{},"revision":{}})",
                       EscapeJson(ws->id), EscapeJson(norm_path), existed, rev));
      });

  // 4. workspace_status
  AddBuiltinTool(
      ToolSpec{
          .name = "workspace_status",
          .description =
              "Inspect revision, virtual file count, durability watermarks, and Salsa query "
              "telemetry for an open workspace over an immutable AnalysisSnapshot.",
          .input_schema_json =
              R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","properties":{"workspace_id":{"type":"string"},"budget_bytes":{"type":"integer","minimum":128}},"required":["workspace_id"],"additionalProperties":false})",
          .output_schema_json =
              R"({"type":"object","properties":{"workspace_id":{"type":"string"},"revision":{"type":"integer"},"file_count":{"type":"integer"},"files":{"type":"array","items":{"type":"string"}},"truncated":{"type":"boolean"},"durability_changed_at":{"type":"object"},"query_stats":{"type":"object"}},"required":["workspace_id","revision","file_count","files","truncated","durability_changed_at","query_stats"]})",
          .read_only = true,
          .supports_async_task = false,
      },
      [this](std::string_view args_json, WorkspaceContext& /*ctx*/,
             const CancellationToken& /*cancel*/) -> ToolCallResult {
        const auto args_res = ParseJson(args_json);
        if (!args_res.has_value() || !args_res->IsObject()) {
          return ToolCallResult::Error("E_INVALID_OPTION", "arguments must be a JSON object");
        }
        const std::string_view ws_id = args_res->GetString("workspace_id").value_or("");
        const WorkspaceEntry* ws = FindWorkspace(ws_id);
        if (ws == nullptr) {
          return ToolCallResult::Error("E_WORKSPACE_NOT_FOUND",
                                       sv::Format("unknown workspace_id '{}'", ws_id));
        }
        const size_t budget = EffectiveBudget(*args_res, default_budget_bytes_);
        const query::AnalysisSnapshot snap = ws->host->Snapshot();
        const std::vector<std::string> paths = snap.Vfs().ListPaths();
        const query::QueryStats stats = ws->host->Stats();
        const size_t cache_size = ws->host->CacheSize();

        auto make_footer = [&](bool is_truncated) {
          return sv::Format(
              R"(],"truncated":{},"durability_changed_at":{"low":{},"medium":{},"high":{}},"query_stats":{"total_queries":{},"cache_hits":{},"early_cutoffs":{},"recomputations":{},"cancelled_queries":{},"revisions_committed":{},"cache_size":{}}})",
              is_truncated, ws->host->DurabilityChangedAt(Durability::kLow),
              ws->host->DurabilityChangedAt(Durability::kMedium),
              ws->host->DurabilityChangedAt(Durability::kHigh), stats.total_queries,
              stats.cache_hits, stats.early_cutoffs, stats.recomputations, stats.cancelled_queries,
              stats.revisions_committed, cache_size);
        };
        const size_t footer_reserve = make_footer(false).size();

        std::string out =
            sv::Format(R"({"workspace_id":{},"revision":{},"file_count":{},"files":[)",
                       EscapeJson(ws->id), snap.GetRevision(), paths.size());
        bool truncated = false;
        bool first = true;
        for (const std::string& p : paths) {
          const std::string item = EscapeJson(p);
          const size_t extra = (first ? 0u : 1u) + item.size();
          if (out.size() + extra + footer_reserve > budget) {
            truncated = true;
            break;
          }
          if (!first) {
            out.push_back(',');
          }
          first = false;
          out.append(item);
        }
        out.append(make_footer(truncated));
        return ToolCallResult::Ok(std::move(out));
      });

  // 5. workspace_close
  AddBuiltinTool(
      ToolSpec{
          .name = "workspace_close",
          .description =
              "Close an open workspace and release all cached DesignGraphs and pending refactor "
              "previews owned by that workspace.",
          .input_schema_json =
              R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","properties":{"workspace_id":{"type":"string"}},"required":["workspace_id"],"additionalProperties":false})",
          .output_schema_json =
              R"({"type":"object","properties":{"workspace_id":{"type":"string"},"closed":{"type":"boolean"}},"required":["workspace_id","closed"]})",
          .read_only = false,
          .supports_async_task = false,
      },
      [this](std::string_view args_json, WorkspaceContext& /*ctx*/,
             const CancellationToken& /*cancel*/) -> ToolCallResult {
        const auto args_res = ParseJson(args_json);
        if (!args_res.has_value() || !args_res->IsObject()) {
          return ToolCallResult::Error("E_INVALID_OPTION", "arguments must be a JSON object");
        }
        const std::string ws_id(args_res->GetString("workspace_id").value_or(""));
        const auto it = workspaces_.find(ws_id);
        if (it == workspaces_.end()) {
          return ToolCallResult::Error("E_WORKSPACE_NOT_FOUND",
                                       sv::Format("unknown workspace_id '{}'", ws_id));
        }
        workspaces_.erase(it);
        if (last_workspace_id_ == ws_id) {
          last_workspace_id_.clear();
        }
        std::erase_if(graphs_,
                      [&ws_id](const auto& kv) { return kv.second.workspace_id == ws_id; });
        std::erase_if(pending_changes_,
                      [&ws_id](const auto& kv) { return kv.second.workspace_id == ws_id; });
        return ToolCallResult::Ok(
            sv::Format(R"({"workspace_id":{},"closed":true})", EscapeJson(ws_id)));
      });

  // 12. lint_file
  AddBuiltinTool(
      ToolSpec{
          .name = "lint_file",
          .description =
              "Run the pure-C++23 sv::lint static linter on a virtual file from the workspace's "
              "immutable AnalysisSnapshot (zero disk I/O), bounded by budget_bytes.",
          .input_schema_json =
              R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","properties":{"workspace_id":{"type":"string"},"path":{"type":"string"},"select":{"type":"array","items":{"type":"string"}},"ignore":{"type":"array","items":{"type":"string"}},"respect_waivers":{"type":"boolean"},"budget_bytes":{"type":"integer","minimum":128}},"required":["workspace_id","path"],"additionalProperties":false})",
          .output_schema_json =
              R"({"type":"object","properties":{"workspace_id":{"type":"string"},"path":{"type":"string"},"revision":{"type":"integer"},"total_findings":{"type":"integer"},"error_count":{"type":"integer"},"warning_count":{"type":"integer"},"waived_count":{"type":"integer"},"truncated":{"type":"boolean"},"findings":{"type":"array"}},"required":["workspace_id","path","revision","total_findings","error_count","warning_count","waived_count","truncated","findings"]})",
          .read_only = true,
          .supports_async_task = false,
      },
      [this](std::string_view args_json, WorkspaceContext& /*ctx*/,
             const CancellationToken& cancel) -> ToolCallResult {
        if (auto st = cancel.Check("lint_file"); !st.has_value()) {
          return ToolCallResult::Error(ErrorCodeName(st.error().code), st.error().message);
        }
        const auto args_res = ParseJson(args_json);
        if (!args_res.has_value() || !args_res->IsObject()) {
          return ToolCallResult::Error("E_INVALID_OPTION", "arguments must be a JSON object");
        }
        const std::string_view ws_id = args_res->GetString("workspace_id").value_or("");
        const std::string_view path = args_res->GetString("path").value_or("");
        const WorkspaceEntry* ws = FindWorkspace(ws_id);
        if (ws == nullptr) {
          return ToolCallResult::Error("E_WORKSPACE_NOT_FOUND",
                                       sv::Format("unknown workspace_id '{}'", ws_id));
        }

        const query::AnalysisSnapshot snap = ws->host->Snapshot();
        const std::string norm_path = NormalizeVfsPath(path);
        const auto content = snap.Vfs().ReadFile(norm_path);
        if (!content.has_value()) {
          return ToolCallResult::Error("E_FILE_NOT_FOUND",
                                       sv::Format("virtual file '{}' not found", norm_path));
        }

        lint::LintOptions opts;
        if (auto sel = args_res->GetStringArray("select"); sel.has_value()) {
          opts.select = std::move(*sel);
        }
        if (auto ign = args_res->GetStringArray("ignore"); ign.has_value()) {
          opts.ignore = std::move(*ign);
        }
        opts.respect_waivers = args_res->GetBool("respect_waivers").value_or(true);

        const lint::LintResult res = lint::LintBuffer(norm_path, *content, opts);
        const size_t budget = EffectiveBudget(*args_res, default_budget_bytes_);
        constexpr std::string_view kFooterFalse = "],\"truncated\":false}";
        constexpr std::string_view kFooterTrue = "],\"truncated\":true}";

        std::string out = sv::Format(
            R"({"workspace_id":{},"path":{},"revision":{},"total_findings":{},"error_count":{},"warning_count":{},"waived_count":{},"findings":[)",
            EscapeJson(ws->id), EscapeJson(norm_path), snap.GetRevision(), res.findings.size(),
            res.error_count, res.warning_count, res.waived_count);

        bool truncated = false;
        bool first = true;
        for (const lint::LintFinding& f : res.findings) {
          const bool has_fix = f.fix.has_value() && !f.fix->edits.empty();
          const std::string_view safety_name =
              has_fix ? FixSafetyName(f.fix->EffectiveSafety()) : std::string_view{"none"};
          std::string item = sv::Format(
              R"({"rule_id":{},"severity":{},"file":{},"line":{},"column":{},"length":{},"message":{},"has_fix":{},"fix_safety":{}})",
              EscapeJson(f.rule_id), EscapeJson(LintSeverityName(f.severity)), EscapeJson(f.file),
              f.line, f.column, f.length, EscapeJson(f.message), has_fix, EscapeJson(safety_name));
          const size_t extra = (first ? 0u : 1u) + item.size();
          if (out.size() + extra + kFooterFalse.size() > budget) {
            truncated = true;
            break;
          }
          if (!first) {
            out.push_back(',');
          }
          first = false;
          out.append(item);
        }
        out.append(truncated ? kFooterTrue : kFooterFalse);
        return ToolCallResult::Ok(std::move(out));
      });

  // 13. refactor_preview (architecturally read-only — NEVER mutates AnalysisHost!)
  AddBuiltinTool(
      ToolSpec{
          .name = "refactor_preview",
          .description =
              "Two-phase transactional AtomicChange dry-run preview over an immutable "
              "AnalysisSnapshot (NEVER mutates the workspace). Accepts explicit edits or "
              "from_lint_file, checks overlaps, macro-call drops, and speculative SystemVerilog "
              "re-parse, and caches an opaque change_id for refactor_apply.",
          .input_schema_json =
              R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","properties":{"workspace_id":{"type":"string"},"title":{"type":"string"},"edits":{"type":"array","items":{"type":"object","properties":{"path":{"type":"string"},"byte_offset":{"type":"integer","minimum":0},"byte_length":{"type":"integer","minimum":0},"replacement":{"type":"string"},"safety":{"type":"string","enum":["safe","unsafe","display_only"]},"rule_id":{"type":"string"},"rationale":{"type":"string"}},"required":["path","byte_offset","byte_length","replacement"],"additionalProperties":false}},"from_lint_file":{"type":"string"},"select":{"type":"array","items":{"type":"string"}},"only_rules":{"type":"array","items":{"type":"string"}},"allow_unsafe":{"type":"boolean"},"reject_macro_drops":{"type":"boolean"},"verify_parse":{"type":"boolean"},"atomic_all_or_nothing":{"type":"boolean"},"budget_bytes":{"type":"integer","minimum":128}},"required":["workspace_id"],"additionalProperties":false})",
          .output_schema_json =
              R"({"type":"object","properties":{"change_id":{"type":"string"},"workspace_id":{"type":"string"},"base_revision":{"type":"integer"},"ok":{"type":"boolean"},"title":{"type":"string"},"files":{"type":"array"},"conflicts":{"type":"array"},"combined_unified_diff":{"type":"string"},"truncated":{"type":"boolean"}},"required":["change_id","workspace_id","base_revision","ok","title","files","conflicts","combined_unified_diff","truncated"]})",
          .read_only = true,
          .supports_async_task = false,
      },
      [this](std::string_view args_json, WorkspaceContext& /*ctx*/,
             const CancellationToken& cancel) -> ToolCallResult {
        const auto args_res = ParseJson(args_json);
        if (!args_res.has_value() || !args_res->IsObject()) {
          return ToolCallResult::Error("E_INVALID_OPTION", "arguments must be a JSON object");
        }
        const std::string_view ws_id = args_res->GetString("workspace_id").value_or("");
        const WorkspaceEntry* ws = FindWorkspace(ws_id);
        if (ws == nullptr) {
          return ToolCallResult::Error("E_WORKSPACE_NOT_FOUND",
                                       sv::Format("unknown workspace_id '{}'", ws_id));
        }

        const query::AnalysisSnapshot snap = ws->host->Snapshot();
        const std::string title(args_res->GetString("title").value_or("mcp-refactor"));

        refactor::PreviewOptions opts;
        opts.allow_unsafe = args_res->GetBool("allow_unsafe").value_or(false);
        opts.reject_macro_drops = args_res->GetBool("reject_macro_drops").value_or(true);
        opts.verify_parse = args_res->GetBool("verify_parse").value_or(true);
        opts.atomic_all_or_nothing = args_res->GetBool("atomic_all_or_nothing").value_or(true);

        refactor::AtomicChange change(title);
        const JsonValue* edits_val = args_res->Find("edits");
        const auto from_lint = args_res->GetString("from_lint_file");

        if (from_lint.has_value() && !from_lint->empty()) {
          const std::string norm_path = NormalizeVfsPath(*from_lint);
          const auto content = snap.Vfs().ReadFile(norm_path);
          if (!content.has_value()) {
            return ToolCallResult::Error("E_FILE_NOT_FOUND",
                                         sv::Format("virtual file '{}' not found", norm_path));
          }
          lint::LintOptions lint_opts;
          if (auto sel = args_res->GetStringArray("select"); sel.has_value()) {
            lint_opts.select = std::move(*sel);
          }
          const lint::LintResult lint_res = lint::LintBuffer(norm_path, *content, lint_opts);

          lint::FixApplyOptions fix_opts;
          fix_opts.unsafe_ok = opts.allow_unsafe;
          if (auto only = args_res->GetStringArray("only_rules"); only.has_value()) {
            fix_opts.only_rules = std::move(*only);
          }
          change = refactor::AtomicChange::FromLintFindings(norm_path, lint_res.findings, fix_opts,
                                                            title);
        }

        if (edits_val != nullptr) {
          if (!edits_val->IsArray()) {
            return ToolCallResult::Error("E_INVALID_OPTION", "'edits' must be a JSON array");
          }
          for (const JsonValue& item : edits_val->arr_val) {
            if (!item.IsObject()) {
              return ToolCallResult::Error("E_INVALID_OPTION",
                                           "each entry in 'edits' must be a JSON object");
            }
            const auto path_opt = item.GetString("path");
            const auto off_opt = item.GetUint("byte_offset");
            const auto len_opt = item.GetUint("byte_length");
            const auto rep_opt = item.GetString("replacement");
            if (!path_opt.has_value() || !off_opt.has_value() || !len_opt.has_value() ||
                !rep_opt.has_value()) {
              return ToolCallResult::Error(
                  "E_INVALID_OPTION",
                  "each edit requires path, byte_offset, byte_length, and replacement");
            }
            if (*off_opt > std::numeric_limits<uint32_t>::max() ||
                *len_opt > std::numeric_limits<uint32_t>::max()) {
              return ToolCallResult::Error("E_INVALID_OPTION",
                                           "edit byte_offset/byte_length exceeds uint32_t");
            }
            lint::FixSafety safety = lint::FixSafety::kSafe;
            if (const auto s_opt = item.GetString("safety"); s_opt.has_value()) {
              const auto parsed_safety = ParseFixSafety(*s_opt);
              if (!parsed_safety.has_value()) {
                return ToolCallResult::Error(
                    "E_INVALID_OPTION",
                    sv::Format("invalid edit safety '{}' (expected safe|unsafe|display_only)",
                               *s_opt));
              }
              safety = *parsed_safety;
            }
            change.AddEdit(refactor::FileEdit{
                .path = std::string(*path_opt),
                .byte_offset = static_cast<uint32_t>(*off_opt),
                .byte_length = static_cast<uint32_t>(*len_opt),
                .replacement = std::string(*rep_opt),
                .safety = safety,
                .rule_id = std::string(item.GetString("rule_id").value_or("")),
                .rationale = std::string(item.GetString("rationale").value_or("")),
            });
          }
        }

        const auto preview_res = change.Preview(snap.Vfs(), opts, cancel);
        if (!preview_res.has_value()) {
          return ToolCallResult::Error(ErrorCodeName(preview_res.error().code),
                                       preview_res.error().message);
        }

        std::string change_id = GenerateOpaqueId("chg");
        while (pending_changes_.contains(change_id)) {
          change_id = GenerateOpaqueId("chg");
        }
        const Revision base_rev = snap.GetRevision();
        pending_changes_.emplace(change_id, PendingChangeEntry{
                                                .change_id = change_id,
                                                .workspace_id = ws->id,
                                                .base_revision = base_rev,
                                                .base_tree_hash = snap.Vfs().TreeHash(),
                                                .change = std::move(change),
                                                .options = opts,
                                                .ok = preview_res->ok,
                                                .applied = false,
                                            });

        const size_t budget = EffectiveBudget(*args_res, default_budget_bytes_);
        return ToolCallResult::Ok(
            BuildBoundedPreviewJson(change_id, ws->id, base_rev, *preview_res, budget));
      });

  // 14. refactor_apply (two-phase transactional commit)
  AddBuiltinTool(
      ToolSpec{
          .name = "refactor_apply",
          .description =
              "Commit a previously previewed ok==true change_id atomically into the workspace's "
              "AnalysisHost, returning the new revision. Rejects invalid, already-applied, "
              "failed (ok==false), or stale change_ids without mutating the workspace.",
          .input_schema_json =
              R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","properties":{"workspace_id":{"type":"string"},"change_id":{"type":"string"}},"required":["workspace_id","change_id"],"additionalProperties":false})",
          .output_schema_json =
              R"({"type":"object","properties":{"change_id":{"type":"string"},"workspace_id":{"type":"string"},"applied":{"type":"boolean"},"previous_revision":{"type":"integer"},"revision":{"type":"integer"},"files_modified":{"type":"array","items":{"type":"string"}},"total_edits_applied":{"type":"integer"}},"required":["change_id","workspace_id","applied","previous_revision","revision","files_modified","total_edits_applied"]})",
          .read_only = false,
          .supports_async_task = false,
      },
      [this](std::string_view args_json, WorkspaceContext& /*ctx*/,
             const CancellationToken& cancel) -> ToolCallResult {
        const auto args_res = ParseJson(args_json);
        if (!args_res.has_value() || !args_res->IsObject()) {
          return ToolCallResult::Error("E_INVALID_OPTION", "arguments must be a JSON object");
        }
        const std::string_view ws_id = args_res->GetString("workspace_id").value_or("");
        const std::string change_id(args_res->GetString("change_id").value_or(""));

        WorkspaceEntry* ws = FindWorkspace(ws_id);
        if (ws == nullptr) {
          return ToolCallResult::Error("E_WORKSPACE_NOT_FOUND",
                                       sv::Format("unknown workspace_id '{}'", ws_id));
        }
        const auto ch_it = pending_changes_.find(change_id);
        if (ch_it == pending_changes_.end() || ch_it->second.workspace_id != ws->id) {
          return ToolCallResult::Error(
              "E_CHANGE_NOT_FOUND",
              sv::Format("unknown change_id '{}' for workspace '{}'", change_id, ws->id));
        }
        PendingChangeEntry& pending = ch_it->second;
        if (pending.applied) {
          return ToolCallResult::Error("E_CHANGE_ALREADY_APPLIED",
                                       sv::Format("change_id '{}' was already applied", change_id));
        }
        if (!pending.ok) {
          return ToolCallResult::Error(
              "E_CHANGE_PREVIEW_FAILED",
              sv::Format("change_id '{}' failed preview validation (ok==false) and cannot be "
                         "applied",
                         change_id));
        }

        const query::AnalysisSnapshot cur_snap = ws->host->Snapshot();
        const Revision prev_rev = cur_snap.GetRevision();
        if (prev_rev != pending.base_revision ||
            cur_snap.Vfs().TreeHash() != pending.base_tree_hash) {
          return ToolCallResult::Error(
              "E_CHANGE_STALE",
              sv::Format("change_id '{}' is stale (previewed at revision {}, workspace is now at "
                         "revision {})",
                         change_id, pending.base_revision, prev_rev));
        }

        const auto recheck = pending.change.Preview(cur_snap.Vfs(), pending.options, cancel);
        if (!recheck.has_value()) {
          return ToolCallResult::Error(ErrorCodeName(recheck.error().code),
                                       recheck.error().message);
        }
        if (!recheck->ok) {
          return ToolCallResult::Error(
              "E_CHANGE_PREVIEW_FAILED",
              sv::Format("change_id '{}' failed re-verification before commit", change_id));
        }

        std::vector<query::FileDelta> deltas;
        std::vector<std::string> modified_paths;
        uint32_t total_edits = 0;
        for (const refactor::FileChangePreview& fc : recheck->files) {
          total_edits += fc.applied_edits;
          if (fc.updated_content == fc.original_content) {
            continue;
          }
          Durability dur = Durability::kLow;
          if (const auto existing = cur_snap.Vfs().GetEntry(fc.path); existing.has_value()) {
            dur = existing->durability;
          }
          deltas.push_back(query::FileDelta{
              .path = fc.path,
              .content = fc.updated_content,
              .durability = dur,
          });
          modified_paths.push_back(fc.path);
        }

        const Revision new_rev = deltas.empty() ? prev_rev : ws->host->ApplyChange(deltas);
        pending.applied = true;

        std::string files_json = "[";
        for (size_t i = 0; i < modified_paths.size(); ++i) {
          if (i > 0) {
            files_json.push_back(',');
          }
          files_json.append(EscapeJson(modified_paths[i]));
        }
        files_json.push_back(']');

        return ToolCallResult::Ok(sv::Format(
            R"({"change_id":{},"workspace_id":{},"applied":true,"previous_revision":{},"revision":{},"files_modified":{},"total_edits_applied":{}})",
            EscapeJson(change_id), EscapeJson(ws->id), prev_rev, new_rev, files_json, total_edits));
      });

  // 15. plugins_list
  AddBuiltinTool(
      ToolSpec{
          .name = "plugins_list",
          .description =
              "List all registered 6-SPI plugins in PluginRegistry in deterministic sorted id "
              "order, optionally filtered by capability.",
          .input_schema_json =
              R"({"$schema":"https://json-schema.org/draft/2020-12/schema","type":"object","properties":{"capability":{"type":"string","enum":["frontend","overlay_schema","pass","backend","sidecar","projection"]}},"additionalProperties":false})",
          .output_schema_json =
              R"({"type":"object","properties":{"count":{"type":"integer"},"plugins":{"type":"array"}},"required":["count","plugins"]})",
          .read_only = true,
          .supports_async_task = false,
      },
      [this](std::string_view args_json, WorkspaceContext& /*ctx*/,
             const CancellationToken& /*cancel*/) -> ToolCallResult {
        const auto args_res = ParseJson(args_json);
        if (!args_res.has_value() || !args_res->IsObject()) {
          return ToolCallResult::Error("E_INVALID_OPTION", "arguments must be a JSON object");
        }
        std::vector<const plugin::PluginDescriptor*> list;
        if (const auto cap_str = args_res->GetString("capability");
            cap_str.has_value() && !cap_str->empty()) {
          const auto cap = ParseCapabilityFilter(*cap_str);
          if (!cap.has_value()) {
            return ToolCallResult::Error("E_INVALID_OPTION",
                                         sv::Format("unknown capability filter '{}'", *cap_str));
          }
          list = plugins_.FindByCapability(*cap);
        } else {
          list = plugins_.ListPlugins();
        }

        auto str_array_json = [](const std::vector<std::string>& items) {
          std::string out = "[";
          for (size_t i = 0; i < items.size(); ++i) {
            if (i > 0) {
              out.push_back(',');
            }
            out.append(EscapeJson(items[i]));
          }
          out.push_back(']');
          return out;
        };

        auto caps_json = [](uint32_t mask) {
          static constexpr std::array<plugin::PluginCapability, 6> kAllCaps = {
              plugin::PluginCapability::kFrontend, plugin::PluginCapability::kOverlaySchema,
              plugin::PluginCapability::kPass,     plugin::PluginCapability::kBackend,
              plugin::PluginCapability::kSidecar,  plugin::PluginCapability::kProjection,
          };
          std::string out = "[";
          bool first = true;
          for (const plugin::PluginCapability c : kAllCaps) {
            if (plugin::HasCapability(mask, c)) {
              if (!first) {
                out.push_back(',');
              }
              first = false;
              out.append(EscapeJson(plugin::PluginCapabilityName(c)));
            }
          }
          out.push_back(']');
          return out;
        };

        std::string out = sv::Format(R"({"count":{},"plugins":[)", list.size());
        for (size_t i = 0; i < list.size(); ++i) {
          const plugin::PluginDescriptor* desc = list[i];
          if (desc == nullptr) {
            continue;
          }
          if (i > 0) {
            out.push_back(',');
          }
          out.append(sv::Format(
              R"({"id":{},"name":{},"version":{},"abi_version":{},"is_builtin":{},"capabilities":{},"extensions":{},"overlay_schemas":{},"mcp_tools":{}})",
              EscapeJson(desc->manifest.id), EscapeJson(desc->manifest.name),
              EscapeJson(desc->manifest.version), desc->manifest.abi_version, desc->is_builtin,
              caps_json(desc->manifest.capabilities), str_array_json(desc->manifest.extensions),
              str_array_json(desc->manifest.overlay_schemas),
              str_array_json(desc->manifest.mcp_tools)));
        }
        out.append("]}");
        return ToolCallResult::Ok(std::move(out));
      });
}

}  // namespace sv::mcp
