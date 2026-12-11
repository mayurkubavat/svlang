#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "sv/base/cancel.hpp"
#include "sv/base/error.hpp"
#include "sv/base/format.hpp"
#include "sv/ir_rdl/rdl.hpp"
#include "sv/ir_sdc/sdc.hpp"
#include "sv/mcp/server.hpp"
#include "sv/mcp/task_store.hpp"

namespace {

std::atomic<int> g_failures{0};

void Check(bool cond, const char* expr, int line) {
  if (!cond) {
    std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
    g_failures.fetch_add(1, std::memory_order_relaxed);
  }
}

#define TEST_CHECK(x) Check(static_cast<bool>(x), #x, __LINE__)

std::string EscapeForTestJson(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 8);
  out.push_back('"');
  for (const char c : s) {
    if (c == '"' || c == '\\') {
      out.push_back('\\');
      out.push_back(c);
    } else if (c == '\n') {
      out.append("\\n");
    } else if (c == '\r') {
      out.append("\\r");
    } else if (c == '\t') {
      out.append("\\t");
    } else {
      out.push_back(c);
    }
  }
  out.push_back('"');
  return out;
}

// Extracts the value of `"key":"..."` starting at `from`.
std::optional<std::string> ExtractStringField(std::string_view json, std::string_view key,
                                              size_t from = 0) {
  const std::string pat = "\"" + std::string(key) + "\":\"";
  const size_t pos = json.find(pat, from);
  if (pos == std::string_view::npos) {
    return std::nullopt;
  }
  size_t i = pos + pat.size();
  std::string out;
  while (i < json.size() && json[i] != '"') {
    if (json[i] == '\\' && i + 1 < json.size()) {
      ++i;
      if (json[i] == 'n') {
        out.push_back('\n');
      } else if (json[i] == 't') {
        out.push_back('\t');
      } else {
        out.push_back(json[i]);
      }
      ++i;
    } else {
      out.push_back(json[i++]);
    }
  }
  return out;
}

// Extracts the `structuredContent` substring from a `tools/call` response.
std::string ExtractStructured(std::string_view resp) {
  const size_t pos = resp.find("\"structuredContent\":");
  if (pos == std::string_view::npos) {
    return {};
  }
  return std::string(resp.substr(pos + 20));
}

std::string CallTool(sv::mcp::McpServer& srv, int id, std::string_view name,
                     std::string_view args_json) {
  const std::string req = sv::Format(
      R"({"jsonrpc":"2.0","id":{},"method":"tools/call","params":{"name":{},"arguments":{}}})", id,
      EscapeForTestJson(name), args_json);
  const auto resp = srv.HandleLine(req);
  TEST_CHECK(resp.has_value());
  return resp.value_or("");
}

void TestInitializePingAndDeterministicToolsList() {
  sv::mcp::McpServer srv;
  TEST_CHECK(!srv.IsInitialized());

  const auto init_resp = srv.HandleLine(
      R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2026-07-28"}})");
  TEST_CHECK(init_resp.has_value());
  TEST_CHECK(srv.IsInitialized());
  if (init_resp.has_value()) {
    TEST_CHECK(init_resp->find(R"("protocolVersion":"2026-07-28")") != std::string::npos);
    TEST_CHECK(init_resp->find(R"("name":"svlang-sdk")") != std::string::npos);
    TEST_CHECK(init_resp->find(R"("version":"0.8.0")") != std::string::npos);
    TEST_CHECK(init_resp->find(R"("io.modelcontextprotocol/tasks":{})") != std::string::npos);
  }

  // Notification has no `"id"` -> MUST return `std::nullopt`.
  const auto notif_resp =
      srv.HandleLine(R"({"jsonrpc":"2.0","method":"notifications/initialized","params":{}})");
  TEST_CHECK(!notif_resp.has_value());

  const auto ping_resp = srv.HandleLine(R"({"jsonrpc":"2.0","id":"p-1","method":"ping"})");
  TEST_CHECK(ping_resp.has_value());
  if (ping_resp.has_value()) {
    TEST_CHECK(*ping_resp == R"({"jsonrpc":"2.0","id":"p-1","result":{}})");
  }

  // Verify `tools/list` returns all 15 built-in tools strictly sorted by name.
  const auto list_resp =
      srv.HandleLine(R"({"jsonrpc":"2.0","id":2,"method":"tools/list","params":{}})");
  TEST_CHECK(list_resp.has_value());
  if (!list_resp.has_value()) {
    return;
  }

  std::vector<std::string> names;
  size_t pos = 0;
  while (true) {
    const size_t found = list_resp->find(R"({"name":")", pos);
    if (found == std::string::npos) {
      break;
    }
    const auto name = ExtractStringField(*list_resp, "name", found);
    TEST_CHECK(name.has_value());
    if (name.has_value()) {
      names.push_back(*name);
    }
    pos = found + 9;
  }
  TEST_CHECK(names.size() == 15u);
  TEST_CHECK(std::ranges::is_sorted(names));
  TEST_CHECK(std::ranges::find(names, "design_build_graph") != names.end());
  TEST_CHECK(std::ranges::find(names, "design_entities") != names.end());
  TEST_CHECK(std::ranges::find(names, "design_fanin_cone") != names.end());
  TEST_CHECK(std::ranges::find(names, "design_fanout_cone") != names.end());
  TEST_CHECK(std::ranges::find(names, "lint_file") != names.end());
  TEST_CHECK(std::ranges::find(names, "overlay_explain") != names.end());
  TEST_CHECK(std::ranges::find(names, "plugins_list") != names.end());
  TEST_CHECK(std::ranges::find(names, "power_crossings") != names.end());
  TEST_CHECK(std::ranges::find(names, "refactor_apply") != names.end());
  TEST_CHECK(std::ranges::find(names, "refactor_preview") != names.end());
  TEST_CHECK(std::ranges::find(names, "workspace_close") != names.end());
  TEST_CHECK(std::ranges::find(names, "workspace_open") != names.end());
  TEST_CHECK(std::ranges::find(names, "workspace_remove_file") != names.end());
  TEST_CHECK(std::ranges::find(names, "workspace_set_file") != names.end());
  TEST_CHECK(std::ranges::find(names, "workspace_status") != names.end());
  TEST_CHECK(list_resp->find(R"("additionalProperties":false)") != std::string::npos);
  TEST_CHECK(list_resp->find(R"("readOnlyHint":true)") != std::string::npos);
  TEST_CHECK(list_resp->find(R"("readOnlyHint":false)") != std::string::npos);
}

