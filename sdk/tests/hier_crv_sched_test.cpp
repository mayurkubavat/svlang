#include <cstdio>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "sv/base/diagnostic.hpp"
#include "sv/query/filelist.hpp"
#include "sv/sema/design_index.hpp"
#include "sv/sema/elab.hpp"
#include "sv/sema/type_resolver.hpp"
#include "sv/syntax/ast.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/source.hpp"
#include "sv/syntax/workspace_driver.hpp"

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
  if (!cond) {
    std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
    ++g_failures;
  }
}

#define EXPECT_TRUE(expr) Check(static_cast<bool>(expr), #expr, __LINE__)

std::filesystem::path MakeScratchDir(std::string_view tag) {
  const auto dir =
      std::filesystem::temp_directory_path() / ("svlang-cpp-hier-crv-sched-" + std::string(tag));
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir);
  return dir;
}

void WriteFile(const std::filesystem::path& p, std::string_view content) {
  std::filesystem::create_directories(p.parent_path());
  std::ofstream ofs(p, std::ios::binary);
  ofs << content;
}

const sv::sema::ElaboratedInstance* FindInstRec(const sv::sema::ElaboratedInstance& inst,
                                                std::string_view full_path) {
  if (inst.full_path == full_path) {
    return &inst;
  }
  for (const auto& ch : inst.children) {
    if (const auto* f = FindInstRec(ch, full_path); f != nullptr) {
      return f;
    }
  }
  return nullptr;
}

const sv::sema::ElaboratedInstance* FindInst(const sv::sema::ElaboratedDesign& design,
                                             std::string_view full_path) {
  for (const auto& r : design.roots) {
    if (const auto* f = FindInstRec(r, full_path); f != nullptr) {
      return f;
    }
  }
  return nullptr;
}

std::optional<int64_t> ParamI64(const sv::sema::ElaboratedDesign& design,
                                std::string_view inst_path, std::string_view pname) {
  const auto* inst = FindInst(design, inst_path);
  if (inst == nullptr) {
    return std::nullopt;
  }
  const auto it = inst->params.find(std::string(pname));
  if (it == inst->params.end()) {
    return std::nullopt;
  }
  const auto* lv = std::get_if<sv::Logic4>(&it->second);
  if (lv == nullptr) {
    return std::nullopt;
  }
  return static_cast<int64_t>(lv->Resize(64, true).ToU64().value_or(0));
}

const sv::sema::ElaboratedPortBinding* FindPortBinding(const sv::sema::ElaboratedInstance* inst,
                                                       std::string_view pname) {
  if (inst == nullptr) {
    return nullptr;
  }
  for (const auto& pb : inst->port_bindings) {
    if (pb.port_name == pname) {
      return &pb;
    }
  }
  return nullptr;
}

// =============================================================================
// SV-33.4-CONFIG-LIBMAP
// =============================================================================

