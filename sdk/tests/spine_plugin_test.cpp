#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "sv/base/cancel.hpp"
#include "sv/base/error.hpp"
#include "sv/ir_power/upf.hpp"
#include "sv/ir_rtl/lower.hpp"
#include "sv/plugin/registry.hpp"
#include "sv/sema/elab.hpp"
#include "sv/spine/canonical_path.hpp"
#include "sv/spine/design_graph.hpp"
#include "sv/spine/overlay.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/source.hpp"

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
  if (!cond) {
    std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
    ++g_failures;
  }
}

#define TEST_CHECK(x) Check(static_cast<bool>(x), #x, __LINE__)

void TestCanonicalPath() {
  using sv::spine::CanonicalPath;

  const CanonicalPath root = CanonicalPath::Root();
  TEST_CHECK(root.IsRoot());
  TEST_CHECK(root.Str() == "/");
  TEST_CHECK(root.LeafName().empty());
  TEST_CHECK(root.PropertyName().empty());
  TEST_CHECK(root.Parent().IsRoot());

  // Dotted SV path normalization.
  const CanonicalPath dotted = CanonicalPath::Parse("top.u_cpu.valid");
  TEST_CHECK(dotted.Str() == "/top/u_cpu/valid");
  TEST_CHECK(!dotted.IsRoot());
  TEST_CHECK(dotted.LeafName() == "valid");
  TEST_CHECK(dotted.PropertyName().empty());
  TEST_CHECK(dotted.Parent().Str() == "/top/u_cpu");
  TEST_CHECK(dotted.Parent().Parent().Str() == "/top");
  TEST_CHECK(dotted.Parent().Parent().Parent().IsRoot());

  // Slash path with property suffix and redundant slashes.
  const CanonicalPath slash_prop = CanonicalPath::Parse("/top//u_cpu/u_alu.valid");
  TEST_CHECK(slash_prop.Str() == "/top/u_cpu/u_alu.valid");
  TEST_CHECK(slash_prop.LeafName() == "u_alu");
  TEST_CHECK(slash_prop.PropertyName() == "valid");
  TEST_CHECK(slash_prop.Parent().Str() == "/top/u_cpu/u_alu");
  TEST_CHECK(slash_prop.Segments().size() == 3);

  // JoinChild, WithProperty, WithDomain.
  const CanonicalPath built =
      CanonicalPath::Parse("top").JoinChild("u_cpu").JoinChild("u_alu").WithProperty("ready");
  TEST_CHECK(built.Str() == "/top/u_cpu/u_alu.ready");
  TEST_CHECK(built.WithProperty("valid").Str() == "/top/u_cpu/u_alu.valid");

  const CanonicalPath dom = CanonicalPath::Parse("/top").WithDomain("PD_CORE");
  TEST_CHECK(dom.Str() == "/top@PD_CORE");
  TEST_CHECK(dom.DomainName() == "PD_CORE");

  // Glob matching (`*`, `**`, `?`).
  const CanonicalPath alu = CanonicalPath::Parse("/top/u_cpu/u_alu");
  TEST_CHECK(alu.MatchesGlob("/top/*/u_alu"));
  TEST_CHECK(!alu.MatchesGlob("/top/*"));
  TEST_CHECK(alu.MatchesGlob("/top/**"));
  TEST_CHECK(alu.MatchesGlob("/top/**/u_alu"));
  TEST_CHECK(CanonicalPath::Parse("/top/u_alu").MatchesGlob("/top/**/u_alu"));
  TEST_CHECK(!CanonicalPath::Parse("/top/foo_u_alu").MatchesGlob("/top/**/u_alu"));
  TEST_CHECK(alu.MatchesGlob("**/u_alu"));
  TEST_CHECK(alu.MatchesGlob("/top/u_?p?/u_alu"));
  TEST_CHECK(slash_prop.MatchesGlob("/top/u_cpu/u_*.valid"));
  TEST_CHECK(CanonicalPath::Parse("/top").MatchesGlob("/top/**"));
  TEST_CHECK(!CanonicalPath::Parse("/top2").MatchesGlob("/top/**"));
}