void TestFullDbFreeWorkflow() {
  sv::mcp::McpServer srv;

  // 1. Open opaque workspace.
  const std::string open_resp = CallTool(srv, 10, "workspace_open", "{}");
  TEST_CHECK(open_resp.find(R"("isError":false)") != std::string::npos);
  const std::string open_sc = ExtractStructured(open_resp);
  const auto ws_id = ExtractStringField(open_sc, "workspace_id");
  TEST_CHECK(ws_id.has_value() && ws_id->starts_with("ws-"));
  if (!ws_id.has_value()) {
    return;
  }

  // 2. Push SV hierarchy + UPF power intent buffers (zero disk I/O).
  const std::string sv_src =
      "module core(input logic [7:0] d_in, output logic [7:0] d_out);\n"
      "  assign d_out = d_in + 8'd1;\n"
      "endmodule\n"
      "module aon(input logic [7:0] x, output logic [7:0] y);\n"
      "  assign y = ~x;\n"
      "endmodule\n"
      "module top(input logic [7:0] din, output logic [7:0] dout);\n"
      "  logic [7:0] mid;\n"
      "  core u_core(.d_in(din), .d_out(mid));\n"
      "  aon u_aon(.x(mid), .y(dout));\n"
      "endmodule\n";

  const std::string upf_src =
      "upf_version 3.1\n"
      "create_power_domain PD_TOP -include_scope\n"
      "create_power_domain PD_CORE -elements {u_core}\n"
      "create_power_switch SW_CORE -domain PD_CORE -input_supply_port {in VDD} "
      "-output_supply_port {out VDD_CORE} -control_port {ctrl pwr_en}\n"
      "set_isolation ISO_CORE -domain PD_CORE -clamp_value 0 -applies_to outputs\n";

  const std::string lint_sv_src =
      "module lint_m(input logic clk, input logic d, output reg q);\n"
      "  always_ff @(posedge clk) q <= d;\n"
      "endmodule\n";

  const std::string set_sv = CallTool(
      srv, 11, "workspace_set_file",
      sv::Format(R"({"workspace_id":{},"path":"rtl/top.sv","content":{},"durability":"low"})",
                 EscapeForTestJson(*ws_id), EscapeForTestJson(sv_src)));
  TEST_CHECK(set_sv.find(R"("isError":false)") != std::string::npos);
  TEST_CHECK(ExtractStructured(set_sv).find(R"("revision":1)") != std::string::npos);

  const std::string set_upf = CallTool(
      srv, 12, "workspace_set_file",
      sv::Format(R"({"workspace_id":{},"path":"power/top.upf","content":{},"durability":"medium"})",
                 EscapeForTestJson(*ws_id), EscapeForTestJson(upf_src)));
  TEST_CHECK(set_upf.find(R"("isError":false)") != std::string::npos);
  TEST_CHECK(ExtractStructured(set_upf).find(R"("revision":2)") != std::string::npos);

  // Check workspace_status.
  const std::string status_resp = CallTool(
      srv, 13, "workspace_status", sv::Format(R"({"workspace_id":{}})", EscapeForTestJson(*ws_id)));
  const std::string status_sc = ExtractStructured(status_resp);
  TEST_CHECK(status_resp.find(R"("isError":false)") != std::string::npos);
  TEST_CHECK(status_sc.find(R"("revision":2)") != std::string::npos);
  TEST_CHECK(status_sc.find(R"("file_count":2)") != std::string::npos);

  // 3. Build immutable DesignGraph (cached via Salsa Memoize + opaque graph_id).
  const std::string build_resp =
      CallTool(srv, 14, "design_build_graph",
               sv::Format(R"({"workspace_id":{}})", EscapeForTestJson(*ws_id)));
  TEST_CHECK(build_resp.find(R"("isError":false)") != std::string::npos);
  const std::string build_sc = ExtractStructured(build_resp);
  const auto graph_id = ExtractStringField(build_sc, "graph_id");
  TEST_CHECK(graph_id.has_value() && graph_id->starts_with("graph-"));
  TEST_CHECK(build_sc.find(R"("entity_count":0)") == std::string::npos);
  TEST_CHECK(build_sc.find(R"("power_crossing_count":0)") == std::string::npos);
  if (!graph_id.has_value()) {
    return;
  }

  // Second build on same revision hits Salsa cache (`cache_hits >= 1`).
  const std::string build_resp2 =
      CallTool(srv, 15, "design_build_graph",
               sv::Format(R"({"workspace_id":{}})", EscapeForTestJson(*ws_id)));
  TEST_CHECK(build_resp2.find(R"("isError":false)") != std::string::npos);
  const std::string status_after_build = CallTool(
      srv, 16, "workspace_status", sv::Format(R"({"workspace_id":{}})", EscapeForTestJson(*ws_id)));
  TEST_CHECK(ExtractStructured(status_after_build).find(R"("cache_hits":1)") != std::string::npos);

  // 4. Paginated `design_entities` with cursor/limit and tight `budget_bytes`.
  const std::string page1 =
      CallTool(srv, 17, "design_entities",
               sv::Format(R"({"graph_id":{},"cursor":0,"limit":3})", EscapeForTestJson(*graph_id)));
  const std::string page1_sc = ExtractStructured(page1);
  TEST_CHECK(page1.find(R"("isError":false)") != std::string::npos);
  TEST_CHECK(page1_sc.find(R"("next_cursor":3)") != std::string::npos);
  TEST_CHECK(page1_sc.find(R"("truncated":true)") != std::string::npos);

  const std::string page2 =
      CallTool(srv, 18, "design_entities",
               sv::Format(R"({"graph_id":{},"cursor":3,"limit":3})", EscapeForTestJson(*graph_id)));
  TEST_CHECK(page2.find(R"("isError":false)") != std::string::npos);
  TEST_CHECK(ExtractStructured(page2).find(R"("cursor":3)") != std::string::npos);

  // Tight budget truncation must still return valid bounded JSON.
  const std::string tiny_page =
      CallTool(srv, 19, "design_entities",
               sv::Format(R"({"graph_id":{},"limit":100,"budget_bytes":260})",
                          EscapeForTestJson(*graph_id)));
  TEST_CHECK(tiny_page.find(R"("isError":false)") != std::string::npos);
  const std::string tiny_sc = ExtractStructured(tiny_page);
  TEST_CHECK(tiny_sc.find(R"("truncated":true)") != std::string::npos);

  // 5. Bounded `design_fanin_cone` and `design_fanout_cone`.
  const std::string fanin = CallTool(
      srv, 20, "design_fanin_cone",
      sv::Format(
          R"({"graph_id":{},"path":"/top/dout","max_depth":8,"max_nodes":32,"budget_bytes":4096})",
          EscapeForTestJson(*graph_id)));
  TEST_CHECK(fanin.find(R"("isError":false)") != std::string::npos);
  const std::string fanin_sc = ExtractStructured(fanin);
  TEST_CHECK(fanin_sc.find(R"("root_path":"/top/dout")") != std::string::npos);
  TEST_CHECK(fanin_sc.find("/top/mid") != std::string::npos);
  TEST_CHECK(fanin_sc.find("/top/din") != std::string::npos);

  const std::string fanout =
      CallTool(srv, 21, "design_fanout_cone",
               sv::Format(R"({"graph_id":{},"path":"/top/din","max_depth":8,"max_nodes":32})",
                          EscapeForTestJson(*graph_id)));
  TEST_CHECK(fanout.find(R"("isError":false)") != std::string::npos);
  TEST_CHECK(ExtractStructured(fanout).find("/top/dout") != std::string::npos);

  // 6. `overlay_explain` provenance on `/top/u_core`.
  const std::string explain = CallTool(
      srv, 22, "overlay_explain",
      sv::Format(
          R"({"graph_id":{},"path":"/top/u_core","schema":"upf.power_domain","property":"domain"})",
          EscapeForTestJson(*graph_id)));
  TEST_CHECK(explain.find(R"("isError":false)") != std::string::npos);
  const std::string explain_sc = ExtractStructured(explain);
  TEST_CHECK(explain_sc.find(R"("schema":"upf.power_domain")") != std::string::npos);
  TEST_CHECK(explain_sc.find(R"("PD_CORE")") != std::string::npos);
  TEST_CHECK(explain_sc.find(R"("layer_name":"upf")") != std::string::npos);

  // 7. `power_crossings` detects PD_CORE <-> PD_TOP crossings and ISO_CORE isolation.
  const std::string crossings = CallTool(
      srv, 23, "power_crossings", sv::Format(R"({"graph_id":{}})", EscapeForTestJson(*graph_id)));
  TEST_CHECK(crossings.find(R"("isError":false)") != std::string::npos);
  const std::string cx_sc = ExtractStructured(crossings);
  TEST_CHECK(cx_sc.find("PD_CORE") != std::string::npos);
  TEST_CHECK(cx_sc.find("PD_TOP") != std::string::npos);
  TEST_CHECK(cx_sc.find("ISO_CORE") != std::string::npos);

  // 8. `lint_file` on a VFS file finds `SVL-BAN-001` with safe fix.
  (void)CallTool(
      srv, 24, "workspace_set_file",
      sv::Format(R"({"workspace_id":{},"path":"rtl/lint_m.sv","content":{},"durability":"low"})",
                 EscapeForTestJson(*ws_id), EscapeForTestJson(lint_sv_src)));
  const std::string lint_resp = CallTool(
      srv, 25, "lint_file",
      sv::Format(R"({"workspace_id":{},"path":"rtl/lint_m.sv"})", EscapeForTestJson(*ws_id)));
  TEST_CHECK(lint_resp.find(R"("isError":false)") != std::string::npos);
  const std::string lint_sc = ExtractStructured(lint_resp);
  TEST_CHECK(lint_sc.find("SVL-BAN-001") != std::string::npos);
  TEST_CHECK(lint_sc.find(R"("has_fix":true)") != std::string::npos);

  // 9. `plugins_list` returns sorted built-ins and supports capability filter.
  const std::string plugins_resp = CallTool(srv, 26, "plugins_list", "{}");
  TEST_CHECK(plugins_resp.find(R"("isError":false)") != std::string::npos);
  const std::string plugins_sc = ExtractStructured(plugins_resp);
  const size_t p1 = plugins_sc.find("svlang.frontend.sv");
  const size_t p2 = plugins_sc.find("svlang.overlay.upf");
  const size_t p3 = plugins_sc.find("svlang.pass.power_crossings");
  TEST_CHECK(p1 != std::string::npos && p2 != std::string::npos && p3 != std::string::npos);
  TEST_CHECK(p1 < p2 && p2 < p3);

  const std::string pass_plugins = CallTool(srv, 27, "plugins_list", R"({"capability":"pass"})");
  TEST_CHECK(ExtractStructured(pass_plugins).find(R"("count":1)") != std::string::npos);

  // 10. `workspace_remove_file` and `workspace_close`.
  const std::string rm_resp = CallTool(
      srv, 28, "workspace_remove_file",
      sv::Format(R"({"workspace_id":{},"path":"rtl/lint_m.sv"})", EscapeForTestJson(*ws_id)));
  TEST_CHECK(ExtractStructured(rm_resp).find(R"("removed":true)") != std::string::npos);

  const std::string close_resp = CallTool(
      srv, 29, "workspace_close", sv::Format(R"({"workspace_id":{}})", EscapeForTestJson(*ws_id)));
  TEST_CHECK(ExtractStructured(close_resp).find(R"("closed":true)") != std::string::npos);

  // Closed workspace & graph must report execution errors cleanly (`isError:true`).
  const std::string stale_ws = CallTool(
      srv, 30, "workspace_status", sv::Format(R"({"workspace_id":{}})", EscapeForTestJson(*ws_id)));
  TEST_CHECK(stale_ws.find(R"("isError":true)") != std::string::npos);
  const std::string stale_graph = CallTool(
      srv, 31, "design_entities", sv::Format(R"({"graph_id":{}})", EscapeForTestJson(*graph_id)));
  TEST_CHECK(stale_graph.find(R"("isError":true)") != std::string::npos);
}

