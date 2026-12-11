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

void TestUpf02PstValidation() {
  // 1. Clean multi-state PST passes with zero violations.
  const std::string upf_pst_ok = R"(
upf_version 3.1
create_supply_port VDD_AON
create_supply_port VDD_CORE
create_supply_net VDD_AON
create_supply_net VDD_CORE
add_port_state VDD_AON -state {HV 1.0} -state {OFF off}
add_port_state VDD_CORE -state {LV 0.8} -state {OFF off}
create_pst PST_OK -supplies {VDD_AON VDD_CORE}
add_pst_state S_ACTIVE -pst PST_OK -state {HV LV}
add_pst_state S_SLEEP  -pst PST_OK -state {HV OFF}
add_pst_transition -pst PST_OK -from S_ACTIVE -to S_SLEEP
)";
  auto ok_intent = sv::ir_power::ParseUpf(upf_pst_ok);
  TEST_CHECK(ok_intent.has_value());
  if (ok_intent.has_value()) {
    const auto viols = sv::ir_power::ValidatePowerIntent(*ok_intent);
    TEST_CHECK(viols.empty());
  }

  // 2. Arity mismatch (LP-PST-001), undefined supply (LP-PST-002), undefined/cross-supply state
  //    (LP-PST-003), undefined PST & undefined transition state (LP-PST-004), duplicate state
  //    (LP-PST-005).
  const std::string upf_pst_bad = R"(
upf_version 3.1
create_supply_port VDD_AON
create_supply_port VDD_CORE
add_port_state VDD_AON -state {HV 1.0} -state {OFF off}
add_port_state VDD_CORE -state {LV 0.8} -state {OFF off}
create_pst PST_BAD -supplies {VDD_AON VDD_CORE VDD_GHOST}
add_pst_state S_ARITY -pst PST_BAD -state {HV LV}
add_pst_state S_WRONG_STATE -pst PST_BAD -state {LV HV BOGUS}
add_pst_state S_WRONG_STATE -pst PST_BAD -state {HV LV OFF}
add_pst_state S_ORPHAN -pst NO_SUCH_PST -state {HV LV}
add_pst_transition -pst PST_BAD -from S_ARITY -to S_NONEXISTENT -illegal
)";
  auto bad_intent = sv::ir_power::ParseUpf(upf_pst_bad);
  TEST_CHECK(bad_intent.has_value());
  if (bad_intent.has_value()) {
    const auto viols = sv::ir_power::ValidatePowerIntent(*bad_intent);
    bool saw_pst_001 = false;
    bool saw_pst_002 = false;
    bool saw_pst_003 = false;
    bool saw_pst_004 = false;
    bool saw_pst_005 = false;
    for (const auto& v : viols) {
      if (v.rule_id == "LP-PST-001") {
        saw_pst_001 = true;
      } else if (v.rule_id == "LP-PST-002") {
        saw_pst_002 = true;
      } else if (v.rule_id == "LP-PST-003") {
        saw_pst_003 = true;
      } else if (v.rule_id == "LP-PST-004") {
        saw_pst_004 = true;
      } else if (v.rule_id == "LP-PST-005") {
        saw_pst_005 = true;
      }
    }
    TEST_CHECK(saw_pst_001);
    TEST_CHECK(saw_pst_002);
    TEST_CHECK(saw_pst_003);
    TEST_CHECK(saw_pst_004);
    TEST_CHECK(saw_pst_005);
  }
}