void TestOverlayRegistry() {
  using sv::spine::LayerPrecedence;
  using sv::spine::OverlayRegistry;
  using sv::spine::OverlayValue;
  using sv::spine::OverlayValueToJson;
  using sv::spine::ValueExplanation;

  OverlayRegistry reg;
  const sv::LayerId l_def =
      reg.AddLayer("defaults", LayerPrecedence::kFunctionalDefault, "builtin://defaults");
  const sv::LayerId l_ip = reg.AddLayer("ip_upf", LayerPrecedence::kIpSublayer, "ip.upf");
  const sv::LayerId l_soc1 = reg.AddLayer("soc_upf_a", LayerPrecedence::kSocSublayer, "soc_a.upf");
  const sv::LayerId l_soc2 = reg.AddLayer("soc_upf_b", LayerPrecedence::kSocSublayer, "soc_b.upf");
  const sv::LayerId l_mode = reg.AddLayer("func_sdc", LayerPrecedence::kModeOverlay, "func.sdc");
  const sv::LayerId l_whatif =
      reg.AddLayer("whatif_eco", LayerPrecedence::kWhatIfOverride, "eco.json");

  const sv::EntityId ent(7u);

  // Precedence + equal-tier tie-breaking (higher LayerId wins).
  reg.ApplyOpinion(l_def, ent, "upf.power_domain", "domain", std::string("PD_DEFAULT"),
                   sv::SourceLoc{.file = 1, .line = 1, .column = 1}, "default");
  reg.ApplyOpinion(l_ip, ent, "upf.power_domain", "domain", std::string("PD_IP"),
                   sv::SourceLoc{.file = 2, .line = 10, .column = 1}, "ip");
  reg.ApplyOpinion(l_soc1, ent, "upf.power_domain", "domain", std::string("PD_SOC_A"),
                   sv::SourceLoc{.file = 3, .line = 20, .column = 1}, "soc_a");
  reg.ApplyOpinion(l_soc2, ent, "upf.power_domain", "domain", std::string("PD_SOC_B"),
                   sv::SourceLoc{.file = 4, .line = 25, .column = 1}, "soc_b");

  TEST_CHECK(reg.HasSchema(ent, "upf.power_domain"));
  const auto val1 = reg.GetValue(ent, "upf.power_domain", "domain");
  TEST_CHECK(val1.has_value());
  if (val1.has_value()) {
    TEST_CHECK(std::get<std::string>(*val1) == "PD_SOC_B");
  }

  // What-if override beats everything and ExplainValueSource exposes full provenance stack.
  reg.ApplyOpinion(l_whatif, ent, "upf.power_domain", "domain", std::string("PD_WHATIF"),
                   sv::SourceLoc{.file = 5, .line = 3, .column = 1}, "experiment");
  const ValueExplanation exp = reg.ExplainValueSource(ent, "upf.power_domain", "domain");
  TEST_CHECK(exp.winner.has_value());
  if (exp.winner.has_value()) {
    TEST_CHECK(exp.winner->layer_id == l_whatif);
    TEST_CHECK(std::get<std::string>(exp.winner->value) == "PD_WHATIF");
  }
  TEST_CHECK(exp.shadowed.size() == 4);
  if (exp.shadowed.size() == 4) {
    TEST_CHECK(exp.shadowed[0].layer_id == l_soc2);
    TEST_CHECK(exp.shadowed[1].layer_id == l_soc1);
    TEST_CHECK(exp.shadowed[2].layer_id == l_ip);
    TEST_CHECK(exp.shadowed[3].layer_id == l_def);
  }

  // Multi-apply named schemas (`sdc.clock:func_mode` & `sdc.clock:test_mode`).
  reg.ApplyOpinion(l_mode, ent, "sdc.clock:func_mode", "period_ns", 1.25);
  reg.ApplyOpinion(l_mode, ent, "sdc.clock:func_mode", "tags",
                   std::vector<std::string>{"core", "fast"});
  reg.ApplyOpinion(l_mode, ent, "sdc.clock:test_mode", "period_ns", 10.0);
  reg.ApplyOpinion(l_mode, ent, "sdc.clock:test_mode", "enabled", true);

  TEST_CHECK(reg.HasSchema(ent, "sdc.clock:func_mode"));
  TEST_CHECK(reg.HasSchema(ent, "sdc.clock:test_mode"));
  const std::vector<std::string> schemas = reg.SchemasForEntity(ent);
  TEST_CHECK(schemas.size() == 3);
  if (schemas.size() == 3) {
    TEST_CHECK(schemas[0] == "sdc.clock:func_mode");
    TEST_CHECK(schemas[1] == "sdc.clock:test_mode");
    TEST_CHECK(schemas[2] == "upf.power_domain");
  }

  // JSON serialization checks.
  TEST_CHECK(OverlayValueToJson(OverlayValue{true}) == "true");
  TEST_CHECK(OverlayValueToJson(OverlayValue{int64_t{-42}}) == "-42");
  TEST_CHECK(OverlayValueToJson(OverlayValue{uint64_t{99}}) == "99");
  TEST_CHECK(OverlayValueToJson(OverlayValue{std::string("a\"b")}) == "\"a\\\"b\"");
  TEST_CHECK(OverlayValueToJson(OverlayValue{std::vector<std::string>{"x", "y"}}) ==
             "[\"x\",\"y\"]");

  const std::string ent_json = reg.DumpEntityOverlaysJson(ent);
  TEST_CHECK(ent_json.find("\"sdc.clock:func_mode\"") != std::string::npos);
  TEST_CHECK(ent_json.find("\"PD_WHATIF\"") != std::string::npos);

  const std::string exp_json = reg.DumpExplanationJson(exp);
  TEST_CHECK(exp_json.find("\"winner\"") != std::string::npos);
  TEST_CHECK(exp_json.find("\"shadowed\"") != std::string::npos);
  TEST_CHECK(exp_json.find("\"soc_upf_b\"") != std::string::npos);
}