void TestTwoPhaseTransactionalRefactor() {
  sv::mcp::McpServer srv;

  const auto ws_id = ExtractStringField(
      ExtractStructured(CallTool(srv, 40, "workspace_open", "{}")), "workspace_id");
  TEST_CHECK(ws_id.has_value());
  if (!ws_id.has_value()) {
    return;
  }

  const std::string good_sv =
      "module m(input logic clk, input logic d, output reg q);\n"
      "  always_ff @(posedge clk) q <= d;\n"
      "endmodule\n";
  const std::string macro_sv = "module mm; initial `MY_MAC(a); endmodule\n";

  (void)CallTool(srv, 41, "workspace_set_file",
                 sv::Format(R"({"workspace_id":{},"path":"m.sv","content":{}})",
                            EscapeForTestJson(*ws_id), EscapeForTestJson(good_sv)));
  (void)CallTool(srv, 42, "workspace_set_file",
                 sv::Format(R"({"workspace_id":{},"path":"macro.sv","content":{}})",
                            EscapeForTestJson(*ws_id), EscapeForTestJson(macro_sv)));

  // 1. Bad syntax edit -> preview returns `ok:false`, `introduces_parse_error`, cannot be applied!
  const size_t body_pos = good_sv.find("always_ff");
  TEST_CHECK(body_pos != std::string::npos);
  const std::string bad_syn_prev = CallTool(
      srv, 43, "refactor_preview",
      sv::Format(
          R"({"workspace_id":{},"title":"corrupt","edits":[{"path":"m.sv","byte_offset":{},"byte_length":34,"replacement":"always_ff @@@ broken"}]})",
          EscapeForTestJson(*ws_id), body_pos));
  TEST_CHECK(bad_syn_prev.find(R"("isError":false)") != std::string::npos);
  const std::string bad_syn_sc = ExtractStructured(bad_syn_prev);
  TEST_CHECK(bad_syn_sc.find(R"("ok":false)") != std::string::npos);
  TEST_CHECK(bad_syn_sc.find("introduces_parse_error") != std::string::npos);
  const auto bad_syn_id = ExtractStringField(bad_syn_sc, "change_id");
  TEST_CHECK(bad_syn_id.has_value());

  if (bad_syn_id.has_value()) {
    const std::string bad_apply =
        CallTool(srv, 44, "refactor_apply",
                 sv::Format(R"({"workspace_id":{},"change_id":{}})", EscapeForTestJson(*ws_id),
                            EscapeForTestJson(*bad_syn_id)));
    TEST_CHECK(bad_apply.find(R"("isError":true)") != std::string::npos);
    TEST_CHECK(bad_apply.find("E_CHANGE_PREVIEW_FAILED") != std::string::npos);
  }

  // 2. Macro-drop edit -> preview returns `ok:false`, `drops_macro_call`, cannot be applied!
  const size_t mac_pos = macro_sv.find("`MY_MAC(a);");
  TEST_CHECK(mac_pos != std::string::npos);
  const std::string bad_mac_prev = CallTool(
      srv, 45, "refactor_preview",
      sv::Format(
          R"({"workspace_id":{},"title":"drop-mac","edits":[{"path":"macro.sv","byte_offset":{},"byte_length":11,"replacement":"foo(a);"}]})",
          EscapeForTestJson(*ws_id), mac_pos));
  const std::string bad_mac_sc = ExtractStructured(bad_mac_prev);
  TEST_CHECK(bad_mac_sc.find(R"("ok":false)") != std::string::npos);
  TEST_CHECK(bad_mac_sc.find("drops_macro_call") != std::string::npos);
  const auto bad_mac_id = ExtractStringField(bad_mac_sc, "change_id");
  if (bad_mac_id.has_value()) {
    const std::string bad_apply =
        CallTool(srv, 46, "refactor_apply",
                 sv::Format(R"({"workspace_id":{},"change_id":{}})", EscapeForTestJson(*ws_id),
                            EscapeForTestJson(*bad_mac_id)));
    TEST_CHECK(bad_apply.find(R"("isError":true)") != std::string::npos);
  }

  // Workspace revision MUST still be 2 (neither preview nor rejected apply mutated it!).
  const std::string st_before = CallTool(
      srv, 47, "workspace_status", sv::Format(R"({"workspace_id":{}})", EscapeForTestJson(*ws_id)));
  TEST_CHECK(ExtractStructured(st_before).find(R"("revision":2)") != std::string::npos);

  // 3. Valid `from_lint_file` preview + commit via `refactor_apply`.
  const std::string good_prev = CallTool(
      srv, 48, "refactor_preview",
      sv::Format(
          R"({"workspace_id":{},"title":"fix-reg","from_lint_file":"m.sv","only_rules":["SVL-BAN-*"]})",
          EscapeForTestJson(*ws_id)));
  TEST_CHECK(good_prev.find(R"("isError":false)") != std::string::npos);
  const std::string good_prev_sc = ExtractStructured(good_prev);
  TEST_CHECK(good_prev_sc.find(R"("ok":true)") != std::string::npos);
  TEST_CHECK(good_prev_sc.find("output logic q") != std::string::npos);
  const auto good_chg_id = ExtractStringField(good_prev_sc, "change_id");
  TEST_CHECK(good_chg_id.has_value());

  // Preview alone MUST NOT mutate workspace (revision still 2).
  const std::string st_mid = CallTool(
      srv, 49, "workspace_status", sv::Format(R"({"workspace_id":{}})", EscapeForTestJson(*ws_id)));
  TEST_CHECK(ExtractStructured(st_mid).find(R"("revision":2)") != std::string::npos);

  // Also preview a second valid change to test staleness rejection after the first commits.
  const std::string stale_prev = CallTool(
      srv, 50, "refactor_preview",
      sv::Format(
          R"({"workspace_id":{},"title":"fix-reg-2","from_lint_file":"m.sv","only_rules":["SVL-BAN-*"]})",
          EscapeForTestJson(*ws_id)));
  const auto stale_chg_id = ExtractStringField(ExtractStructured(stale_prev), "change_id");
  TEST_CHECK(stale_chg_id.has_value());

  // Commit first preview.
  if (good_chg_id.has_value()) {
    const std::string apply_resp =
        CallTool(srv, 51, "refactor_apply",
                 sv::Format(R"({"workspace_id":{},"change_id":{}})", EscapeForTestJson(*ws_id),
                            EscapeForTestJson(*good_chg_id)));
    TEST_CHECK(apply_resp.find(R"("isError":false)") != std::string::npos);
    const std::string apply_sc = ExtractStructured(apply_resp);
    TEST_CHECK(apply_sc.find(R"("applied":true)") != std::string::npos);
    TEST_CHECK(apply_sc.find(R"("revision":3)") != std::string::npos);

    // Re-applying same change_id must be rejected.
    const std::string dup_apply =
        CallTool(srv, 52, "refactor_apply",
                 sv::Format(R"({"workspace_id":{},"change_id":{}})", EscapeForTestJson(*ws_id),
                            EscapeForTestJson(*good_chg_id)));
    TEST_CHECK(dup_apply.find(R"("isError":true)") != std::string::npos);
    TEST_CHECK(dup_apply.find("E_CHANGE_ALREADY_APPLIED") != std::string::npos);
  }

  // Second preview is now stale -> rejected cleanly!
  if (stale_chg_id.has_value()) {
    const std::string stale_apply =
        CallTool(srv, 53, "refactor_apply",
                 sv::Format(R"({"workspace_id":{},"change_id":{}})", EscapeForTestJson(*ws_id),
                            EscapeForTestJson(*stale_chg_id)));
    TEST_CHECK(stale_apply.find(R"("isError":true)") != std::string::npos);
    TEST_CHECK(stale_apply.find("E_CHANGE_STALE") != std::string::npos);
  }

  // Re-linting `m.sv` confirms `SVL-BAN-001` is resolved.
  const std::string lint_after =
      CallTool(srv, 54, "lint_file",
               sv::Format(R"({"workspace_id":{},"path":"m.sv"})", EscapeForTestJson(*ws_id)));
  TEST_CHECK(ExtractStructured(lint_after).find("SVL-BAN-001") == std::string::npos);
}

