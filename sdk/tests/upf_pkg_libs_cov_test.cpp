// =============================================================================
// tests/upf_pkg_libs_cov_test.cpp — Standalone SDK Verification Suite for:
//   1. Built-in IEEE 1801-2018 §7.4 `UPF` SystemVerilog Package Declarations
//   2. Multi-Library `.svdb` Persistence & Separate Analyze -> Elaborate Flows
//   3. Partitioned Incremental Elaboration Caching & Sound Invalidation
//   4. IEEE 1800-2023 §19.5.2 Coverpoint Transition-Bin AST & Semantic Binding
// =============================================================================

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sv/base/diagnostic.hpp"
#include "sv/base/error.hpp"
#include "sv/db/svdb.hpp"
#include "sv/sema/design_index.hpp"
#include "sv/sema/elab.hpp"
#include "sv/sema/type_resolver.hpp"
#include "sv/syntax/ast.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/source.hpp"

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
  if (!cond) {
    std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, line, expr);
    ++g_failures;
  }
}

#define EXPECT_TRUE(expr) Check(static_cast<bool>(expr), #expr, __LINE__)

#define EXPECT_EQ(a, b)                                                             \
  do {                                                                              \
    const auto lhs_val = (a);                                                       \
    const auto rhs_val = (b);                                                       \
    if (!(lhs_val == rhs_val)) {                                                    \
      std::fprintf(stderr, "FAIL [%s:%d]: %s != %s\n", __FILE__, __LINE__, #a, #b); \
      ++g_failures;                                                                 \
    }                                                                               \
  } while (0)

const sv::sema::ElaboratedInstance* FindInstByPath(const sv::sema::ElaboratedInstance& inst,
                                                   std::string_view path) {
  if (inst.full_path == path) {
    return &inst;
  }
  for (const sv::sema::ElaboratedInstance& c : inst.children) {
    if (const auto* found = FindInstByPath(c, path); found != nullptr) {
      return found;
    }
  }
  return nullptr;
}

const sv::sema::ElaboratedInstance* FindInst(const sv::sema::ElaboratedDesign& d,
                                             std::string_view path) {
  for (const sv::sema::ElaboratedInstance& r : d.roots) {
    if (const auto* found = FindInstByPath(r, path); found != nullptr) {
      return found;
    }
  }
  return nullptr;
}

std::optional<int64_t> ParamI64(const sv::sema::ElaboratedInstance* inst, std::string_view name) {
  if (inst == nullptr) {
    return std::nullopt;
  }
  const auto it = inst->params.find(std::string(name));
  if (it == inst->params.end()) {
    return std::nullopt;
  }
  if (const auto* lv = std::get_if<sv::Logic4>(&it->second); lv != nullptr) {
    if (const auto u = lv->Resize(64, lv->IsSigned()).ToU64(); u.has_value()) {
      return static_cast<int64_t>(*u);
    }
  }
  return std::nullopt;
}

void CollectCallsInStmt(const sv::syntax::Stmt* stmt,
                        std::vector<const sv::syntax::CallExpr*>& out);

void CollectCallsInExpr(const sv::syntax::Expr* expr,
                        std::vector<const sv::syntax::CallExpr*>& out) {
  if (expr == nullptr) {
    return;
  }
  if (const auto* call = std::get_if<sv::syntax::CallExpr>(&expr->node); call != nullptr) {
    out.push_back(call);
    for (const auto& a : call->args) {
      CollectCallsInExpr(a.get(), out);
    }
  } else if (const auto* cast = std::get_if<sv::syntax::CastExpr>(&expr->node); cast != nullptr) {
    CollectCallsInExpr(cast->operand.get(), out);
  } else if (const auto* bin = std::get_if<sv::syntax::BinaryExpr>(&expr->node); bin != nullptr) {
    CollectCallsInExpr(bin->lhs.get(), out);
    CollectCallsInExpr(bin->rhs.get(), out);
  } else if (const auto* un = std::get_if<sv::syntax::UnaryExpr>(&expr->node); un != nullptr) {
    CollectCallsInExpr(un->operand.get(), out);
  }
}

void CollectCallsInStmt(const sv::syntax::Stmt* stmt,
                        std::vector<const sv::syntax::CallExpr*>& out) {
  if (stmt == nullptr) {
    return;
  }
  if (const auto* blk = std::get_if<sv::syntax::BlockStmt>(&stmt->node); blk != nullptr) {
    for (const auto& s : blk->stmts) {
      CollectCallsInStmt(s.get(), out);
    }
  } else if (const auto* asgn = std::get_if<sv::syntax::AssignStmt>(&stmt->node); asgn != nullptr) {
    CollectCallsInExpr(asgn->rhs.get(), out);
  } else if (const auto* es = std::get_if<sv::syntax::ExprStmt>(&stmt->node); es != nullptr) {
    CollectCallsInExpr(es->expr.get(), out);
  } else if (const auto* ifs = std::get_if<sv::syntax::IfStmt>(&stmt->node); ifs != nullptr) {
    CollectCallsInExpr(ifs->cond.get(), out);
    CollectCallsInStmt(ifs->then_branch.get(), out);
    CollectCallsInStmt(ifs->else_branch.get(), out);
  }
}

// =============================================================================
// 1. Built-in IEEE 1801-2018 §7.4 `UPF` SystemVerilog Package
// =============================================================================

void TestBuiltinUpfPackageImportAndCalls() {
  const std::string sv_src = R"(
package pwr_seq_pkg;
  import UPF::*;
  function bit power_up_domain(string supply_path);
    bit ok;
    ok = supply_on(supply_path, 0.9);
    return ok;
  endfunction
endpackage

module tb_power_ctrl;
  import UPF::*;
  import pwr_seq_pkg::*;

  power_state_e cur_state;
  UPF::power_state_e next_state;
  UPF::supply_net_type vdd_net;
  bit ok_on;
  bit ok_off;
  bit ok_partial;
  bit ok_exists;
  bit ok_bind;
  int mv_val;
  real v_real;
  string st_name;

  initial begin
    cur_state = UPF_POWER_ON;
    next_state = UPF::UPF_PARTIAL_ON;
    ok_on = UPF::supply_on("tb_power_ctrl.VDD", 0.85);
    ok_partial = UPF::supply_partial_on("tb_power_ctrl.VDD", 0.65);
    ok_off = UPF::supply_off("tb_power_ctrl.VDD");
    mv_val = UPF::get_supply_value("tb_power_ctrl.VDD");
    ok_exists = UPF::supply_exists("tb_power_ctrl.VDD");
    ok_bind = UPF::bind_checker("tb_power_ctrl.u_dut", "iso_chk");
    ok_on = supply_on("tb_power_ctrl.VDD_CORE", 1.0);
    ok_partial = supply_partial_on("tb_power_ctrl.VDD_CORE", 0.5);
    ok_off = supply_off("tb_power_ctrl.VDD_CORE");
    mv_val = get_supply_value("tb_power_ctrl.VDD_CORE");
    ok_exists = supply_exists("tb_power_ctrl.VDD_CORE");
    ok_bind = bind_checker("tb_power_ctrl.u_dut", "ret_chk");
    v_real = UPF::get_supply_voltage(vdd_net);
    st_name = UPF::get_power_state("PD_CORE");
  end
endmodule
)";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto cu = sv::syntax::ParseSourceString(sm, "tb_power_ctrl.sv", sv_src, {}, {}, &diags);
  EXPECT_TRUE(cu.has_value());
  EXPECT_EQ(diags.ErrorCount(), 0u);
  if (!cu.has_value()) {
    return;
  }

  // Elaborate without any external UPF package stub file.
  auto elab = sv::sema::Elaborate(*cu, {.top_module = "tb_power_ctrl", .diagnostics = &diags});
  EXPECT_TRUE(elab.has_value());
  EXPECT_EQ(diags.ErrorCount(), 0u);
  if (!elab.has_value()) {
    return;
  }
  EXPECT_TRUE(elab->packages.contains("UPF"));
  EXPECT_TRUE(elab->package_typedefs.contains("UPF"));
  EXPECT_TRUE(elab->package_typedefs.at("UPF").contains("power_state_e"));
  EXPECT_TRUE(elab->package_typedefs.at("UPF").contains("supply_net_type"));
  EXPECT_TRUE(elab->package_enums.at("UPF").contains("UPF_POWER_ON"));
  EXPECT_TRUE(elab->package_enums.at("UPF").contains("UPF_POWER_OFF"));
  EXPECT_TRUE(elab->package_enums.at("UPF").contains("FULL_ON"));

  const auto* top = FindInst(*elab, "tb_power_ctrl");
  EXPECT_TRUE(top != nullptr);

  // Verify DesignIndex & TypeResolver bind every scoped and unqualified UPF call with exact types.
  const sv::sema::DesignIndex idx = sv::sema::DesignIndex::Build(*cu);
  const sv::sema::PackageSymbol* upf_pkg = idx.FindPackage("UPF");
  EXPECT_TRUE(upf_pkg != nullptr);
  const sv::sema::ModuleSymbol* mod_sym = idx.FindModule("tb_power_ctrl");
  EXPECT_TRUE(mod_sym != nullptr);
  if (upf_pkg == nullptr || mod_sym == nullptr) {
    return;
  }

  const sv::sema::TypeResolver tr(idx);
  const sv::sema::ScopeContext mod_ctx = tr.MakeModuleScope(mod_sym->id);

  std::vector<const sv::syntax::CallExpr*> calls;
  for (const sv::syntax::ModuleItem& item : cu->modules[0].items) {
    if (const auto* proc = std::get_if<sv::syntax::ProcessDecl>(&item.node); proc != nullptr) {
      CollectCallsInStmt(proc->body.get(), calls);
    }
  }
  EXPECT_EQ(calls.size(), 14u);

  size_t bound_count = 0u;
  bool saw_get_supply_value_int = false;
  bool saw_supply_on_bit = false;
  bool saw_supply_off_bit = false;
  bool saw_supply_partial_on_bit = false;
  bool saw_supply_exists_bit = false;
  bool saw_bind_checker_bit = false;
  bool saw_get_supply_voltage_real = false;
  bool saw_get_power_state_string = false;

  for (const sv::syntax::CallExpr* call : calls) {
    const sv::sema::CallBinding cb = tr.BindCall(*call, mod_ctx);
    EXPECT_TRUE(cb.is_bound);
    if (!cb.is_bound) {
      continue;
    }
    ++bound_count;
    if (cb.formatted_callee.ends_with("get_supply_value")) {
      EXPECT_EQ(cb.return_type_name, "int");
      saw_get_supply_value_int = true;
    } else if (cb.formatted_callee.ends_with("supply_on")) {
      EXPECT_EQ(cb.return_type_name, "bit");
      saw_supply_on_bit = true;
    } else if (cb.formatted_callee.ends_with("supply_off")) {
      EXPECT_EQ(cb.return_type_name, "bit");
      saw_supply_off_bit = true;
    } else if (cb.formatted_callee.ends_with("supply_partial_on")) {
      EXPECT_EQ(cb.return_type_name, "bit");
      saw_supply_partial_on_bit = true;
    } else if (cb.formatted_callee.ends_with("supply_exists")) {
      EXPECT_EQ(cb.return_type_name, "bit");
      saw_supply_exists_bit = true;
    } else if (cb.formatted_callee.ends_with("bind_checker")) {
      EXPECT_EQ(cb.return_type_name, "bit");
      saw_bind_checker_bit = true;
    } else if (cb.formatted_callee.ends_with("get_supply_voltage")) {
      EXPECT_EQ(cb.return_type_name, "real");
      saw_get_supply_voltage_real = true;
    } else if (cb.formatted_callee.ends_with("get_power_state")) {
      EXPECT_EQ(cb.return_type_name, "string");
      saw_get_power_state_string = true;
    }
  }
  EXPECT_EQ(bound_count, 14u);
  EXPECT_TRUE(saw_get_supply_value_int);
  EXPECT_TRUE(saw_supply_on_bit);
  EXPECT_TRUE(saw_supply_off_bit);
  EXPECT_TRUE(saw_supply_partial_on_bit);
  EXPECT_TRUE(saw_supply_exists_bit);
  EXPECT_TRUE(saw_bind_checker_bit);
  EXPECT_TRUE(saw_get_supply_voltage_real);
  EXPECT_TRUE(saw_get_power_state_string);

  // Verify explicit user-defined `package UPF;` cleanly overrides built-in UPF without conflict.
  const std::string user_override_sv = R"(
package UPF;
  localparam int CUSTOM_UPF_REV = 42;
endpackage
module m;
  import UPF::*;
  localparam int R = CUSTOM_UPF_REV;
endmodule
)";
  sv::syntax::SourceManager sm2;
  auto cu2 = sv::syntax::ParseSourceString(sm2, "user_upf.sv", user_override_sv);
  EXPECT_TRUE(cu2.has_value());
  if (cu2.has_value()) {
    auto elab2 = sv::sema::Elaborate(*cu2);
    EXPECT_TRUE(elab2.has_value());
    if (elab2.has_value()) {
      EXPECT_EQ(ParamI64(FindInst(*elab2, "m"), "R").value_or(-1), 42);
    }
  }
}

