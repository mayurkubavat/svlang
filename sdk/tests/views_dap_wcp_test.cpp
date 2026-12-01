#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

#include "sv/base/cancel.hpp"
#include "sv/base/error.hpp"
#include "sv/base/ids.hpp"
#include "sv/dap_wcp/dap.hpp"
#include "sv/dap_wcp/wcp.hpp"
#include "sv/db/svdb.hpp"
#include "sv/ir_power/upf.hpp"
#include "sv/ir_rtl/lower.hpp"
#include "sv/ir_rtl/netlist.hpp"
#include "sv/sema/elab.hpp"
#include "sv/spine/design_graph.hpp"
#include "sv/spine/overlay.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/source.hpp"
#include "sv/views/artifact_cache.hpp"
#include "sv/views/merging_view.hpp"
#include "sv/views/ui_bridge.hpp"

namespace {

std::atomic<int> g_failures{0};

void Check(bool cond, const char* expr, int line) {
  if (!cond) {
    std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
    g_failures.fetch_add(1, std::memory_order_relaxed);
  }
}

#define TEST_CHECK(x) Check(static_cast<bool>(x), #x, __LINE__)

bool ContainsSubstr(std::string_view haystack, std::string_view needle) noexcept {
  return haystack.find(needle) != std::string_view::npos;
}

struct TestDesignFixture {
  sv::spine::DesignGraph graph;
  sv::db::CausalTrace sim_trace;
  sv::db::CausalTrace formal_trace;
  sv::EntityId din_id = sv::EntityId::Invalid();
  sv::EntityId mid_net_id = sv::EntityId::Invalid();
  sv::EntityId mid_var_id = sv::EntityId::Invalid();
  sv::EntityId q_iso_id = sv::EntityId::Invalid();
  sv::EntityId clk_id = sv::EntityId::Invalid();
  sv::EntityId u_core_id = sv::EntityId::Invalid();
};

std::optional<TestDesignFixture> BuildFixture() {
  const std::string rtl = R"(
module core(input logic clk, input logic d, output logic q);
  always_ff @(posedge clk) q <= d;
endmodule

module top(
  input  logic clk,
  input  logic din,
  output logic q_iso
);
  wire mid_net;
  logic mid_var;
  assign mid_net = din;
  always_comb mid_var = mid_net;
  core u_core(.clk(clk), .d(mid_var), .q(q_iso));
endmodule
)";

  const std::string upf_src = R"(
upf_version 3.1
set_scope top
create_supply_port VDD
create_supply_port VSS
create_supply_net VDD
create_supply_net VDD_SW
create_supply_net VSS
connect_supply_net VDD -ports {VDD}
create_supply_set SS_AON  -function {power VDD}    -function {ground VSS}
create_supply_set SS_CORE -function {power VDD_SW} -function {ground VSS}
create_power_domain PD_TOP  -include_scope     -supply {primary SS_AON}
create_power_domain PD_CORE -elements {u_core} -supply {primary SS_CORE}
set_isolation ISO_CORE -domain PD_CORE -isolation_supply_set SS_AON \
  -clamp_value 0 -isolation_signal iso_en -isolation_sense high -location parent
)";

  sv::syntax::SourceManager sm;
  auto unit = sv::syntax::ParseSourceString(sm, "soc.sv", rtl);
  TEST_CHECK(unit.has_value());
  if (!unit.has_value()) {
    return std::nullopt;
  }

  auto elab_res = sv::sema::Elaborate(*unit);
  TEST_CHECK(elab_res.has_value());
  if (!elab_res.has_value()) {
    return std::nullopt;
  }

  auto nl_res = sv::ir_rtl::LowerToNetlist(*elab_res);
  TEST_CHECK(nl_res.has_value());
  if (!nl_res.has_value()) {
    return std::nullopt;
  }

  auto upf_res = sv::ir_power::ParseUpf(upf_src);
  TEST_CHECK(upf_res.has_value());
  if (!upf_res.has_value()) {
    return std::nullopt;
  }

  auto graph_res = sv::spine::DesignGraph::Build(&(*elab_res), &(*nl_res), &(*upf_res));
  TEST_CHECK(graph_res.has_value());
  if (!graph_res.has_value()) {
    return std::nullopt;
  }

  TestDesignFixture fx;
  fx.graph = std::move(*graph_res);

  const auto din_opt = fx.graph.FindByPath("/top/din");
  const auto mid_net_opt = fx.graph.FindByPath("/top/mid_net");
  const auto mid_var_opt = fx.graph.FindByPath("/top/mid_var");
  const auto q_iso_opt = fx.graph.FindByPath("/top/q_iso");
  const auto clk_opt = fx.graph.FindByPath("/top/clk");
  const auto u_core_opt = fx.graph.FindByPath("/top/u_core");

  TEST_CHECK(din_opt.has_value());
  TEST_CHECK(mid_net_opt.has_value());
  TEST_CHECK(mid_var_opt.has_value());
  TEST_CHECK(q_iso_opt.has_value());
  TEST_CHECK(clk_opt.has_value());
  TEST_CHECK(u_core_opt.has_value());
  if (!din_opt.has_value() || !mid_net_opt.has_value() || !mid_var_opt.has_value() ||
      !q_iso_opt.has_value() || !clk_opt.has_value() || !u_core_opt.has_value()) {
    return std::nullopt;
  }

  fx.din_id = *din_opt;
  fx.mid_net_id = *mid_net_opt;
  fx.mid_var_id = *mid_var_opt;
  fx.q_iso_id = *q_iso_opt;
  fx.clk_id = *clk_opt;
  fx.u_core_id = *u_core_opt;

  // Apply an additional SDC multi-apply overlay layer onto clk and q_iso.
  const sv::LayerId sdc_layer = fx.graph.Overlays().AddLayer(
      "func_sdc", sv::spine::LayerPrecedence::kModeOverlay, "soc_func.sdc");
  fx.graph.Overlays().ApplyOpinion(sdc_layer, fx.clk_id, "sdc.clock:func_mode", "period_ns", 2.5);
  fx.graph.Overlays().ApplyOpinion(sdc_layer, fx.q_iso_id, "sdc.output_delay:func_mode", "max_ns",
                                   0.4);
  fx.graph.Overlays().ApplyOpinion(sdc_layer, fx.q_iso_id, "upf.power_domain", "domain",
                                   std::string("PD_TOP"));

  // Intentionally insert trace events out of timestamp order to verify lazy sorting.
  fx.sim_trace.name = "smoke_sim";
  fx.sim_trace.origin = "sim";
  fx.sim_trace.events = {
      sv::db::CausalEvent{
          .entity = fx.q_iso_id,
          .time_or_cycle = 30,
          .value = "1'b1",
          .driver_entity = fx.mid_var_id,
          .note = "captured at posedge",
      },
      sv::db::CausalEvent{
          .entity = fx.din_id,
          .time_or_cycle = 0,
          .value = "1'b0",
          .driver_entity = sv::EntityId::Invalid(),
          .note = "reset",
      },
      sv::db::CausalEvent{
          .entity = fx.q_iso_id,
          .time_or_cycle = 0,
          .value = "1'b0",
          .driver_entity = fx.mid_var_id,
          .note = "reset",
      },
      sv::db::CausalEvent{
          .entity = fx.din_id,
          .time_or_cycle = 10,
          .value = "1'b1",
          .driver_entity = sv::EntityId::Invalid(),
          .note = "stimulus high",
      },
      sv::db::CausalEvent{
          .entity = fx.mid_net_id,
          .time_or_cycle = 10,
          .value = "1'b1",
          .driver_entity = fx.din_id,
          .note = "assign propagate",
      },
      sv::db::CausalEvent{
          .entity = fx.mid_var_id,
          .time_or_cycle = 20,
          .value = "1'b1",
          .driver_entity = fx.mid_net_id,
          .note = "comb propagate",
      },
      sv::db::CausalEvent{
          .entity = fx.din_id,
          .time_or_cycle = 30,
          .value = "1'b0",
          .driver_entity = sv::EntityId::Invalid(),
          .note = "stimulus low",
      },
  };

  fx.formal_trace.name = "cex_iso_violation";
  fx.formal_trace.origin = "formal";
  fx.formal_trace.events = {
      sv::db::CausalEvent{
          .entity = fx.din_id,
          .time_or_cycle = 0,
          .value = "1'b0",
          .driver_entity = sv::EntityId::Invalid(),
          .note = "init",
      },
      sv::db::CausalEvent{
          .entity = fx.din_id,
          .time_or_cycle = 1,
          .value = "1'b1",
          .driver_entity = sv::EntityId::Invalid(),
          .note = "cex drive",
      },
      sv::db::CausalEvent{
          .entity = fx.q_iso_id,
          .time_or_cycle = 2,
          .value = "1'bx",
          .driver_entity = fx.mid_var_id,
          .note = "unisolated X",
      },
  };

  return fx;
}