void TestDesignGraphBuildAndPowerCrossings() {
  const std::string rtl = R"(
module core(input logic clk, input logic d, output logic q);
  always_ff @(posedge clk) q <= d;
endmodule

module uniso_blk(input logic clk, input logic d, output logic q);
  always_ff @(posedge clk) q <= d;
endmodule

module top(
  input  logic clk,
  input  logic din,
  output logic q_iso,
  output logic q_bad
);
  wire mid_net;
  logic mid_var;
  logic [7:0] mem [0:3];
  assign mid_net = din;
  always_comb mid_var = mid_net;
  always_ff @(posedge clk) mem[0] <= {7'd0, mid_var};
  core      u_core (.clk(clk), .d(mid_var), .q(q_iso));
  uniso_blk u_uniso(.clk(clk), .d(mid_var), .q(q_bad));
endmodule
)";

  const std::string upf_src = R"(
upf_version 3.1
set_scope top
create_supply_set SS_AON  -function {power VDD}    -function {ground VSS}
create_supply_set SS_CORE -function {power VDD_SW} -function {ground VSS}
create_supply_set SS_BAD  -function {power VDD_B}  -function {ground VSS}
create_power_domain PD_TOP   -include_scope      -supply {primary SS_AON}
create_power_domain PD_CORE  -elements {u_core}  -supply {primary SS_CORE}
create_power_domain PD_UNISO -elements {u_uniso} -supply {primary SS_BAD}
create_power_switch SW_CORE -domain PD_CORE \
  -input_supply_port {in VDD} -output_supply_port {out VDD_SW} -control_port {ctrl en_c}
create_power_switch SW_BAD -domain PD_UNISO \
  -input_supply_port {in VDD} -output_supply_port {out VDD_B} -control_port {ctrl en_b}
set_isolation ISO_CORE -domain PD_CORE -isolation_supply_set SS_AON \
  -clamp_value 0 -isolation_signal iso_en -isolation_sense high -location parent
set_retention RET_CORE -domain PD_CORE -retention_supply_set SS_AON \
  -save_signal {ret_save high} -restore_signal {ret_restore high}
)";

  sv::syntax::SourceManager sm;
  auto unit = sv::syntax::ParseSourceString(sm, "soc.sv", rtl);
  TEST_CHECK(unit.has_value());
  if (!unit.has_value()) {
    return;
  }
  auto elab = sv::sema::Elaborate(*unit);
  TEST_CHECK(elab.has_value());
  if (!elab.has_value()) {
    return;
  }
  auto nl = sv::ir_rtl::LowerToNetlist(*elab);
  TEST_CHECK(nl.has_value());
  if (!nl.has_value()) {
    return;
  }
  auto upf = sv::ir_power::ParseUpf(upf_src);
  TEST_CHECK(upf.has_value());
  if (!upf.has_value()) {
    return;
  }

  auto graph_res = sv::spine::DesignGraph::Build(&*elab, &*nl, &*upf);
  TEST_CHECK(graph_res.has_value());
  if (!graph_res.has_value()) {
    return;
  }
  sv::spine::DesignGraph& g = *graph_res;
  TEST_CHECK(g.EntityCount() > 10);

  // Verify explicit `kNet` vs `kVar` vs `kPort` vs `kMemory` distinction.
  const auto mid_net_id = g.FindByPath("/top/mid_net");
  const auto mid_var_id = g.FindByPath("top.mid_var");
  const auto mem_id = g.FindByPath("/top/mem");
  const auto q_iso_id = g.FindByPath("/top/q_iso");
  const auto u_core_id = g.FindByPath("/top/u_core");
  const auto u_core_q_id = g.FindByPath("/top/u_core/q");
  const auto u_uniso_q_id = g.FindByPath("/top/u_uniso/q");

  TEST_CHECK(mid_net_id.has_value());
  TEST_CHECK(mid_var_id.has_value());
  TEST_CHECK(mem_id.has_value());
  TEST_CHECK(q_iso_id.has_value());
  TEST_CHECK(u_core_id.has_value());
  TEST_CHECK(u_core_q_id.has_value());
  TEST_CHECK(u_uniso_q_id.has_value());

  if (mid_net_id.has_value()) {
    const auto* r = g.GetEntity(*mid_net_id);
    TEST_CHECK(r != nullptr && r->kind == sv::spine::EntityKind::kNet);
  }
  if (mid_var_id.has_value()) {
    const auto* r = g.GetEntity(*mid_var_id);
    TEST_CHECK(r != nullptr && r->kind == sv::spine::EntityKind::kVar);
  }
  if (mem_id.has_value()) {
    const auto* r = g.GetEntity(*mem_id);
    TEST_CHECK(r != nullptr && r->kind == sv::spine::EntityKind::kMemory);
  }
  if (q_iso_id.has_value()) {
    const auto* r = g.GetEntity(*q_iso_id);
    TEST_CHECK(r != nullptr && r->kind == sv::spine::EntityKind::kPort);
  }

  // Verify UPF overlays attached to `u_core`.
  if (u_core_id.has_value()) {
    TEST_CHECK(g.Overlays().HasSchema(*u_core_id, "upf.power_domain"));
    TEST_CHECK(g.Overlays().HasSchema(*u_core_id, "upf.isolation"));
    TEST_CHECK(g.Overlays().HasSchema(*u_core_id, "upf.retention"));
    TEST_CHECK(g.ResolvePowerDomain(*u_core_id) == "PD_CORE");
  }
  if (u_core_q_id.has_value()) {
    TEST_CHECK(g.ResolvePowerDomain(*u_core_q_id) == "PD_CORE");
  }

  // Verify FaninCone traces from `/top/q_iso` back through `u_core/q` -> `u_core/d` -> `mid_var`
  // -> `mid_net` -> `din`.
  if (q_iso_id.has_value() && u_core_q_id.has_value()) {
    auto fanin = g.FaninCone(*q_iso_id, /*max_depth=*/8, /*max_nodes=*/64);
    TEST_CHECK(fanin.has_value());
    if (fanin.has_value()) {
      TEST_CHECK(std::ranges::find(fanin->nodes, *u_core_q_id) != fanin->nodes.end());
      TEST_CHECK(!fanin->edges.empty());
    }
  }

  // Verify FindPowerCrossings distinguishes isolated (`PD_CORE -> PD_TOP`) vs unisolated
  // (`PD_UNISO -> PD_TOP`).
  const std::vector<sv::spine::PowerCrossing> crossings = g.FindPowerCrossings();
  bool saw_isolated_core_to_top = false;
  bool saw_unisolated_bad_to_top = false;
  for (const sv::spine::PowerCrossing& cx : crossings) {
    if (cx.src_domain == "PD_CORE" && cx.dst_domain == "PD_TOP" && cx.has_isolation &&
        cx.isolation_rule == "ISO_CORE") {
      saw_isolated_core_to_top = true;
    }
    if (cx.src_domain == "PD_UNISO" && cx.dst_domain == "PD_TOP" && !cx.has_isolation) {
      saw_unisolated_bad_to_top = true;
    }
  }
  TEST_CHECK(saw_isolated_core_to_top);
  TEST_CHECK(saw_unisolated_bad_to_top);

  // What-if override changes `u_uniso`'s domain to `PD_TOP` -> eliminates `PD_UNISO` crossing!
  const auto u_uniso_id = g.FindByPath("/top/u_uniso");
  if (u_uniso_id.has_value()) {
    const sv::LayerId whatif =
        g.Overlays().AddLayer("eco", sv::spine::LayerPrecedence::kWhatIfOverride, "eco");
    g.Overlays().ApplyOpinion(whatif, *u_uniso_id, "upf.power_domain", "domain",
                              std::string("PD_TOP"));
    TEST_CHECK(g.ResolvePowerDomain(*u_uniso_id) == "PD_TOP");
    const auto updated = g.FindPowerCrossings();
    bool still_has_uniso = false;
    for (const sv::spine::PowerCrossing& cx : updated) {
      if (cx.src_domain == "PD_UNISO" || cx.dst_domain == "PD_UNISO") {
        still_has_uniso = true;
      }
    }
    TEST_CHECK(!still_has_uniso);
  }
}