void TestConfigLibmapViewSelection() {
  const auto dir = MakeScratchDir("config-libmap");
  WriteFile(dir / "rtl/alu.sv",
            "module alu #(parameter int IMPL = 1) (input logic a, output logic y);\n"
            "  assign y = a;\n"
            "endmodule\n"
            "module sub_cell #(parameter int VIEW = 10) (input logic x, output logic z);\n"
            "  assign z = x;\n"
            "endmodule\n");
  WriteFile(dir / "gate/alu.sv",
            "module alu #(parameter int IMPL = 2) (input logic a, output logic y);\n"
            "  assign y = ~a;\n"
            "endmodule\n"
            "module sub_cell #(parameter int VIEW = 20) (input logic x, output logic z);\n"
            "  assign z = ~x;\n"
            "endmodule\n");
  WriteFile(dir / "top.sv",
            "module wrap (input logic a, output logic y);\n"
            "  alu u_inner (.a(a), .y(y));\n"
            "endmodule\n"
            "module top (input logic a, output logic y0, output logic y1, output logic y2,\n"
            "            output logic y3);\n"
            "  alu u_rtl (.a(a), .y(y0));\n"
            "  alu u_gate (.a(a), .y(y1));\n"
            "  sub_cell u_sub (.x(a), .z(y2));\n"
            "  wrap u_wrap (.a(a), .y(y3));\n"
            "endmodule\n"
            "config cfg_mixed;\n"
            "  design top_lib.top;\n"
            "  default liblist rtl_lib top_lib;\n"
            "  instance top.u_gate use gate_lib.alu;\n"
            "  cell sub_cell liblist gate_lib;\n"
            "  instance top.u_wrap liblist gate_lib;\n"
            "endconfig\n"
            "config cfg_all_gate;\n"
            "  design top_lib.top;\n"
            "  default liblist gate_lib top_lib;\n"
            "endconfig\n");
  WriteFile(dir / "lib.map",
            "// IEEE 1800-2023 Clause 33.3 library map\n"
            "library rtl_lib rtl/*.sv;\n"
            "library gate_lib gate/*.sv;\n"
            "library top_lib top.sv;\n");

  const std::string lm = (dir / "lib.map").string();
  const std::string top = (dir / "top.sv").string();
  const std::vector<std::string_view> args = {"-libmap", lm, top};
  auto fl = sv::query::ParseFilelistArgs(args);
  EXPECT_TRUE(fl.has_value());
  if (!fl.has_value()) {
    return;
  }
  EXPECT_TRUE(fl->lib_maps.size() == 1u);

  sv::syntax::SourceManager sm;
  auto unit = sv::syntax::LoadCompilationUnitFromFilelist(*fl, sm);
  EXPECT_TRUE(unit.has_value());
  if (!unit.has_value()) {
    return;
  }

  auto mixed = sv::sema::Elaborate(*unit, {.config_name = "cfg_mixed"});
  EXPECT_TRUE(mixed.has_value());
  if (mixed.has_value()) {
    const auto* top_i = FindInst(*mixed, "top");
    const auto* rtl_i = FindInst(*mixed, "top.u_rtl");
    const auto* gate_i = FindInst(*mixed, "top.u_gate");
    const auto* sub_i = FindInst(*mixed, "top.u_sub");
    const auto* inner_i = FindInst(*mixed, "top.u_wrap.u_inner");
    EXPECT_TRUE(top_i != nullptr && top_i->library_name == "top_lib");
    EXPECT_TRUE(rtl_i != nullptr && rtl_i->library_name == "rtl_lib");
    EXPECT_TRUE(gate_i != nullptr && gate_i->library_name == "gate_lib");
    EXPECT_TRUE(sub_i != nullptr && sub_i->library_name == "gate_lib");
    EXPECT_TRUE(inner_i != nullptr && inner_i->library_name == "gate_lib");
    EXPECT_TRUE(ParamI64(*mixed, "top.u_rtl", "IMPL") == 1);
    EXPECT_TRUE(ParamI64(*mixed, "top.u_gate", "IMPL") == 2);
    EXPECT_TRUE(ParamI64(*mixed, "top.u_sub", "VIEW") == 20);
    EXPECT_TRUE(ParamI64(*mixed, "top.u_wrap.u_inner", "IMPL") == 2);
  }

  auto all_gate = sv::sema::Elaborate(*unit, {.config_name = "cfg_all_gate"});
  EXPECT_TRUE(all_gate.has_value());
  if (all_gate.has_value()) {
    EXPECT_TRUE(ParamI64(*all_gate, "top.u_rtl", "IMPL") == 2);
    EXPECT_TRUE(ParamI64(*all_gate, "top.u_gate", "IMPL") == 2);
    EXPECT_TRUE(ParamI64(*all_gate, "top.u_sub", "VIEW") == 20);
    EXPECT_TRUE(ParamI64(*all_gate, "top.u_wrap.u_inner", "IMPL") == 2);
  }

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

// =============================================================================
// SV-33.7-LIB-CELL-SEARCH
// =============================================================================

void TestLibCellSearchCelldefineAndMultiView() {
  const auto dir = MakeScratchDir("lib-cell-search");
  WriteFile(dir / "prim_lib.v",
            "`celldefine\n"
            "module prim_buf #(parameter int DRIVE = 4) (input wire a, output wire y);\n"
            "  assign y = a;\n"
            "endmodule\n"
            "`endcelldefine\n"
            "module non_cell_helper (input wire a, output wire y);\n"
            "  assign y = a;\n"
            "endmodule\n"
            "`celldefine\n"
            "module reset_cell (input wire a, output wire y);\n"
            "  assign y = a;\n"
            "endmodule\n"
            "`resetall\n"
            "module post_reset_mod (input wire a, output wire y);\n"
            "  assign y = a;\n"
            "endmodule\n");
  WriteFile(dir / "stdcells/inv_cell.sv",
            "`celldefine\n"
            "module inv_cell #(parameter int STRENGTH = 2) (input wire a, output wire y);\n"
            "  prim_buf #(.DRIVE(STRENGTH)) u_drv (.a(a), .y(y));\n"
            "endmodule\n"
            "`endcelldefine\n");
  WriteFile(dir / "alt_lib/inv_cell.sv",
            "`celldefine\n"
            "module inv_cell #(parameter int STRENGTH = 9) (input wire a, output wire y);\n"
            "  assign y = ~a;\n"
            "endmodule\n"
            "`endcelldefine\n");
  WriteFile(dir / "lib.map", "library alt_lib alt_lib/*.sv;\n");
  WriteFile(dir / "top.sv",
            "module top (input wire a, output wire y0, output wire y1, output wire y2,\n"
            "            output wire y3, output wire y4);\n"
            "  inv_cell u_std (.a(a), .y(y0));\n"
            "  inv_cell u_alt (.a(a), .y(y1));\n"
            "  non_cell_helper u_nc (.a(a), .y(y2));\n"
            "  reset_cell u_rc (.a(a), .y(y3));\n"
            "  post_reset_mod u_pr (.a(a), .y(y4));\n"
            "endmodule\n"
            "config cfg_cells;\n"
            "  design work.top;\n"
            "  default liblist work;\n"
            "  instance top.u_alt use alt_lib.inv_cell;\n"
            "endconfig\n");

  const std::string vfile = (dir / "prim_lib.v").string();
  const std::string ydir = (dir / "stdcells").string();
  const std::string lm = (dir / "lib.map").string();
  const std::string top = (dir / "top.sv").string();
  const std::vector<std::string_view> args = {"-v",      vfile, "-y", ydir, "+libext+.sv+.v",
                                              "-libmap", lm,    top};
  auto fl = sv::query::ParseFilelistArgs(args);
  EXPECT_TRUE(fl.has_value());
  if (!fl.has_value()) {
    return;
  }

  sv::syntax::SourceManager sm;
  auto unit = sv::syntax::LoadCompilationUnitFromFilelist(*fl, sm);
  EXPECT_TRUE(unit.has_value());
  if (!unit.has_value()) {
    return;
  }

  auto elab = sv::sema::Elaborate(*unit, {.config_name = "cfg_cells"});
  EXPECT_TRUE(elab.has_value());
  if (elab.has_value()) {
    const auto* u_std = FindInst(*elab, "top.u_std");
    const auto* u_drv = FindInst(*elab, "top.u_std.u_drv");
    const auto* u_alt = FindInst(*elab, "top.u_alt");
    const auto* u_rc = FindInst(*elab, "top.u_rc");
    const auto* u_nc = FindInst(*elab, "top.u_nc");
    const auto* u_pr = FindInst(*elab, "top.u_pr");
    EXPECT_TRUE(u_std != nullptr && u_std->is_cell && u_std->library_name == "work");
    EXPECT_TRUE(u_drv != nullptr && u_drv->is_cell);
    EXPECT_TRUE(u_alt != nullptr && u_alt->is_cell && u_alt->library_name == "alt_lib");
    EXPECT_TRUE(u_rc != nullptr && u_rc->is_cell);
    EXPECT_TRUE(u_nc != nullptr && !u_nc->is_cell);
    EXPECT_TRUE(u_pr != nullptr && !u_pr->is_cell);
    EXPECT_TRUE(ParamI64(*elab, "top.u_std", "STRENGTH") == 2);
    EXPECT_TRUE(ParamI64(*elab, "top.u_std.u_drv", "DRIVE") == 2);
    EXPECT_TRUE(ParamI64(*elab, "top.u_alt", "STRENGTH") == 9);
  }

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

// =============================================================================
// SV-23.11-BIND-TARGETS
// =============================================================================

void TestBindModuleTypeAndInstanceList() {
  sv::syntax::SourceManager sm;
  const std::string src = R"sv(
module mon #(parameter int TAG = 0) (input logic d);
endmodule

module leaf (input logic d);
endmodule

module sub (input logic d);
  leaf u_b (.d(d));
endmodule

module top (input logic d);
  leaf u_a (.d(d));
  leaf u_c (.d(d));
  sub  u_sub (.d(d));
  bind leaf mon #(.TAG(1)) u_all (.d(d));
  bind leaf : u_a, u_sub.u_b mon #(.TAG(2)) u_sel (.d(d));
  bind top.u_c mon #(.TAG(3)) u_path (.d(d));
endmodule
)sv";
  auto unit = sv::syntax::ParseSourceString(sm, "bind_targets.sv", src);
  EXPECT_TRUE(unit.has_value());
  if (!unit.has_value()) {
    return;
  }
  auto elab = sv::sema::Elaborate(*unit, {.top_module = "top"});
  EXPECT_TRUE(elab.has_value());
  if (elab.has_value()) {
    EXPECT_TRUE(ParamI64(*elab, "top.u_a.u_all", "TAG") == 1);
    EXPECT_TRUE(ParamI64(*elab, "top.u_c.u_all", "TAG") == 1);
    EXPECT_TRUE(ParamI64(*elab, "top.u_sub.u_b.u_all", "TAG") == 1);

    EXPECT_TRUE(ParamI64(*elab, "top.u_a.u_sel", "TAG") == 2);
    EXPECT_TRUE(ParamI64(*elab, "top.u_sub.u_b.u_sel", "TAG") == 2);
    EXPECT_TRUE(FindInst(*elab, "top.u_c.u_sel") == nullptr);

    EXPECT_TRUE(ParamI64(*elab, "top.u_c.u_path", "TAG") == 3);
    EXPECT_TRUE(FindInst(*elab, "top.u_a.u_path") == nullptr);
  }
}

// =============================================================================
// SV-23.11-BIND-GENERATE
// =============================================================================

void TestBindInsideAndTargetingGenerate() {
  sv::syntax::SourceManager sm;
  const std::string src = R"sv(
module probe #(parameter int ID = 0, parameter int W = 4) (
  input logic [W-1:0] sig
);
endmodule

module lane #(parameter int LANE_W = 8) (
  input logic [LANE_W-1:0] d
);
endmodule