void TestUiBridgeAndHitlDecisions() {
  sv::views::HeadlessUiBridge bridge(std::string("sess-01"));
  TEST_CHECK(bridge.Snapshot().revision == 0u);
  TEST_CHECK(bridge.Snapshot().session_id == std::optional<std::string>("sess-01"));

  (void)bridge.Apply(sv::views::CmdSetPanel{.panel = "schematic"});
  (void)bridge.Apply(sv::views::CmdFocusTime{
      .t_start = 10,
      .t_end = 50,
      .cursor_primary = 20,
      .cursor_secondary = 40,
  });
  (void)bridge.Apply(sv::views::CmdAddSignals{.signals = {"/top/din", "/top/q_iso", "/top/din"}});
  (void)bridge.Apply(sv::views::CmdHighlightCone{.signals = {"/top/din", "/top/mid_net"}});
  (void)bridge.Apply(sv::views::CmdSelectScope{.scope = "/top/u_core"});
  (void)bridge.Apply(sv::views::CmdAddAnnotation{
      .time = 20,
      .signal_path = std::string("/top/q_iso"),
      .label = "iso clamp check",
      .severity = sv::views::AnnotationSeverity::kWarning,
  });

  // HITL decision lifecycle: propose -> pending -> resolve / dismiss.
  (void)bridge.Apply(sv::views::CmdProposeDecision{
      .title = "Insert Isolation Cell",
      .summary = "Crossing from PD_CORE to PD_TOP lacks clamp.",
      .options =
          {
              sv::views::DecisionOption{
                  .id = "clamp0",
                  .label = "Clamp 0",
                  .description = "Add clamp-low isolation cell",
              },
              sv::views::DecisionOption{
                  .id = "waive",
                  .label = "Waive",
                  .description = "Record formal waiver",
              },
          },
  });
  (void)bridge.Apply(sv::views::CmdProposeDecision{
      .title = "Optional Retiming",
      .summary = "Balance pipeline stage.",
      .options =
          {
              sv::views::DecisionOption{
                  .id = "skip",
                  .label = "Skip",
                  .description = "Keep current RTL",
              },
          },
  });

  const sv::views::UiState mid = bridge.Snapshot();
  TEST_CHECK(mid.decisions.size() == 2u);
  TEST_CHECK(mid.decisions[0].id == 1u);
  TEST_CHECK(mid.decisions[0].state == sv::views::DecisionStateKind::kPending);
  TEST_CHECK(mid.decisions[1].id == 2u);
  TEST_CHECK(mid.decisions[1].state == sv::views::DecisionStateKind::kPending);

  (void)bridge.Apply(sv::views::CmdResolveDecision{
      .decision_id = 1u,
      .option_id = "clamp0",
      .note = std::string("Approved for tapeout"),
  });
  (void)bridge.Apply(sv::views::CmdDismissDecision{.decision_id = 2u});

  const sv::views::UiState snap = bridge.Snapshot();
  TEST_CHECK(snap.revision == 10u);
  TEST_CHECK(snap.active_panel == "schematic");
  TEST_CHECK(snap.viewport.t_start == 10u && snap.viewport.t_end == 50u);
  TEST_CHECK(snap.viewport.cursor_primary == std::optional<uint64_t>(20u));
  TEST_CHECK(snap.viewport.cursor_secondary == std::optional<uint64_t>(40u));
  TEST_CHECK(snap.watched_signals.size() == 2u);
  TEST_CHECK(snap.annotations.size() == 1u);
  TEST_CHECK(snap.annotations[0].severity == sv::views::AnnotationSeverity::kWarning);
  TEST_CHECK(snap.decisions[0].state == sv::views::DecisionStateKind::kResolved);
  TEST_CHECK(snap.decisions[0].resolved_option_id == std::optional<std::string>("clamp0"));
  TEST_CHECK(snap.decisions[0].resolved_note == std::optional<std::string>("Approved for tapeout"));
  TEST_CHECK(snap.decisions[1].state == sv::views::DecisionStateKind::kDismissed);

  // JSON round-trip with schema `"svsdk.ui_state/1"`.
  const std::string json = snap.ToJson();
  TEST_CHECK(ContainsSubstr(json, "\"schema\":\"svsdk.ui_state/1\""));
  auto parsed = sv::views::UiState::FromJson(json);
  TEST_CHECK(parsed.has_value());
  if (parsed.has_value()) {
    TEST_CHECK(*parsed == snap);
  }

  // SyncFrom restores state and preserves monotonic ID watermarks.
  sv::views::HeadlessUiBridge restored;
  restored.SyncFrom(snap);
  const sv::views::UiState after_new_ann = restored.Apply(sv::views::CmdAddAnnotation{
      .time = 30,
      .signal_path = std::nullopt,
      .label = "after sync",
      .severity = sv::views::AnnotationSeverity::kError,
  });
  TEST_CHECK(after_new_ann.annotations.size() == 2u);
  TEST_CHECK(after_new_ann.annotations.back().id == 2u);
  restored.BindSession(std::string("sess-02"));
  TEST_CHECK(restored.Snapshot().session_id == std::optional<std::string>("sess-02"));

  // Command JSON round-trip across representative command types + error handling.
  const sv::views::UiCommand propose_cmd = sv::views::CmdProposeDecision{
      .title = "Check CDC",
      .summary = "Add 2FF sync",
      .options = {sv::views::DecisionOption{.id = "yes", .label = "Yes", .description = "Add"}},
  };
  const std::string cmd_json = sv::views::UiCommandToJson(propose_cmd);
  auto parsed_cmd = sv::views::UiCommandFromJson(cmd_json);
  TEST_CHECK(parsed_cmd.has_value());
  if (parsed_cmd.has_value()) {
    TEST_CHECK(std::holds_alternative<sv::views::CmdProposeDecision>(*parsed_cmd));
  }

  const sv::views::UiCommand watched_cmd =
      sv::views::CmdSetWatchedSignals{.signals = {"/top/clk", "/top/din"}};
  auto parsed_watched = sv::views::UiCommandFromJson(sv::views::UiCommandToJson(watched_cmd));
  TEST_CHECK(parsed_watched.has_value() &&
             std::holds_alternative<sv::views::CmdSetWatchedSignals>(*parsed_watched));
  if (parsed_watched.has_value()) {
    (void)bridge.Apply(*parsed_watched);
    TEST_CHECK(bridge.Snapshot().watched_signals.size() == 2u);
  }

  TEST_CHECK(!sv::views::UiCommandFromJson(R"({"action":"bogus"})").has_value());
  TEST_CHECK(!sv::views::UiState::FromJson("{bad json").has_value());

  // Clear annotations & remove signal.
  (void)bridge.Apply(sv::views::CmdRemoveSignals{.signals = {"/top/din"}});
  (void)bridge.Apply(sv::views::CmdClearAnnotations{});
  TEST_CHECK(bridge.Snapshot().watched_signals.size() == 1u);
  TEST_CHECK(bridge.Snapshot().annotations.empty());

  // Multi-threaded HeadlessUiBridge stress (TSan check).
  sv::views::HeadlessUiBridge mt_bridge(std::string("mt"));
  std::vector<std::thread> threads;
  threads.reserve(4);
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&, t]() {
      for (int i = 0; i < 40; ++i) {
        (void)mt_bridge.Apply(sv::views::CmdAddAnnotation{
            .time = static_cast<uint64_t>((t * 100) + i),
            .signal_path = std::nullopt,
            .label = "evt",
            .severity = sv::views::AnnotationSeverity::kInfo,
        });
        const sv::views::UiState s = mt_bridge.Snapshot();
        TEST_CHECK(s.revision > 0u);
      }
    });
  }
  for (std::thread& th : threads) {
    th.join();
  }
  TEST_CHECK(mt_bridge.Snapshot().revision == 160u);
  TEST_CHECK(mt_bridge.Snapshot().annotations.size() == 160u);
}