// =============================================================================
// 2. Multi-Library `.svdb` Persistence & Separate Analyze -> Elaborate
// =============================================================================

void TestSvdbMultiLibraryPersistReloadAndElaborate() {
  const std::string rtl_pkg_src = R"(
package rtl_pkg;
  localparam int DATA_W = 16;
  localparam int BIAS = 8;
endpackage
)";
  const std::string rtl_alu_src = R"(
module alu #(parameter int WIDTH = 16, parameter int IMPL_ID = 101) (
  input  logic [WIDTH-1:0] a,
  output logic [WIDTH-1:0] y
);
  import rtl_pkg::*;
  localparam int SUM_W = WIDTH + BIAS;
  assign y = a;
endmodule
)";
  const std::string gate_alu_src = R"(
module alu #(parameter int WIDTH = 16, parameter int IMPL_ID = 202) (
  input  logic [WIDTH-1:0] a,
  output logic [WIDTH-1:0] y
);
  assign y = ~a;
endmodule
)";
  const std::string vip_pkg_src = R"(
package vip_pkg;
  import rtl_pkg::*;
  localparam int MON_TAG_W = DATA_W + 4;
endpackage
)";
  const std::string vip_mon_src = R"(
module alu_mon #(parameter int TAG_W = 20) (
  input logic [TAG_W-1:0] obs
);
  import vip_pkg::*;
  localparam int EFF_TAG_W = MON_TAG_W;
