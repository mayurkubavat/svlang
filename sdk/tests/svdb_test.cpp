#include "sv/db/svdb.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "sv/base/error.hpp"
#include "sv/base/ids.hpp"
#include "sv/base/logic4.hpp"
#include "sv/ir_power/upf.hpp"
#include "sv/ir_rtl/lower.hpp"
#include "sv/ir_rtl/netlist.hpp"
#include "sv/sema/elab.hpp"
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

uint64_t ReadU64Le(std::span<const uint8_t> bytes, size_t offset) {
  uint64_t v = 0;
  for (size_t i = 0; i < 8u; ++i) {
    v |= static_cast<uint64_t>(bytes[offset + i]) << (i * 8u);
  }
  return v;
}

uint32_t ReadU32Le(std::span<const uint8_t> bytes, size_t offset) {
  uint32_t v = 0;
  for (size_t i = 0; i < 4u; ++i) {
    v |= static_cast<uint32_t>(bytes[offset + i]) << (i * 8u);
  }
  return v;
}

std::optional<sv::db::SvdbSnapshot> BuildRichSnapshot() {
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
  always_ff @(posedge clk) begin
    p_sanity: assert (q_iso == q_iso);
  end
endmodule
)";

  const std::string upf_src = R"(
upf_version 3.1
set_scope top
create_supply_port VDD
create_supply_port VSS
create_supply_net VDD
create_supply_net VDD_SW
create_supply_net VDD_B
create_supply_net VSS
connect_supply_net VDD -ports {VDD}
create_supply_set SS_AON  -function {power VDD}    -function {ground VSS}
create_supply_set SS_CORE -function {power VDD_SW} -function {ground VSS}
create_supply_set SS_BAD  -function {power VDD_B}  -function {ground VSS}
create_power_domain PD_TOP   -include_scope      -supply {primary SS_AON}
create_power_domain PD_CORE  -elements {u_core}  -supply {primary SS_CORE}
create_power_domain PD_UNISO -elements {u_uniso} -supply {primary SS_BAD}
create_power_switch SW_CORE -domain PD_CORE \
  -input_supply_port {in VDD} -output_supply_port {out VDD_SW} \
  -control_port {ctrl en_c} -ack_port {ack ack_c}
create_power_switch SW_BAD -domain PD_UNISO \
  -input_supply_port {in VDD} -output_supply_port {out VDD_B} -control_port {ctrl en_b}
set_isolation ISO_CORE -domain PD_CORE -isolation_supply_set SS_AON \
  -clamp_value 0 -isolation_signal iso_en -isolation_sense high -location parent
set_retention RET_CORE -domain PD_CORE -retention_supply_set SS_AON \
  -save_signal {ret_save high} -restore_signal {ret_restore high}