void TestMergingViewIndex(const TestDesignFixture& fx) {
  sv::views::MergingViewIndex index(fx.graph);
  TEST_CHECK(index.TraceCount() == 0u);
  index.AttachTrace(nullptr);
  TEST_CHECK(index.TraceCount() == 0u);

  index.AttachTrace(&fx.sim_trace);
  TEST_CHECK(index.TraceCount() == 1u);

  // Timestamp t=5: latest event <= 5 is t=0 (din=0, q_iso=0, mid_var unset).
  const auto ev_din_5 = index.ResolveValueAtTime(fx.din_id, 5);
  const auto ev_q_5 = index.ResolveValueAtTime(fx.q_iso_id, 5);
  const auto ev_mid_5 = index.ResolveValueAtTime(fx.mid_var_id, 5);
  TEST_CHECK(ev_din_5.has_value() && ev_din_5->value == "1'b0");
  TEST_CHECK(ev_q_5.has_value() && ev_q_5->value == "1'b0" &&
             ev_q_5->driver_entity == fx.mid_var_id);
  TEST_CHECK(!ev_mid_5.has_value());
  TEST_CHECK(!index.ResolveValueAtTime(sv::EntityId::Invalid(), 5).has_value());

  // Timestamp t=15: din=1, mid_net=1 (driver=din).
  const auto ev_din_15 = index.ResolveValueAtTime(fx.din_id, 15);
  const auto ev_mn_15 = index.ResolveValueAtTime(fx.mid_net_id, 15);
  TEST_CHECK(ev_din_15.has_value() && ev_din_15->value == "1'b1");
  TEST_CHECK(ev_mn_15.has_value() && ev_mn_15->value == "1'b1" &&
             ev_mn_15->driver_entity == fx.din_id);

  // Timestamp t=35: din=0, mid_var=1, q_iso=1.
  const auto ev_din_35 = index.ResolveValueAtTime(fx.din_id, 35);
  const auto ev_mv_35 = index.ResolveValueAtTime(fx.mid_var_id, 35);
  const auto ev_q_35 = index.ResolveValueAtTime(fx.q_iso_id, 35);
  TEST_CHECK(ev_din_35.has_value() && ev_din_35->value == "1'b0");
  TEST_CHECK(ev_mv_35.has_value() && ev_mv_35->value == "1'b1");
  TEST_CHECK(ev_q_35.has_value() && ev_q_35->value == "1'b1");

  // Multi-trace tie-breaking: later trace wins at equal timestamp.
  sv::db::CausalTrace override_trace;
  override_trace.name = "override";
  override_trace.origin = "sim";
  override_trace.events = {
      sv::db::CausalEvent{
          .entity = fx.din_id,
          .time_or_cycle = 30,
          .value = "1'bz",
          .driver_entity = sv::EntityId::Invalid(),
          .note = "override",
      },
  };
  index.AttachTrace(&override_trace);
  TEST_CHECK(index.TraceCount() == 2u);
  const auto ev_din_override = index.ResolveValueAtTime(fx.din_id, 30);
  TEST_CHECK(ev_din_override.has_value() && ev_din_override->value == "1'bz");

  index.ClearTraces();
  TEST_CHECK(index.TraceCount() == 0u);
  index.AttachTrace(&fx.sim_trace);

  // QueryViewport fusing static RTL, UPF power domains, overlays, live trace, and UI highlights.
  sv::views::UiState ui;
  ui.viewport.cursor_primary = 35u;
  ui.highlighted_cone = {"top.q_iso", "/top/din"};

  sv::views::ViewportQuery q_all;
  q_all.path_glob = "/top/*";
  q_all.limit = 64u;
  auto page_all = index.QueryViewport(q_all, &ui);
  TEST_CHECK(page_all.has_value());
  if (page_all.has_value()) {
    TEST_CHECK(page_all->total_matched >= 4u);
    TEST_CHECK(!page_all->truncated_by_budget);
    bool saw_q = false;
    bool saw_din = false;
    for (const sv::views::MergedEntityView& item : page_all->items) {
      if (item.id == fx.q_iso_id) {
        saw_q = true;
        TEST_CHECK(item.live_value == std::optional<std::string>("1'b1"));
        TEST_CHECK(item.live_driver == std::optional<sv::EntityId>(fx.mid_var_id));
        TEST_CHECK(item.power_domain == std::optional<std::string>("PD_TOP"));
        TEST_CHECK(item.highlighted);
        TEST_CHECK(std::ranges::find(item.overlay_schemas, "sdc.output_delay:func_mode") !=
                   item.overlay_schemas.end());
        TEST_CHECK(std::ranges::find(item.overlay_schemas, "upf.power_domain") !=
                   item.overlay_schemas.end());
      }
      if (item.id == fx.din_id) {
        saw_din = true;
        TEST_CHECK(item.live_value == std::optional<std::string>("1'b0"));
        TEST_CHECK(item.highlighted);
      }
    }
    TEST_CHECK(saw_q);
    TEST_CHECK(saw_din);
  }

  // Pagination with small limit.
  sv::views::ViewportQuery q_page1;
  q_page1.path_glob = "/top/*";
  q_page1.at_time = 20u;
  q_page1.cursor = 0u;
  q_page1.limit = 2u;
  auto p1 = index.QueryViewport(q_page1, nullptr);
  TEST_CHECK(p1.has_value() && p1->items.size() == 2u &&
             p1->next_cursor == std::optional<size_t>(2u));
  if (p1.has_value() && p1->next_cursor.has_value()) {
    sv::views::ViewportQuery q_page2 = q_page1;
    q_page2.cursor = *p1->next_cursor;
    auto p2 = index.QueryViewport(q_page2, nullptr);
    TEST_CHECK(p2.has_value() && !p2->items.empty());
  }

  // Tight budget_bytes truncation check (ToJson must respect budget_bytes).
  sv::views::ViewportQuery q_tight;
  q_tight.path_glob = "**";
  q_tight.at_time = 35u;
  q_tight.budget_bytes = 350u;
  auto page_tight = index.QueryViewport(q_tight, &ui);
  TEST_CHECK(page_tight.has_value());
  if (page_tight.has_value()) {
    TEST_CHECK(page_tight->truncated_by_budget);
    TEST_CHECK(page_tight->next_cursor.has_value());
    TEST_CHECK(page_tight->items.size() < page_tight->total_matched);
    const std::string bounded_json = page_tight->ToJson();
    TEST_CHECK(bounded_json.size() <= q_tight.budget_bytes);
    TEST_CHECK(ContainsSubstr(bounded_json, "\"truncated_by_budget\":true"));
  }

  // Cooperative cancellation check.
  sv::CancellationSource cancel_src;
  cancel_src.Cancel(sv::CancelReason::kUserRequested);
  auto cancelled = index.QueryViewport(sv::views::ViewportQuery{}, nullptr, cancel_src.Token());
  TEST_CHECK(!cancelled.has_value());
  if (!cancelled.has_value()) {
    TEST_CHECK(cancelled.error().code == sv::ErrorCode::kCancelled);
  }
}