module top #(parameter int EN = 1, parameter int MODE = 2) (
  input logic [7:0] bus0,
  input logic [7:0] bus1
);
  for (genvar i = 0; i < 2; i = i + 1) begin : g_arr
    lane #(.LANE_W(4 + i * 4)) u_lane (.d(i == 0 ? bus0[3:0] : bus1));
    bind u_lane probe #(.ID(200 + i), .W(LANE_W)) u_local_probe (.sig(d));
    if (i == 1) begin : g_nested
      bind u_lane probe #(.ID(300 + i), .W(LANE_W)) u_nested_probe (.sig(d));
    end
  end

  if (EN) begin
    lane #(.LANE_W(6)) u_anon (.d(bus0[5:0]));
  end

  for (genvar k = 0; k < 2; k = k + 1) begin : g_bind
    if (EN) begin : g_en
      bind g_arr[k].u_lane probe #(.ID(100 + k), .W(LANE_W)) u_for_probe (.sig(d));
    end else begin : g_dis
      bind g_arr[k].u_lane probe #(.ID(999), .W(LANE_W)) u_dead_probe (.sig(d));
    end
  end

  case (MODE)
    2: begin : g_mode2
      bind genblk2.u_anon probe #(.ID(42), .W(LANE_W)) u_case_probe (.sig(d));
    end
    default: begin : g_other
      bind genblk2.u_anon probe #(.ID(99), .W(LANE_W)) u_other_probe (.sig(d));
    end
  endcase
endmodule
)sv";
  auto unit = sv::syntax::ParseSourceString(sm, "bind_gen.sv", src);
  EXPECT_TRUE(unit.has_value());
  if (!unit.has_value()) {
    return;
  }
  auto elab = sv::sema::Elaborate(*unit, {.top_module = "top"});
  EXPECT_TRUE(elab.has_value());
  if (elab.has_value()) {
    EXPECT_TRUE(ParamI64(*elab, "top.g_arr[0].u_lane.u_for_probe", "ID") == 100);
    EXPECT_TRUE(ParamI64(*elab, "top.g_arr[0].u_lane.u_for_probe", "W") == 4);
    EXPECT_TRUE(ParamI64(*elab, "top.g_arr[1].u_lane.u_for_probe", "ID") == 101);
    EXPECT_TRUE(ParamI64(*elab, "top.g_arr[1].u_lane.u_for_probe", "W") == 8);

    EXPECT_TRUE(ParamI64(*elab, "top.g_arr[0].u_lane.u_local_probe", "ID") == 200);
    EXPECT_TRUE(ParamI64(*elab, "top.g_arr[1].u_lane.u_local_probe", "ID") == 201);
    EXPECT_TRUE(ParamI64(*elab, "top.g_arr[1].u_lane.u_nested_probe", "ID") == 301);
    EXPECT_TRUE(FindInst(*elab, "top.g_arr[0].u_lane.u_nested_probe") == nullptr);

    EXPECT_TRUE(ParamI64(*elab, "top.genblk2.u_anon.u_case_probe", "ID") == 42);
    EXPECT_TRUE(ParamI64(*elab, "top.genblk2.u_anon.u_case_probe", "W") == 6);

    EXPECT_TRUE(FindInst(*elab, "top.g_arr[0].u_lane.u_dead_probe") == nullptr);
    EXPECT_TRUE(FindInst(*elab, "top.genblk2.u_anon.u_other_probe") == nullptr);
  }
}

// =============================================================================
// SV-23.8-UPWARD-XMR
// =============================================================================