void TestCustomExtensionToolsAndReadOnlyEnforcement() {
  sv::mcp::McpServer srv;

  // Reject duplicate or empty tool names.
  TEST_CHECK(!srv.RegisterTool(
                     sv::mcp::ToolSpec{.name = "", .description = "bad"},
                     [](std::string_view, sv::mcp::WorkspaceContext&,
                        const sv::CancellationToken&) { return sv::mcp::ToolCallResult::Ok("{}"); })
                  .has_value());
  TEST_CHECK(!srv.RegisterTool(
                     sv::mcp::ToolSpec{.name = "workspace_open", .description = "dup"},
                     [](std::string_view, sv::mcp::WorkspaceContext&,
                        const sv::CancellationToken&) { return sv::mcp::ToolCallResult::Ok("{}"); })
                  .has_value());

  bool ro_saw_snapshot = false;
  bool ro_host_was_null = false;
  bool ro_mut_plugins_was_null = false;
  TEST_CHECK(
      srv.RegisterTool(
             sv::mcp::ToolSpec{
                 .name = "aaa_custom_ro_inspect",
                 .description = "Custom read-only tool verifying snapshot enforcement.",
                 .input_schema_json =
                     R"({"type":"object","properties":{"workspace_id":{"type":"string"}},"required":["workspace_id"],"additionalProperties":false})",
                 .output_schema_json = R"({"type":"object"})",
                 .read_only = true,
             },
             [&](std::string_view /*args*/, sv::mcp::WorkspaceContext& ctx,
                 const sv::CancellationToken& /*cancel*/) {
               ro_saw_snapshot = (ctx.snapshot != nullptr);
               ro_host_was_null = (ctx.host == nullptr);
               ro_mut_plugins_was_null = (ctx.mutable_plugins == nullptr);
               const size_t n = (ctx.snapshot != nullptr) ? ctx.snapshot->Vfs().FileCount() : 0u;
               return sv::mcp::ToolCallResult::Ok(
                   sv::Format(R"({"file_count":{},"read_only":{}})", n, ctx.read_only));
             })
          .has_value());

  bool rw_mutated_host = false;
  TEST_CHECK(
      srv.RegisterTool(
             sv::mcp::ToolSpec{
                 .name = "zzz_custom_rw_inject",
                 .description = "Custom mutating tool writing into AnalysisHost.",
                 .input_schema_json =
                     R"({"type":"object","properties":{"workspace_id":{"type":"string"}},"required":["workspace_id"],"additionalProperties":false})",
                 .output_schema_json = R"({"type":"object"})",
                 .read_only = false,
             },
             [&](std::string_view /*args*/, sv::mcp::WorkspaceContext& ctx,
                 const sv::CancellationToken& /*cancel*/) {
               if (ctx.host != nullptr && ctx.mutable_plugins != nullptr) {
                 const sv::Revision rev =
                     ctx.host->SetFile("injected.sv", "module inj; endmodule\n");
                 rw_mutated_host = (rev > 0u);
                 return sv::mcp::ToolCallResult::Ok(
                     sv::Format(R"({"injected":true,"revision":{}})", rev));
               }
               return sv::mcp::ToolCallResult::Error("E_INTERNAL", "missing host");
             })
          .has_value());

  // Custom tools appear in deterministic sorted order (`aaa_...` first, `zzz_...` last).
  const auto list_resp = srv.HandleLine(R"({"jsonrpc":"2.0","id":60,"method":"tools/list"})");
  TEST_CHECK(list_resp.has_value());
  if (list_resp.has_value()) {
    const size_t p_aaa = list_resp->find("aaa_custom_ro_inspect");
    const size_t p_ws = list_resp->find("workspace_open");
    const size_t p_zzz = list_resp->find("zzz_custom_rw_inject");
    TEST_CHECK(p_aaa != std::string::npos && p_ws != std::string::npos &&
               p_zzz != std::string::npos);
    TEST_CHECK(p_aaa < p_ws && p_ws < p_zzz);
  }

  const auto ws_id = ExtractStringField(
      ExtractStructured(CallTool(srv, 61, "workspace_open", "{}")), "workspace_id");
  TEST_CHECK(ws_id.has_value());
  if (!ws_id.has_value()) {
    return;
  }

  const std::string ro_resp =
      CallTool(srv, 62, "aaa_custom_ro_inspect",
               sv::Format(R"({"workspace_id":{}})", EscapeForTestJson(*ws_id)));
  TEST_CHECK(ro_resp.find(R"("isError":false)") != std::string::npos);
  TEST_CHECK(ro_saw_snapshot);
  TEST_CHECK(ro_host_was_null);
  TEST_CHECK(ro_mut_plugins_was_null);

  const std::string rw_resp =
      CallTool(srv, 63, "zzz_custom_rw_inject",
               sv::Format(R"({"workspace_id":{}})", EscapeForTestJson(*ws_id)));
  TEST_CHECK(rw_resp.find(R"("isError":false)") != std::string::npos);
  TEST_CHECK(rw_mutated_host);

  const std::string ro_resp2 =
      CallTool(srv, 64, "aaa_custom_ro_inspect",
               sv::Format(R"({"workspace_id":{}})", EscapeForTestJson(*ws_id)));
  TEST_CHECK(ExtractStructured(ro_resp2).find(R"("file_count":1)") != std::string::npos);
}