void TestConesCancellationAndJsonBudget() {
  sv::spine::DesignGraph g;
  const sv::EntityId root = g.AddEntity(sv::EntityId::Invalid(), sv::spine::EntityKind::kRoot, "");
  const sv::EntityId top = g.AddEntity(root, sv::spine::EntityKind::kModule, "top");

  std::vector<sv::EntityId> chain;
  for (int i = 0; i < 6; ++i) {
    chain.push_back(g.AddEntity(top, sv::spine::EntityKind::kVar, "n" + std::to_string(i), 8u));
    if (i > 0) {
      g.AddEdge(chain[static_cast<size_t>(i - 1)], chain[static_cast<size_t>(i)], "drives");
    }
  }

  // Full fanin and fanout.
  auto full_in = g.FaninCone(chain[5], /*max_depth=*/10, /*max_nodes=*/64);
  TEST_CHECK(full_in.has_value());
  if (full_in.has_value()) {
    TEST_CHECK(full_in->nodes.size() == 6);
    TEST_CHECK(full_in->edges.size() == 5);
    TEST_CHECK(!full_in->truncated);
  }

  auto full_out = g.FanoutCone(chain[0], /*max_depth=*/10, /*max_nodes=*/64);
  TEST_CHECK(full_out.has_value());
  if (full_out.has_value()) {
    TEST_CHECK(full_out->nodes.size() == 6);
    TEST_CHECK(full_out->edges.size() == 5);
    TEST_CHECK(!full_out->truncated);
  }

  // Depth bounding (`max_depth = 2` -> 3 nodes + truncated).
  auto depth_in = g.FaninCone(chain[5], /*max_depth=*/2, /*max_nodes=*/64);
  TEST_CHECK(depth_in.has_value());
  if (depth_in.has_value()) {
    TEST_CHECK(depth_in->nodes.size() == 3);
    TEST_CHECK(depth_in->truncated);
  }

  // Node-count bounding (`max_nodes = 3` -> 3 nodes + truncated).
  auto node_out = g.FanoutCone(chain[0], /*max_depth=*/10, /*max_nodes=*/3);
  TEST_CHECK(node_out.has_value());
  if (node_out.has_value()) {
    TEST_CHECK(node_out->nodes.size() == 3);
    TEST_CHECK(node_out->truncated);
  }

  // Cooperative cancellation returns `ErrorCode::kCancelled`.
  sv::CancellationSource csrc;
  csrc.Cancel(sv::CancelReason::kUserRequested);
  auto cancelled_in = g.FaninCone(chain[5], 8, 64, csrc.Token());
  TEST_CHECK(!cancelled_in.has_value());
  if (!cancelled_in.has_value()) {
    TEST_CHECK(cancelled_in.error().code == sv::ErrorCode::kCancelled);
  }
  auto cancelled_build = sv::spine::DesignGraph::Build(nullptr, nullptr, nullptr, csrc.Token());
  TEST_CHECK(!cancelled_build.has_value());
  if (!cancelled_build.has_value()) {
    TEST_CHECK(cancelled_build.error().code == sv::ErrorCode::kCancelled);
  }

  // Byte-budgeted JSON export.
  const std::string ent_full = g.ExportEntitiesJson(64, 65536);
  TEST_CHECK(ent_full.starts_with(R"({"total":)"));
  TEST_CHECK(ent_full.find("\"truncated\":false}") != std::string::npos);

  constexpr size_t kTightBudget = 240;
  const std::string ent_tight = g.ExportEntitiesJson(64, kTightBudget);
  TEST_CHECK(ent_tight.starts_with(R"({"total":)"));
  TEST_CHECK(ent_tight.size() <= kTightBudget);
  TEST_CHECK(ent_tight.find("\"truncated\":true}") != std::string::npos);

  if (full_in.has_value()) {
    const std::string cone_full = g.ExportConeJson(*full_in, 65536);
    TEST_CHECK(cone_full.starts_with(R"({"root":)"));
    TEST_CHECK(cone_full.find("\"truncated\":false}") != std::string::npos);
    const std::string cone_tight = g.ExportConeJson(*full_in, 260);
    TEST_CHECK(cone_tight.starts_with(R"({"root":)"));
    TEST_CHECK(cone_tight.size() <= 260);
    TEST_CHECK(cone_tight.find("\"truncated\":true}") != std::string::npos);
  }
}

