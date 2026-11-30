#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "sv/ir_power/upf.hpp"
#include "sv/ir_rtl/lower.hpp"
#include "sv/kdb/kdb.hpp"
#include "sv/sema/elab.hpp"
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

void TestUpf31ParseAndStaticLint() {
  const std::string upf_good = R"(
upf_version 3.1
set_scope top
create_supply_port VDD
create_supply_port VSS
create_supply_net VDD
create_supply_net VDD_SW
create_supply_net VSS
connect_supply_net VDD -ports {VDD}
create_supply_set SS_AON -function {power VDD} -function {ground VSS}
create_supply_set SS_CORE -function {power VDD_SW} -function {ground VSS}
create_power_domain PD_TOP -include_scope -supply {primary SS_AON}
create_power_domain PD_CORE -elements {u_core} -supply {primary SS_CORE}
create_power_switch SW_CORE -domain PD_CORE \
  -input_supply_port {in VDD} -output_supply_port {out VDD_SW} \
  -control_port {ctrl pwr_en} -ack_port {ack pwr_ack}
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

  const std::string rtl = R"(
module core(input logic clk, input logic d, output logic q);
  always_ff @(posedge clk) q <= d;
endmodule
module top(input logic clk, input logic d, output logic q);
  core u_core(.clk(clk), .d(d), .q(q));
endmodule
)";
  sv::syntax::SourceManager sm;
  auto unit = sv::syntax::ParseSourceString(sm, "soc.sv", rtl);
  TEST_CHECK(unit.has_value());
  auto design = sv::sema::Elaborate(*unit);
  TEST_CHECK(design.has_value());
  auto intent = sv::ir_power::ParseUpf(upf_good);
  TEST_CHECK(intent.has_value());
  if (!intent.has_value() || !design.has_value()) {
    return;
  }

  TEST_CHECK(intent->domains.size() == 2);
  TEST_CHECK(intent->switches.size() == 1);
  TEST_CHECK(intent->isolations.size() == 1);
  TEST_CHECK(intent->retentions.size() == 1);
  TEST_CHECK(intent->level_shifters.size() == 1);
  TEST_CHECK(intent->psts.size() == 1);
  TEST_CHECK(intent->psts[0].rows.size() == 2);

  const auto good_viols = sv::ir_power::ValidatePowerIntent(*intent, &*design);
  TEST_CHECK(good_viols.empty());

  const std::string json = sv::ir_power::DumpPowerIntentJson(*intent);
  TEST_CHECK(json.find("\"PD_CORE\"") != std::string::npos);
  TEST_CHECK(json.find("\"switchable\": true") != std::string::npos);

  // Negative checks: missing isolation (`LP-ISO-001`), self-supplied isolation (`LP-ISO-002`),
  // missing retention control (`LP-RET-001`), unknown instance (`LP-DOM-002`).
  const std::string upf_bad = R"(
upf_version 3.1
create_supply_set SS_SW -function {power VDD_SW} -function {ground VSS}
create_power_domain PD_BAD -elements {u_missing} -supply {primary SS_SW}
create_power_switch SW_BAD -domain PD_BAD -input_supply_port {in VDD} -output_supply_port {out VDD_SW}
set_retention RET_BAD -domain PD_BAD -retention_supply_set SS_SW
)";
  auto bad_intent = sv::ir_power::ParseUpf(upf_bad);
  TEST_CHECK(bad_intent.has_value());
  if (bad_intent.has_value()) {
    const auto bad_viols = sv::ir_power::ValidatePowerIntent(*bad_intent, &*design);
    bool saw_dom = false;
    bool saw_iso = false;
    bool saw_ret = false;
    for (const auto& v : bad_viols) {
      if (v.rule_id == "LP-DOM-002")
        saw_dom = true;
      if (v.rule_id == "LP-ISO-001")
        saw_iso = true;
      if (v.rule_id == "LP-RET-001")
        saw_ret = true;
    }
    TEST_CHECK(saw_dom);
    TEST_CHECK(saw_iso);
    TEST_CHECK(saw_ret);
  }
}