void TestTaskStoreAndMcpTasksProtocol() {
  sv::mcp::McpServer srv;

  // 1. Direct TaskStore lifecycle + `tasks/get`, `tasks/list`, `tasks/cancel`.
  auto [tid1, tok1] = srv.Tasks().CreateTask("formal_prove", 60000, 250);
  TEST_CHECK(tid1.starts_with("task-"));
  TEST_CHECK(!tok1.IsCancelled());
  TEST_CHECK(srv.Tasks().UpdateProgress(tid1, 45, "running BMC depth 12"));
  TEST_CHECK(srv.Tasks().RequestInput(tid1, "confirm clock reset polarity"));

  const auto get_resp = srv.HandleLine(
      sv::Format(R"({"jsonrpc":"2.0","id":70,"method":"tasks/get","params":{"taskId":{}}})",
                 EscapeForTestJson(tid1)));
  TEST_CHECK(get_resp.has_value());
  if (get_resp.has_value()) {
    TEST_CHECK(get_resp->find(R"("status":"input_required")") != std::string::npos);
    TEST_CHECK(get_resp->find(R"("progressPercent":45)") != std::string::npos);
    TEST_CHECK(get_resp->find("confirm clock reset polarity") != std::string::npos);
  }

  // `tasks/cancel` cancels the task AND triggers `CancellationToken` with `kUserRequested`.
  const auto cancel_resp = srv.HandleLine(
      sv::Format(R"({"jsonrpc":"2.0","id":71,"method":"tasks/cancel","params":{"taskId":{}}})",
                 EscapeForTestJson(tid1)));
  TEST_CHECK(cancel_resp.has_value());
  TEST_CHECK(tok1.IsCancelled());
  TEST_CHECK(tok1.Reason() == sv::CancelReason::kUserRequested);
  if (cancel_resp.has_value()) {
    TEST_CHECK(cancel_resp->find(R"("status":"cancelled")") != std::string::npos);
  }
  // Cannot complete an already cancelled task.
  TEST_CHECK(!srv.Tasks().CompleteTask(tid1, R"({"done":true})"));

  // 2. `notifications/cancelled` with `taskId` AND `requestId` cancels tasks silently.
  auto [tid2, tok2] = srv.Tasks().CreateTask("sim_run");
  auto [tid3, tok3] = srv.Tasks().CreateTask("lint_sweep");
  TEST_CHECK(!tok2.IsCancelled() && !tok3.IsCancelled());

  const auto notif1 = srv.HandleLine(sv::Format(
      R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"taskId":{},"reason":"user abort"}})",
      EscapeForTestJson(tid2)));
  TEST_CHECK(!notif1.has_value());
  TEST_CHECK(tok2.IsCancelled());
  TEST_CHECK(tok2.Reason() == sv::CancelReason::kUserRequested);
  const auto rec2 = srv.Tasks().GetTask(tid2);
  TEST_CHECK(rec2.has_value() && rec2->status == sv::mcp::TaskStatus::kCancelled);

  const auto notif2 = srv.HandleLine(sv::Format(
      R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":{}}})",
      EscapeForTestJson(tid3)));
  TEST_CHECK(!notif2.has_value());
  TEST_CHECK(tok3.IsCancelled());
  const auto rec3 = srv.Tasks().GetTask(tid3);
  TEST_CHECK(rec3.has_value() && rec3->status == sv::mcp::TaskStatus::kCancelled);

  // 3. `tasks/list` returns all tasks deterministically.
  const auto list_resp = srv.HandleLine(R"({"jsonrpc":"2.0","id":72,"method":"tasks/list"})");
  TEST_CHECK(list_resp.has_value());
  if (list_resp.has_value()) {
    TEST_CHECK(list_resp->find(tid1) != std::string::npos);
    TEST_CHECK(list_resp->find(tid2) != std::string::npos);
    TEST_CHECK(list_resp->find(tid3) != std::string::npos);
  }

  // 4. Async task upgrade on `design_build_graph` via `params.task`.
  const auto ws_id = ExtractStringField(
      ExtractStructured(CallTool(srv, 73, "workspace_open", "{}")), "workspace_id");
  TEST_CHECK(ws_id.has_value());
  if (ws_id.has_value()) {
    (void)CallTool(
        srv, 74, "workspace_set_file",
        sv::Format(
            R"({"workspace_id":{},"path":"t.sv","content":"module t(input logic a, output logic y); assign y = a; endmodule\n"})",
            EscapeForTestJson(*ws_id)));
    const auto task_call = srv.HandleLine(sv::Format(
        R"({"jsonrpc":"2.0","id":75,"method":"tools/call","params":{"name":"design_build_graph","arguments":{"workspace_id":{}},"task":{"ttl":60000,"pollInterval":200}}})",
        EscapeForTestJson(*ws_id)));
    TEST_CHECK(task_call.has_value());
    if (task_call.has_value()) {
      TEST_CHECK(task_call->find(R"("isError":false)") != std::string::npos);
      TEST_CHECK(task_call->find(R"("task":{"taskId":"task-)") != std::string::npos);
      TEST_CHECK(task_call->find(R"("status":"completed")") != std::string::npos);
    }
  }
}