set_level_shifter LS_CORE -domain PD_CORE -rule both -location parent
add_power_state SS_AON -state {ON -simstate NORMAL}
add_power_state SS_CORE -state {OFF -simstate CORRUPT}
create_pst PST_SOC -supplies {VDD VDD_SW}
add_pst_state S_RUN -pst PST_SOC -state {ON ON}
add_pst_state S_SLEEP -pst PST_SOC -state {ON OFF}
)";

  sv::syntax::SourceManager sm;
  auto unit = sv::syntax::ParseSourceString(sm, "soc.sv", rtl);
  TEST_CHECK(unit.has_value());
  if (!unit.has_value()) {
    return std::nullopt;
  }
  auto elab = sv::sema::Elaborate(*unit);
  TEST_CHECK(elab.has_value());
  if (!elab.has_value()) {
    return std::nullopt;
  }
  auto nl = sv::ir_rtl::LowerToNetlist(*elab);
  TEST_CHECK(nl.has_value());
  if (!nl.has_value()) {
    return std::nullopt;
  }
  // Attach a 4-state X/Z constant & memory init entry to verify full Logic4 planar round-trip.
  const auto x_const = sv::Logic4::ParseSvLiteral("8'b1010xz01");
  TEST_CHECK(x_const.has_value());
  if (x_const.has_value()) {
    (void)nl->AddConst(*x_const, sv::SourceLoc{.file = 1, .line = 12, .column = 3});
    if (!nl->memories.empty()) {
      nl->memories[0].init.push_back(x_const);
      nl->memories[0].init.emplace_back(std::nullopt);
    }
  }

  auto upf = sv::ir_power::ParseUpf(upf_src);
  TEST_CHECK(upf.has_value());
  if (!upf.has_value()) {
    return std::nullopt;
  }
  if (!upf->power_states.empty()) {
    upf->power_states[0].voltage_nom = 0.85;
  }

  auto graph_res = sv::spine::DesignGraph::Build(&*elab, &*nl, &*upf);
  TEST_CHECK(graph_res.has_value());
  if (!graph_res.has_value()) {
    return std::nullopt;
  }

  sv::db::SvdbSnapshot snap;
  snap.producer = "svlang-sdk 0.7.0-test";
  snap.source_tree_hash = 0xa1b2c3d4e5f60718ULL;
  snap.graph = std::move(*graph_res);
  snap.netlist = std::move(*nl);
  snap.power_intent = std::move(*upf);

  // Add multi-layer overlays exercising all 6 OverlayValue types + shadowed opinion provenance.
  const auto u_core_id = snap.graph.FindByPath("/top/u_core");
  const auto mid_var_id = snap.graph.FindByPath("/top/mid_var");
  const auto q_iso_id = snap.graph.FindByPath("/top/q_iso");
  TEST_CHECK(u_core_id.has_value());
  TEST_CHECK(mid_var_id.has_value());
  TEST_CHECK(q_iso_id.has_value());

  if (u_core_id.has_value()) {
    auto& ov = snap.graph.Overlays();
    const sv::LayerId l_ip =
        ov.AddLayer("ip_sdc", sv::spine::LayerPrecedence::kIpSublayer, "ip/core.sdc");
    const sv::LayerId l_mode =
        ov.AddLayer("func_mode", sv::spine::LayerPrecedence::kModeOverlay, "soc/func.sdc");
    const sv::LayerId l_eco =
        ov.AddLayer("eco_whatif", sv::spine::LayerPrecedence::kWhatIfOverride, "eco/patch.json");

    // Layered opinions on the same slot to verify shadowed provenance round-trips intact.
    ov.ApplyOpinion(l_ip, *u_core_id, "sdc.clock:func_mode", "period_ns", 2.0,
                    sv::SourceLoc{.file = 2, .line = 14, .column = 5}, "ip baseline");
    ov.ApplyOpinion(l_mode, *u_core_id, "sdc.clock:func_mode", "period_ns", 1.25,
                    sv::SourceLoc{.file = 3, .line = 40, .column = 1}, "soc target");
    ov.ApplyOpinion(l_eco, *u_core_id, "sdc.clock:func_mode", "period_ns", 1.125,
                    sv::SourceLoc{.file = 4, .line = 7, .column = 2}, "eco tighten");

    // Exercise bool, int64_t, uint64_t, string (with escapes), and vector<string>.
    ov.ApplyOpinion(l_mode, *u_core_id, "sdc.clock:func_mode", "enabled", true);
    ov.ApplyOpinion(l_mode, *u_core_id, "sdc.clock:func_mode", "skew_ps", int64_t{-35});
    ov.ApplyOpinion(l_mode, *u_core_id, "sdc.clock:func_mode", "max_fanout", uint64_t{64u});
    ov.ApplyOpinion(l_mode, *u_core_id, "sdc.clock:func_mode", "comment",
                    std::string("clock \"core\"\nline2"));
    ov.ApplyOpinion(l_mode, *u_core_id, "sdc.clock:func_mode", "tags",
                    std::vector<std::string>{"fast", "critical"});
    ov.ApplyOpinion(l_mode, *u_core_id, "sdc.clock:test_mode", "period_ns", 10.0);
  }

  // Causal traces: both simulation and formal (with driver_entity).
  const sv::EntityId e_mid = mid_var_id.value_or(sv::EntityId::Invalid());
  const sv::EntityId e_q = q_iso_id.value_or(sv::EntityId::Invalid());
  snap.traces.push_back(sv::db::CausalTrace{
      .name = "sim_smoke_0",
      .origin = "sim",
      .events =
          {
              sv::db::CausalEvent{
                  .entity = e_mid,
                  .time_or_cycle = 100u,
                  .value = "1'b1",
                  .driver_entity = sv::EntityId::Invalid(),
                  .note = "stimulus toggle",
              },
              sv::db::CausalEvent{
                  .entity = e_q,
                  .time_or_cycle = 110u,
                  .value = "1'b1",
                  .driver_entity = e_mid,
                  .note = "propagated via u_core",
              },
          },
  });
  snap.traces.push_back(sv::db::CausalTrace{
      .name = "cex_p_sanity",
      .origin = "formal",
      .events =
          {
              sv::db::CausalEvent{
                  .entity = e_q,
                  .time_or_cycle = 3u,
                  .value = "1'bx",
                  .driver_entity = e_mid,
                  .note = "formal witness cycle 3",
              },
          },
  });

  // Sidecar links: waveform, witness, ucis, proof.
  snap.sidecars.push_back(sv::db::SidecarLink{
      .kind = "waveform",
      .uri = "file:///runs/smoke/waves.fst",
      .schema = "fst/v1",
      .content_hash = 0x1111222233334444ULL,
  });
  snap.sidecars.push_back(sv::db::SidecarLink{
      .kind = "witness",
      .uri = "file:///runs/formal/cex_p_sanity.btorw",
      .schema = "btor2-witness/v1",
      .content_hash = 0x5555666677778888ULL,
  });
  snap.sidecars.push_back(sv::db::SidecarLink{
      .kind = "ucis",
      .uri = "file:///runs/cov/merged.ucis",
      .schema = "ucis/v1.0",
      .content_hash = 0x9999aaaabbbbccccULL,
  });
  snap.sidecars.push_back(sv::db::SidecarLink{
      .kind = "proof",
      .uri = "file:///runs/formal/proof_cert.aig",
      .schema = "aiger-proof/v1",
      .content_hash = 0xddddeeeeffff0001ULL,
  });

  return snap;
}