void TestUpwardXmrRootUnitGenerateAndSubprograms() {
  sv::syntax::SourceManager sm;
  const std::string src = R"sv(
function automatic logic [7:0] unit_inc(input logic [7:0] v);
  return v + 8'h10;
endfunction

class helper_c;
  extern function int calc(int x);
endclass

function int helper_c::calc(int x);
  return x + 1;
endfunction

module leaf (input logic [7:0] a);
endmodule

module mid_mod (input logic [7:0] a);
  logic [7:0] mid_sig;
  function automatic logic [7:0] mid_fn(input logic [7:0] x);
    return x ^ 8'h55;
  endfunction
  for (genvar i = 0; i < 1; i = i + 1) begin : g_outer
    if (1) begin : inner
      logic [7:0] gen_sig;
      leaf u_leaf (.a(a));
    end
  end
endmodule

module top (input logic [7:0] a);
  logic [7:0] top_sig;
  function automatic logic [7:0] top_fn(input logic [7:0] x);
    return x + 8'h03;
  endfunction
  for (genvar j = 0; j < 2; j = j + 1) begin
    logic [7:0] peer_sig;
  end
  mid_mod u_mid (.a(a));
endmodule
)sv";
  auto unit = sv::syntax::ParseSourceString(sm, "upward_xmr.sv", src);
  EXPECT_TRUE(unit.has_value());
  if (!unit.has_value()) {
    return;
  }

  // Out-of-block class method definition links cleanly in DesignIndex.
  const sv::sema::DesignIndex index = sv::sema::DesignIndex::Build(*unit);
  const auto* cls = index.FindClass("helper_c");
  EXPECT_TRUE(cls != nullptr);
  if (cls != nullptr) {
    const auto mr = index.FindMember(cls->id, "calc");
    EXPECT_TRUE(mr.kind == sv::sema::ClassMemberResult::Kind::kMethod && mr.method != nullptr &&
                mr.method->proto_decl != nullptr && mr.method->impl_decl != nullptr);
  }

  auto elab = sv::sema::Elaborate(*unit, {.top_module = "top"});
  EXPECT_TRUE(elab.has_value());
  if (elab.has_value()) {
    const auto* leaf_i = FindInst(*elab, "top.u_mid.g_outer[0].inner.u_leaf");
    EXPECT_TRUE(leaf_i != nullptr);
    if (leaf_i != nullptr) {
      const auto* s_up_inst = elab->ResolveHierarchicalSignal(*leaf_i, "", "u_mid.mid_sig");
      const auto* s_up_mod = elab->ResolveHierarchicalSignal(*leaf_i, "", "mid_mod.mid_sig");
      const auto* s_up_top = elab->ResolveHierarchicalSignal(*leaf_i, "", "top.top_sig");
      const auto* s_up_gen = elab->ResolveHierarchicalSignal(*leaf_i, "", "inner.gen_sig");
      const auto* s_root =
          elab->ResolveHierarchicalSignal(*leaf_i, "", "$root.top.genblk1[1].peer_sig");
      EXPECT_TRUE(s_up_inst != nullptr && s_up_inst->name == "mid_sig");
      EXPECT_TRUE(s_up_mod != nullptr && s_up_mod == s_up_inst);
      EXPECT_TRUE(s_up_top != nullptr && s_up_top->name == "top_sig");
      EXPECT_TRUE(s_up_gen != nullptr && s_up_gen->name == "g_outer[0].inner.gen_sig");
      EXPECT_TRUE(s_root != nullptr && s_root->name == "genblk1[1].peer_sig");

      const auto* f_mid = elab->ResolveHierarchicalSubprogram(*leaf_i, "", "mid_mod.mid_fn");
      const auto* f_top = elab->ResolveHierarchicalSubprogram(*leaf_i, "", "$root.top.top_fn");
      const auto* f_unit = elab->ResolveHierarchicalSubprogram(*leaf_i, "", "$unit::unit_inc");
      EXPECT_TRUE(f_mid != nullptr && f_mid->name == "mid_fn");
      EXPECT_TRUE(f_top != nullptr && f_top->name == "top_fn");
      EXPECT_TRUE(f_unit != nullptr && f_unit->name == "unit_inc");
    }
  }
}

// =============================================================================
// SV-23.3-INOUT-REF-COLLAPSE
// =============================================================================

void TestInoutCollapsingRefAliasingAndImplicitPorts() {
  sv::syntax::SourceManager sm;
  const std::string good_src = R"sv(
module io_child (
  input  logic       clk,
  inout  wire  [7:0] pad,
  ref    logic [7:0] shared_var,
  output logic [7:0] obs
);
  assign obs = shared_var;
endmodule

module top;
  logic       clk;
  wire  [7:0] pad;
  logic [7:0] shared_var;
  logic [7:0] obs;
  logic [7:0] obs2;

  io_child u_named (.clk, .pad, .shared_var, .obs(obs));
  io_child u_wild (.*, .obs(obs2));
endmodule
)sv";
  auto unit = sv::syntax::ParseSourceString(sm, "inout_ref_good.sv", good_src);
  EXPECT_TRUE(unit.has_value());
  if (unit.has_value()) {
    auto elab = sv::sema::Elaborate(*unit, {.top_module = "top"});
    EXPECT_TRUE(elab.has_value());
    if (elab.has_value()) {
      for (std::string_view p : {"top.u_named", "top.u_wild"}) {
        const auto* ci = FindInst(*elab, p);
        EXPECT_TRUE(ci != nullptr);
        const auto* pad_b = FindPortBinding(ci, "pad");
        const auto* ref_b = FindPortBinding(ci, "shared_var");
        EXPECT_TRUE(pad_b != nullptr && pad_b->is_collapsed_inout && pad_b->is_implicit &&
                    pad_b->parent_signal_name == "pad");
        EXPECT_TRUE(ref_b != nullptr && ref_b->is_ref_alias && ref_b->is_implicit &&
                    ref_b->parent_signal_name == "shared_var");
      }
    }
  }

  // Negative cases: inout to var, ref to net, ref width mismatch, undeclared `.name`.
  const std::vector<std::pair<std::string, std::string>> bad_cases = {
      {"inout_var.sv",
       "module c(inout wire [7:0] pad); endmodule\n"
       "module top; logic [7:0] v; c u(.pad(v)); endmodule\n"},
      {"inout_lit.sv",
       "module c(inout wire [7:0] pad); endmodule\n"
       "module top; c u(.pad(8'h00)); endmodule\n"},
      {"ref_net.sv",
       "module c(ref logic [7:0] r); endmodule\n"
       "module top; wire [7:0] w; c u(.r(w)); endmodule\n"},
      {"ref_width.sv",
       "module c(ref logic [7:0] r); endmodule\n"
       "module top; logic [3:0] v; c u(.r(v)); endmodule\n"},
      {"implicit_missing.sv",
       "module c(input logic clk); endmodule\n"
       "module top; c u(.clk); endmodule\n"},
  };
  for (const auto& [fname, bsrc] : bad_cases) {
    sv::syntax::SourceManager bsm;
    auto bu = sv::syntax::ParseSourceString(bsm, fname, bsrc);
    EXPECT_TRUE(bu.has_value());
    if (bu.has_value()) {
      auto be = sv::sema::Elaborate(*bu, {.top_module = "top"});
      EXPECT_TRUE(!be.has_value());
    }
  }
}