endmodule
)";
  const std::string tb_top_src = R"(
module tb_top;
  import rtl_pkg::*;
  import vip_pkg::*;
  logic [DATA_W-1:0] a, y0, y1;
  logic [MON_TAG_W-1:0] obs;
  alu #(.WIDTH(DATA_W)) u_alu_rtl (.a(a), .y(y0));
  alu #(.WIDTH(DATA_W)) u_alu_alt (.a(a), .y(y1));
  alu_mon #(.TAG_W(MON_TAG_W)) u_mon (.obs(obs));
endmodule

config cfg_rtl;
  design work.tb_top;
  default liblist rtl_lib vip_lib work;
endconfig

config cfg_split;
  design work.tb_top;
  default liblist rtl_lib vip_lib work;
  instance tb_top.u_alu_alt use gate_lib.alu;
endconfig
)";

  // Step 1: Analyze each unit into its logical library (`rtl_lib`, `gate_lib`, `vip_lib`, `work`).
  sv::db::LogicalLibraryCatalog cat;
  cat.search_order = {"work", "rtl_lib", "vip_lib", "gate_lib"};

  auto u_rtl_pkg = sv::db::AnalyzeLibraryUnit("rtl_lib", "rtl/rtl_pkg.sv", rtl_pkg_src);
  auto u_rtl_alu = sv::db::AnalyzeLibraryUnit("rtl_lib", "rtl/alu.sv", rtl_alu_src);
  auto u_gate_alu = sv::db::AnalyzeLibraryUnit("gate_lib", "gate/alu.sv", gate_alu_src);
  auto u_vip_pkg = sv::db::AnalyzeLibraryUnit("vip_lib", "vip/vip_pkg.sv", vip_pkg_src);
  auto u_vip_mon = sv::db::AnalyzeLibraryUnit("vip_lib", "vip/alu_mon.sv", vip_mon_src);
  auto u_tb_top = sv::db::AnalyzeLibraryUnit("work", "tb/tb_top.sv", tb_top_src);
  EXPECT_TRUE(u_rtl_pkg.has_value());
  EXPECT_TRUE(u_rtl_alu.has_value());
  EXPECT_TRUE(u_gate_alu.has_value());
  EXPECT_TRUE(u_vip_pkg.has_value());
  EXPECT_TRUE(u_vip_mon.has_value());
  EXPECT_TRUE(u_tb_top.has_value());
  if (!u_rtl_pkg || !u_rtl_alu || !u_gate_alu || !u_vip_pkg || !u_vip_mon || !u_tb_top) {
    return;
  }

  cat.units = {std::move(*u_rtl_pkg), std::move(*u_rtl_alu), std::move(*u_gate_alu),
               std::move(*u_vip_pkg), std::move(*u_vip_mon), std::move(*u_tb_top)};
  sv::db::BuildLibraryDependencyGraph(cat);

  // Verify cross-library dependency graph edges.
  auto has_edge = [&](std::string_view flib, std::string_view tlib, sv::db::LibraryDepKind kind,
                      std::string_view sym) {
    return std::ranges::any_of(cat.dependencies, [&](const sv::db::LibraryDependencyEdge& e) {
      return e.from_library == flib && e.to_library == tlib && e.kind == kind && e.symbol == sym;
    });
  };
  EXPECT_TRUE(has_edge("vip_lib", "rtl_lib", sv::db::LibraryDepKind::kPackageImport, "rtl_pkg"));
  EXPECT_TRUE(has_edge("work", "rtl_lib", sv::db::LibraryDepKind::kPackageImport, "rtl_pkg"));
  EXPECT_TRUE(has_edge("work", "vip_lib", sv::db::LibraryDepKind::kPackageImport, "vip_pkg"));
  EXPECT_TRUE(has_edge("work", "rtl_lib", sv::db::LibraryDepKind::kCellInstantiation, "alu"));
  EXPECT_TRUE(has_edge("work", "vip_lib", sv::db::LibraryDepKind::kCellInstantiation, "alu_mon"));

  // Persist to `.svdb` binary container on disk.
  const std::filesystem::path svdb_path =
      std::filesystem::temp_directory_path() / "svlang_multilib_analyze_elab.svdb";
  std::error_code ec;
  std::filesystem::remove(svdb_path, ec);

  sv::db::SvdbSnapshot snap;
  snap.producer = "svlang-sdk-multilib-test";
  snap.source_tree_hash = 0x123456789abcdef0ULL;
  snap.logical_libraries = std::move(cat);
  auto save_st = sv::db::SaveSvdbFile(snap, svdb_path);
  EXPECT_TRUE(save_st.has_value());

  // Inspect header without full decode and verify `logical_libraries` section is present.
  auto summary = sv::db::InspectSvdbFile(svdb_path);
  EXPECT_TRUE(summary.has_value());
  if (summary.has_value()) {
    EXPECT_TRUE(std::ranges::find(summary->sections, "logical_libraries") !=
                summary->sections.end());
  }

  // Step 2: Reload `.svdb` in a fresh session and elaborate cross-library hierarchy.
  auto loaded = sv::db::LoadSvdbFile(svdb_path);
  EXPECT_TRUE(loaded.has_value());
  EXPECT_TRUE(loaded.has_value() && loaded->logical_libraries.has_value());
  if (!loaded.has_value() || !loaded->logical_libraries.has_value()) {
    return;
  }

  const sv::db::LogicalLibraryCatalog& reloaded_cat = *loaded->logical_libraries;
  EXPECT_EQ(reloaded_cat.units.size(), 6u);
  EXPECT_TRUE(!reloaded_cat.dependencies.empty());

  // Verify transitive cross-library invalidation when `rtl_lib::rtl/rtl_pkg.sv` changes.
  const std::vector<std::pair<std::string, std::string>> changed = {{"rtl_lib", "rtl/rtl_pkg.sv"}};
  const auto invalidated = sv::db::ComputeInvalidatedLibraryUnits(reloaded_cat, changed);
  auto is_inv = [&](std::string_view lib, std::string_view path) {
    return std::ranges::any_of(
        invalidated, [&](const auto& kv) { return kv.first == lib && kv.second == path; });
  };
  EXPECT_TRUE(is_inv("rtl_lib", "rtl/rtl_pkg.sv"));
  EXPECT_TRUE(is_inv("rtl_lib", "rtl/alu.sv"));
  EXPECT_TRUE(is_inv("vip_lib", "vip/vip_pkg.sv"));
  EXPECT_TRUE(is_inv("vip_lib", "vip/alu_mon.sv"));
  EXPECT_TRUE(is_inv("work", "tb/tb_top.sv"));
  EXPECT_TRUE(!is_inv("gate_lib", "gate/alu.sv"));

  // Elaborate default view (`rtl_lib` ahead of `gate_lib`).
  {
    sv::syntax::CompilationUnit cu;
    sv::syntax::SourceManager sm;
    auto elab = sv::db::ElaborateFromCatalog(reloaded_cat, cu, sm, {.top_module = "tb_top"});
    EXPECT_TRUE(elab.has_value());
    if (elab.has_value()) {
      const auto* top = FindInst(*elab, "tb_top");
      const auto* u_rtl = FindInst(*elab, "tb_top.u_alu_rtl");
      const auto* u_alt = FindInst(*elab, "tb_top.u_alu_alt");
      const auto* u_mon = FindInst(*elab, "tb_top.u_mon");
      EXPECT_TRUE(top != nullptr && u_rtl != nullptr && u_alt != nullptr && u_mon != nullptr);
      if (top && u_rtl && u_alt && u_mon) {
        EXPECT_EQ(top->library_name, "work");
        EXPECT_EQ(u_rtl->library_name, "rtl_lib");
        EXPECT_EQ(u_alt->library_name, "rtl_lib");
        EXPECT_EQ(u_mon->library_name, "vip_lib");
        EXPECT_EQ(ParamI64(u_rtl, "IMPL_ID").value_or(-1), 101);
        EXPECT_EQ(ParamI64(u_rtl, "SUM_W").value_or(-1), 24);
        EXPECT_EQ(ParamI64(u_mon, "EFF_TAG_W").value_or(-1), 20);
      }
    }
  }

  // Elaborate Clause 33 `cfg_split` view (`u_alu_rtl` -> `rtl_lib`, `u_alu_alt` -> `gate_lib`).
  {
    sv::syntax::CompilationUnit cu;
    sv::syntax::SourceManager sm;
    auto elab = sv::db::ElaborateFromCatalog(reloaded_cat, cu, sm, {.config_name = "cfg_split"});
    EXPECT_TRUE(elab.has_value());
    if (elab.has_value()) {
      const auto* u_rtl = FindInst(*elab, "tb_top.u_alu_rtl");
      const auto* u_alt = FindInst(*elab, "tb_top.u_alu_alt");
      EXPECT_TRUE(u_rtl != nullptr && u_alt != nullptr);
      if (u_rtl && u_alt) {
        EXPECT_EQ(u_rtl->library_name, "rtl_lib");
        EXPECT_EQ(u_alt->library_name, "gate_lib");
        EXPECT_EQ(ParamI64(u_rtl, "IMPL_ID").value_or(-1), 101);
        EXPECT_EQ(ParamI64(u_alt, "IMPL_ID").value_or(-1), 202);
      }
    }
  }

  std::filesystem::remove(svdb_path, ec);
}