void TestFullRoundTripAndAlignment() {
  auto maybe_snap = BuildRichSnapshot();
  TEST_CHECK(maybe_snap.has_value());
  if (!maybe_snap.has_value()) {
    return;
  }
  const sv::db::SvdbSnapshot& orig = *maybe_snap;

  auto bytes_res = sv::db::SerializeSvdb(orig);
  TEST_CHECK(bytes_res.has_value());
  if (!bytes_res.has_value()) {
    return;
  }
  const std::vector<uint8_t>& bytes = *bytes_res;

  // Verify 64-byte header, magic, version, and 8-byte alignment of file & every section.
  TEST_CHECK(bytes.size() >= sv::db::kSvdbHeaderBytes);
  TEST_CHECK(bytes.size() % sv::db::kSvdbAlignment == 0u);
  for (size_t i = 0; i < sv::db::kSvdbMagic.size(); ++i) {
    TEST_CHECK(bytes[i] == sv::db::kSvdbMagic[i]);
  }
  TEST_CHECK(ReadU32Le(bytes, 8u) == sv::db::kSvdbFormatVersion);
  const uint32_t sec_count = ReadU32Le(bytes, 16u);
  TEST_CHECK(sec_count == 7u);
  const uint64_t total_bytes = ReadU64Le(bytes, 32u);
  const uint64_t sec_table_off = ReadU64Le(bytes, 40u);
  TEST_CHECK(total_bytes == bytes.size());
  TEST_CHECK(sec_table_off == sv::db::kSvdbHeaderBytes);
  for (uint32_t i = 0; i < sec_count; ++i) {
    const size_t entry_off = static_cast<size_t>(sec_table_off) +
                             static_cast<size_t>(i) * sv::db::kSvdbSectionEntryBytes;
    const uint64_t payload_off = ReadU64Le(bytes, entry_off + 8u);
    TEST_CHECK(payload_off % sv::db::kSvdbAlignment == 0u);
  }

  // Fast InspectSvdb summary + JSON dump.
  auto summary_res = sv::db::InspectSvdb(bytes);
  TEST_CHECK(summary_res.has_value());
  if (summary_res.has_value()) {
    TEST_CHECK(summary_res->format_version == sv::db::kSvdbFormatVersion);
    TEST_CHECK(summary_res->content_digest != 0u);
    TEST_CHECK(summary_res->total_bytes == bytes.size());
    TEST_CHECK(summary_res->source_tree_hash == orig.source_tree_hash);
    TEST_CHECK(summary_res->producer == orig.producer);
    TEST_CHECK(summary_res->sections.size() == 7u);
    TEST_CHECK(summary_res->entity_count == orig.graph.EntityCount());
    TEST_CHECK(summary_res->sidecar_count == orig.sidecars.size());
    TEST_CHECK(summary_res->trace_count == orig.traces.size());

    const std::string json = sv::db::DumpSummaryJson(*summary_res);
    TEST_CHECK(json.starts_with(R"({"format_version":2,)"));
    TEST_CHECK(json.find("\"design_graph\"") != std::string::npos);
    TEST_CHECK(json.find("\"overlays\"") != std::string::npos);
    TEST_CHECK(json.find("\"rtl_netlist\"") != std::string::npos);
    TEST_CHECK(json.find("\"power_intent\"") != std::string::npos);
    TEST_CHECK(json.find("\"causal_trace\"") != std::string::npos);
    TEST_CHECK(json.find("\"sidecars\"") != std::string::npos);
    TEST_CHECK(json.find("\"svlang-sdk 0.7.0-test\"") != std::string::npos);
    TEST_CHECK(json.find("\"0xa1b2c3d4e5f60718\"") != std::string::npos);
  }

  // Full DeserializeSvdb round-trip verification.
  auto loaded_res = sv::db::DeserializeSvdb(bytes);
  TEST_CHECK(loaded_res.has_value());
  if (!loaded_res.has_value()) {
    return;
  }
  const sv::db::SvdbSnapshot& loaded = *loaded_res;

  TEST_CHECK(loaded.format_version == sv::db::kSvdbFormatVersion);
  TEST_CHECK(loaded.producer == orig.producer);
  TEST_CHECK(loaded.source_tree_hash == orig.source_tree_hash);

  // DesignGraph entities, kinds, fanin cone, and power crossings.
  TEST_CHECK(loaded.graph.EntityCount() == orig.graph.EntityCount());
  TEST_CHECK(loaded.graph.Edges().size() == orig.graph.Edges().size());

  const auto mid_net = loaded.graph.FindByPath("/top/mid_net");
  const auto mid_var = loaded.graph.FindByPath("/top/mid_var");
  const auto mem = loaded.graph.FindByPath("/top/mem");
  const auto q_iso = loaded.graph.FindByPath("/top/q_iso");
  const auto u_core = loaded.graph.FindByPath("/top/u_core");
  const auto u_core_q = loaded.graph.FindByPath("/top/u_core/q");

  TEST_CHECK(mid_net.has_value());
  TEST_CHECK(mid_var.has_value());
  TEST_CHECK(mem.has_value());
  TEST_CHECK(q_iso.has_value());
  TEST_CHECK(u_core.has_value());
  TEST_CHECK(u_core_q.has_value());

  if (mid_net.has_value()) {
    const auto* r = loaded.graph.GetEntity(*mid_net);
    TEST_CHECK(r != nullptr && r->kind == sv::spine::EntityKind::kNet);
  }
  if (mid_var.has_value()) {
    const auto* r = loaded.graph.GetEntity(*mid_var);
    TEST_CHECK(r != nullptr && r->kind == sv::spine::EntityKind::kVar);
  }
  if (mem.has_value()) {
    const auto* r = loaded.graph.GetEntity(*mem);
    TEST_CHECK(r != nullptr && r->kind == sv::spine::EntityKind::kMemory);
  }
  if (q_iso.has_value() && u_core_q.has_value()) {
    auto fanin = loaded.graph.FaninCone(*q_iso, /*max_depth=*/8, /*max_nodes=*/64);
    TEST_CHECK(fanin.has_value());
    if (fanin.has_value()) {
      TEST_CHECK(std::ranges::find(fanin->nodes, *u_core_q) != fanin->nodes.end());
    }
  }

  // Multi-layer OverlayRegistry & shadowed opinion provenance verification.
  TEST_CHECK(loaded.graph.Overlays().LayerCount() == orig.graph.Overlays().LayerCount());
  if (u_core.has_value()) {
    const auto& ov = loaded.graph.Overlays();
    TEST_CHECK(loaded.graph.ResolvePowerDomain(*u_core) == "PD_CORE");
    TEST_CHECK(ov.HasSchema(*u_core, "upf.power_domain"));
    TEST_CHECK(ov.HasSchema(*u_core, "upf.isolation"));
    TEST_CHECK(ov.HasSchema(*u_core, "upf.retention"));
    TEST_CHECK(ov.HasSchema(*u_core, "sdc.clock:func_mode"));
    TEST_CHECK(ov.HasSchema(*u_core, "sdc.clock:test_mode"));

    const auto exp = ov.ExplainValueSource(*u_core, "sdc.clock:func_mode", "period_ns");
    TEST_CHECK(exp.winner.has_value());
    if (exp.winner.has_value()) {
      TEST_CHECK(exp.winner->layer_name == "eco_whatif");
      TEST_CHECK(exp.winner->precedence == sv::spine::LayerPrecedence::kWhatIfOverride);
      TEST_CHECK(std::get<double>(exp.winner->value) == 1.125);
      TEST_CHECK(exp.winner->source_loc.file == 4u && exp.winner->source_loc.line == 7u);
      TEST_CHECK(exp.winner->note == "eco tighten");
    }
    TEST_CHECK(exp.shadowed.size() == 2u);
    if (exp.shadowed.size() == 2u) {
      TEST_CHECK(exp.shadowed[0].layer_name == "func_mode");
      TEST_CHECK(std::get<double>(exp.shadowed[0].value) == 1.25);
      TEST_CHECK(exp.shadowed[0].note == "soc target");
      TEST_CHECK(exp.shadowed[1].layer_name == "ip_sdc");
      TEST_CHECK(std::get<double>(exp.shadowed[1].value) == 2.0);
      TEST_CHECK(exp.shadowed[1].note == "ip baseline");
    }

    const auto enabled_v = ov.GetValue(*u_core, "sdc.clock:func_mode", "enabled");
    const auto skew_v = ov.GetValue(*u_core, "sdc.clock:func_mode", "skew_ps");
    const auto fanout_v = ov.GetValue(*u_core, "sdc.clock:func_mode", "max_fanout");
    const auto comment_v = ov.GetValue(*u_core, "sdc.clock:func_mode", "comment");
    const auto tags_v = ov.GetValue(*u_core, "sdc.clock:func_mode", "tags");
    TEST_CHECK(enabled_v.has_value() && std::get<bool>(*enabled_v));
    TEST_CHECK(skew_v.has_value() && std::get<int64_t>(*skew_v) == -35);
    TEST_CHECK(fanout_v.has_value() && std::get<uint64_t>(*fanout_v) == 64u);
    TEST_CHECK(comment_v.has_value() &&
               std::get<std::string>(*comment_v) == "clock \"core\"\nline2");
    TEST_CHECK(tags_v.has_value() && std::get<std::vector<std::string>>(*tags_v) ==
                                         (std::vector<std::string>{"fast", "critical"}));
  }

  // Power crossings preserved identically.
  const auto orig_crossings = orig.graph.FindPowerCrossings();
  const auto loaded_crossings = loaded.graph.FindPowerCrossings();
  TEST_CHECK(loaded_crossings.size() == orig_crossings.size());
  bool saw_iso = false;
  bool saw_uniso = false;
  for (const auto& cx : loaded_crossings) {
    if (cx.src_domain == "PD_CORE" && cx.dst_domain == "PD_TOP" && cx.has_isolation &&
        cx.isolation_rule == "ISO_CORE") {
      saw_iso = true;
    }
    if (cx.src_domain == "PD_UNISO" && cx.dst_domain == "PD_TOP" && !cx.has_isolation) {
      saw_uniso = true;
    }
  }
  TEST_CHECK(saw_iso);
  TEST_CHECK(saw_uniso);

  // RTL Netlist round-trip verification (including 4-state X/Z Logic4 & memories & wires).
  TEST_CHECK(loaded.netlist.has_value());
  if (loaded.netlist.has_value() && orig.netlist.has_value()) {
    TEST_CHECK(loaded.netlist->top_name == orig.netlist->top_name);
    TEST_CHECK(loaded.netlist->values.size() == orig.netlist->values.size());
    TEST_CHECK(loaded.netlist->states.size() == orig.netlist->states.size());
    TEST_CHECK(loaded.netlist->memories.size() == orig.netlist->memories.size());
    TEST_CHECK(loaded.netlist->ports.size() == orig.netlist->ports.size());
    TEST_CHECK(loaded.netlist->checks.size() == orig.netlist->checks.size());
    TEST_CHECK(loaded.netlist->wires.size() == orig.netlist->wires.size());
    if (!loaded.netlist->values.empty() && !orig.netlist->values.empty()) {
      TEST_CHECK(loaded.netlist->values.back().const_val == orig.netlist->values.back().const_val);
      TEST_CHECK(loaded.netlist->values.back().const_val.HasX());
      TEST_CHECK(loaded.netlist->values.back().const_val.HasZ());
      TEST_CHECK(loaded.netlist->values.back().loc == orig.netlist->values.back().loc);
    }
    if (!loaded.netlist->memories.empty()) {
      TEST_CHECK(loaded.netlist->memories[0].init.size() == 2u);
      TEST_CHECK(loaded.netlist->memories[0].init[0].has_value());
      TEST_CHECK(!loaded.netlist->memories[0].init[1].has_value());
    }
  }

  // UPF PowerIntent lossless round-trip verification.
  TEST_CHECK(loaded.power_intent.has_value());
  if (loaded.power_intent.has_value() && orig.power_intent.has_value()) {
    const auto& lp = *loaded.power_intent;
    const auto& op = *orig.power_intent;
    TEST_CHECK(lp.upf_version == op.upf_version);
    TEST_CHECK(lp.top_scope == op.top_scope);
    TEST_CHECK(lp.supply_ports.size() == op.supply_ports.size());
    TEST_CHECK(lp.supply_nets.size() == op.supply_nets.size());
    TEST_CHECK(lp.supply_sets.size() == op.supply_sets.size());
    TEST_CHECK(lp.domains.size() == op.domains.size());
    TEST_CHECK(lp.switches.size() == op.switches.size());
    TEST_CHECK(lp.isolations.size() == op.isolations.size());
    TEST_CHECK(lp.retentions.size() == op.retentions.size());
    TEST_CHECK(lp.level_shifters.size() == op.level_shifters.size());
    TEST_CHECK(lp.power_states.size() == op.power_states.size());
    TEST_CHECK(lp.psts.size() == op.psts.size());
    if (!lp.power_states.empty()) {
      const auto& vnom = lp.power_states[0].voltage_nom;
      TEST_CHECK(vnom.has_value());
      if (vnom.has_value()) {
        TEST_CHECK(*vnom == 0.85);
      }
    }
    if (!lp.psts.empty()) {
      TEST_CHECK(lp.psts[0].rows.size() == 2u);
    }
  }

  // CausalTrace (sim + formal with driver_entity) round-trip verification.
  TEST_CHECK(loaded.traces.size() == 2u);
  if (loaded.traces.size() == 2u) {
    TEST_CHECK(loaded.traces[0].name == "sim_smoke_0");
    TEST_CHECK(loaded.traces[0].origin == "sim");
    TEST_CHECK(loaded.traces[0].events.size() == 2u);
    TEST_CHECK(!loaded.traces[0].events[0].driver_entity.IsValid());
    TEST_CHECK(loaded.traces[0].events[1].driver_entity == orig.traces[0].events[1].driver_entity);
    TEST_CHECK(loaded.traces[0].events[1].time_or_cycle == 110u);
    TEST_CHECK(loaded.traces[0].events[1].note == "propagated via u_core");

    TEST_CHECK(loaded.traces[1].name == "cex_p_sanity");
    TEST_CHECK(loaded.traces[1].origin == "formal");
    TEST_CHECK(loaded.traces[1].events.size() == 1u);
    TEST_CHECK(loaded.traces[1].events[0].value == "1'bx");
    TEST_CHECK(loaded.traces[1].events[0].driver_entity == orig.traces[1].events[0].driver_entity);
  }

  // SidecarLink round-trip verification.
  TEST_CHECK(loaded.sidecars.size() == 4u);
  if (loaded.sidecars.size() == 4u) {
    TEST_CHECK(loaded.sidecars[0].kind == "waveform");
    TEST_CHECK(loaded.sidecars[0].uri == "file:///runs/smoke/waves.fst");
    TEST_CHECK(loaded.sidecars[0].schema == "fst/v1");
    TEST_CHECK(loaded.sidecars[0].content_hash == 0x1111222233334444ULL);
    TEST_CHECK(loaded.sidecars[3].kind == "proof");
    TEST_CHECK(loaded.sidecars[3].content_hash == 0xddddeeeeffff0001ULL);
  }
}