void TestPluginRegistryAndSystemCMock() {
  using sv::plugin::PluginCapability;
  using sv::plugin::PluginDescriptor;
  using sv::plugin::PluginManifest;
  using sv::plugin::PluginRegistry;

  // 1. Zero-dependency RFC 8259 manifest JSON parsing (capability names + bitmask + errors).
  const std::string sc_manifest_json = R"({
    "id": "acme.frontend.systemc",
    "name": "SystemC / TLM-2.0 Mock Frontend",
    "version": "1.0.0",
    "abi_version": 1,
    "capabilities": ["frontend", "overlay_schema", "projection"],
    "extensions": [".sc", ".tlm"],
    "overlay_schemas": ["sc.object"],
    "mcp_tools": ["sc_list_sockets"],
    "library_path": "/opt/plugins/libsv_systemc.so",
    "extra_metadata": {"nested": [1, true, null, "ignored"]}
  })";
  auto parsed = sv::plugin::ParsePluginManifestJson(sc_manifest_json);
  TEST_CHECK(parsed.has_value());
  if (!parsed.has_value()) {
    return;
  }
  TEST_CHECK(parsed->id == "acme.frontend.systemc");
  TEST_CHECK(parsed->abi_version == 1u);
  TEST_CHECK(sv::plugin::HasCapability(parsed->capabilities, PluginCapability::kFrontend));
  TEST_CHECK(sv::plugin::HasCapability(parsed->capabilities, PluginCapability::kOverlaySchema));
  TEST_CHECK(sv::plugin::HasCapability(parsed->capabilities, PluginCapability::kProjection));
  TEST_CHECK(!sv::plugin::HasCapability(parsed->capabilities, PluginCapability::kPass));
  TEST_CHECK(parsed->extensions.size() == 2);
  TEST_CHECK(parsed->overlay_schemas.size() == 1 && parsed->overlay_schemas[0] == "sc.object");
  TEST_CHECK(parsed->mcp_tools.size() == 1 && parsed->mcp_tools[0] == "sc_list_sockets");

  // Integer bitmask form.
  auto parsed_mask = sv::plugin::ParsePluginManifestJson(
      R"({"id":"mask.plugin","abi_version":1,"capabilities":5})");
  TEST_CHECK(parsed_mask.has_value());
  if (parsed_mask.has_value()) {
    TEST_CHECK(sv::plugin::HasCapability(parsed_mask->capabilities, PluginCapability::kFrontend));
    TEST_CHECK(sv::plugin::HasCapability(parsed_mask->capabilities, PluginCapability::kPass));
  }

  // Negative manifest JSON checks.
  TEST_CHECK(!sv::plugin::ParsePluginManifestJson(R"({"name":"missing_id"})").has_value());
  TEST_CHECK(!sv::plugin::ParsePluginManifestJson(R"({"id":"bad"} trailing)").has_value());
  TEST_CHECK(
      !sv::plugin::ParsePluginManifestJson(R"({"id":"bad","capabilities":["nonexistent_cap"]})")
           .has_value());

  // 2. Builtin registration, duplicate & ABI version rejection.
  PluginRegistry reg;
  TEST_CHECK(reg.RegisterCoreBuiltins().has_value());
  TEST_CHECK(reg.PluginCount() == 3);
  TEST_CHECK(reg.FindById("svlang.frontend.sv") != nullptr);
  TEST_CHECK(reg.FindById("svlang.overlay.upf") != nullptr);
  TEST_CHECK(reg.FindById("svlang.pass.power_crossings") != nullptr);

  // Deterministic sorted listing.
  const auto listed = reg.ListPlugins();
  TEST_CHECK(listed.size() == 3);
  if (listed.size() == 3) {
    TEST_CHECK(listed[0]->manifest.id == "svlang.frontend.sv");
    TEST_CHECK(listed[1]->manifest.id == "svlang.overlay.upf");
    TEST_CHECK(listed[2]->manifest.id == "svlang.pass.power_crossings");
  }

  // Reject duplicate ID.
  PluginDescriptor dup;
  dup.manifest.id = "svlang.frontend.sv";
  dup.manifest.abi_version = 1;
  TEST_CHECK(!reg.RegisterPlugin(std::move(dup)).has_value());

  // Reject ABI mismatch.
  PluginDescriptor bad_abi;
  bad_abi.manifest.id = "future.plugin";
  bad_abi.manifest.abi_version = 99;
  TEST_CHECK(!reg.RegisterPlugin(std::move(bad_abi)).has_value());

  // 3. Host-injected DynamicLoaderFn loads SystemC mock frontend without `sv_plugin` touching OS
  // dynamic loader APIs.
  bool host_loader_called = false;
  auto load_st = reg.LoadDynamicManifest(
      *parsed, [&](const PluginManifest& m) -> sv::Result<PluginDescriptor> {
        host_loader_called = true;
        PluginDescriptor desc;
        desc.manifest = m;
        desc.on_frontend = [](sv::spine::DesignGraph& graph, std::string_view uri,
                              std::string_view /*content*/,
                              const sv::CancellationToken& cancel) -> sv::Status {
          SV_RETURN_IF_ERROR(cancel.Check("acme.frontend.systemc"));
          sv::EntityId root = graph.FindByPath("/").value_or(sv::EntityId::Invalid());
          if (!root.IsValid()) {
            root = graph.AddEntity(sv::EntityId::Invalid(), sv::spine::EntityKind::kRoot, "");
          }
          const sv::EntityId sc_mod =
              graph.AddEntity(root, sv::spine::EntityKind::kScModule, "sc_dma");
          const sv::EntityId sc_sock =
              graph.AddEntity(sc_mod, sv::spine::EntityKind::kScSocket, "axi_init_sock", 64u);
          const sv::LayerId sc_layer = graph.Overlays().AddLayer(
              "systemc", sv::spine::LayerPrecedence::kIpSublayer, std::string(uri));
          graph.Overlays().ApplyOpinion(sc_layer, sc_mod, "sc.object", "sc_kind",
                                        std::string("sc_module"));
          graph.Overlays().ApplyOpinion(sc_layer, sc_sock, "sc.object", "tlm_protocol",
                                        std::string("axi4"));
          graph.Overlays().ApplyOpinion(sc_layer, sc_sock, "sc.object", "is_initiator", true);
          return sv::OkStatus();
        };
        return desc;
      });
  TEST_CHECK(load_st.has_value());
  TEST_CHECK(host_loader_called);
  TEST_CHECK(reg.FindFrontendForExtension(".sc") != nullptr);
  TEST_CHECK(reg.FindFrontendForExtension("SC") != nullptr);
  TEST_CHECK(reg.FindByCapability(PluginCapability::kFrontend).size() == 3);

  // 4. End-to-end multi-domain pipeline via `PluginRegistry`: SV + UPF + SystemC + Passes!
  sv::spine::DesignGraph graph;
  const std::string sv_src = R"(