// =============================================================================
// 3. Partitioned Incremental Elaboration Caching & Sound Invalidation
// =============================================================================

struct DesignSnapshotParams {
  int rtl_pkg_w = 16;
  int tb_pkg_seed = 7;
  int dut_width_override = 16;
  int bus_width_override = 16;
  int tb_stimulus_val = 1;
  bool add_extra_dut_port = false;
  bool change_bus_if_extra_sig = false;
};

std::string MakePartitionedDesignSource(const DesignSnapshotParams& p) {
  std::string extra_port = p.add_extra_dut_port ? ", output logic parity_o" : "";
  std::string extra_port_conn = p.add_extra_dut_port ? ", .parity_o(tb_parity)" : "";
  std::string extra_if_sig = p.change_bus_if_extra_sig ? "  logic [7:0] sideband;\n" : "";

  return "package rtl_pkg;\n"
         "  localparam int BASE_W = " +
         std::to_string(p.rtl_pkg_w) +
         ";\n"
         "endpackage\n"
         "package tb_pkg;\n"
         "  localparam int TB_SEED = " +
         std::to_string(p.tb_pkg_seed) +
         ";\n"
         "endpackage\n"
         "interface bus_if #(parameter int BUS_W = 16) (input logic clk);\n"
         "  logic [BUS_W-1:0] data;\n"
         "  logic valid;\n" +
         extra_if_sig +
         "endinterface\n"
         "module leaf_alu #(parameter int ALU_W = 16) (\n"
         "  input  logic [ALU_W-1:0] a,\n"
         "  output logic [ALU_W-1:0] y\n"
         ");\n"
         "  assign y = a;\n"
         "endmodule\n"
         "module dut_core #(parameter int CORE_W = 16) (\n"
         "  input  logic [CORE_W-1:0] d,\n"
         "  output logic [CORE_W-1:0] q\n"
         ");\n"
         "  leaf_alu #(.ALU_W(CORE_W)) u_alu (.a(d), .y(q));\n"
         "endmodule\n"
         "module dut_top #(parameter int WIDTH = 16) (\n"
         "  input  logic clk,\n"
         "  bus_if bus,\n"
         "  input  logic [WIDTH-1:0] din,\n"
         "  output logic [WIDTH-1:0] dout" +
         extra_port +
         "\n"
         ");\n"
         "  import rtl_pkg::*;\n"
         "  localparam int EFF_W = WIDTH + BASE_W;\n"
         "  dut_core #(.CORE_W(WIDTH)) u_core (.d(din), .q(dout));\n"
         "endmodule\n"
         "module tb_top;\n"
         "  import tb_pkg::*;\n"
         "  logic clk;\n"
         "  logic [" +
         std::to_string(p.dut_width_override - 1) +
         ":0] din, dout;\n"
         "  logic tb_parity;\n"
         "  localparam int TB_STIM = " +
         std::to_string(p.tb_stimulus_val) +
         " + TB_SEED;\n"
         "  bus_if #(.BUS_W(" +
         std::to_string(p.bus_width_override) +
         ")) u_bus (.clk(clk));\n"
         "  dut_top #(.WIDTH(" +
         std::to_string(p.dut_width_override) +
         ")) u_dut (.clk(clk), .bus(u_bus), .din(din), .dout(dout)" + extra_port_conn +
         ");\n"
         "endmodule\n";
}