void TestArtifactCacheAndTsan() {
  const sv::views::ArtifactKey k1{
      .source_tree_hash = 0x1111ULL,
      .dep_files_hash = 0x2222ULL,
      .tool_id = "sv_elab",
      .options_hash = 0x3333ULL,
  };
  const sv::views::ArtifactKey k2{
      .source_tree_hash = 0x1111ULL,
      .dep_files_hash = 0x2222ULL,
      .tool_id = "sv_lint",
      .options_hash = 0x3333ULL,
  };
  const sv::views::ArtifactKey k3{
      .source_tree_hash = 0x9999ULL,
      .dep_files_hash = 0x2222ULL,
      .tool_id = "sv_elab",
      .options_hash = 0x3333ULL,
  };
  TEST_CHECK(k1.ComputeDigest() == k1.ComputeDigest());
  TEST_CHECK(k1.ComputeDigest() != k2.ComputeDigest());
  TEST_CHECK(k1.ComputeDigest() != k3.ComputeDigest());

  // Max budget = 20 bytes -> holds at most two 10-byte payloads.
  sv::views::ArtifactCache cache(20u);
  TEST_CHECK(cache.MaxBytes() == 20u);
  TEST_CHECK(!cache.Contains(k1));
  TEST_CHECK(!cache.Get(k1).has_value());
  TEST_CHECK(cache.Stats().misses == 1u);

  TEST_CHECK(cache.Put(k1, std::vector<uint8_t>(10u, 0xAAu)));
  TEST_CHECK(cache.Put(k2, std::vector<uint8_t>(10u, 0xBBu)));
  TEST_CHECK(cache.Stats().bytes_stored == 20u);
  TEST_CHECK(cache.Stats().entry_count == 2u);

  // Promote k1 to MRU so k2 becomes LRU victim.
  const auto hit1 = cache.Get(k1);
  TEST_CHECK(hit1.has_value() && hit1->size() == 10u && (*hit1)[0] == 0xAAu);
  TEST_CHECK(cache.Stats().hits == 1u);

  // Inserting k3 (10 bytes) evicts k2 (LRU), keeping k1!
  TEST_CHECK(cache.Put(k3, std::vector<uint8_t>(10u, 0xCCu)));
  TEST_CHECK(cache.Contains(k1));
  TEST_CHECK(!cache.Contains(k2));
  TEST_CHECK(cache.Contains(k3));
  TEST_CHECK(cache.Stats().evictions == 1u);
  TEST_CHECK(cache.Stats().bytes_stored == 20u);

  // Replacing k1 with a larger 16-byte payload evicts k3 (LRU).
  TEST_CHECK(cache.Put(k1, std::vector<uint8_t>(16u, 0xDDu)));
  TEST_CHECK(cache.Contains(k1));
  TEST_CHECK(!cache.Contains(k3));
  TEST_CHECK(cache.Stats().bytes_stored == 16u);
  TEST_CHECK(cache.Stats().evictions == 2u);

  // Oversized payload is rejected without corrupting budget.
  TEST_CHECK(!cache.Put(k2, std::vector<uint8_t>(25u, 0xFFu)));
  TEST_CHECK(cache.Stats().bytes_stored == 16u);

  cache.Clear();
  TEST_CHECK(cache.Stats().entry_count == 0u);
  TEST_CHECK(cache.Stats().bytes_stored == 0u);

  // TSan multi-threaded stress test.
  sv::views::ArtifactCache mt_cache(4096u);
  std::vector<std::thread> workers;
  workers.reserve(4);
  for (uint64_t tid = 0; tid < 4; ++tid) {
    workers.emplace_back([&, tid]() {
      for (uint64_t iter = 0; iter < 100; ++iter) {
        sv::views::ArtifactKey key{
            .source_tree_hash = (iter % 16u),
            .dep_files_hash = tid,
            .tool_id = "worker",
            .options_hash = iter % 4u,
        };
        std::vector<uint8_t> data(64u, static_cast<uint8_t>((tid + iter) & 0xFFu));
        (void)mt_cache.Put(key, std::move(data));
        (void)mt_cache.Get(key);
        (void)mt_cache.Contains(key);
        const sv::views::CacheStats st = mt_cache.Stats();
        TEST_CHECK(st.bytes_stored <= mt_cache.MaxBytes());
      }
    });
  }
  for (std::thread& w : workers) {
    w.join();
  }
  const sv::views::CacheStats final_stats = mt_cache.Stats();
  TEST_CHECK(final_stats.hits > 0u);
  TEST_CHECK(final_stats.bytes_stored <= mt_cache.MaxBytes());
}