module sub(input logic clk, input logic d, output logic q);
  always_ff @(posedge clk) q <= d;
endmodule
module top(input logic clk, input logic d, output logic q);
  sub u_sub(.clk(clk), .d(d), .q(q));
endmodule
)";
  const std::string upf_src = R"(
upf_version 3.1
set_scope top
create_power_domain PD_TOP -include_scope
create_power_domain PD_SUB -elements {u_sub}
)";
  TEST_CHECK(reg.RunFrontend(".sv", graph, "top.sv", sv_src).has_value());
  TEST_CHECK(reg.RunFrontend(".upf", graph, "top.upf", upf_src).has_value());
  TEST_CHECK(reg.RunFrontend(".sc", graph, "dma.sc", "SC_MODULE(sc_dma) {};").has_value());

  // Register a custom pass to verify deterministic pass execution alongside builtin pass.
  bool custom_pass_ran = false;
  PluginDescriptor custom_pass;
  custom_pass.manifest = PluginManifest{
      .id = "zzz.pass.verify_sc",
      .name = "Verify SystemC Entities Pass",
      .version = "1.0.0",
      .abi_version = 1u,
      .capabilities = static_cast<uint32_t>(PluginCapability::kPass),
  };
  custom_pass.on_pass = [&](sv::spine::DesignGraph& g,
                            const sv::CancellationToken& cancel) -> sv::Status {
    SV_RETURN_IF_ERROR(cancel.Check("zzz.pass.verify_sc"));
    custom_pass_ran = g.FindByPath("/sc_dma/axi_init_sock").has_value();
    return sv::OkStatus();
  };
  TEST_CHECK(reg.RegisterPlugin(std::move(custom_pass)).has_value());

  TEST_CHECK(reg.RunPasses(graph).has_value());
  TEST_CHECK(custom_pass_ran);

  // Verify SystemC entities & `sc.object` overlay.
  const auto sc_mod_id = graph.FindByPath("/sc_dma");
  const auto sc_sock_id = graph.FindByPath("/sc_dma/axi_init_sock");
  TEST_CHECK(sc_mod_id.has_value());
  TEST_CHECK(sc_sock_id.has_value());
  if (sc_mod_id.has_value()) {
    const auto* rec = graph.GetEntity(*sc_mod_id);
    TEST_CHECK(rec != nullptr && rec->kind == sv::spine::EntityKind::kScModule);
    TEST_CHECK(graph.Overlays().HasSchema(*sc_mod_id, "sc.object"));
  }
  if (sc_sock_id.has_value()) {
    const auto* rec = graph.GetEntity(*sc_sock_id);
    TEST_CHECK(rec != nullptr && rec->kind == sv::spine::EntityKind::kScSocket);
    const auto proto = graph.Overlays().GetValue(*sc_sock_id, "sc.object", "tlm_protocol");
    TEST_CHECK(proto.has_value() && std::get<std::string>(*proto) == "axi4");
  }

  // Verify built-in `svlang.pass.power_crossings` annotated `/top/u_sub/q` with crossing overlay!
  const auto u_sub_q_id = graph.FindByPath("/top/u_sub/q");
  TEST_CHECK(u_sub_q_id.has_value());
  if (u_sub_q_id.has_value()) {
    TEST_CHECK(graph.Overlays().HasSchema(*u_sub_q_id, "analysis.power_crossing:PD_TOP"));
    const auto has_iso =
        graph.Overlays().GetValue(*u_sub_q_id, "analysis.power_crossing:PD_TOP", "has_isolation");
    TEST_CHECK(has_iso.has_value() && !std::get<bool>(*has_iso));
  }
}