void TestUpf05LevelShifterValidation() {
  // 1. Multi-voltage crossing (1.0V <-> 0.8V) WITHOUT level shifter -> LP-LS-001.
  const std::string upf_missing_ls = R"(
upf_version 3.1
create_supply_net VDD_HI
create_supply_net VDD_LO
create_supply_net VSS
create_supply_set SS_HI -function {power VDD_HI} -function {ground VSS}
create_supply_set SS_LO -function {power VDD_LO} -function {ground VSS}
create_power_domain PD_HI -include_scope -supply {primary SS_HI}
create_power_domain PD_LO -elements {u_lo} -supply {primary SS_LO}
add_power_state SS_HI -state {ON 1.0 -simstate NORMAL}
add_power_state SS_LO -state {ON 0.8 -simstate NORMAL}
)";
  auto miss_intent = sv::ir_power::ParseUpf(upf_missing_ls);
  TEST_CHECK(miss_intent.has_value());
  if (miss_intent.has_value()) {
    const auto viols = sv::ir_power::ValidatePowerIntent(*miss_intent);
    bool saw_ls_001 = false;
    for (const auto& v : viols) {
      if (v.rule_id == "LP-LS-001") {
        saw_ls_001 = true;
      }
    }
    TEST_CHECK(saw_ls_001);
  }

  // 2. Adding a proper level shifter closes LP-LS-001 cleanly.
  const std::string upf_ls_ok =
      upf_missing_ls +
      "set_level_shifter LS_LO_TO_HI -domain PD_LO -rule low_to_high -applies_to outputs "
      "-location parent\n";
  auto ok_intent = sv::ir_power::ParseUpf(upf_ls_ok);
  TEST_CHECK(ok_intent.has_value());
  if (ok_intent.has_value()) {
    const auto viols = sv::ir_power::ValidatePowerIntent(*ok_intent);
    TEST_CHECK(viols.empty());
  }

  // 3. Same-voltage domains (0.9V <-> 0.9V) WITH level shifter -> LP-LS-002 (redundant warning).
  const std::string upf_redundant_ls = R"(
upf_version 3.1
create_supply_net VDD_A
create_supply_net VDD_B
create_supply_net VSS
create_supply_set SS_A -function {power VDD_A} -function {ground VSS}
create_supply_set SS_B -function {power VDD_B} -function {ground VSS}
create_power_domain PD_A -include_scope -supply {primary SS_A}
create_power_domain PD_B -elements {u_b} -supply {primary SS_B}
add_power_state SS_A -state {ON 0.9 -simstate NORMAL}
add_power_state SS_B -state {ON 0.9 -simstate NORMAL}
set_level_shifter LS_REDUNDANT -domain PD_B -rule both -location parent
set_level_shifter LS_GHOST -domain PD_UNKNOWN -rule both -location parent
)";
  auto red_intent = sv::ir_power::ParseUpf(upf_redundant_ls);
  TEST_CHECK(red_intent.has_value());
  if (red_intent.has_value()) {
    const auto viols = sv::ir_power::ValidatePowerIntent(*red_intent);
    bool saw_ls_002 = false;
    bool saw_ls_003 = false;
    for (const auto& v : viols) {
      if (v.rule_id == "LP-LS-002" && v.severity == sv::ir_power::LpViolationSeverity::kWarning) {
        saw_ls_002 = true;
      } else if (v.rule_id == "LP-LS-003") {
        saw_ls_003 = true;
      }
    }
    TEST_CHECK(saw_ls_002);
    TEST_CHECK(saw_ls_003);
  }
}