// =============================================================================
// SV-27.5-GEN-ARRAY-SLICE
// =============================================================================

void TestInstanceInterfaceArraySlicingFanoutAndVif() {
  sv::syntax::SourceManager sm;
  const std::string src = R"sv(
interface bus_if #(parameter int W = 8);
  logic [W-1:0] data;
endinterface

class drv_c #(type VIF = int);
  VIF vif;
endclass

module lane (
  input  logic       clk,
  input  logic [3:0] din,
  output logic [3:0] dout
);
  assign dout = din;
endmodule

module top;
  logic        clk;
  logic [15:0] bus16;
  logic [15:0] out_desc;
  logic [15:0] out_asc;

  lane u_desc[3:0] (.clk(clk), .din(bus16), .dout(out_desc));
  lane u_asc[0:3]  (.clk(clk), .din(bus16), .dout(out_asc));

  bus_if #(.W(8)) ifs[0:3] ();
  drv_c #(virtual bus_if #(.W(8))) drv;
endmodule
)sv";
  auto unit = sv::syntax::ParseSourceString(sm, "array_slice.sv", src);
  EXPECT_TRUE(unit.has_value());
  if (!unit.has_value()) {
    return;
  }
  auto elab = sv::sema::Elaborate(*unit, {.top_module = "top"});
  EXPECT_TRUE(elab.has_value());
  if (elab.has_value()) {
    // Descending `u_desc[3:0]`: [0]->lsb 0, [1]->4, [2]->8, [3]->12.
    for (int i = 0; i < 4; ++i) {
      const auto* inst = FindInst(*elab, "top.u_desc[" + std::to_string(i) + "]");
      EXPECT_TRUE(inst != nullptr);
      const auto* clk_b = FindPortBinding(inst, "clk");
      const auto* din_b = FindPortBinding(inst, "din");
      EXPECT_TRUE(clk_b != nullptr && clk_b->is_array_scalar_fanout);
      EXPECT_TRUE(din_b != nullptr && din_b->array_slice_lsb.has_value() &&
                  *din_b->array_slice_lsb == static_cast<uint32_t>(i * 4) &&
                  din_b->array_slice_width == 4u);
    }
    // Ascending `u_asc[0:3]`: [0]->lsb 12, [1]->8, [2]->4, [3]->0.
    for (int i = 0; i < 4; ++i) {
      const auto* inst = FindInst(*elab, "top.u_asc[" + std::to_string(i) + "]");
      EXPECT_TRUE(inst != nullptr);
      const auto* din_b = FindPortBinding(inst, "din");
      EXPECT_TRUE(din_b != nullptr && din_b->array_slice_lsb.has_value() &&
                  *din_b->array_slice_lsb == static_cast<uint32_t>((3 - i) * 4) &&
                  din_b->array_slice_width == 4u);
    }
    // Parameterized interface array `ifs[0:3]` elaborated with W = 8.
    for (int i = 0; i < 4; ++i) {
      const auto* if_i = FindInst(*elab, "top.ifs[" + std::to_string(i) + "]");
      EXPECT_TRUE(if_i != nullptr && if_i->is_interface);
      EXPECT_TRUE(ParamI64(*elab, "top.ifs[" + std::to_string(i) + "]", "W") == 8);
    }
    // Parameterized virtual interface class specialization discovered.
    bool saw_vif_spec = false;
    for (const auto& [k, spec] : elab->class_specializations) {
      (void)k;
      if (spec.base_class_name == "drv_c" && !spec.args.empty() && spec.args[0].is_type &&
          spec.args[0].type_val.kind == sv::syntax::BaseTypeKind::kVirtualInterface) {
        saw_vif_spec = true;
      }
    }
    EXPECT_TRUE(saw_vif_spec);
  }

  // Negative width mismatch on instance array.
  sv::syntax::SourceManager bsm;
  auto bu = sv::syntax::ParseSourceString(
      bsm, "array_bad.sv",
      "module lane(input logic [3:0] din); endmodule\n"
      "module top; logic [11:0] bad; lane u[3:0](.din(bad)); endmodule\n");
  EXPECT_TRUE(bu.has_value());
  if (bu.has_value()) {
    auto be = sv::sema::Elaborate(*bu, {.top_module = "top"});
    EXPECT_TRUE(!be.has_value());
  }
}

// =============================================================================
// SV-23.10-DEFPARAM-PRECEDENCE
// =============================================================================

void TestDefparamPrecedenceAndNestedGenerate() {
  sv::syntax::SourceManager sm;
  const std::string src = R"sv(
module leaf #(parameter int BASE = 1, localparam int DERIVED = BASE * 10) ();
endmodule

module top;
  leaf #(.BASE(4)) u_ov ();
  defparam u_ov.BASE = 12;

  for (genvar i = 0; i < 2; i = i + 1) begin : g_lane
    leaf #(.BASE(3)) u_lane ();
    if (i == 1) begin : g_ov
      defparam u_lane.BASE = 7;
    end
  end
endmodule
)sv";
  auto unit = sv::syntax::ParseSourceString(sm, "defparam_prec.sv", src);
  EXPECT_TRUE(unit.has_value());
  if (!unit.has_value()) {
    return;
  }
  auto elab = sv::sema::Elaborate(*unit, {.top_module = "top"});
  EXPECT_TRUE(elab.has_value());
  if (elab.has_value()) {
    EXPECT_TRUE(ParamI64(*elab, "top.u_ov", "BASE") == 12);
    EXPECT_TRUE(ParamI64(*elab, "top.u_ov", "DERIVED") == 120);
    EXPECT_TRUE(ParamI64(*elab, "top.g_lane[0].u_lane", "BASE") == 3);
    EXPECT_TRUE(ParamI64(*elab, "top.g_lane[0].u_lane", "DERIVED") == 30);
    EXPECT_TRUE(ParamI64(*elab, "top.g_lane[1].u_lane", "BASE") == 7);
    EXPECT_TRUE(ParamI64(*elab, "top.g_lane[1].u_lane", "DERIVED") == 70);
  }
}

// =============================================================================
// SV-18.5.10-SOLVE-BEFORE-DIST
// =============================================================================