void TestWcpServer(const TestDesignFixture& fx) {
  sv::views::HeadlessUiBridge bridge(std::string("wcp-sess"));
  sv::dap_wcp::WcpServer wcp(bridge, &fx.graph);
  TEST_CHECK(wcp.DesignGraph() == &fx.graph);

  // 1. Greeting.
  const std::string greet = wcp.HandleMessage(R"({"command":"greeting"})");
  TEST_CHECK(ContainsSubstr(greet, "\"type\":\"greeting\""));
  TEST_CHECK(ContainsSubstr(greet, "\"server\":\"svlang-sdk\""));

  // 2. Initial empty item list.
  const std::string r0 = wcp.HandleMessage(R"({"command":"get_item_list"})");
  TEST_CHECK(ContainsSubstr(r0, "\"ok\":true"));
  TEST_CHECK(ContainsSubstr(r0, "\"ids\":[]"));

  // 3. Add variables (including dotted SV path validated & normalized via DesignGraph).
  const std::string r1 =
      wcp.HandleMessage(R"({"command":"add_variables","variables":["top.din","/top/q_iso"]})");
  TEST_CHECK(ContainsSubstr(r1, "\"ok\":true"));
  TEST_CHECK(ContainsSubstr(r1, "\"/top/din\""));
  TEST_CHECK(ContainsSubstr(r1, "\"/top/q_iso\""));

  // Missing variable fails cleanly without mutating bridge.
  const std::string r_missing =
      wcp.HandleMessage(R"({"command":"add_variables","variables":["/top/nonexistent"]})");
  TEST_CHECK(ContainsSubstr(r_missing, "\"type\":\"error\""));
  TEST_CHECK(ContainsSubstr(r_missing, "\"variable_not_found\""));
  TEST_CHECK(bridge.Snapshot().watched_signals.size() == 2u);

  // 4. Query item list again.
  const std::string r2 = wcp.HandleMessage(R"({"command":"get_item_list"})");
  TEST_CHECK(ContainsSubstr(r2, "\"/top/din\""));
  TEST_CHECK(ContainsSubstr(r2, "\"/top/q_iso\""));

  // 5. Viewport & cursor control.
  const std::string r3 = wcp.HandleMessage(
      R"({"command":"focus_time","t_start":5,"t_end":45,"cursor_primary":15,"cursor_secondary":35})");
  TEST_CHECK(ContainsSubstr(r3, "\"ok\":true"));
  TEST_CHECK(bridge.Snapshot().viewport.t_start == 5u);
  TEST_CHECK(bridge.Snapshot().viewport.t_end == 45u);
  TEST_CHECK(bridge.Snapshot().viewport.cursor_primary == std::optional<uint64_t>(15u));
  TEST_CHECK(bridge.Snapshot().viewport.cursor_secondary == std::optional<uint64_t>(35u));

  const std::string r4 = wcp.HandleMessage(R"({"command":"set_cursor","timestamp":20})");
  TEST_CHECK(ContainsSubstr(r4, "\"ok\":true"));
  TEST_CHECK(bridge.Snapshot().viewport.cursor_primary == std::optional<uint64_t>(20u));

  // 6. Highlight cone & add annotation.
  const std::string r5 =
      wcp.HandleMessage(R"({"command":"highlight_cone","signals":["/top/q_iso","/top/din"]})");
  TEST_CHECK(ContainsSubstr(r5, "\"ok\":true"));
  TEST_CHECK(bridge.Snapshot().highlighted_cone.size() == 2u);

  const std::string r6 = wcp.HandleMessage(
      R"({"command":"add_annotation","time":30,"signal_path":"/top/q_iso","label":"latch","severity":"warning"})");
  TEST_CHECK(ContainsSubstr(r6, "\"ok\":true"));
  TEST_CHECK(bridge.Snapshot().annotations.size() == 1u);
  TEST_CHECK(bridge.Snapshot().annotations[0].signal_path ==
             std::optional<std::string>("/top/q_iso"));

  // 7. Remove item (dotted path normalized to canonical).
  const std::string r7 = wcp.HandleMessage(R"({"command":"remove_items","items":["top.din"]})");
  TEST_CHECK(ContainsSubstr(r7, "\"ok\":true"));
  TEST_CHECK(bridge.Snapshot().watched_signals.size() == 1u);
  TEST_CHECK(bridge.Snapshot().watched_signals[0] == "/top/q_iso");

  // 8. get_state matches UiState::ToJson().
  const std::string st_json = wcp.HandleMessage(R"({"command":"get_state"})");
  TEST_CHECK(st_json == bridge.Snapshot().ToJson());
  TEST_CHECK(ContainsSubstr(st_json, "\"schema\":\"svsdk.ui_state/1\""));

  // 9. Error handling for unknown command & bad JSON.
  const std::string err1 = wcp.HandleMessage(R"({"command":"unknown_op"})");
  TEST_CHECK(ContainsSubstr(err1, "\"type\":\"error\""));
  TEST_CHECK(ContainsSubstr(err1, "\"unknown_command\""));
  const std::string err2 = wcp.HandleMessage("{bad json");
  TEST_CHECK(ContainsSubstr(err2, "\"type\":\"error\""));
  TEST_CHECK(ContainsSubstr(err2, "\"parse_error\""));
}