void TestPartitionedIncrementalElaborationReuseAndInvalidation() {
  sv::sema::PartitionedElabCache cache;

  auto parse_shared =
      [](std::string_view name,
         const std::string& src) -> std::shared_ptr<const sv::syntax::CompilationUnit> {
    sv::syntax::SourceManager sm;
    auto cu = sv::syntax::ParseSourceString(sm, std::string(name), src);
    EXPECT_TRUE(cu.has_value());
    if (!cu.has_value()) {
      return nullptr;
    }
    return std::make_shared<sv::syntax::CompilationUnit>(std::move(*cu));
  };

  // Run 1: Cold elaboration populates partitioned cache for `tb_top`, `tb_top.u_bus`,
  // `tb_top.u_dut`, `tb_top.u_dut.u_core`, `tb_top.u_dut.u_core.u_alu`.
  DesignSnapshotParams p1{};
  {
    auto cu1 = parse_shared("run1.sv", MakePartitionedDesignSource(p1));
    EXPECT_TRUE(cu1 != nullptr);
    auto elab1 = sv::sema::Elaborate(cu1, {.top_module = "tb_top", .partition_cache = &cache});
    EXPECT_TRUE(elab1.has_value());
    if (!elab1.has_value()) {
      return;
    }
    EXPECT_EQ(elab1->partition_cache_hits, 0u);
    EXPECT_TRUE(elab1->partition_cache_misses >= 5u);
    EXPECT_EQ(ParamI64(FindInst(*elab1, "tb_top.u_dut"), "WIDTH").value_or(-1), 16);
    EXPECT_EQ(ParamI64(FindInst(*elab1, "tb_top.u_dut"), "EFF_W").value_or(-1), 32);
    EXPECT_EQ(ParamI64(FindInst(*elab1, "tb_top.u_dut.u_core.u_alu"), "ALU_W").value_or(-1), 16);
  }
  // Note: `cu1` is now out of scope; cached RTL AST stays safely alive via `ast_owner`!

  // Run 2: Testbench-only edit (`tb_pkg::TB_SEED` and `tb_top::TB_STIM` changed; RTL untouched).
  // MUST reuse cached `tb_top.u_dut` (and skip re-elaborating `dut_top`, `dut_core`, `leaf_alu`)!
  DesignSnapshotParams p2 = p1;
  p2.tb_pkg_seed = 99;
  p2.tb_stimulus_val = 777;
  {
    auto cu2 = parse_shared("run2.sv", MakePartitionedDesignSource(p2));
    auto elab2 = sv::sema::Elaborate(cu2, {.top_module = "tb_top", .partition_cache = &cache});
    auto oracle2 = sv::sema::Elaborate(*cu2, {.top_module = "tb_top"});
    EXPECT_TRUE(elab2.has_value() && oracle2.has_value());
    if (!elab2.has_value() || !oracle2.has_value()) {
      return;
    }
    // `tb_top` invalidated/missed, `tb_top.u_bus` & `tb_top.u_dut` hit cache directly!
    EXPECT_TRUE(elab2->partition_cache_hits >= 2u);
    EXPECT_EQ(elab2->partition_cache_invalidations, 1u);
    // Only `tb_top` body was elaborated; `dut_top`/`dut_core`/`leaf_alu`/`bus_if` were skipped!
    EXPECT_EQ(elab2->canonical_body_misses, 1u);
    EXPECT_EQ(elab2->TotalInstances(), oracle2->TotalInstances());
    EXPECT_EQ(elab2->TotalSignals(), oracle2->TotalSignals());
    EXPECT_EQ(ParamI64(FindInst(*elab2, "tb_top"), "TB_STIM").value_or(-1), 777 + 99);
    EXPECT_EQ(ParamI64(FindInst(*elab2, "tb_top.u_dut"), "EFF_W").value_or(-1), 32);
    EXPECT_EQ(ParamI64(FindInst(*elab2, "tb_top.u_dut.u_core.u_alu"), "ALU_W").value_or(-1), 16);
    EXPECT_TRUE(!elab2->retained_ast_owners.empty());
  }

  // Run 3: RTL parameter override change (`dut_top #(.WIDTH(32))`) -> MUST invalidate `u_dut`!
  DesignSnapshotParams p3 = p2;
  p3.dut_width_override = 32;
  {
    auto cu3 = parse_shared("run3.sv", MakePartitionedDesignSource(p3));
    auto elab3 = sv::sema::Elaborate(cu3, {.top_module = "tb_top", .partition_cache = &cache});
    auto oracle3 = sv::sema::Elaborate(*cu3, {.top_module = "tb_top"});
    EXPECT_TRUE(elab3.has_value() && oracle3.has_value());
    if (!elab3.has_value() || !oracle3.has_value()) {
      return;
    }
    EXPECT_TRUE(elab3->partition_cache_invalidations >= 2u);
    EXPECT_EQ(ParamI64(FindInst(*elab3, "tb_top.u_dut"), "WIDTH").value_or(-1), 32);
    EXPECT_EQ(ParamI64(FindInst(*elab3, "tb_top.u_dut"), "EFF_W").value_or(-1), 48);
    EXPECT_EQ(ParamI64(FindInst(*elab3, "tb_top.u_dut.u_core"), "CORE_W").value_or(-1), 32);
    EXPECT_EQ(ParamI64(FindInst(*elab3, "tb_top.u_dut.u_core.u_alu"), "ALU_W").value_or(-1), 32);
    EXPECT_EQ(elab3->TotalInstances(), oracle3->TotalInstances());
    EXPECT_EQ(elab3->TotalSignals(), oracle3->TotalSignals());
  }

  // Run 4: Connected interface parameter change (`bus_if #(.BUS_W(24))`) -> MUST invalidate
  // `u_dut`!
  DesignSnapshotParams p4 = p3;
  p4.bus_width_override = 24;
  {
    auto cu4 = parse_shared("run4.sv", MakePartitionedDesignSource(p4));
    auto elab4 = sv::sema::Elaborate(cu4, {.top_module = "tb_top", .partition_cache = &cache});
    EXPECT_TRUE(elab4.has_value());
    if (!elab4.has_value()) {
      return;
    }
    // `tb_top`, `u_bus`, AND `u_dut` must all invalidate due to interface parameter boundary
    // change!
    EXPECT_TRUE(elab4->partition_cache_invalidations >= 3u);
    EXPECT_EQ(ParamI64(FindInst(*elab4, "tb_top.u_bus"), "BUS_W").value_or(-1), 24);
  }

  // Run 5: Interface body change (adding `sideband` signal to `bus_if`) -> MUST invalidate `u_dut`!
  DesignSnapshotParams p5 = p4;
  p5.change_bus_if_extra_sig = true;
  {
    auto cu5 = parse_shared("run5.sv", MakePartitionedDesignSource(p5));
    auto elab5 = sv::sema::Elaborate(cu5, {.top_module = "tb_top", .partition_cache = &cache});
    EXPECT_TRUE(elab5.has_value());
    if (!elab5.has_value()) {
      return;
    }
    EXPECT_TRUE(elab5->partition_cache_invalidations >= 3u);
  }

  // Run 6: RTL port signature change (`parity_o`) and imported `rtl_pkg::BASE_W` change -> MUST
  // invalidate `u_dut`!
  DesignSnapshotParams p6 = p5;
  p6.add_extra_dut_port = true;
  p6.rtl_pkg_w = 64;
  {
    auto cu6 = parse_shared("run6.sv", MakePartitionedDesignSource(p6));
    auto elab6 = sv::sema::Elaborate(cu6, {.top_module = "tb_top", .partition_cache = &cache});
    EXPECT_TRUE(elab6.has_value());
    if (!elab6.has_value()) {
      return;
    }
    EXPECT_TRUE(elab6->partition_cache_invalidations >= 2u);
    const auto* dut = FindInst(*elab6, "tb_top.u_dut");
    EXPECT_TRUE(dut != nullptr);
    if (dut != nullptr) {
      EXPECT_EQ(ParamI64(dut, "EFF_W").value_or(-1), 32 + 64);
      EXPECT_TRUE(std::ranges::any_of(dut->ports,
                                      [](const auto& port) { return port.name == "parity_o"; }));
    }
  }
}