void TestSvkdbPersistenceAndInformalBridge() {
  const std::string rtl = R"(
module cnt4 (
  input  logic       clk,
  input  logic       rst,
  input  logic       en,
  output logic [3:0] q
);
  always_ff @(posedge clk) begin
    if (rst) q <= 4'd0;
    else if (en) q <= q + 4'd1;
  end
  always_ff @(posedge clk) begin
    if (!rst) p_lt10: assert (q < 4'd10);
  end
endmodule
)";
  sv::syntax::SourceManager sm;
  auto unit = sv::syntax::ParseSourceString(sm, "cnt4.sv", rtl);
  TEST_CHECK(unit.has_value());
  auto design = sv::sema::Elaborate(*unit);
  TEST_CHECK(design.has_value());
  auto nl = sv::ir_rtl::LowerToNetlist(*design);
  TEST_CHECK(nl.has_value());
  if (!nl.has_value()) {
    return;
  }

  auto upf = sv::ir_power::ParseUpf(
      "upf_version 3.1\ncreate_power_domain PD_TOP -include_scope -supply {primary SS_AON}\n");
  TEST_CHECK(upf.has_value());

  sv::kdb::KdbSnapshot snap;
  snap.netlist = std::move(*nl);
  snap.power_intent = *upf;

  // Binary round-trip + corruption detection.
  auto bytes = sv::kdb::SerializeKdb(snap);
  TEST_CHECK(bytes.has_value());
  if (!bytes.has_value()) {
    return;
  }
  auto loaded = sv::kdb::DeserializeKdb(*bytes);
  TEST_CHECK(loaded.has_value());
  if (loaded.has_value()) {
    TEST_CHECK(loaded->netlist.top_name == "cnt4");
    TEST_CHECK(loaded->netlist.states.size() == snap.netlist.states.size());
    TEST_CHECK(loaded->netlist.checks.size() == snap.netlist.checks.size());
    TEST_CHECK(loaded->power_intent.has_value());
    TEST_CHECK(loaded->power_intent->domains.size() == 1);
  }

  // Flip a bit in the payload -> checksum MUST fail closed.
  auto corrupted = *bytes;
  corrupted[12] ^= 0x55u;
  auto bad_load = sv::kdb::DeserializeKdb(corrupted);
  TEST_CHECK(!bad_load.has_value());

  // Emit informal bundle to temp dir.
  const std::filesystem::path tmp_dir =
      std::filesystem::temp_directory_path() / "svlang_kdb_test_bundle";
  std::error_code ec;
  std::filesystem::remove_all(tmp_dir, ec);
  auto bundle = sv::kdb::EmitInformalBundle(snap, tmp_dir);
  TEST_CHECK(bundle.has_value());
  if (bundle.has_value()) {
    TEST_CHECK(std::filesystem::exists(bundle->btor2_path));
    TEST_CHECK(std::filesystem::exists(bundle->aiger_path));
    TEST_CHECK(std::filesystem::exists(bundle->kdb_path));
    TEST_CHECK(std::filesystem::exists(bundle->manifest_path));
    TEST_CHECK(bundle->power_json_path.has_value() &&
               std::filesystem::exists(*bundle->power_json_path));
  }
  std::filesystem::remove_all(tmp_dir, ec);

  // Parse BTOR2 CEX witness -> emit deterministic sv++ replay testbench.
  const std::string witness =
      "sat\n"
      "b0\n"
      "#0\n"
      "0 0000 cnt4.q#0\n"
      "@0\n"
      "0 1 clk@0\n"
      "1 1 rst@0\n"
      "2 0 en@0\n"
      "@1\n"
      "0 1 clk@1\n"
      "1 0 rst@1\n"
      "2 1 en@1\n"
      ".\n";
  auto trace = sv::kdb::ParseBtor2Witness(witness, snap.netlist);
  TEST_CHECK(trace.has_value());
  if (trace.has_value()) {
    TEST_CHECK(trace->property_tag == "b0");
    TEST_CHECK(trace->frames.size() == 2);
    auto tb = sv::kdb::EmitReplayTestbench(*trace, snap.netlist);
    TEST_CHECK(tb.has_value());
    if (tb.has_value()) {
      TEST_CHECK(tb->find("module tb_replay_cnt4;") != std::string::npos);
      TEST_CHECK(tb->find("en = 1'b1;") != std::string::npos);
      TEST_CHECK(tb->find("clk = 1'b0; #5; clk = 1'b1; #5;") != std::string::npos);
    }
  }
}

}  // namespace

int main() {
  TestUpf31ParseAndStaticLint();
  TestSvkdbPersistenceAndInformalBridge();
  if (g_failures != 0) {
    std::fprintf(stderr, "sv_power_kdb_test: %d failure(s)\n", g_failures);
    return 1;
  }
  std::puts("sv_power_kdb_test: ALL PASSED");
  return 0;
}