void TestSolveBeforeAndDistConstraints() {
  sv::syntax::SourceManager sm;
  const std::string src = R"sv(
class pkt_c;
  rand bit [7:0] mode;
  rand bit [7:0] len;
  rand bit [7:0] q[$];
  constraint c_order_dist {
    solve mode, q.size() before len;
    mode dist { 8'h00 := 5, [8'h01:8'h04] :/ 20, default := 1 };
    (len dist { [1:4] := 2, [5:8] :/ 4 });
  }
endclass
module top;
  pkt_c p;
endmodule
)sv";
  const sv::syntax::FeatureFlags flags{.enable_crv = true};
  auto unit = sv::syntax::ParseSourceString(sm, "solve_dist.sv", src, {}, flags);
  EXPECT_TRUE(unit.has_value());
  if (!unit.has_value()) {
    return;
  }

  const sv::sema::DesignIndex idx = sv::sema::DesignIndex::Build(*unit);
  const auto* cls = idx.FindClass("pkt_c");
  EXPECT_TRUE(cls != nullptr && cls->decl != nullptr);
  if (cls != nullptr && cls->decl != nullptr) {
    EXPECT_TRUE(cls->decl->constraints.size() == 1u);
    const auto& items = cls->decl->constraints[0].items;
    EXPECT_TRUE(items.size() == 3u);
    if (items.size() == 3u) {
      const auto* so = std::get_if<sv::syntax::AstSolveOrder>(&items[0].node);
      EXPECT_TRUE(so != nullptr && so->before.size() == 2u && so->after.size() == 1u);
      if (so != nullptr && so->before.size() == 2u && so->after.size() == 1u) {
        EXPECT_TRUE(so->before[0] == "mode");
        EXPECT_TRUE(so->before[1] == "q.size()");
        EXPECT_TRUE(so->after[0] == "len");
      }

      const auto* d1 = std::get_if<sv::syntax::AstDistConstraint>(&items[1].node);
      EXPECT_TRUE(d1 != nullptr && d1->items.size() == 3u);
      if (d1 != nullptr && d1->items.size() == 3u) {
        EXPECT_TRUE(!d1->items[0].is_per_range && !d1->items[0].is_default);
        EXPECT_TRUE(d1->items[1].is_per_range && d1->items[1].high != nullptr);
        EXPECT_TRUE(d1->items[2].is_default && !d1->items[2].is_per_range);
      }

      const auto* d2 = std::get_if<sv::syntax::AstDistConstraint>(&items[2].node);
      EXPECT_TRUE(d2 != nullptr && d2->items.size() == 2u);
      if (d2 != nullptr && d2->items.size() == 2u) {
        EXPECT_TRUE(!d2->items[0].is_per_range && d2->items[1].is_per_range);
      }
    }
  }
}

// =============================================================================
// SV-18.5.14-SOFT-INHERITANCE
// =============================================================================

void TestSoftDisableSoftInheritanceAndInlineWith() {
  sv::syntax::SourceManager sm;
  const std::string src = R"sv(
class base_tx;
  rand int addr;
  rand int burst;
  constraint c_base {
    soft addr inside {[0:15]};
    soft burst == 4;
  }
endclass

class ext_tx extends base_tx;
  constraint c_ext {
    disable soft addr;
    soft burst == 8;
    addr inside {[16:31]};
  }
endclass

module top;
  ext_tx tx;
  initial begin
    tx = new();
    void'(tx.randomize() with {
      disable soft burst;
      burst == 16;
    });
  end
endmodule
)sv";
  const sv::syntax::FeatureFlags flags{.enable_crv = true};
  auto unit = sv::syntax::ParseSourceString(sm, "soft_inh.sv", src, {}, flags);
  EXPECT_TRUE(unit.has_value());
  if (!unit.has_value()) {
    return;
  }

  const sv::sema::DesignIndex idx = sv::sema::DesignIndex::Build(*unit);
  const auto* base_cls = idx.FindClass("base_tx");
  const auto* ext_cls = idx.FindClass("ext_tx");
  EXPECT_TRUE(base_cls != nullptr && ext_cls != nullptr);
  if (base_cls != nullptr && ext_cls != nullptr) {
    EXPECT_TRUE(ext_cls->base_class_id == base_cls->id);
    EXPECT_TRUE(base_cls->decl->constraints.size() == 1u &&
                base_cls->decl->constraints[0].items.size() == 2u);
    const auto* b0 =
        std::get_if<sv::syntax::AstConstraintExpr>(&base_cls->decl->constraints[0].items[0].node);
    const auto* b1 =
        std::get_if<sv::syntax::AstConstraintExpr>(&base_cls->decl->constraints[0].items[1].node);
    EXPECT_TRUE(b0 != nullptr && b0->is_soft && !b0->is_disable_soft);
    EXPECT_TRUE(b1 != nullptr && b1->is_soft && !b1->is_disable_soft);

    EXPECT_TRUE(ext_cls->decl->constraints.size() == 1u &&
                ext_cls->decl->constraints[0].items.size() == 3u);
    const auto* e0 =
        std::get_if<sv::syntax::AstConstraintExpr>(&ext_cls->decl->constraints[0].items[0].node);
    const auto* e1 =
        std::get_if<sv::syntax::AstConstraintExpr>(&ext_cls->decl->constraints[0].items[1].node);
    EXPECT_TRUE(e0 != nullptr && e0->is_disable_soft && e0->expr != nullptr);
    if (e0 != nullptr && e0->expr != nullptr) {
      const auto* id = std::get_if<sv::syntax::IdentExpr>(&e0->expr->node);
      EXPECT_TRUE(id != nullptr && id->name == "addr");
    }
    EXPECT_TRUE(e1 != nullptr && e1->is_soft);
  }

  // Verify inline `tx.randomize() with { disable soft burst; burst == 16; }` preserved in AST.
  bool found_inline_disable_soft = false;
  for (const auto& mod : unit->modules) {
    if (mod.name != "top") {
      continue;
    }
    for (const auto& item : mod.items) {
      const auto* proc = std::get_if<sv::syntax::ProcessDecl>(&item.node);
      if (proc == nullptr || proc->body == nullptr) {
        continue;
      }
      const auto* blk = std::get_if<sv::syntax::BlockStmt>(&proc->body->node);
      if (blk == nullptr || blk->stmts.size() < 2u) {
        continue;
      }
      const auto* es = std::get_if<sv::syntax::ExprStmt>(&blk->stmts[1]->node);
      if (es == nullptr || es->expr == nullptr) {
        continue;
      }
      const auto* cast = std::get_if<sv::syntax::CastExpr>(&es->expr->node);
      const sv::syntax::Expr* call_node = (cast != nullptr) ? cast->operand.get() : es->expr.get();
      const auto* call =
          (call_node != nullptr) ? std::get_if<sv::syntax::CallExpr>(&call_node->node) : nullptr;
      if (call != nullptr && call->has_with_clause && call->with_constraints.size() == 2u) {
        const auto* ds =
            std::get_if<sv::syntax::AstConstraintExpr>(&call->with_constraints[0].node);
        if (ds != nullptr && ds->is_disable_soft && ds->expr != nullptr) {
          const auto* id = std::get_if<sv::syntax::IdentExpr>(&ds->expr->node);
          if (id != nullptr && id->name == "burst") {
            found_inline_disable_soft = true;
          }
        }
      }
    }
  }
  EXPECT_TRUE(found_inline_disable_soft);
}