// =============================================================================
// 4. IEEE 1800-2023 §19.5.2 Coverpoint Transition-Bin AST & Semantic Binding
// =============================================================================

void TestCoverpointTransitionBinsAstAndSema() {
  const std::string cov_src = R"(
package cov_pkg;
  typedef enum int {
    ST_IDLE = 0,
    ST_REQ  = 1,
    ST_ACK  = 2,
    ST_DONE = 3
  } fsm_state_e;

  localparam int REP_MIN = 1;
  localparam int REP_MAX = 3;

  covergroup pkg_cg(ref int s);
    cp_fsm: coverpoint s {
      bins t_enum = (ST_IDLE => ST_REQ => ST_ACK => ST_DONE);
      bins t_goto_param = (ST_IDLE => ST_REQ[->REP_MIN:REP_MAX] => ST_DONE);
    }
  endgroup
endpackage

module cov_tb;
  import cov_pkg::*;
  logic clk;
  logic [3:0] val;
  logic en;

  covergroup trans_cg @(posedge clk);
    cp_val: coverpoint val {
      bins t_single         = (0 => 1 => 2);
      bins t_list           = (0, 1 => 2, 3);
      bins t_range          = ([0:1], [4:5] => [2:3]);
      bins t_consec_fixed   = (3[*3]);
      bins t_consec_range   = (1 => 3[*2:4] => 5);
      bins t_goto_fixed     = (1 => 3[->2] => 5);
      bins t_goto_range     = (1 => 3[->1:3] => 5);
      bins t_nonconsec_fix  = (1 => 3[=2] => 5);
      bins t_nonconsec_rng  = (1 => 3[=1:3] => 5);
      bins t_multi_seq      = (0 => 1), (2 => 3);
      bins t_arr[]          = (0, 1 => 2, 3);
      bins t_fixed_arr[2]   = (0, 1 => 2, 3);
      ignore_bins ig_trans  = (7 => 0[*2]);
      illegal_bins il_trans = (6 => 7[->1:2] => 0) iff (en);
      wildcard bins wc_tr   = (4'b000? => 4'b111?);
      bins def_seq          = default sequence;
    }
  endgroup
endmodule
)";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  const sv::syntax::FeatureFlags cov_flags{.enable_crv = true, .enable_coverage = true};
  auto cu = sv::syntax::ParseSourceString(sm, "cov_trans.sv", cov_src, {}, cov_flags, &diags);
  EXPECT_TRUE(cu.has_value());
  EXPECT_EQ(diags.ErrorCount(), 0u);
  if (!cu.has_value()) {
    return;
  }

  auto elab = sv::sema::Elaborate(*cu, {.top_module = "cov_tb", .diagnostics = &diags});
  EXPECT_TRUE(elab.has_value());
  EXPECT_EQ(diags.ErrorCount(), 0u);
  if (!elab.has_value()) {
    return;
  }

  // Verify package covergroup transition bins bound cleanly with enum/localparam evaluation.
  EXPECT_EQ(elab->unit_bound_transition_bins.size(), 2u);
  auto find_bound = [](const std::vector<sv::sema::BoundTransitionBin>& bins,
                       std::string_view name) -> const sv::sema::BoundTransitionBin* {
    for (const auto& b : bins) {
      if (b.bin_name == name) {
        return &b;
      }
    }
    return nullptr;
  };
  if (const auto* b_enum = find_bound(elab->unit_bound_transition_bins, "t_enum");
      b_enum != nullptr) {
    EXPECT_EQ(b_enum->sequences.size(), 1u);
    EXPECT_EQ(b_enum->sequences[0].size(), 4u);
    EXPECT_EQ(b_enum->sequences[0][0].values[0].low, 0);
    EXPECT_EQ(b_enum->sequences[0][1].values[0].low, 1);
    EXPECT_EQ(b_enum->sequences[0][2].values[0].low, 2);
    EXPECT_EQ(b_enum->sequences[0][3].values[0].low, 3);
  }
  if (const auto* b_gp = find_bound(elab->unit_bound_transition_bins, "t_goto_param");
      b_gp != nullptr) {
    EXPECT_EQ(b_gp->sequences.size(), 1u);
    EXPECT_EQ(b_gp->sequences[0].size(), 3u);
    EXPECT_EQ(b_gp->sequences[0][1].repeat_kind, sv::sema::TransRepeatKind::kGoto);
    EXPECT_EQ(b_gp->sequences[0][1].min_repeat, 1u);
    EXPECT_EQ(b_gp->sequences[0][1].max_repeat, 3u);
  }

  // Verify all 16 module coverpoint transition bins parsed and semantically bound cleanly.
  const auto* top = FindInst(*elab, "cov_tb");
  EXPECT_TRUE(top != nullptr);
  if (top == nullptr) {
    return;
  }
  EXPECT_EQ(top->bound_transition_bins.size(), 16u);

  // 1. Single transition: `0 => 1 => 2`
  if (const auto* b = find_bound(top->bound_transition_bins, "t_single"); b != nullptr) {
    EXPECT_EQ(b->bin_kind, 6u);
    EXPECT_EQ(b->sequences.size(), 1u);
    EXPECT_EQ(b->sequences[0].size(), 3u);
    EXPECT_EQ(b->sequences[0][0].values[0].low, 0);
    EXPECT_EQ(b->sequences[0][1].values[0].low, 1);
    EXPECT_EQ(b->sequences[0][2].values[0].low, 2);
  } else {
    EXPECT_TRUE(false);
  }

  // 2. List transition: `(0, 1 => 2, 3)`
  if (const auto* b = find_bound(top->bound_transition_bins, "t_list"); b != nullptr) {
    EXPECT_EQ(b->sequences.size(), 1u);
    EXPECT_EQ(b->sequences[0].size(), 2u);
    EXPECT_EQ(b->sequences[0][0].values.size(), 2u);
    EXPECT_EQ(b->sequences[0][0].values[0].low, 0);
    EXPECT_EQ(b->sequences[0][0].values[1].low, 1);
    EXPECT_EQ(b->sequences[0][1].values.size(), 2u);
    EXPECT_EQ(b->sequences[0][1].values[0].low, 2);
    EXPECT_EQ(b->sequences[0][1].values[1].low, 3);
  } else {
    EXPECT_TRUE(false);
  }

  // 3. Range transition: `([0:1], [4:5] => [2:3])`
  if (const auto* b = find_bound(top->bound_transition_bins, "t_range"); b != nullptr) {
    EXPECT_EQ(b->sequences[0][0].values.size(), 2u);
    EXPECT_TRUE(b->sequences[0][0].values[0].is_range);
    EXPECT_EQ(b->sequences[0][0].values[0].low, 0);
    EXPECT_EQ(b->sequences[0][0].values[0].high, 1);
    EXPECT_EQ(b->sequences[0][0].values[1].low, 4);
    EXPECT_EQ(b->sequences[0][0].values[1].high, 5);
    EXPECT_EQ(b->sequences[0][1].values[0].low, 2);
    EXPECT_EQ(b->sequences[0][1].values[0].high, 3);
  } else {
    EXPECT_TRUE(false);
  }

  // 4. Consecutive repetition: `3[*3]` and `1 => 3[*2:4] => 5`
  if (const auto* b = find_bound(top->bound_transition_bins, "t_consec_fixed"); b != nullptr) {
    EXPECT_EQ(b->sequences[0].size(), 1u);
    EXPECT_EQ(b->sequences[0][0].repeat_kind, sv::sema::TransRepeatKind::kConsecutive);
    EXPECT_EQ(b->sequences[0][0].min_repeat, 3u);
    EXPECT_EQ(b->sequences[0][0].max_repeat, 3u);
  } else {
    EXPECT_TRUE(false);
  }
  if (const auto* b = find_bound(top->bound_transition_bins, "t_consec_range"); b != nullptr) {
    EXPECT_EQ(b->sequences[0].size(), 3u);
    EXPECT_EQ(b->sequences[0][1].repeat_kind, sv::sema::TransRepeatKind::kConsecutive);
    EXPECT_EQ(b->sequences[0][1].min_repeat, 2u);
    EXPECT_EQ(b->sequences[0][1].max_repeat, 4u);
  } else {
    EXPECT_TRUE(false);
  }

  // 5. Goto repetition: `3[->2]` and `3[->1:3]`
  if (const auto* b = find_bound(top->bound_transition_bins, "t_goto_fixed"); b != nullptr) {
    EXPECT_EQ(b->sequences[0][1].repeat_kind, sv::sema::TransRepeatKind::kGoto);
    EXPECT_EQ(b->sequences[0][1].min_repeat, 2u);
    EXPECT_EQ(b->sequences[0][1].max_repeat, 2u);
  } else {
    EXPECT_TRUE(false);
  }
  if (const auto* b = find_bound(top->bound_transition_bins, "t_goto_range"); b != nullptr) {
    EXPECT_EQ(b->sequences[0][1].repeat_kind, sv::sema::TransRepeatKind::kGoto);
    EXPECT_EQ(b->sequences[0][1].min_repeat, 1u);
    EXPECT_EQ(b->sequences[0][1].max_repeat, 3u);
  } else {
    EXPECT_TRUE(false);
  }

  // 6. Non-consecutive repetition: `3[=2]` and `3[=1:3]`
  if (const auto* b = find_bound(top->bound_transition_bins, "t_nonconsec_fix"); b != nullptr) {
    EXPECT_EQ(b->sequences[0][1].repeat_kind, sv::sema::TransRepeatKind::kNonConsecutive);
    EXPECT_EQ(b->sequences[0][1].min_repeat, 2u);
    EXPECT_EQ(b->sequences[0][1].max_repeat, 2u);
  } else {
    EXPECT_TRUE(false);
  }
  if (const auto* b = find_bound(top->bound_transition_bins, "t_nonconsec_rng"); b != nullptr) {
    EXPECT_EQ(b->sequences[0][1].repeat_kind, sv::sema::TransRepeatKind::kNonConsecutive);
    EXPECT_EQ(b->sequences[0][1].min_repeat, 1u);
    EXPECT_EQ(b->sequences[0][1].max_repeat, 3u);
  } else {
    EXPECT_TRUE(false);
  }

  // 7. Multi-sequence, array, fixed-size array, ignore, illegal, wildcard, default sequence.
  if (const auto* b = find_bound(top->bound_transition_bins, "t_multi_seq"); b != nullptr) {
    EXPECT_EQ(b->sequences.size(), 2u);
  } else {
    EXPECT_TRUE(false);
  }
  if (const auto* b = find_bound(top->bound_transition_bins, "t_arr"); b != nullptr) {
    EXPECT_EQ(b->bin_kind, 7u);
  } else {
    EXPECT_TRUE(false);
  }
  if (const auto* b = find_bound(top->bound_transition_bins, "t_fixed_arr"); b != nullptr) {
    EXPECT_EQ(b->bin_kind, 7u);
    EXPECT_TRUE(b->fixed_array_size.has_value());
    EXPECT_EQ(b->fixed_array_size.value_or(0u), 2u);
  } else {
    EXPECT_TRUE(false);
  }
  if (const auto* b = find_bound(top->bound_transition_bins, "ig_trans"); b != nullptr) {
    EXPECT_EQ(b->bin_kind, 8u);
  } else {
    EXPECT_TRUE(false);
  }
  if (const auto* b = find_bound(top->bound_transition_bins, "il_trans"); b != nullptr) {
    EXPECT_EQ(b->bin_kind, 9u);
  } else {
    EXPECT_TRUE(false);
  }
  if (const auto* b = find_bound(top->bound_transition_bins, "wc_tr"); b != nullptr) {
    EXPECT_TRUE(b->is_wildcard);
  } else {
    EXPECT_TRUE(false);
  }
  if (const auto* b = find_bound(top->bound_transition_bins, "def_seq"); b != nullptr) {
    EXPECT_EQ(b->bin_kind, 10u);
  } else {
    EXPECT_TRUE(false);
  }

  // Negative semantic validation: zero repeat count and inverted repeat range must error.
  const std::string bad_zero_rep = R"(