void TestProtocolErrorsAndStdioLoop() {
  sv::mcp::McpServer srv;

  // Unknown tool -> JSON-RPC -32602.
  const auto unk_tool = srv.HandleLine(
      R"({"jsonrpc":"2.0","id":80,"method":"tools/call","params":{"name":"does_not_exist","arguments":{}}})");
  TEST_CHECK(unk_tool.has_value() && unk_tool->find("-32602") != std::string::npos);

  // Missing required arg -> JSON-RPC -32602.
  const auto miss_arg = srv.HandleLine(
      R"({"jsonrpc":"2.0","id":81,"method":"tools/call","params":{"name":"workspace_set_file","arguments":{"workspace_id":"ws-x","path":"a.sv"}}})");
  TEST_CHECK(miss_arg.has_value() && miss_arg->find("-32602") != std::string::npos);

  // Missing polymorphic target on `design_fanin_cone` -> JSON-RPC -32602.
  const auto miss_target = srv.HandleLine(
      R"({"jsonrpc":"2.0","id":82,"method":"tools/call","params":{"name":"design_fanin_cone","arguments":{"graph_id":"graph-x"}}})");
  TEST_CHECK(miss_target.has_value() && miss_target->find("-32602") != std::string::npos);

  // Missing `edits`/`from_lint_file` on `refactor_preview` -> JSON-RPC -32602.
  const auto miss_ref = srv.HandleLine(
      R"({"jsonrpc":"2.0","id":83,"method":"tools/call","params":{"name":"refactor_preview","arguments":{"workspace_id":"ws-x"}}})");
  TEST_CHECK(miss_ref.has_value() && miss_ref->find("-32602") != std::string::npos);

  // Tool execution error (valid args, unknown workspace) -> result with `isError:true`, NOT -32602.
  const auto exec_err = CallTool(srv, 84, "workspace_status", R"({"workspace_id":"ws-missing"})");
  TEST_CHECK(exec_err.find(R"("isError":true)") != std::string::npos);
  TEST_CHECK(exec_err.find("-32602") == std::string::npos);

  // Parse error -> JSON-RPC -32700; unknown method -> JSON-RPC -32601.
  const auto parse_err = srv.HandleLine("{bad json");
  TEST_CHECK(parse_err.has_value() && parse_err->find("-32700") != std::string::npos);
  const auto unk_method = srv.HandleLine(R"({"jsonrpc":"2.0","id":85,"method":"bogus/method"})");
  TEST_CHECK(unk_method.has_value() && unk_method->find("-32601") != std::string::npos);

  // `RunStdio` newline-delimited transport loop.
  std::istringstream in(
      "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{}}\n"
      "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\",\"params\":{}}\n"
      "\n"
      "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"ping\"}\n");
  std::ostringstream out;
  TEST_CHECK(srv.RunStdio(in, out) == 0);
  std::istringstream lines(out.str());
  std::vector<std::string> out_lines;
  std::string line;
  while (std::getline(lines, line)) {
    out_lines.push_back(line);
  }
  TEST_CHECK(out_lines.size() == 2u);
  if (out_lines.size() == 2u) {
    TEST_CHECK(out_lines[0].find("2026-07-28") != std::string::npos);
    TEST_CHECK(out_lines[1] == R"({"jsonrpc":"2.0","id":2,"result":{}})");
  }
}