void TestDeterministicCasDigestStability() {
  auto snap_a = BuildRichSnapshot();
  auto snap_b = BuildRichSnapshot();
  TEST_CHECK(snap_a.has_value() && snap_b.has_value());
  if (!snap_a.has_value() || !snap_b.has_value()) {
    return;
  }

  auto bytes_a = sv::db::SerializeSvdb(*snap_a);
  auto bytes_b = sv::db::SerializeSvdb(*snap_b);
  TEST_CHECK(bytes_a.has_value() && bytes_b.has_value());
  if (!bytes_a.has_value() || !bytes_b.has_value()) {
    return;
  }
  // Identical snapshots produce byte-for-byte identical containers & identical CAS content_digest.
  TEST_CHECK(*bytes_a == *bytes_b);
  auto sum_a = sv::db::InspectSvdb(*bytes_a);
  auto sum_b = sv::db::InspectSvdb(*bytes_b);
  TEST_CHECK(sum_a.has_value() && sum_b.has_value());
  if (sum_a.has_value() && sum_b.has_value()) {
    TEST_CHECK(sum_a->content_digest == sum_b->content_digest);
  }

  // Deserialize -> re-serialize MUST be 100% idempotent with identical CAS content_digest!
  auto rt = sv::db::DeserializeSvdb(*bytes_a);
  TEST_CHECK(rt.has_value());
  if (rt.has_value()) {
    auto bytes_rt = sv::db::SerializeSvdb(*rt);
    TEST_CHECK(bytes_rt.has_value());
    if (bytes_rt.has_value()) {
      TEST_CHECK(*bytes_rt == *bytes_a);
      auto sum_rt = sv::db::InspectSvdb(*bytes_rt);
      TEST_CHECK(sum_rt.has_value() && sum_a.has_value() &&
                 sum_rt->content_digest == sum_a->content_digest);
    }
  }

  // Mutating a single field changes content_digest deterministically.
  snap_b->sidecars[0].content_hash ^= 1ULL;
  auto bytes_mut = sv::db::SerializeSvdb(*snap_b);
  TEST_CHECK(bytes_mut.has_value());
  if (bytes_mut.has_value() && sum_a.has_value()) {
    auto sum_mut = sv::db::InspectSvdb(*bytes_mut);
    TEST_CHECK(sum_mut.has_value());
    if (sum_mut.has_value()) {
      TEST_CHECK(sum_mut->content_digest != sum_a->content_digest);
    }
  }
}