module bad_cov_zero;
  logic [3:0] v;
  covergroup cg;
    coverpoint v { bins b = (3[*0]); }
  endgroup
endmodule
)";
  {
    sv::syntax::SourceManager sm_bad;
    auto cu_bad = sv::syntax::ParseSourceString(sm_bad, "bad_zero.sv", bad_zero_rep, {}, cov_flags);
    EXPECT_TRUE(cu_bad.has_value());
    if (cu_bad.has_value()) {
      auto elab_bad = sv::sema::Elaborate(*cu_bad);
      EXPECT_TRUE(!elab_bad.has_value());
    }
  }

  const std::string bad_inv_rep = R"(
module bad_cov_inv;
  logic [3:0] v;
  covergroup cg;
    coverpoint v { bins b = (3[->4:2]); }
  endgroup
endmodule
)";
  {
    sv::syntax::SourceManager sm_bad;
    auto cu_bad = sv::syntax::ParseSourceString(sm_bad, "bad_inv.sv", bad_inv_rep, {}, cov_flags);
    EXPECT_TRUE(cu_bad.has_value());
    if (cu_bad.has_value()) {
      auto elab_bad = sv::sema::Elaborate(*cu_bad);
      EXPECT_TRUE(!elab_bad.has_value());
    }
  }
}

}  // namespace

int main() {
  TestBuiltinUpfPackageImportAndCalls();
  TestSvdbMultiLibraryPersistReloadAndElaborate();
  TestPartitionedIncrementalElaborationReuseAndInvalidation();
  TestCoverpointTransitionBinsAstAndSema();

  if (g_failures > 0) {
    std::fprintf(stderr, "FAILED with %d error(s)\n", g_failures);
    return 1;
  }
  std::printf("ALL UPF PKG / LOGICAL LIBS / PARTITIONED ELAB / TRANSITION BINS TESTS PASSED\n");
  return 0;
}