void TestTaskStoreMultiThreadedSafety() {
  sv::mcp::TaskStore store;
  constexpr int kThreads = 6;
  constexpr int kTasksPerThread = 25;
  std::atomic<int> completed_count{0};
  std::atomic<int> cancelled_count{0};

  std::vector<std::thread> workers;
  workers.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    workers.emplace_back([&, t]() {
      for (int i = 0; i < kTasksPerThread; ++i) {
        auto [tid, tok] = store.CreateTask(sv::Format("worker_{}", t));
        (void)store.UpdateProgress(tid, 50u, "halfway");
        const auto snap = store.GetTask(tid);
        TEST_CHECK(snap.has_value());
        if ((i % 3) == 0) {
          if (store.CancelTask(tid, "concurrent cancel")) {
            cancelled_count.fetch_add(1, std::memory_order_relaxed);
          }
          TEST_CHECK(tok.IsCancelled());
        } else if ((i % 3) == 1) {
          if (store.CompleteTask(tid, R"({"ok":true})")) {
            completed_count.fetch_add(1, std::memory_order_relaxed);
          }
        } else {
          (void)store.FailTask(tid, "synthetic failure");
        }
        if ((i % 5) == 0) {
          const auto all = store.ListTasks();
          TEST_CHECK(!all.empty());
        }
      }
    });
  }
  for (std::thread& th : workers) {
    th.join();
  }

  const auto final_list = store.ListTasks();
  TEST_CHECK(final_list.size() == static_cast<size_t>(kThreads * kTasksPerThread));
  TEST_CHECK(completed_count.load(std::memory_order_relaxed) > 0);
  TEST_CHECK(cancelled_count.load(std::memory_order_relaxed) > 0);
}