void TestMinimalSnapshot() {
  sv::db::SvdbSnapshot empty_snap;
  empty_snap.source_tree_hash = 0x42ULL;
  auto bytes = sv::db::SerializeSvdb(empty_snap);
  TEST_CHECK(bytes.has_value());
  if (!bytes.has_value()) {
    return;
  }
  auto summary = sv::db::InspectSvdb(*bytes);
  TEST_CHECK(summary.has_value());
  if (summary.has_value()) {
    TEST_CHECK(summary->sections.size() == 1u);
    TEST_CHECK(summary->sections[0] == "metadata");
    TEST_CHECK(summary->entity_count == 0u);
    TEST_CHECK(summary->sidecar_count == 0u);
    TEST_CHECK(summary->trace_count == 0u);
  }
  auto loaded = sv::db::DeserializeSvdb(*bytes);
  TEST_CHECK(loaded.has_value());
  if (loaded.has_value()) {
    TEST_CHECK(loaded->graph.EntityCount() == 0u);
    TEST_CHECK(!loaded->netlist.has_value());
    TEST_CHECK(!loaded->power_intent.has_value());
    TEST_CHECK(loaded->traces.empty());
    TEST_CHECK(loaded->sidecars.empty());
    TEST_CHECK(loaded->source_tree_hash == 0x42ULL);
  }

  // Reject unsupported snapshot format_version on serialize.
  empty_snap.format_version = 99u;
  TEST_CHECK(!sv::db::SerializeSvdb(empty_snap).has_value());
}