void TestDesignGraphUnconnectedAndPositionalPorts() {
  const std::string src = R"sv(
    module leaf(input logic a, input logic b, output logic y);
      assign y = a ^ b;
    endmodule
    module top(input logic a, input logic b, input logic alt_a, output logic y0, output logic y1);
      logic y;
      // Wildcard with explicit unconnected `.a()` and explicit override `.y(y0)`
      leaf u_wild (.a(), .*, .y(y0));
      // Positional with leading empty slot `(, b, y1)` must bind `b -> b`, `y1 -> y`, leaving `a` unconnected
      leaf u_pos (, b, y1);
      assign y = alt_a;
    endmodule
  )sv";

  sv::syntax::SourceManager sm;
  auto cu = sv::syntax::ParseSourceString(sm, "dg_unconn.sv", src);
  TEST_CHECK(cu.has_value());
  if (!cu.has_value()) {
    return;
  }
  sv::sema::ElaborateOptions opts;
  opts.top_module = "top";
  auto elab = sv::sema::Elaborate(*cu, opts);
  TEST_CHECK(elab.has_value());
  if (!elab.has_value()) {
    return;
  }
  auto graph_res = sv::spine::DesignGraph::Build(&*elab, nullptr, nullptr);
  TEST_CHECK(graph_res.has_value());
  if (!graph_res.has_value()) {
    return;
  }
  const sv::spine::DesignGraph& g = *graph_res;
  const auto has_drives_edge = [&](std::string_view src_path, std::string_view dst_path) -> bool {
    const auto s = g.FindByPath(src_path);
    const auto d = g.FindByPath(dst_path);
    if (!s.has_value() || !d.has_value()) {
      return false;
    }
    auto cone = g.FanoutCone(*s, /*max_depth=*/1, /*max_nodes=*/64);
    if (!cone.has_value()) {
      return false;
    }
    return std::ranges::find(cone->nodes, *d) != cone->nodes.end();
  };

  // u_wild: `.a()` must NOT be wired from top.a; `.*` wires top.b -> u_wild.b; `.y(y0)` wires
  // u_wild.y -> top.y0 (NOT top.y)
  TEST_CHECK(!has_drives_edge("/top/a", "/top/u_wild/a"));
  TEST_CHECK(has_drives_edge("/top/b", "/top/u_wild/b"));
  TEST_CHECK(has_drives_edge("/top/u_wild/y", "/top/y0"));
  TEST_CHECK(!has_drives_edge("/top/u_wild/y", "/top/y"));

  // u_pos: leading empty slot leaves `u_pos.a` unconnected; second slot connects `top.b ->
  // u_pos.b`; third connects `u_pos.y -> top.y1`
  TEST_CHECK(!has_drives_edge("/top/b", "/top/u_pos/a"));
  TEST_CHECK(has_drives_edge("/top/b", "/top/u_pos/b"));
  TEST_CHECK(has_drives_edge("/top/u_pos/y", "/top/y1"));
}

}  // namespace

int main() {
  TestCanonicalPath();
  TestOverlayRegistry();
  TestDesignGraphBuildAndPowerCrossings();
  TestConesCancellationAndJsonBudget();
  TestPluginRegistryAndSystemCMock();
  TestDesignGraphUnconnectedAndPositionalPorts();

  if (g_failures != 0) {
    std::fprintf(stderr, "sv_spine_plugin_test: %d failure(s)\n", g_failures);
    return 1;
  }
  std::puts("sv_spine_plugin_test: ALL PASSED");
  return 0;
}