void TestMcpSdcMbistAndRdlOverlayExplain() {
  sv::mcp::McpServer srv;
  TEST_CHECK(sv::ir_sdc::RegisterSdcPlugin(srv.Plugins()).has_value());
  TEST_CHECK(sv::ir_rdl::RegisterRdlPlugin(srv.Plugins()).has_value());

  const std::string ws_resp = CallTool(srv, 500, "workspace_open", "{}");
  const auto ws_id = ExtractStringField(ExtractStructured(ws_resp), "workspace_id");
  TEST_CHECK(ws_id.has_value());
  if (!ws_id.has_value()) {
    return;
  }

  const std::string sv_src =
      "module soc(input logic clk, input logic [7:0] din, output logic [7:0] dout);\n"
      "  assign dout = din;\n"
      "endmodule\n";
  const std::string func_sdc = "create_clock -name clk_func -period 5.0 [get_ports clk]\n";
  const std::string scan_sdc = "create_clock -name clk_scan -period 25.0 [get_ports clk]\n";
  const std::string mbist_sdc = "create_clock -name clk_mbist -period 10.0 [get_ports clk]\n";
  const std::string rdl_src =
      "addrmap soc_csr { reg { field { sw = rw; reset = 1; } en[0]; } CTRL @ 0x0; };\n";

  (void)CallTool(
      srv, 501, "workspace_set_file",
      sv::Format(R"({"workspace_id":{},"path":"soc.sv","content":{},"durability":"low"})",
                 EscapeForTestJson(*ws_id), EscapeForTestJson(sv_src)));
  (void)CallTool(
      srv, 502, "workspace_set_file",
      sv::Format(
          R"({"workspace_id":{},"path":"constraints/func.sdc","content":{},"durability":"medium"})",
          EscapeForTestJson(*ws_id), EscapeForTestJson(func_sdc)));
  (void)CallTool(
      srv, 503, "workspace_set_file",
      sv::Format(
          R"({"workspace_id":{},"path":"constraints/scan.sdc","content":{},"durability":"medium"})",
          EscapeForTestJson(*ws_id), EscapeForTestJson(scan_sdc)));
  (void)CallTool(
      srv, 504, "workspace_set_file",
      sv::Format(
          R"({"workspace_id":{},"path":"constraints/mbist.sdc","content":{},"durability":"medium"})",
          EscapeForTestJson(*ws_id), EscapeForTestJson(mbist_sdc)));
  (void)CallTool(
      srv, 505, "workspace_set_file",
      sv::Format(R"({"workspace_id":{},"path":"soc.rdl","content":{},"durability":"high"})",
                 EscapeForTestJson(*ws_id), EscapeForTestJson(rdl_src)));

  const std::string graph_resp =
      CallTool(srv, 507, "design_build_graph",
               sv::Format(R"({"workspace_id":{},"top":"soc"})", EscapeForTestJson(*ws_id)));
  TEST_CHECK(graph_resp.find(R"("isError":false)") != std::string::npos);
  const auto graph_id = ExtractStringField(ExtractStructured(graph_resp), "graph_id");
  TEST_CHECK(graph_id.has_value());
  if (!graph_id.has_value()) {
    return;
  }

  const std::string exp_mbist = CallTool(
      srv, 508, "overlay_explain",
      sv::Format(
          R"({"graph_id":{},"path":"/soc/clk","schema":"sdc.clock:mbist","property":"period_ns"})",
          EscapeForTestJson(*graph_id)));
  TEST_CHECK(exp_mbist.find(R"("isError":false)") != std::string::npos);
  TEST_CHECK(ExtractStructured(exp_mbist).find("10") != std::string::npos);

  const std::string exp_rdl = CallTool(
      srv, 509, "overlay_explain",
      sv::Format(
          R"({"graph_id":{},"path":"/soc_csr/CTRL/en","schema":"rdl.field","property":"reset"})",
          EscapeForTestJson(*graph_id)));
  TEST_CHECK(exp_rdl.find(R"("isError":false)") != std::string::npos);
  TEST_CHECK(ExtractStructured(exp_rdl).find("1") != std::string::npos);

  (void)CallTool(srv, 510, "workspace_close",
                 sv::Format(R"({"workspace_id":{}})", EscapeForTestJson(*ws_id)));
}

}  // namespace

int main() {
  TestInitializePingAndDeterministicToolsList();
  TestFullDbFreeWorkflow();
  TestTwoPhaseTransactionalRefactor();
  TestCustomExtensionToolsAndReadOnlyEnforcement();
  TestTaskStoreAndMcpTasksProtocol();
  TestProtocolErrorsAndStdioLoop();
  TestTaskStoreMultiThreadedSafety();
  TestMcpSdcMbistAndRdlOverlayExplain();

  const int failures = g_failures.load(std::memory_order_relaxed);
  if (failures != 0) {
    std::fprintf(stderr, "sv_mcp_test: %d failure(s)\n", failures);
    return 1;
  }
  std::puts("sv_mcp_test: ALL PASSED");
  return 0;
}