void TestCorruptionAndTruncationRejection() {
  auto snap = BuildRichSnapshot();
  TEST_CHECK(snap.has_value());
  if (!snap.has_value()) {
    return;
  }
  auto valid_res = sv::db::SerializeSvdb(*snap);
  TEST_CHECK(valid_res.has_value());
  if (!valid_res.has_value()) {
    return;
  }
  const std::vector<uint8_t>& valid = *valid_res;

  // 1. Empty and every short truncation through header + section directory + early payloads.
  const size_t prefix_limit = std::min(valid.size(), size_t{360u});
  for (size_t len = 0; len < prefix_limit; ++len) {
    const std::span<const uint8_t> trunc(valid.data(), len);
    TEST_CHECK(!sv::db::InspectSvdb(trunc).has_value());
    TEST_CHECK(!sv::db::DeserializeSvdb(trunc).has_value());
  }
  // Also truncate 1, 7, 8, 64 bytes from the tail.
  for (const size_t cut : {size_t{1u}, size_t{7u}, size_t{8u}, size_t{64u}}) {
    if (valid.size() > cut) {
      const std::span<const uint8_t> trunc(valid.data(), valid.size() - cut);
      TEST_CHECK(!sv::db::InspectSvdb(trunc).has_value());
      TEST_CHECK(!sv::db::DeserializeSvdb(trunc).has_value());
    }
  }

  // 2. Bad magic.
  {
    std::vector<uint8_t> bad = valid;
    bad[0] = 'X';
    TEST_CHECK(!sv::db::InspectSvdb(bad).has_value());
    TEST_CHECK(!sv::db::DeserializeSvdb(bad).has_value());
  }

  // 3. Unsupported format version.
  {
    std::vector<uint8_t> bad = valid;
    bad[8] = 1u;
    TEST_CHECK(!sv::db::InspectSvdb(bad).has_value());
    TEST_CHECK(!sv::db::DeserializeSvdb(bad).has_value());
  }

  // 4. Non-zero header flags / reserved / padding.
  for (const size_t offset : {size_t{12u}, size_t{20u}, size_t{56u}, size_t{63u}}) {
    std::vector<uint8_t> bad = valid;
    bad[offset] ^= 0x01u;
    TEST_CHECK(!sv::db::InspectSvdb(bad).has_value());
    TEST_CHECK(!sv::db::DeserializeSvdb(bad).has_value());
  }

  // 5. Corrupted header checksum.
  {
    std::vector<uint8_t> bad = valid;
    bad[48] ^= 0x80u;
    TEST_CHECK(!sv::db::InspectSvdb(bad).has_value());
    TEST_CHECK(!sv::db::DeserializeSvdb(bad).has_value());
  }

  // 6. Corrupted section directory entry (kind, offset, length, checksum).
  for (const size_t delta : {size_t{0u}, size_t{8u}, size_t{16u}, size_t{24u}}) {
    std::vector<uint8_t> bad = valid;
    bad[sv::db::kSvdbHeaderBytes + delta] ^= 0x01u;
    TEST_CHECK(!sv::db::InspectSvdb(bad).has_value());
    TEST_CHECK(!sv::db::DeserializeSvdb(bad).has_value());
  }

  // 7. Corrupted payload byte inside every section.
  const uint32_t sec_count = ReadU32Le(valid, 16u);
  const uint64_t sec_table_off = ReadU64Le(valid, 40u);
  for (uint32_t i = 0; i < sec_count; ++i) {
    const size_t entry_off = static_cast<size_t>(sec_table_off) +
                             static_cast<size_t>(i) * sv::db::kSvdbSectionEntryBytes;
    const uint64_t payload_off = ReadU64Le(valid, entry_off + 8u);
    const uint64_t payload_len = ReadU64Le(valid, entry_off + 16u);
    if (payload_len > 0u) {
      std::vector<uint8_t> bad = valid;
      bad[static_cast<size_t>(payload_off + (payload_len / 2u))] ^= 0x5au;
      TEST_CHECK(!sv::db::InspectSvdb(bad).has_value());
      TEST_CHECK(!sv::db::DeserializeSvdb(bad).has_value());
    }
  }

  // 8. Extra trailing byte appended -> total_bytes mismatch.
  {
    std::vector<uint8_t> bad = valid;
    bad.push_back(0x00u);
    TEST_CHECK(!sv::db::InspectSvdb(bad).has_value());
    TEST_CHECK(!sv::db::DeserializeSvdb(bad).has_value());
  }
}