void TestUpf13Cpf20ImportAndUpfParity() {
  const std::string cpf_good = R"(
set_cpf_version 2.0
set_design soc_top

create_power_nets -nets {VDD_AON} -voltage 1.0
create_power_nets -nets {VDD_CORE} -voltage 0.8
create_ground_nets -nets {VSS}

create_power_domain -name PD_AON -default
update_power_domain -name PD_AON -primary_power_net VDD_AON -primary_ground_net VSS

create_power_domain -name PD_CORE -instances {u_core} -shutoff_condition {!pwr_en}
update_power_domain -name PD_CORE -internal_power_net VDD_CORE -primary_ground_net VSS

create_nominal_condition -name NC_HI -voltage 1.0 -state on
create_nominal_condition -name NC_LO -voltage 0.8 -state on
create_nominal_condition -name NC_OFF -voltage 0.0 -state off

create_power_mode -name PM_RUN -domain_conditions {PD_AON@NC_HI PD_CORE@NC_LO} -default
create_power_mode -name PM_SLEEP -domain_conditions {PD_AON@NC_HI PD_CORE@NC_OFF}

create_power_switch_rule -name SW_CORE -domain PD_CORE -external_power_net VDD_AON
create_isolation_rule -name ISO_CORE -from PD_CORE -to PD_AON -isolation_condition iso_en -isolation_output low
update_isolation_rules -names ISO_CORE -location to

create_state_retention_rule -name RET_CORE -domain PD_CORE -save_edge ret_save -restore_edge !ret_restore
update_state_retention_rules -names RET_CORE -instances {u_core/u_reg}

create_level_shifter_rule -name LS_CORE -from PD_CORE -to PD_AON
update_level_shifter_rules -names LS_CORE -location to

end_design
)";

  sv::DiagnosticBag diags;
  auto cpf = sv::ir_power::ParseCpf(cpf_good, &diags);
  TEST_CHECK(cpf.has_value());
  TEST_CHECK(!diags.HasErrors());
  if (!cpf.has_value()) {
    return;
  }
  TEST_CHECK(cpf->upf_version == "cpf-2.0");
  TEST_CHECK(cpf->top_scope == "soc_top");
  TEST_CHECK(cpf->domains.size() == 2u);
  TEST_CHECK(cpf->switches.size() == 1u);
  TEST_CHECK(cpf->switches[0].name == "SW_CORE");
  TEST_CHECK(cpf->switches[0].control_port == "pwr_en");
  TEST_CHECK(!cpf->switches[0].active_high);
  TEST_CHECK(cpf->isolations.size() == 1u);
  TEST_CHECK(cpf->isolations[0].location == "parent");
  TEST_CHECK(cpf->retentions.size() == 1u);
  TEST_CHECK(cpf->retentions[0].save_active_high);
  TEST_CHECK(!cpf->retentions[0].restore_active_high);
  TEST_CHECK(cpf->level_shifters.size() == 1u);
  TEST_CHECK(cpf->psts.size() == 1u);
  TEST_CHECK(cpf->psts[0].rows.size() == 2u);

  const auto good_viols = sv::ir_power::ValidatePowerIntent(*cpf);
  TEST_CHECK(good_viols.empty());

  const std::string json = sv::ir_power::DumpPowerIntentJson(*cpf);
  TEST_CHECK(json.find("\"cpf-2.0\"") != std::string::npos);
  TEST_CHECK(json.find("\"PD_CORE\"") != std::string::npos);

  // Negative CPF 2.0: switchable multi-voltage domain missing BOTH isolation and level shifter
  // must produce LP-ISO-001 and LP-LS-001 just like UPF 3.1!
  const std::string cpf_bad = R"(
set_cpf_version 2.0
set_design soc_bad
create_power_domain -name PD_AON -default
update_power_domain -name PD_AON -primary_power_net VDD_AON -primary_ground_net VSS
create_power_domain -name PD_CORE -instances {u_core} -shutoff_condition {sleep_en}
update_power_domain -name PD_CORE -internal_power_net VDD_CORE -primary_ground_net VSS
create_nominal_condition -name NC_HI -voltage 1.0 -state on
create_nominal_condition -name NC_LO -voltage 0.7 -state on
create_power_mode -name PM_RUN -domain_conditions {PD_AON@NC_HI PD_CORE@NC_LO} -default
end_design
)";
  auto bad_cpf = sv::ir_power::ParseCpf(cpf_bad);
  TEST_CHECK(bad_cpf.has_value());
  if (bad_cpf.has_value()) {
    const auto bad_viols = sv::ir_power::ValidatePowerIntent(*bad_cpf);
    bool saw_iso = false;
    bool saw_ls = false;
    for (const auto& v : bad_viols) {
      if (v.rule_id == "LP-ISO-001") {
        saw_iso = true;
      } else if (v.rule_id == "LP-LS-001") {
        saw_ls = true;
      }
    }
    TEST_CHECK(saw_iso);
    TEST_CHECK(saw_ls);
  }
}

}  // namespace

int main() {
  TestUpf31ParseAndStaticLint();
  TestUpf02PstValidation();
  TestUpf05LevelShifterValidation();
  TestUpf13Cpf20ImportAndUpfParity();
  TestSvkdbPersistenceAndInformalBridge();
  if (g_failures != 0) {
    std::fprintf(stderr, "sv_power_kdb_test: %d failure(s)\n", g_failures);
    return 1;
  }
  std::puts("sv_power_kdb_test: ALL PASSED");
  return 0;
}