// =============================================================================
// SV-18.5.8.2-ARRAY-REDUCE-CONSTR
// =============================================================================

void TestArrayReductionMethodsInConstraints() {
  sv::syntax::SourceManager sm;
  const std::string src = R"sv(
typedef struct packed {
  bit [7:0] w;
  bit [7:0] tag;
} entry_t;

class reduce_c;
  rand bit [3:0] arr[4];
  rand entry_t   entries[4];
  constraint c_red {
    arr.sum() with (int'(item)) == 32;
    arr.product() with (int'(item + 1)) < 1000;
    arr.and() with (item) == 4'h0;
    arr.or() with (item) != 4'h0;
    arr.xor() with (item) == 4'h5;
    arr.sum(x) with (int'(x)) == 32;
    arr.sum with (int'(item)) == 32;
    entries.sum() with (int'(item.w)) == 64;
  }
endclass
module top;
  reduce_c r;
endmodule
)sv";
  const sv::syntax::FeatureFlags flags{.enable_crv = true};
  auto unit = sv::syntax::ParseSourceString(sm, "arr_reduce.sv", src, {}, flags);
  EXPECT_TRUE(unit.has_value());
  if (!unit.has_value()) {
    return;
  }

  const sv::sema::DesignIndex idx = sv::sema::DesignIndex::Build(*unit);
  sv::sema::TypeResolver tr(idx);
  const auto* cls = idx.FindClass("reduce_c");
  EXPECT_TRUE(cls != nullptr && cls->decl != nullptr);
  if (cls == nullptr || cls->decl == nullptr) {
    return;
  }
  const sv::sema::ScopeContext cls_ctx{.class_id = cls->id};
  EXPECT_TRUE(cls->decl->constraints.size() == 1u);
  const auto& items = cls->decl->constraints[0].items;
  EXPECT_TRUE(items.size() == 8u);

  const std::vector<std::pair<std::string, uint32_t>> expected = {
      {"sum", 32u}, {"product", 32u}, {"and", 4u},  {"or", 4u},
      {"xor", 4u},  {"sum", 32u},     {"sum", 32u}, {"sum", 32u},
  };
  for (size_t i = 0; i < items.size() && i < expected.size(); ++i) {
    const auto* ce = std::get_if<sv::syntax::AstConstraintExpr>(&items[i].node);
    EXPECT_TRUE(ce != nullptr && ce->expr != nullptr);
    if (ce == nullptr || ce->expr == nullptr) {
      continue;
    }
    const auto* bin = std::get_if<sv::syntax::BinaryExpr>(&ce->expr->node);
    EXPECT_TRUE(bin != nullptr && bin->lhs != nullptr);
    if (bin == nullptr || bin->lhs == nullptr) {
      continue;
    }
    const auto* call = std::get_if<sv::syntax::CallExpr>(&bin->lhs->node);
    EXPECT_TRUE(call != nullptr && call->has_array_with && call->array_with_expr != nullptr);
    if (call == nullptr) {
      continue;
    }
    const sv::sema::CallBinding cb = tr.BindCall(*call, cls_ctx);
    EXPECT_TRUE(cb.is_bound && cb.is_builtin_method);
    EXPECT_TRUE(cb.return_type.width == expected[i].second);
    if (i == 5u) {
      EXPECT_TRUE(call->array_with_iter == "x");
    }
  }
}

// =============================================================================
// SV-18.16-RANDCASE-RANDSEQ
// =============================================================================

void TestRandcaseAndRandsequence() {
  sv::syntax::SourceManager sm;
  const std::string src = R"sv(
module top;
  int sel;
  int count;
  initial begin
    sel = 1;
    count = 0;
    randcase
      3: count = count + 1;
      2: count = count + 2;
      5: count = count + 5;
    endcase

    randsequence (main)
      main : init repeat(2) step done;
      init : { count = 1; };
      step : case (sel)
               0 : leaf_a;
               1 : leaf_b;
               default : leaf_a;
             endcase;
      done : rand join leaf_a leaf_b;
      leaf_a : if (count > 10) { break; } else { count = count + 3; };
      leaf_b : { if (count > 20) return; count = count + 4; };
    endsequence
  end
endmodule
)sv";
  auto unit = sv::syntax::ParseSourceString(sm, "randcase_seq.sv", src);
  EXPECT_TRUE(unit.has_value());
  if (unit.has_value()) {
    auto elab = sv::sema::Elaborate(*unit, {.top_module = "top"});
    EXPECT_TRUE(elab.has_value());
    if (elab.has_value()) {
      const auto* top = FindInst(*elab, "top");
      EXPECT_TRUE(top != nullptr && top->processes.size() == 1u);
    }
  }

  // Negative check: unknown start production in randsequence must fail.
  sv::syntax::SourceManager bsm;
  auto bad = sv::syntax::ParseSourceString(
      bsm, "bad_rseq.sv",
      "module top; initial randsequence (missing_prod) a : {}; endsequence endmodule\n");
  EXPECT_TRUE(!bad.has_value());
}

// =============================================================================
// SV-24.3-PROGRAM-REACTIVE
// =============================================================================

void TestProgramReactiveSemantics() {
  sv::syntax::SourceManager sm;
  const std::string good_src = R"sv(
program automatic tb_prog (input logic clk, output logic drive_sig);
  initial begin
    drive_sig = 1'b0;
    @(posedge clk);
    drive_sig = 1'b1;
  end
  final begin
    $display("done");
  end
endprogram

module top;
  logic clk;
  logic sig;
  tb_prog u_tb (.clk(clk), .drive_sig(sig));
endmodule
)sv";
  auto unit = sv::syntax::ParseSourceString(sm, "prog_good.sv", good_src);
  EXPECT_TRUE(unit.has_value());
  if (unit.has_value()) {
    auto elab = sv::sema::Elaborate(*unit, {.top_module = "top"});
    EXPECT_TRUE(elab.has_value());
    if (elab.has_value()) {
      const auto* tb = FindInst(*elab, "top.u_tb");
      EXPECT_TRUE(tb != nullptr && tb->is_program && tb->processes.size() == 2u);
    }
  }

  // Negative check (IEEE §24.3): `always` procedure is illegal inside a `program`.
  sv::syntax::SourceManager bsm;
  const std::string bad_src = R"sv(
program bad_prog (input logic clk);
  logic q;
  always @(posedge clk) q <= ~q;
endprogram
)sv";
  auto bad_unit = sv::syntax::ParseSourceString(bsm, "prog_bad.sv", bad_src);
  EXPECT_TRUE(bad_unit.has_value());
  if (bad_unit.has_value()) {
    auto bad_elab = sv::sema::Elaborate(*bad_unit, {.top_module = "bad_prog"});
    EXPECT_TRUE(!bad_elab.has_value());
  }
}

// =============================================================================
// SV-14.4-CLOCKING-SKEWS-1STEP
// =============================================================================

void TestClockingSkews1StepAndIffGating() {
  sv::syntax::SourceManager sm;
  const std::string good_src = R"sv(
module top;
  logic clk, en, req, ack, bidir;

  clocking cb_default @(posedge clk);
    input req;
    output ack;
  endclocking

  clocking cb_gated @(posedge clk iff en);
    default input #2ns output #1ns;
    input #1step req;
    output #3ns ack;
    inout #1ns #2ns bidir;
  endclocking

  default clocking cb_gated;

  initial begin
    ##2 cb_gated.ack <= 1'b1;
    cb_gated.ack <= ##1 1'b0;
  end
endmodule
)sv";
  auto unit = sv::syntax::ParseSourceString(sm, "clocking_good.sv", good_src);
  EXPECT_TRUE(unit.has_value());
  if (!unit.has_value()) {
    return;
  }
  auto elab = sv::sema::Elaborate(*unit, {.top_module = "top"});
  EXPECT_TRUE(elab.has_value());
  if (elab.has_value()) {
    const auto* top = FindInst(*elab, "top");
    EXPECT_TRUE(top != nullptr && top->clockings.size() == 3u);
    if (top != nullptr && top->clockings.size() == 3u) {
      // 1. Default `#1step` input skew on `cb_default`.
      const auto* cb0 = top->clockings[0];
      EXPECT_TRUE(cb0->name == "cb_default" && cb0->default_input_skew == "1step");

      // 2. Explicit skews & `iff` gating preserved on `cb_gated`.
      const auto* cb1 = top->clockings[1];
      EXPECT_TRUE(cb1->name == "cb_gated");
      EXPECT_TRUE(cb1->default_input_skew == "2ns");
      EXPECT_TRUE(cb1->default_output_skew == "1ns");
      EXPECT_TRUE(cb1->event.terms.size() == 1u && cb1->event.terms[0].iff_expr != nullptr);
      if (cb1->event.terms.size() == 1u && cb1->event.terms[0].iff_expr != nullptr) {
        const auto* iff_id =
            std::get_if<sv::syntax::IdentExpr>(&cb1->event.terms[0].iff_expr->node);
        EXPECT_TRUE(iff_id != nullptr && iff_id->name == "en");
      }
      EXPECT_TRUE(cb1->signals.size() == 3u);
      if (cb1->signals.size() == 3u) {
        EXPECT_TRUE(cb1->signals[0].skew_text == "#1step");
        EXPECT_TRUE(cb1->signals[1].skew_text == "#3ns");
        EXPECT_TRUE(cb1->signals[2].dir == sv::syntax::PortDir::kInout &&
                    cb1->signals[2].skew_text == "#1ns" && cb1->signals[2].out_skew_text == "#2ns");
      }

      // 3. `default clocking cb_gated;` reference.
      const auto* cb2 = top->clockings[2];
      EXPECT_TRUE(cb2->is_default && cb2->is_default_ref && cb2->name == "cb_gated");
    }
  }

  // Negative check 1: driving a clocking `input` signal is illegal (IEEE §14.16).
  sv::syntax::SourceManager bsm1;
  auto bad1 =
      sv::syntax::ParseSourceString(bsm1, "clk_bad_drive.sv",
                                    "module top;\n"
                                    "  logic clk, req;\n"
                                    "  clocking cb @(posedge clk); input #1step req; endclocking\n"
                                    "  initial cb.req <= 1'b1;\n"
                                    "endmodule\n");
  EXPECT_TRUE(bad1.has_value());
  if (bad1.has_value()) {
    auto e1 = sv::sema::Elaborate(*bad1, {.top_module = "top"});
    EXPECT_TRUE(!e1.has_value());
  }

  // Negative check 2: `default clocking` referencing an unknown clocking block fails.
  sv::syntax::SourceManager bsm2;
  auto bad2 = sv::syntax::ParseSourceString(bsm2, "clk_bad_def.sv",
                                            "module top;\n"
                                            "  default clocking missing_cb;\n"
                                            "endmodule\n");
  EXPECT_TRUE(bad2.has_value());
  if (bad2.has_value()) {
    auto e2 = sv::sema::Elaborate(*bad2, {.top_module = "top"});
    EXPECT_TRUE(!e2.has_value());
  }
}

}  // namespace

int main() {
  TestConfigLibmapViewSelection();
  TestLibCellSearchCelldefineAndMultiView();
  TestBindModuleTypeAndInstanceList();
  TestBindInsideAndTargetingGenerate();
  TestUpwardXmrRootUnitGenerateAndSubprograms();
  TestInoutCollapsingRefAliasingAndImplicitPorts();
  TestInstanceInterfaceArraySlicingFanoutAndVif();
  TestDefparamPrecedenceAndNestedGenerate();
  TestSolveBeforeAndDistConstraints();
  TestSoftDisableSoftInheritanceAndInlineWith();
  TestArrayReductionMethodsInConstraints();
  TestRandcaseAndRandsequence();
  TestProgramReactiveSemantics();
  TestClockingSkews1StepAndIffGating();

  if (g_failures != 0) {
    std::fprintf(stderr, "sv_hier_crv_sched_test: %d failure(s)\n", g_failures);
    return 1;
  }
  std::printf("sv_hier_crv_sched_test: all 14 hierarchy, CRV, and scheduling suites passed\n");
  return 0;
}