void TestFileSaveInspectLoadRoundTrip() {
  auto snap = BuildRichSnapshot();
  TEST_CHECK(snap.has_value());
  if (!snap.has_value()) {
    return;
  }

  const std::filesystem::path tmp_path =
      std::filesystem::temp_directory_path() / "svlang_test_svdb_v2.svdb";
  std::error_code ec;
  std::filesystem::remove(tmp_path, ec);

  const auto save_st = sv::db::SaveSvdbFile(*snap, tmp_path);
  TEST_CHECK(save_st.has_value());
  TEST_CHECK(std::filesystem::exists(tmp_path));

  const auto inspect_res = sv::db::InspectSvdbFile(tmp_path);
  TEST_CHECK(inspect_res.has_value());
  if (inspect_res.has_value()) {
    TEST_CHECK(inspect_res->format_version == sv::db::kSvdbFormatVersion);
    TEST_CHECK(inspect_res->entity_count == snap->graph.EntityCount());
    TEST_CHECK(inspect_res->trace_count == snap->traces.size());
    TEST_CHECK(inspect_res->sidecar_count == snap->sidecars.size());
  }

  const auto load_res = sv::db::LoadSvdbFile(tmp_path);
  TEST_CHECK(load_res.has_value());
  if (load_res.has_value()) {
    TEST_CHECK(load_res->producer == snap->producer);
    TEST_CHECK(load_res->source_tree_hash == snap->source_tree_hash);
    TEST_CHECK(load_res->graph.EntityCount() == snap->graph.EntityCount());
    TEST_CHECK(load_res->traces.size() == snap->traces.size());
    TEST_CHECK(load_res->sidecars.size() == snap->sidecars.size());
  }

  std::filesystem::remove(tmp_path, ec);

  // Non-existent file returns clean kIo error.
  const std::filesystem::path missing_path =
      std::filesystem::temp_directory_path() / "svlang_nonexistent_12345.svdb";
  const auto missing_load = sv::db::LoadSvdbFile(missing_path);
  TEST_CHECK(!missing_load.has_value() && missing_load.error().code == sv::ErrorCode::kIo);
  const auto missing_inspect = sv::db::InspectSvdbFile(missing_path);
  TEST_CHECK(!missing_inspect.has_value() && missing_inspect.error().code == sv::ErrorCode::kIo);
}

}  // namespace

int main() {
  TestFullRoundTripAndAlignment();
  TestDeterministicCasDigestStability();
  TestMinimalSnapshot();
  TestCorruptionAndTruncationRejection();
  TestFileSaveInspectLoadRoundTrip();

  if (g_failures != 0) {
    std::fprintf(stderr, "sv_db_test: %d failure(s)\n", g_failures);
    return 1;
  }
  std::puts("sv_db_test: ALL PASSED");
  return 0;
}