void TestDapServerSimAndFormal(const TestDesignFixture& fx) {
  sv::views::HeadlessUiBridge bridge(std::string("dap-sim"));
  sv::dap_wcp::DapServer dap(&fx.sim_trace, &fx.graph, &bridge);
  TEST_CHECK(dap.TotalSteps() == 4u);  // times: 0, 10, 20, 30
  TEST_CHECK(dap.CurrentTime() == std::optional<uint64_t>(0u));
  TEST_CHECK(!dap.IsDisconnected());

  // 1. initialize
  const std::string init_resp =
      dap.HandleRequest(R"({"seq":1,"type":"request","command":"initialize","arguments":{}})");
  TEST_CHECK(ContainsSubstr(init_resp, "\"success\":true"));
  TEST_CHECK(ContainsSubstr(init_resp, "\"svsdkProtocol\":\"dap/1.71\""));
  TEST_CHECK(ContainsSubstr(init_resp, "\"supportsStepBack\":true"));

  // 2. launch & configurationDone
  const std::string launch_resp =
      dap.HandleRequest(R"({"seq":2,"type":"request","command":"launch","arguments":{}})");
  TEST_CHECK(ContainsSubstr(launch_resp, "\"success\":true"));
  TEST_CHECK(ContainsSubstr(launch_resp, "\"origin\":\"sim\""));
  TEST_CHECK(ContainsSubstr(launch_resp, "\"steps\":4"));
  TEST_CHECK(dap.CurrentTime() == std::optional<uint64_t>(0u));

  const std::string cfg_resp =
      dap.HandleRequest(R"({"seq":3,"type":"request","command":"configurationDone"})");
  TEST_CHECK(ContainsSubstr(cfg_resp, "\"success\":true"));

  // 3. threads
  const std::string threads_resp =
      dap.HandleRequest(R"({"seq":4,"type":"request","command":"threads"})");
  TEST_CHECK(ContainsSubstr(threads_resp, "\"name\":\"sim\""));

  // 4. setBreakpoints (time=20)
  const std::string bp_resp = dap.HandleRequest(
      R"({"seq":5,"type":"request","command":"setBreakpoints","arguments":{"breakpoints":[{"time":20}]}})");
  TEST_CHECK(ContainsSubstr(bp_resp, "\"success\":true"));
  TEST_CHECK(ContainsSubstr(bp_resp, "\"verified\":true"));
  TEST_CHECK(ContainsSubstr(bp_resp, "\"time\":20"));

  // 5. continue -> stops at breakpoint time=20 and syncs UiBridge cursor & causal cone!
  const std::string cont1 =
      dap.HandleRequest(R"({"seq":6,"type":"request","command":"continue","arguments":{}})");
  TEST_CHECK(ContainsSubstr(cont1, "\"hitBreakpoint\":true"));
  TEST_CHECK(ContainsSubstr(cont1, "\"time\":20"));
  TEST_CHECK(dap.CurrentTime() == std::optional<uint64_t>(20u));
  TEST_CHECK(dap.CurrentStepIndex() == 2u);
  const sv::views::UiState ui_at_20 = bridge.Snapshot();
  TEST_CHECK(ui_at_20.viewport.cursor_primary == std::optional<uint64_t>(20u));
  TEST_CHECK(std::ranges::find(ui_at_20.highlighted_cone, "/top/mid_var") !=
             ui_at_20.highlighted_cone.end());
  TEST_CHECK(std::ranges::find(ui_at_20.highlighted_cone, "/top/mid_net") !=
             ui_at_20.highlighted_cone.end());

  // 6. stackTrace at t=20
  const std::string st_resp =
      dap.HandleRequest(R"({"seq":7,"type":"request","command":"stackTrace","arguments":{}})");
  TEST_CHECK(ContainsSubstr(st_resp, "\"time\":20"));
  TEST_CHECK(ContainsSubstr(st_resp, "\"/top/mid_var\""));

  // 7. scopes -> Signals (1) & Overlays (2)
  const std::string scopes_resp =
      dap.HandleRequest(R"({"seq":8,"type":"request","command":"scopes","arguments":{}})");
  TEST_CHECK(ContainsSubstr(scopes_resp, "\"name\":\"Signals\""));
  TEST_CHECK(ContainsSubstr(scopes_resp, "\"name\":\"Overlays\""));

  // 8. variables (Signals & Overlays)
  const std::string vars_sig = dap.HandleRequest(
      R"({"seq":9,"type":"request","command":"variables","arguments":{"variablesReference":1}})");
  TEST_CHECK(ContainsSubstr(vars_sig, "\"name\":\"/top/mid_var\""));
  TEST_CHECK(ContainsSubstr(vars_sig, "\"value\":\"1'b1\""));
  TEST_CHECK(ContainsSubstr(vars_sig, "\"driver\":\"/top/mid_net\""));

  const std::string vars_ov = dap.HandleRequest(
      R"({"seq":10,"type":"request","command":"variables","arguments":{"variablesReference":2}})");
  TEST_CHECK(ContainsSubstr(vars_ov, "\"type\":\"overlay\""));
  TEST_CHECK(ContainsSubstr(vars_ov, "sdc.clock:func_mode"));
  TEST_CHECK(ContainsSubstr(vars_ov, "upf.power_domain"));

  const std::string vars_bad = dap.HandleRequest(
      R"({"seq":11,"type":"request","command":"variables","arguments":{"variablesReference":99}})");
  TEST_CHECK(ContainsSubstr(vars_bad, "\"success\":false"));

  // 9. next -> advances to t=30 (end of trace)
  const std::string next_resp =
      dap.HandleRequest(R"({"seq":12,"type":"request","command":"next","arguments":{}})");
  TEST_CHECK(ContainsSubstr(next_resp, "\"time\":30"));
  TEST_CHECK(ContainsSubstr(next_resp, "\"atEnd\":true"));
  TEST_CHECK(dap.CurrentTime() == std::optional<uint64_t>(30u));

  // 10. evaluate at t=30 (canonical, dotted SV path, and driver() queries)
  const std::string eval_q = dap.HandleRequest(
      R"({"seq":13,"type":"request","command":"evaluate","arguments":{"expression":"/top/q_iso"}})");
  TEST_CHECK(ContainsSubstr(eval_q, "\"success\":true"));
  TEST_CHECK(ContainsSubstr(eval_q, "\"result\":\"1'b1\""));

  const std::string eval_drv1 = dap.HandleRequest(
      R"json({"seq":14,"type":"request","command":"evaluate","arguments":{"expression":"driver(/top/q_iso)"}})json");
  TEST_CHECK(ContainsSubstr(eval_drv1, "\"success\":true"));
  TEST_CHECK(ContainsSubstr(eval_drv1, "\"result\":\"/top/mid_var\""));

  const std::string eval_drv2 = dap.HandleRequest(
      R"({"seq":15,"type":"request","command":"evaluate","arguments":{"expression":"/top/q_iso.driver"}})");
  TEST_CHECK(ContainsSubstr(eval_drv2, "\"success\":true"));
  TEST_CHECK(ContainsSubstr(eval_drv2, "\"result\":\"/top/mid_var\""));

  const std::string eval_din = dap.HandleRequest(
      R"({"seq":16,"type":"request","command":"evaluate","arguments":{"expression":"top.din"}})");
  TEST_CHECK(ContainsSubstr(eval_din, "\"success\":true"));
  TEST_CHECK(ContainsSubstr(eval_din, "\"result\":\"1'b0\""));

  // 11. stepBack -> t=20, where din was 1'b1 and q_iso was 1'b0!
  const std::string back_resp =
      dap.HandleRequest(R"({"seq":17,"type":"request","command":"stepBack","arguments":{}})");
  TEST_CHECK(ContainsSubstr(back_resp, "\"time\":20"));
  TEST_CHECK(ContainsSubstr(back_resp, "\"atStart\":false"));
  TEST_CHECK(dap.CurrentTime() == std::optional<uint64_t>(20u));

  const std::string eval_q_back = dap.HandleRequest(
      R"({"seq":18,"type":"request","command":"evaluate","arguments":{"expression":"/top/q_iso"}})");
  TEST_CHECK(ContainsSubstr(eval_q_back, "\"result\":\"1'b0\""));

  // 12. evaluate unknown signal -> clean DAP error
  const std::string eval_bad = dap.HandleRequest(
      R"({"seq":19,"type":"request","command":"evaluate","arguments":{"expression":"/top/missing"}})");
  TEST_CHECK(ContainsSubstr(eval_bad, "\"success\":false"));

  // 13. disconnect
  const std::string disc_resp =
      dap.HandleRequest(R"({"seq":20,"type":"request","command":"disconnect","arguments":{}})");
  TEST_CHECK(ContainsSubstr(disc_resp, "\"success\":true"));
  TEST_CHECK(dap.IsDisconnected());

  // 14. Rebind to formal counterexample witness trace (`origin == "formal"`).
  dap.AttachTrace(&fx.formal_trace);
  dap.ClearBreakpoints();
  TEST_CHECK(dap.TotalSteps() == 3u);  // cycles 0, 1, 2
  const std::string f_launch =
      dap.HandleRequest(R"({"seq":21,"type":"request","command":"launch","arguments":{}})");
  TEST_CHECK(ContainsSubstr(f_launch, "\"origin\":\"formal\""));
  TEST_CHECK(!dap.IsDisconnected());

  const std::string f_threads =
      dap.HandleRequest(R"({"seq":22,"type":"request","command":"threads"})");
  TEST_CHECK(ContainsSubstr(f_threads, "\"name\":\"formal:cex_iso_violation\""));

  const std::string f_cont =
      dap.HandleRequest(R"({"seq":23,"type":"request","command":"continue","arguments":{}})");
  TEST_CHECK(ContainsSubstr(f_cont, "\"time\":2"));
  TEST_CHECK(dap.CurrentTime() == std::optional<uint64_t>(2u));

  const std::string f_stack =
      dap.HandleRequest(R"({"seq":24,"type":"request","command":"stackTrace","arguments":{}})");
  TEST_CHECK(ContainsSubstr(f_stack, "cycle 2"));

  const std::string f_eval = dap.HandleRequest(
      R"({"seq":25,"type":"request","command":"evaluate","arguments":{"expression":"/top/q_iso"}})");
  TEST_CHECK(ContainsSubstr(f_eval, "\"result\":\"1'bx\""));

  const std::string f_back =
      dap.HandleRequest(R"({"seq":26,"type":"request","command":"stepBack","arguments":{}})");
  TEST_CHECK(ContainsSubstr(f_back, "\"time\":1"));
  TEST_CHECK(dap.CurrentTime() == std::optional<uint64_t>(1u));

  // 15. Multi-threaded DapServer TSan check.
  std::vector<std::thread> readers;
  readers.reserve(4);
  for (int t = 0; t < 4; ++t) {
    readers.emplace_back([&, t]() {
      for (int i = 0; i < 20; ++i) {
        const std::string r = dap.HandleRequest(
            (i % 2 == 0) ? R"({"seq":1,"type":"request","command":"next","arguments":{}})"
                         : R"({"seq":2,"type":"request","command":"stepBack","arguments":{}})");
        TEST_CHECK(ContainsSubstr(r, "\"success\":true"));
        if (t == 0 && i == 10) {
          TEST_CHECK(dap.CurrentTime().has_value());
        }
      }
    });
  }
  for (std::thread& th : readers) {
    th.join();
  }
}

}  // namespace

int main() {
  TestUiBridgeAndHitlDecisions();

  auto fixture = BuildFixture();
  TEST_CHECK(fixture.has_value());
  if (fixture.has_value()) {
    TestMergingViewIndex(*fixture);
    TestWcpServer(*fixture);
    TestDapServerSimAndFormal(*fixture);
  }

  TestArtifactCacheAndTsan();

  const int failures = g_failures.load(std::memory_order_relaxed);
  if (failures == 0) {
    std::printf("PASS: views_dap_wcp_test\n");
    return 0;
  }
  std::fprintf(stderr, "FAIL: views_dap_wcp_test (%d failures)\n", failures);
  return 1;
}
