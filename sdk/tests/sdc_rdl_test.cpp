#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <thread>
#include <variant>
#include <vector>

#include "sv/base/cancel.hpp"
#include "sv/base/error.hpp"
#include "sv/base/format.hpp"
#include "sv/ir_rdl/rdl.hpp"
#include "sv/ir_rtl/lower.hpp"
#include "sv/ir_sdc/sdc.hpp"
#include "sv/plugin/registry.hpp"
#include "sv/sema/elab.hpp"
#include "sv/spine/design_graph.hpp"
#include "sv/spine/overlay.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/source.hpp"

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
  if (!cond) {
    const std::string msg = sv::Format("FAIL line {}: {}\n", line, expr);
    std::fputs(msg.c_str(), stderr);
    ++g_failures;
  }
}

#define TEST_CHECK(x) Check(static_cast<bool>(x), #x, __LINE__)

bool ApproxEq(double a, double b, double eps = 1e-9) noexcept {
  return std::fabs(a - b) <= eps;
}

void TestSdcParsingAndMultiModeOverlays() {
  // 1. Build a real SV DesignGraph with top-level ports and a sub-instance.
  const std::string sv_src = R"(
module clk_div2(
  input  logic clk_in,
  output logic clk_div
);
  assign clk_div = clk_in;
endmodule

module top(
  input  logic       clk,
  input  logic       aux_clk,
  input  logic       async_rst_n,
  input  logic [7:0] din_a,
  input  logic [7:0] din_b,
  output logic [7:0] dout
);
  logic div_sig;
  clk_div2 u_div(.clk_in(clk), .clk_div(div_sig));
  assign dout = din_a ^ din_b;
endmodule
)";

  sv::syntax::SourceManager sm;
  auto unit = sv::syntax::ParseSourceString(sm, "top.sv", sv_src);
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
  const sv::ir_rtl::Netlist* nl_ptr = nl.has_value() ? &*nl : nullptr;
  auto graph_res = sv::spine::DesignGraph::Build(&*elab, nl_ptr, nullptr);
  TEST_CHECK(graph_res.has_value());
  if (!graph_res.has_value()) {
    return;
  }
  sv::spine::DesignGraph graph = std::move(*graph_res);

  // 2. Parse functional-mode SDC (comments, line continuations, all supported commands).
  const std::string func_sdc_src = R"(
# Functional timing mode constraints
create_clock -name clk_func \
  -period 5.0 \
  -waveform {0.0 2.5} \
  [get_ports clk]

create_clock -name clk_aux -period 12.5 [get_ports aux_clk]

create_generated_clock -name clk_div \
  -source [get_ports clk] \
  -divide_by 2 \
  [get_pins u_div/clk_div]

set_input_delay -clock clk_func -max 1.25 [get_ports {din_a din_b}]
set_output_delay -clock clk_func -max 0.75 [get_ports dout]

set_false_path -from [get_ports async_rst_n] -to [get_ports dout]
set_multicycle_path 2 -setup -from [get_ports din_a] -to [get_ports dout]
set_clock_groups -asynchronous -group {clk_func} -group {clk_aux}
)";

  const std::string scan_sdc_src = R"(
# Scan/ATP mode slower clock
create_clock -name clk_scan -period 25.0 -waveform {0.0 12.5} [get_ports clk]
set_input_delay -clock clk_scan 4.0 [get_ports {din_a din_b}]
set_output_delay -clock clk_scan 3.5 [get_ports dout]
)";

  const std::string mbist_sdc_src = R"(
# MBIST memory built-in self-test mode clock and constraints
create_clock -name clk_mbist -period 10.0 -waveform {0.0 5.0} [get_ports clk]
set_input_delay -clock clk_mbist -max 2.0 [get_ports {din_a din_b}]
set_output_delay -clock clk_mbist -max 1.5 [get_ports dout]
set_false_path -from [get_ports async_rst_n] -to [get_ports dout]
)";

  auto func_sdc = sv::ir_sdc::ParseSdc(func_sdc_src, "func");
  TEST_CHECK(func_sdc.has_value());
  if (!func_sdc.has_value()) {
    return;
  }
  TEST_CHECK(func_sdc->mode_name == "func");
  TEST_CHECK(func_sdc->clocks.size() == 3u);
  if (func_sdc->clocks.size() == 3u) {
    TEST_CHECK(func_sdc->clocks[0].name == "clk_func");
    TEST_CHECK(ApproxEq(func_sdc->clocks[0].period_ns, 5.0));
    TEST_CHECK(func_sdc->clocks[0].waveform.size() == 2u);
    if (func_sdc->clocks[0].waveform.size() == 2u) {
      TEST_CHECK(ApproxEq(func_sdc->clocks[0].waveform[0], 0.0));
      TEST_CHECK(ApproxEq(func_sdc->clocks[0].waveform[1], 2.5));
    }
    TEST_CHECK(!func_sdc->clocks[0].is_generated);
    TEST_CHECK(func_sdc->clocks[0].targets.size() == 1u);
    TEST_CHECK(func_sdc->clocks[0].targets[0] == "clk");

    TEST_CHECK(func_sdc->clocks[2].name == "clk_div");
    TEST_CHECK(func_sdc->clocks[2].is_generated);
    TEST_CHECK(func_sdc->clocks[2].source_target == "clk");
    TEST_CHECK(ApproxEq(func_sdc->clocks[2].period_ns, 10.0));
    TEST_CHECK(func_sdc->clocks[2].targets.size() == 1u);
    TEST_CHECK(func_sdc->clocks[2].targets[0] == "u_div/clk_div");
  }

  TEST_CHECK(func_sdc->io_delays.size() == 2u);
  if (func_sdc->io_delays.size() == 2u) {
    TEST_CHECK(func_sdc->io_delays[0].is_input);
    TEST_CHECK(func_sdc->io_delays[0].clock_name == "clk_func");
    TEST_CHECK(ApproxEq(func_sdc->io_delays[0].delay_ns, 1.25));
    TEST_CHECK(func_sdc->io_delays[0].targets.size() == 2u);
    TEST_CHECK(!func_sdc->io_delays[1].is_input);
    TEST_CHECK(ApproxEq(func_sdc->io_delays[1].delay_ns, 0.75));
  }

  TEST_CHECK(func_sdc->exceptions.size() == 3u);
  if (func_sdc->exceptions.size() == 3u) {
    TEST_CHECK(func_sdc->exceptions[0].kind == "false_path");
    TEST_CHECK(func_sdc->exceptions[0].from.size() == 1u);
    TEST_CHECK(func_sdc->exceptions[0].from[0] == "async_rst_n");
    TEST_CHECK(func_sdc->exceptions[0].to.size() == 1u);
    TEST_CHECK(func_sdc->exceptions[0].to[0] == "dout");

    TEST_CHECK(func_sdc->exceptions[1].kind == "multicycle_path");
    TEST_CHECK(func_sdc->exceptions[1].multiplier == 2u);

    TEST_CHECK(func_sdc->exceptions[2].kind == "clock_groups");
    TEST_CHECK(func_sdc->exceptions[2].async_groups);
    TEST_CHECK(func_sdc->exceptions[2].from.size() == 1u);
    TEST_CHECK(func_sdc->exceptions[2].from[0] == "clk_func");
    TEST_CHECK(func_sdc->exceptions[2].to.size() == 1u);
    TEST_CHECK(func_sdc->exceptions[2].to[0] == "clk_aux");
  }

  auto scan_sdc = sv::ir_sdc::ParseSdc(scan_sdc_src, "scan");
  TEST_CHECK(scan_sdc.has_value());
  if (!scan_sdc.has_value()) {
    return;
  }
  TEST_CHECK(scan_sdc->mode_name == "scan");
  TEST_CHECK(scan_sdc->clocks.size() == 1u);
  TEST_CHECK(ApproxEq(scan_sdc->clocks[0].period_ns, 25.0));

  auto mbist_sdc = sv::ir_sdc::ParseSdc(mbist_sdc_src, "mbist");
  TEST_CHECK(mbist_sdc.has_value());
  if (!mbist_sdc.has_value()) {
    return;
  }
  TEST_CHECK(mbist_sdc->mode_name == "mbist");
  TEST_CHECK(mbist_sdc->clocks.size() == 1u);
  TEST_CHECK(ApproxEq(mbist_sdc->clocks[0].period_ns, 10.0));
  TEST_CHECK(mbist_sdc->io_delays.size() == 2u);
  TEST_CHECK(mbist_sdc->exceptions.size() == 1u);

  // 3. Apply `func`, `scan`, and `mbist` modes onto the same SV DesignGraph.
  auto st_func = sv::ir_sdc::ApplySdcOverlay(graph, *func_sdc, "constraints/func.sdc");
  TEST_CHECK(st_func.has_value());
  auto st_scan = sv::ir_sdc::ApplySdcOverlay(graph, *scan_sdc, "constraints/scan.sdc");
  TEST_CHECK(st_scan.has_value());
  auto st_mbist = sv::ir_sdc::ApplySdcOverlay(graph, *mbist_sdc, "constraints/mbist.sdc");
  TEST_CHECK(st_mbist.has_value());

  // 4. Verify multi-apply named overlays + provenance via ExplainValueSource.
  const auto clk_id = graph.FindByPath("/top/clk");
  TEST_CHECK(clk_id.has_value());
  if (clk_id.has_value()) {
    const auto func_exp =
        graph.Overlays().ExplainValueSource(*clk_id, "sdc.clock:func", "period_ns");
    TEST_CHECK(func_exp.winner.has_value());
    if (func_exp.winner.has_value()) {
      TEST_CHECK(func_exp.winner->precedence == sv::spine::LayerPrecedence::kModeOverlay);
      TEST_CHECK(func_exp.winner->layer_name.find("func") != std::string::npos);
      const auto* period = std::get_if<double>(&func_exp.winner->value);
      TEST_CHECK(period != nullptr && ApproxEq(*period, 5.0));
    }

    const auto scan_exp =
        graph.Overlays().ExplainValueSource(*clk_id, "sdc.clock:scan", "period_ns");
    TEST_CHECK(scan_exp.winner.has_value());
    if (scan_exp.winner.has_value()) {
      TEST_CHECK(scan_exp.winner->precedence == sv::spine::LayerPrecedence::kModeOverlay);
      TEST_CHECK(scan_exp.winner->layer_name.find("scan") != std::string::npos);
      const auto* period = std::get_if<double>(&scan_exp.winner->value);
      TEST_CHECK(period != nullptr && ApproxEq(*period, 25.0));
    }

    const auto mbist_exp =
        graph.Overlays().ExplainValueSource(*clk_id, "sdc.clock:mbist", "period_ns");
    TEST_CHECK(mbist_exp.winner.has_value());
    if (mbist_exp.winner.has_value()) {
      TEST_CHECK(mbist_exp.winner->precedence == sv::spine::LayerPrecedence::kModeOverlay);
      TEST_CHECK(mbist_exp.winner->layer_name.find("mbist") != std::string::npos);
      const auto* period = std::get_if<double>(&mbist_exp.winner->value);
      TEST_CHECK(period != nullptr && ApproxEq(*period, 10.0));
    }

    const auto func_gen = graph.Overlays().GetValue(*clk_id, "sdc.clock:func", "is_generated");
    TEST_CHECK(func_gen.has_value());
    if (func_gen.has_value()) {
      const auto* b = std::get_if<bool>(&*func_gen);
      TEST_CHECK(b != nullptr && !*b);
    }
  }

  // Verify generated clock matched sub-instance pin `/top/u_div/clk_div`.
  const auto div_id = graph.FindByPath("/top/u_div/clk_div");
  TEST_CHECK(div_id.has_value());
  if (div_id.has_value()) {
    const auto gen_flag = graph.Overlays().GetValue(*div_id, "sdc.clock:func", "is_generated");
    TEST_CHECK(gen_flag.has_value());
    if (gen_flag.has_value()) {
      const auto* b = std::get_if<bool>(&*gen_flag);
      TEST_CHECK(b != nullptr && *b);
    }
    const auto gen_period = graph.Overlays().GetValue(*div_id, "sdc.clock:func", "period_ns");
    TEST_CHECK(gen_period.has_value());
    if (gen_period.has_value()) {
      const auto* p = std::get_if<double>(&*gen_period);
      TEST_CHECK(p != nullptr && ApproxEq(*p, 10.0));
    }
  }

  // Verify IO delay overlays for both modes on `/top/din_a` and `/top/dout`.
  const auto din_a_id = graph.FindByPath("/top/din_a");
  TEST_CHECK(din_a_id.has_value());
  if (din_a_id.has_value()) {
    const auto func_io_dir = graph.Overlays().GetValue(*din_a_id, "sdc.io_delay:func", "direction");
    const auto func_io_del = graph.Overlays().GetValue(*din_a_id, "sdc.io_delay:func", "delay_ns");
    const auto scan_io_del = graph.Overlays().GetValue(*din_a_id, "sdc.io_delay:scan", "delay_ns");
    const auto mbist_io_del =
        graph.Overlays().GetValue(*din_a_id, "sdc.io_delay:mbist", "delay_ns");
    TEST_CHECK(func_io_dir.has_value() && std::get<std::string>(*func_io_dir) == "input");
    TEST_CHECK(func_io_del.has_value() && ApproxEq(std::get<double>(*func_io_del), 1.25));
    TEST_CHECK(scan_io_del.has_value() && ApproxEq(std::get<double>(*scan_io_del), 4.0));
    TEST_CHECK(mbist_io_del.has_value() && ApproxEq(std::get<double>(*mbist_io_del), 2.0));
  }

  const auto dout_id = graph.FindByPath("/top/dout");
  TEST_CHECK(dout_id.has_value());
  if (dout_id.has_value()) {
    const auto out_dir = graph.Overlays().GetValue(*dout_id, "sdc.io_delay:func", "direction");
    const auto mbist_out_del =
        graph.Overlays().GetValue(*dout_id, "sdc.io_delay:mbist", "delay_ns");
    TEST_CHECK(out_dir.has_value() && std::get<std::string>(*out_dir) == "output");
    TEST_CHECK(mbist_out_del.has_value() && ApproxEq(std::get<double>(*mbist_out_del), 1.5));
    TEST_CHECK(graph.Overlays().HasSchema(*dout_id, "sdc.exception:func"));
    TEST_CHECK(graph.Overlays().HasSchema(*dout_id, "sdc.exception:mbist"));
  }

  // Verify root exception overlay.
  const auto root_id = graph.FindByPath("/");
  TEST_CHECK(root_id.has_value());
  if (root_id.has_value()) {
    TEST_CHECK(graph.Overlays().HasSchema(*root_id, "sdc.exception:func"));
    const auto exc_cnt = graph.Overlays().GetValue(*root_id, "sdc.exception:func", "count");
    TEST_CHECK(exc_cnt.has_value() && std::get<uint64_t>(*exc_cnt) == 3u);
  }

  // Verify deterministic JSON dump.
  const std::string json1 = sv::ir_sdc::DumpSdcJson(*func_sdc);
  const std::string json2 = sv::ir_sdc::DumpSdcJson(*func_sdc);
  TEST_CHECK(json1 == json2);
  TEST_CHECK(json1.find("\"mode_name\":\"func\"") != std::string::npos);
  TEST_CHECK(json1.find("\"name\":\"clk_func\"") != std::string::npos);
  TEST_CHECK(json1.find("\"kind\":\"multicycle_path\"") != std::string::npos);
  TEST_CHECK(json1.find("\"async_groups\":true") != std::string::npos);

  // Verify error handling and cancellation.
  TEST_CHECK(!sv::ir_sdc::ParseSdc("create_clock -name bad_clk [get_ports clk]\n").has_value());
  TEST_CHECK(!sv::ir_sdc::ParseSdc("create_clock -name x -period 5.0 {unclosed\n").has_value());
  TEST_CHECK(!sv::ir_sdc::ParseSdc("set_multicycle_path -from a -to b\n").has_value());

  sv::CancellationSource cancel_src;
  cancel_src.Cancel();
  const auto cancel_st = sv::ir_sdc::ApplySdcOverlay(graph, *func_sdc, "", cancel_src.Token());
  TEST_CHECK(!cancel_st.has_value());
  if (!cancel_st.has_value()) {
    TEST_CHECK(cancel_st.error().code == sv::ErrorCode::kCancelled);
  }
}

void TestSdcWildcardMatching() {
  const std::string sv_src = R"(
module sub_block(
  input  logic clk_leaf,
  output logic q_out
);
  assign q_out = clk_leaf;
endmodule

module chip(
  input  logic       clk_main,
  input  logic       clk_aux,
  input  logic [7:0] din_0,
  input  logic [7:0] din_1,
  input  logic [7:0] cfg_in,
  output logic [7:0] dout_0,
  output logic [7:0] dout_1
);
  logic q_sig;
  sub_block u_sub(.clk_leaf(clk_main), .q_out(q_sig));
  assign dout_0 = din_0 ^ cfg_in;
  assign dout_1 = din_1;
endmodule
)";

  sv::syntax::SourceManager sm;
  auto unit = sv::syntax::ParseSourceString(sm, "chip.sv", sv_src);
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
  const sv::ir_rtl::Netlist* nl_ptr = nl.has_value() ? &*nl : nullptr;
  auto graph_res = sv::spine::DesignGraph::Build(&*elab, nl_ptr, nullptr);
  TEST_CHECK(graph_res.has_value());
  if (!graph_res.has_value()) {
    return;
  }
  sv::spine::DesignGraph graph = std::move(*graph_res);

  // Exercise `*`, `?`, canonical slash glob `/chip/...`, and dotted hierarchy globs.
  const std::string glob_sdc_src = R"(
create_clock -name all_clks -period 8.0 [get_ports /chip/clk_*]
create_generated_clock -name sub_clk -source [get_ports clk_main] -divide_by 4 [get_pins u_sub.clk_*]
set_input_delay -clock all_clks 1.5 [get_ports din_*]
set_output_delay -clock all_clks 2.25 [get_ports dout_?]
)";

  auto sdc = sv::ir_sdc::ParseSdc(glob_sdc_src, "glob_mode");
  TEST_CHECK(sdc.has_value());
  if (!sdc.has_value()) {
    return;
  }
  TEST_CHECK(sv::ir_sdc::ApplySdcOverlay(graph, *sdc, "glob.sdc").has_value());

  const auto clk_main = graph.FindByPath("/chip/clk_main");
  const auto clk_aux = graph.FindByPath("/chip/clk_aux");
  const auto sub_leaf = graph.FindByPath("/chip/u_sub/clk_leaf");
  const auto din_0 = graph.FindByPath("/chip/din_0");
  const auto din_1 = graph.FindByPath("/chip/din_1");
  const auto cfg_in = graph.FindByPath("/chip/cfg_in");
  const auto dout_0 = graph.FindByPath("/chip/dout_0");
  const auto dout_1 = graph.FindByPath("/chip/dout_1");

  TEST_CHECK(clk_main.has_value() && clk_aux.has_value() && sub_leaf.has_value());
  TEST_CHECK(din_0.has_value() && din_1.has_value() && cfg_in.has_value());
  TEST_CHECK(dout_0.has_value() && dout_1.has_value());

  if (clk_main.has_value() && clk_aux.has_value()) {
    const auto p0 = graph.Overlays().GetValue(*clk_main, "sdc.clock:glob_mode", "period_ns");
    const auto p1 = graph.Overlays().GetValue(*clk_aux, "sdc.clock:glob_mode", "period_ns");
    TEST_CHECK(p0.has_value() && ApproxEq(std::get<double>(*p0), 8.0));
    TEST_CHECK(p1.has_value() && ApproxEq(std::get<double>(*p1), 8.0));
  }
  if (sub_leaf.has_value()) {
    const auto p = graph.Overlays().GetValue(*sub_leaf, "sdc.clock:glob_mode", "period_ns");
    const auto gen = graph.Overlays().GetValue(*sub_leaf, "sdc.clock:glob_mode", "is_generated");
    TEST_CHECK(p.has_value() && ApproxEq(std::get<double>(*p), 32.0));
    TEST_CHECK(gen.has_value() && std::get<bool>(*gen));
  }
  if (din_0.has_value() && din_1.has_value() && cfg_in.has_value()) {
    const auto d0 = graph.Overlays().GetValue(*din_0, "sdc.io_delay:glob_mode", "delay_ns");
    const auto d1 = graph.Overlays().GetValue(*din_1, "sdc.io_delay:glob_mode", "delay_ns");
    TEST_CHECK(d0.has_value() && ApproxEq(std::get<double>(*d0), 1.5));
    TEST_CHECK(d1.has_value() && ApproxEq(std::get<double>(*d1), 1.5));
    // Non-matching port `cfg_in` must NOT receive `din_*` delay overlay.
    TEST_CHECK(!graph.Overlays().HasSchema(*cfg_in, "sdc.io_delay:glob_mode"));
  }
  if (dout_0.has_value() && dout_1.has_value()) {
    const auto o0 = graph.Overlays().GetValue(*dout_0, "sdc.io_delay:glob_mode", "delay_ns");
    const auto o1 = graph.Overlays().GetValue(*dout_1, "sdc.io_delay:glob_mode", "delay_ns");
    TEST_CHECK(o0.has_value() && ApproxEq(std::get<double>(*o0), 2.25));
    TEST_CHECK(o1.has_value() && ApproxEq(std::get<double>(*o1), 2.25));
  }
}

void TestSystemRdlParsingAndGraphIngestion() {
  const std::string rdl_src = R"(
// Top-level reusable register type
reg irq_reg_t {
  desc = "Interrupt status/enable register";
  field {
    sw = rw;
    hw = w;
    reset = 1'b0;
    desc = "TX FIFO empty interrupt";
  } tx_empty[0];
  field {
    sw = r;
    hw = rw;
    reset = 8'hA5;
    desc = "Error code";
  } err_code[15:8];
};

/* Primary peripheral CSR map */
addrmap uart_csr {
  default regwidth = 32;

  // Inline register at explicit hex offset 0x00
  reg {
    desc = "Control register";
    field {
      sw = rw;
      hw = r;
      reset = 0x1;
      desc = "UART enable";
    } enable[0:0];
    field {
      sw = rw;
      hw = r;
      reset = 0x3;
      desc = "Baud divider";
    } baud_div[11:4];
  } CTRL @ 0x00;

  // Auto-incremented offset (should be 0x04)
  reg {
    field {
      sw = r;
      hw = w;
    } busy[0] = 0;
    field {
      sw = r;
      hw = w;
      reset = 0x0;
    } rx_count[7:1];
  } STATUS;

  // Named register type defined inside addrmap
  reg data_reg_t {
    regwidth = 64;
    desc = "64-bit DMA data window";
    field {
      sw = rw;
      hw = rw;
      reset = 0x0;
    } payload[63:0];
  };

  // Explicit offset @ 0x10 and auto-incremented 64-bit register (+8 -> 0x18)
  data_reg_t DATA_LO @ 0x10;
  data_reg_t DATA_HI;

  // Instantiation of top-level named type at explicit decimal offset
  irq_reg_t IRQ @ 32;
};
)";

  auto map_res = sv::ir_rdl::ParseSystemRdl(rdl_src);
  TEST_CHECK(map_res.has_value());
  if (!map_res.has_value()) {
    return;
  }
  const sv::ir_rdl::RdlAddrMap& map = *map_res;
  TEST_CHECK(map.name == "uart_csr");
  TEST_CHECK(map.base_addr == 0u);
  TEST_CHECK(map.registers.size() == 5u);

  if (map.registers.size() == 5u) {
    // CTRL @ 0x00
    TEST_CHECK(map.registers[0].name == "CTRL");
    TEST_CHECK(map.registers[0].offset == 0x00u);
    TEST_CHECK(map.registers[0].width_bits == 32u);
    TEST_CHECK(map.registers[0].desc == "Control register");
    TEST_CHECK(map.registers[0].fields.size() == 2u);
    if (map.registers[0].fields.size() == 2u) {
      TEST_CHECK(map.registers[0].fields[0].name == "enable");
      TEST_CHECK(map.registers[0].fields[0].msb == 0u);
      TEST_CHECK(map.registers[0].fields[0].lsb == 0u);
      TEST_CHECK(map.registers[0].fields[0].sw_access == "rw");
      TEST_CHECK(map.registers[0].fields[0].hw_access == "r");
      TEST_CHECK(map.registers[0].fields[0].reset_value == 1u);
      TEST_CHECK(map.registers[0].fields[1].name == "baud_div");
      TEST_CHECK(map.registers[0].fields[1].msb == 11u);
      TEST_CHECK(map.registers[0].fields[1].lsb == 4u);
      TEST_CHECK(map.registers[0].fields[1].reset_value == 3u);
    }

    // STATUS auto-offset @ 0x04
    TEST_CHECK(map.registers[1].name == "STATUS");
    TEST_CHECK(map.registers[1].offset == 0x04u);
    TEST_CHECK(map.registers[1].fields.size() == 2u);
    if (map.registers[1].fields.size() == 2u) {
      TEST_CHECK(map.registers[1].fields[0].name == "busy");
      TEST_CHECK(map.registers[1].fields[0].msb == 0u);
      TEST_CHECK(map.registers[1].fields[0].lsb == 0u);
      TEST_CHECK(map.registers[1].fields[0].reset_value == 0u);
      TEST_CHECK(map.registers[1].fields[1].msb == 7u);
      TEST_CHECK(map.registers[1].fields[1].lsb == 1u);
    }

    // DATA_LO @ 0x10 (64-bit), DATA_HI auto-offset @ 0x18
    TEST_CHECK(map.registers[2].name == "DATA_LO");
    TEST_CHECK(map.registers[2].offset == 0x10u);
    TEST_CHECK(map.registers[2].width_bits == 64u);
    TEST_CHECK(map.registers[3].name == "DATA_HI");
    TEST_CHECK(map.registers[3].offset == 0x18u);
    TEST_CHECK(map.registers[3].width_bits == 64u);

    // IRQ @ 32 (0x20)
    TEST_CHECK(map.registers[4].name == "IRQ");
    TEST_CHECK(map.registers[4].offset == 32u);
    TEST_CHECK(map.registers[4].fields.size() == 2u);
    if (map.registers[4].fields.size() == 2u) {
      TEST_CHECK(map.registers[4].fields[1].name == "err_code");
      TEST_CHECK(map.registers[4].fields[1].msb == 15u);
      TEST_CHECK(map.registers[4].fields[1].lsb == 8u);
      TEST_CHECK(map.registers[4].fields[1].reset_value == 0xA5u);
    }
  }

  // Ingest into DesignGraph and verify hierarchy + overlay provenance.
  sv::spine::DesignGraph graph;
  auto ing_st = sv::ir_rdl::IngestRdlToGraph(graph, map, "rtl/uart_csr.rdl");
  TEST_CHECK(ing_st.has_value());

  const auto map_ent = graph.FindByPath("/uart_csr");
  const auto ctrl_ent = graph.FindByPath("/uart_csr/CTRL");
  const auto data_hi_ent = graph.FindByPath("/uart_csr/DATA_HI");
  const auto baud_ent = graph.FindByPath("/uart_csr/CTRL/baud_div");
  const auto err_ent = graph.FindByPath("/uart_csr/IRQ/err_code");

  TEST_CHECK(map_ent.has_value());
  TEST_CHECK(ctrl_ent.has_value());
  TEST_CHECK(data_hi_ent.has_value());
  TEST_CHECK(baud_ent.has_value());
  TEST_CHECK(err_ent.has_value());

  if (data_hi_ent.has_value()) {
    const auto off_exp =
        graph.Overlays().ExplainValueSource(*data_hi_ent, "rdl.register", "offset");
    TEST_CHECK(off_exp.winner.has_value());
    if (off_exp.winner.has_value()) {
      TEST_CHECK(std::get<uint64_t>(off_exp.winner->value) == 0x18u);
      TEST_CHECK(off_exp.winner->layer_name.find("uart_csr.rdl") != std::string::npos);
    }
    const auto width_val = graph.Overlays().GetValue(*data_hi_ent, "rdl.register", "width_bits");
    TEST_CHECK(width_val.has_value() && std::get<uint64_t>(*width_val) == 64u);
  }

  if (baud_ent.has_value()) {
    const auto msb = graph.Overlays().GetValue(*baud_ent, "rdl.field", "msb");
    const auto lsb = graph.Overlays().GetValue(*baud_ent, "rdl.field", "lsb");
    const auto sw = graph.Overlays().GetValue(*baud_ent, "rdl.field", "sw_access");
    const auto hw = graph.Overlays().GetValue(*baud_ent, "rdl.field", "hw_access");
    const auto rst = graph.Overlays().GetValue(*baud_ent, "rdl.field", "reset");
    TEST_CHECK(msb.has_value() && std::get<uint64_t>(*msb) == 11u);
    TEST_CHECK(lsb.has_value() && std::get<uint64_t>(*lsb) == 4u);
    TEST_CHECK(sw.has_value() && std::get<std::string>(*sw) == "rw");
    TEST_CHECK(hw.has_value() && std::get<std::string>(*hw) == "r");
    TEST_CHECK(rst.has_value() && std::get<uint64_t>(*rst) == 3u);
  }

  if (err_ent.has_value()) {
    const auto rst_exp = graph.Overlays().ExplainValueSource(*err_ent, "rdl.field", "reset");
    TEST_CHECK(rst_exp.winner.has_value());
    if (rst_exp.winner.has_value()) {
      TEST_CHECK(std::get<uint64_t>(rst_exp.winner->value) == 0xA5u);
    }
  }

  // Deterministic JSON dump.
  const std::string json1 = sv::ir_rdl::DumpRdlJson(map);
  const std::string json2 = sv::ir_rdl::DumpRdlJson(map);
  TEST_CHECK(json1 == json2);
  TEST_CHECK(json1.find("\"name\":\"uart_csr\"") != std::string::npos);
  TEST_CHECK(json1.find("\"name\":\"DATA_HI\",\"offset\":24,\"width_bits\":64") !=
             std::string::npos);
  TEST_CHECK(json1.find("\"name\":\"err_code\",\"msb\":15,\"lsb\":8") != std::string::npos);

  // Error cases & cancellation.
  TEST_CHECK(!sv::ir_rdl::ParseSystemRdl("reg orphan { field {} a[0]; };").has_value());
  TEST_CHECK(!sv::ir_rdl::ParseSystemRdl("addrmap m { unknown_t r0 @ 0x0; };").has_value());
  TEST_CHECK(!sv::ir_rdl::ParseSystemRdl("/* unterminated comment").has_value());

  sv::CancellationSource cancel_src;
  cancel_src.Cancel();
  const auto cancel_st = sv::ir_rdl::IngestRdlToGraph(graph, map, "", cancel_src.Token());
  TEST_CHECK(!cancel_st.has_value());
  if (!cancel_st.has_value()) {
    TEST_CHECK(cancel_st.error().code == sv::ErrorCode::kCancelled);
  }
}

void TestIpXactXmlParsingAndGraphIngestion() {
  // 1. IEEE 1685-2014 `ipxact:` XML with comments, CDATA, entity escapes,
  //    registerFile offset, register reset inheritance, and field reset override.
  const std::string ipxact_xml = R"(<?xml version="1.0" encoding="UTF-8"?>
<!-- SPI Master Controller IP-XACT Register Map -->
<ipxact:component xmlns:ipxact="http://www.accellera.org/XMLSchema/IPXACT/1685-2014">
  <ipxact:vendor>svlang</ipxact:vendor>
  <ipxact:library>periph</ipxact:library>
  <ipxact:name>spi_ctrl</ipxact:name>
  <ipxact:version>1.0</ipxact:version>
  <ipxact:memoryMaps>
    <ipxact:memoryMap>
      <ipxact:name>spi_csr</ipxact:name>
      <ipxact:addressBlock>
        <ipxact:name>regs</ipxact:name>
        <ipxact:baseAddress>0x4000_0000</ipxact:baseAddress>
        <ipxact:range>0x100</ipxact:range>
        <ipxact:width>32</ipxact:width>
        <ipxact:register>
          <ipxact:name>SPI_CTRL</ipxact:name>
          <ipxact:description>SPI Control &amp; Mode &lt;v1&gt;</ipxact:description>
          <ipxact:addressOffset>0x00</ipxact:addressOffset>
          <ipxact:size>32</ipxact:size>
          <ipxact:reset>
            <ipxact:value>0x00000011</ipxact:value>
          </ipxact:reset>
          <ipxact:field>
            <ipxact:name>enable</ipxact:name>
            <ipxact:description><![CDATA[Enable SPI engine]]></ipxact:description>
            <ipxact:bitOffset>0</ipxact:bitOffset>
            <ipxact:bitWidth>1</ipxact:bitWidth>
            <ipxact:access>read-write</ipxact:access>
          </ipxact:field>
          <ipxact:field>
            <ipxact:name>clk_div</ipxact:name>
            <ipxact:bitOffset>4</ipxact:bitOffset>
            <ipxact:bitWidth>4</ipxact:bitWidth>
            <ipxact:access>read-write</ipxact:access>
            <ipxact:resets>
              <ipxact:reset>
                <ipxact:value>0x5</ipxact:value>
              </ipxact:reset>
            </ipxact:resets>
          </ipxact:field>
        </ipxact:register>
        <ipxact:register>
          <ipxact:name>SPI_STAT</ipxact:name>
          <ipxact:addressOffset>'h04</ipxact:addressOffset>
          <ipxact:size>32</ipxact:size>
          <ipxact:field>
            <ipxact:name>busy</ipxact:name>
            <ipxact:bitOffset>0</ipxact:bitOffset>
            <ipxact:bitWidth>1</ipxact:bitWidth>
            <ipxact:access>read-only</ipxact:access>
            <ipxact:resets>
              <ipxact:reset>
                <ipxact:value>0</ipxact:value>
              </ipxact:reset>
            </ipxact:resets>
          </ipxact:field>
        </ipxact:register>
        <ipxact:registerFile>
          <ipxact:name>fifo_rf</ipxact:name>
          <ipxact:addressOffset>0x20</ipxact:addressOffset>
          <ipxact:register>
            <ipxact:name>TX_DATA</ipxact:name>
            <ipxact:addressOffset>0x04</ipxact:addressOffset>
            <ipxact:size>32</ipxact:size>
            <ipxact:field>
              <ipxact:name>byte</ipxact:name>
              <ipxact:bitOffset>0</ipxact:bitOffset>
              <ipxact:bitWidth>8</ipxact:bitWidth>
              <ipxact:access>write-only</ipxact:access>
            </ipxact:field>
          </ipxact:register>
        </ipxact:registerFile>
      </ipxact:addressBlock>
    </ipxact:memoryMap>
  </ipxact:memoryMaps>
</ipxact:component>
)";

  auto xml_res = sv::ir_rdl::ParseIpXactXml(ipxact_xml);
  TEST_CHECK(xml_res.has_value());
  if (!xml_res.has_value()) {
    return;
  }

  const sv::ir_rdl::RdlAddrMap& map = *xml_res;
  TEST_CHECK(map.name == "spi_csr");
  TEST_CHECK(map.base_addr == 0x40000000u);
  TEST_CHECK(map.registers.size() == 3u);

  if (map.registers.size() == 3u) {
    // SPI_CTRL @ 0x00
    TEST_CHECK(map.registers[0].name == "SPI_CTRL");
    TEST_CHECK(map.registers[0].offset == 0x00u);
    TEST_CHECK(map.registers[0].width_bits == 32u);
    TEST_CHECK(map.registers[0].desc == "SPI Control & Mode <v1>");
    TEST_CHECK(map.registers[0].fields.size() == 2u);
    if (map.registers[0].fields.size() == 2u) {
      // `enable` inherits bit 0 from register reset 0x11 -> 1.
      TEST_CHECK(map.registers[0].fields[0].name == "enable");
      TEST_CHECK(map.registers[0].fields[0].lsb == 0u);
      TEST_CHECK(map.registers[0].fields[0].msb == 0u);
      TEST_CHECK(map.registers[0].fields[0].sw_access == "rw");
      TEST_CHECK(map.registers[0].fields[0].desc == "Enable SPI engine");
      TEST_CHECK(map.registers[0].fields[0].reset_value == 1u);

      // `clk_div` overrides register reset with explicit 0x5.
      TEST_CHECK(map.registers[0].fields[1].name == "clk_div");
      TEST_CHECK(map.registers[0].fields[1].lsb == 4u);
      TEST_CHECK(map.registers[0].fields[1].msb == 7u);
      TEST_CHECK(map.registers[0].fields[1].sw_access == "rw");
      TEST_CHECK(map.registers[0].fields[1].reset_value == 5u);
    }

    // SPI_STAT @ 'h04
    TEST_CHECK(map.registers[1].name == "SPI_STAT");
    TEST_CHECK(map.registers[1].offset == 0x04u);
    TEST_CHECK(map.registers[1].fields.size() == 1u);
    if (map.registers[1].fields.size() == 1u) {
      TEST_CHECK(map.registers[1].fields[0].name == "busy");
      TEST_CHECK(map.registers[1].fields[0].sw_access == "r");
      TEST_CHECK(map.registers[1].fields[0].reset_value == 0u);
    }

    // TX_DATA inside registerFile (0x20 + 0x04 = 0x24)
    TEST_CHECK(map.registers[2].name == "TX_DATA");
    TEST_CHECK(map.registers[2].offset == 0x24u);
    TEST_CHECK(map.registers[2].fields.size() == 1u);
    if (map.registers[2].fields.size() == 1u) {
      TEST_CHECK(map.registers[2].fields[0].name == "byte");
      TEST_CHECK(map.registers[2].fields[0].lsb == 0u);
      TEST_CHECK(map.registers[2].fields[0].msb == 7u);
      TEST_CHECK(map.registers[2].fields[0].sw_access == "w");
      TEST_CHECK(!map.registers[2].fields[0].reset_value.has_value());
    }
  }

  // 2. Also verify IEEE 1685-2009 `spirit:` prefix & `#hex` offset literal.
  const std::string spirit_xml = R"(
<spirit:memoryMap>
  <spirit:name>gpio_map</spirit:name>
  <spirit:addressBlock>
    <spirit:name>blk</spirit:name>
    <spirit:baseAddress>#1000</spirit:baseAddress>
    <spirit:width>32</spirit:width>
    <spirit:register>
      <spirit:name>OUT_VAL</spirit:name>
      <spirit:addressOffset>#08</spirit:addressOffset>
      <spirit:field>
        <spirit:name>pins</spirit:name>
        <spirit:bitOffset>0</spirit:bitOffset>
        <spirit:bitWidth>16</spirit:bitWidth>
        <spirit:access>read-write</spirit:access>
      </spirit:field>
    </spirit:register>
  </spirit:addressBlock>
</spirit:memoryMap>
)";
  auto spirit_res = sv::ir_rdl::ParseIpXactXml(spirit_xml);
  TEST_CHECK(spirit_res.has_value());
  if (spirit_res.has_value()) {
    TEST_CHECK(spirit_res->name == "gpio_map");
    TEST_CHECK(spirit_res->base_addr == 0x1000u);
    TEST_CHECK(spirit_res->registers.size() == 1u);
    if (spirit_res->registers.size() == 1u) {
      TEST_CHECK(spirit_res->registers[0].offset == 0x08u);
      TEST_CHECK(spirit_res->registers[0].fields.size() == 1u);
      if (spirit_res->registers[0].fields.size() == 1u) {
        TEST_CHECK(spirit_res->registers[0].fields[0].msb == 15u);
        TEST_CHECK(spirit_res->registers[0].fields[0].lsb == 0u);
      }
    }
  }

  // 3. Ingest IP-XACT map into DesignGraph and verify overlays + provenance.
  sv::spine::DesignGraph graph;
  TEST_CHECK(sv::ir_rdl::IngestRdlToGraph(graph, map, "ipxact/spi_csr.xml").has_value());
  const auto tx_reg = graph.FindByPath("/spi_csr/TX_DATA");
  const auto clk_div_fld = graph.FindByPath("/spi_csr/SPI_CTRL/clk_div");
  TEST_CHECK(tx_reg.has_value());
  TEST_CHECK(clk_div_fld.has_value());
  if (tx_reg.has_value()) {
    const auto abs_addr = graph.Overlays().GetValue(*tx_reg, "rdl.register", "abs_addr");
    TEST_CHECK(abs_addr.has_value() && std::get<uint64_t>(*abs_addr) == 0x40000024u);
  }
  if (clk_div_fld.has_value()) {
    const auto rst_exp = graph.Overlays().ExplainValueSource(*clk_div_fld, "rdl.field", "reset");
    TEST_CHECK(rst_exp.winner.has_value());
    if (rst_exp.winner.has_value()) {
      TEST_CHECK(std::get<uint64_t>(rst_exp.winner->value) == 5u);
      TEST_CHECK(rst_exp.winner->layer_name.find("spi_csr.xml") != std::string::npos);
    }
  }

  // 4. Deterministic JSON dump for IP-XACT map.
  const std::string xml_json1 = sv::ir_rdl::DumpRdlJson(map);
  const std::string xml_json2 = sv::ir_rdl::DumpRdlJson(map);
  TEST_CHECK(xml_json1 == xml_json2);
  TEST_CHECK(xml_json1.find("\"name\":\"spi_csr\"") != std::string::npos);
  TEST_CHECK(xml_json1.find("\"name\":\"TX_DATA\",\"offset\":36") != std::string::npos);

  // 5. Malformed IP-XACT XML error handling.
  TEST_CHECK(!sv::ir_rdl::ParseIpXactXml("").has_value());
  TEST_CHECK(!sv::ir_rdl::ParseIpXactXml("<memoryMap><name>x</other></memoryMap>").has_value());
  TEST_CHECK(
      !sv::ir_rdl::ParseIpXactXml("<component><name>no_maps</name></component>").has_value());
  TEST_CHECK(!sv::ir_rdl::ParseIpXactXml("<memoryMap><!-- unclosed").has_value());
}

void TestPluginRegistryDispatch() {
  sv::plugin::PluginRegistry registry;
  TEST_CHECK(registry.RegisterCoreBuiltins().has_value());
  TEST_CHECK(sv::ir_sdc::RegisterSdcPlugin(registry).has_value());
  TEST_CHECK(sv::ir_rdl::RegisterRdlPlugin(registry).has_value());

  // Duplicate registration must fail deterministically.
  TEST_CHECK(!sv::ir_sdc::RegisterSdcPlugin(registry).has_value());
  TEST_CHECK(!sv::ir_rdl::RegisterRdlPlugin(registry).has_value());

  const auto* sdc_plugin = registry.FindById("svlang.frontend.sdc");
  TEST_CHECK(sdc_plugin != nullptr);
  if (sdc_plugin != nullptr) {
    TEST_CHECK(sv::plugin::HasCapability(sdc_plugin->manifest.capabilities,
                                         sv::plugin::PluginCapability::kFrontend));
    TEST_CHECK(sv::plugin::HasCapability(sdc_plugin->manifest.capabilities,
                                         sv::plugin::PluginCapability::kOverlaySchema));
    TEST_CHECK(registry.FindFrontendForExtension(".sdc") == sdc_plugin);
    TEST_CHECK(!sdc_plugin->manifest.overlay_schemas.empty());
    TEST_CHECK(sdc_plugin->manifest.overlay_schemas[0] == "sdc.clock");
  }

  const auto* rdl_plugin = registry.FindById("svlang.frontend.rdl");
  TEST_CHECK(rdl_plugin != nullptr);
  if (rdl_plugin != nullptr) {
    TEST_CHECK(sv::plugin::HasCapability(rdl_plugin->manifest.capabilities,
                                         sv::plugin::PluginCapability::kFrontend));
    TEST_CHECK(sv::plugin::HasCapability(rdl_plugin->manifest.capabilities,
                                         sv::plugin::PluginCapability::kOverlaySchema));
    TEST_CHECK(registry.FindFrontendForExtension(".rdl") == rdl_plugin);
    TEST_CHECK(registry.FindFrontendForExtension(".xml") == rdl_plugin);
    TEST_CHECK(!rdl_plugin->manifest.overlay_schemas.empty());
    TEST_CHECK(rdl_plugin->manifest.overlay_schemas[0] == "rdl.register");
  }

  // Dispatch SV + SDC + RDL + IP-XACT XML plugins onto a single unified DesignGraph.
  sv::spine::DesignGraph unified;
  const std::string sv_src =
      "module soc(input logic sys_clk, output logic irq_out); assign irq_out = sys_clk; "
      "endmodule\n";
  const std::string sdc_src = "create_clock -name sys_clk -period 4.0 [get_ports sys_clk]\n";
  const std::string rdl_src = R"(
addrmap soc_regs {
  reg {
    field { sw = rw; hw = r; reset = 0x1; } en[0];
  } CFG @ 0x0;
};
)";
  const std::string xml_src = R"(<?xml version="1.0"?>
<ipxact:memoryMap>
  <ipxact:name>dma_regs</ipxact:name>
  <ipxact:addressBlock>
    <ipxact:name>blk</ipxact:name>
    <ipxact:baseAddress>0x2000</ipxact:baseAddress>
    <ipxact:width>32</ipxact:width>
    <ipxact:register>
      <ipxact:name>DMA_GO</ipxact:name>
      <ipxact:addressOffset>0x0</ipxact:addressOffset>
      <ipxact:field>
        <ipxact:name>start</ipxact:name>
        <ipxact:bitOffset>0</ipxact:bitOffset>
        <ipxact:bitWidth>1</ipxact:bitWidth>
        <ipxact:access>write-only</ipxact:access>
      </ipxact:field>
    </ipxact:register>
  </ipxact:addressBlock>
</ipxact:memoryMap>
)";

  TEST_CHECK(registry.RunFrontend(".sv", unified, "soc.sv", sv_src).has_value());
  TEST_CHECK(registry.RunFrontend(".sdc", unified, "soc.sdc", sdc_src).has_value());
  TEST_CHECK(registry.RunFrontend(".rdl", unified, "soc.rdl", rdl_src).has_value());
  TEST_CHECK(registry.RunFrontend(".xml", unified, "dma.xml", xml_src).has_value());

  const auto sys_clk = unified.FindByPath("/soc/sys_clk");
  TEST_CHECK(sys_clk.has_value());
  if (sys_clk.has_value()) {
    const auto p = unified.Overlays().GetValue(*sys_clk, "sdc.clock:default", "period_ns");
    TEST_CHECK(p.has_value() && ApproxEq(std::get<double>(*p), 4.0));
  }

  const auto cfg_en = unified.FindByPath("/soc_regs/CFG/en");
  TEST_CHECK(cfg_en.has_value());
  if (cfg_en.has_value()) {
    const auto rst = unified.Overlays().GetValue(*cfg_en, "rdl.field", "reset");
    TEST_CHECK(rst.has_value() && std::get<uint64_t>(*rst) == 1u);
  }

  const auto dma_start = unified.FindByPath("/dma_regs/DMA_GO/start");
  TEST_CHECK(dma_start.has_value());
  if (dma_start.has_value()) {
    const auto sw = unified.Overlays().GetValue(*dma_start, "rdl.field", "sw_access");
    TEST_CHECK(sw.has_value() && std::get<std::string>(*sw) == "w");
  }
}

void TestThreadSafety() {
  // Exercise concurrent stateless parsing & independent graph ingestion under TSan.
  const std::string sdc_text = "create_clock -name c0 -period 2.5 [get_ports c0]\n";
  const std::string rdl_text = "addrmap m { reg { field { sw = rw; } f[3:0]; } r0 @ 0x0; };\n";
  const std::string xml_text =
      "<memoryMap><name>xm</name><addressBlock><name>b</name>"
      "<register><name>r0</name><addressOffset>0</addressOffset>"
      "<field><name>f0</name><bitOffset>0</bitOffset><bitWidth>4</bitWidth></field>"
      "</register></addressBlock></memoryMap>";
  bool ok_a = false;
  bool ok_b = false;
  bool ok_c = false;

  std::thread t1([&]() {
    auto res = sv::ir_sdc::ParseSdc(sdc_text, "turbo");
    ok_a = res.has_value() && res->clocks.size() == 1u && ApproxEq(res->clocks[0].period_ns, 2.5);
  });
  std::thread t2([&]() {
    auto res = sv::ir_rdl::ParseSystemRdl(rdl_text);
    sv::spine::DesignGraph g;
    ok_b = res.has_value() && sv::ir_rdl::IngestRdlToGraph(g, *res).has_value() &&
           g.FindByPath("/m/r0/f").has_value();
  });
  std::thread t3([&]() {
    auto res = sv::ir_rdl::ParseIpXactXml(xml_text);
    sv::spine::DesignGraph g;
    ok_c = res.has_value() && sv::ir_rdl::IngestRdlToGraph(g, *res).has_value() &&
           g.FindByPath("/xm/r0/f0").has_value();
  });
  t1.join();
  t2.join();
  t3.join();
  TEST_CHECK(ok_a);
  TEST_CHECK(ok_b);
  TEST_CHECK(ok_c);
}

void TestRdlAndIpXactOverlapValidation() {
  // 1. SystemRDL overlapping field bit-slices inside a register.
  const std::string rdl_field_overlap = R"(
addrmap bad_fields {
  reg {
    field { sw = rw; } lo[7:0];
    field { sw = rw; } hi[11:4];
  } CTRL @ 0x0;
};
)";
  const auto rf_res = sv::ir_rdl::ParseSystemRdl(rdl_field_overlap);
  TEST_CHECK(!rf_res.has_value());
  if (!rf_res.has_value()) {
    TEST_CHECK(rf_res.error().message.find("overlapping fields") != std::string::npos);
  }

  // 2. SystemRDL field exceeding register width.
  const std::string rdl_field_oob = R"(
addrmap bad_width {
  reg {
    regwidth = 32;
    field { sw = rw; } wide[35:28];
  } CTRL @ 0x0;
};
)";
  const auto rw_res = sv::ir_rdl::ParseSystemRdl(rdl_field_oob);
  TEST_CHECK(!rw_res.has_value());
  if (!rw_res.has_value()) {
    TEST_CHECK(rw_res.error().message.find("exceeds register") != std::string::npos);
  }

  // 3. SystemRDL colliding register address offsets (exact & 64-bit partial overlap & regfile).
  const std::string rdl_reg_exact_overlap = R"(
addrmap bad_offsets {
  reg { field {} a[0]; } R0 @ 0x04;
  reg { field {} b[0]; } R1 @ 0x04;
};
)";
  const auto re_res = sv::ir_rdl::ParseSystemRdl(rdl_reg_exact_overlap);
  TEST_CHECK(!re_res.has_value());
  if (!re_res.has_value()) {
    TEST_CHECK(re_res.error().message.find("overlapping register offsets") != std::string::npos);
  }

  const std::string rdl_reg_partial_overlap = R"(
addrmap bad_partial {
  reg { regwidth = 64; field {} w[63:0]; } R64 @ 0x00;
  reg { regwidth = 32; field {} v[31:0]; } R32 @ 0x04;
};
)";
  const auto rp_res = sv::ir_rdl::ParseSystemRdl(rdl_reg_partial_overlap);
  TEST_CHECK(!rp_res.has_value());
  if (!rp_res.has_value()) {
    TEST_CHECK(rp_res.error().message.find("overlapping register offsets") != std::string::npos);
  }

  const std::string rdl_regfile_overlap = R"(
addrmap bad_rf {
  reg { field {} a[0]; } BASE_REG @ 0x10;
  regfile {
    reg { field {} b[0]; } INNER @ 0x00;
  } RF @ 0x10;
};
)";
  const auto rrf_res = sv::ir_rdl::ParseSystemRdl(rdl_regfile_overlap);
  TEST_CHECK(!rrf_res.has_value());
  if (!rrf_res.has_value()) {
    TEST_CHECK(rrf_res.error().message.find("overlapping register offsets") != std::string::npos);
  }

  // 4. IP-XACT XML overlapping field bit-slices inside a register.
  const std::string xml_field_overlap = R"(<?xml version="1.0"?>
<ipxact:memoryMap>
  <ipxact:name>bad_xml_fields</ipxact:name>
  <ipxact:addressBlock>
    <ipxact:name>blk</ipxact:name>
    <ipxact:width>32</ipxact:width>
    <ipxact:register>
      <ipxact:name>CTRL</ipxact:name>
      <ipxact:addressOffset>0x0</ipxact:addressOffset>
      <ipxact:field><ipxact:name>f0</ipxact:name><ipxact:bitOffset>0</ipxact:bitOffset><ipxact:bitWidth>8</ipxact:bitWidth></ipxact:field>
      <ipxact:field><ipxact:name>f1</ipxact:name><ipxact:bitOffset>6</ipxact:bitOffset><ipxact:bitWidth>4</ipxact:bitWidth></ipxact:field>
    </ipxact:register>
  </ipxact:addressBlock>
</ipxact:memoryMap>
)";
  const auto xf_res = sv::ir_rdl::ParseIpXactXml(xml_field_overlap);
  TEST_CHECK(!xf_res.has_value());
  if (!xf_res.has_value()) {
    TEST_CHECK(xf_res.error().message.find("overlapping fields") != std::string::npos);
  }

  // 5. IP-XACT XML colliding register address offsets (direct & registerFile).
  const std::string xml_reg_overlap = R"(<?xml version="1.0"?>
<ipxact:memoryMap>
  <ipxact:name>bad_xml_offsets</ipxact:name>
  <ipxact:addressBlock>
    <ipxact:name>blk</ipxact:name>
    <ipxact:width>32</ipxact:width>
    <ipxact:register>
      <ipxact:name>R0</ipxact:name>
      <ipxact:addressOffset>0x10</ipxact:addressOffset>
      <ipxact:size>32</ipxact:size>
      <ipxact:field><ipxact:name>a</ipxact:name><ipxact:bitOffset>0</ipxact:bitOffset><ipxact:bitWidth>1</ipxact:bitWidth></ipxact:field>
    </ipxact:register>
    <ipxact:registerFile>
      <ipxact:name>rf</ipxact:name>
      <ipxact:addressOffset>0x10</ipxact:addressOffset>
      <ipxact:register>
        <ipxact:name>R1</ipxact:name>
        <ipxact:addressOffset>0x00</ipxact:addressOffset>
        <ipxact:size>32</ipxact:size>
        <ipxact:field><ipxact:name>b</ipxact:name><ipxact:bitOffset>0</ipxact:bitOffset><ipxact:bitWidth>1</ipxact:bitWidth></ipxact:field>
      </ipxact:register>
    </ipxact:registerFile>
  </ipxact:addressBlock>
</ipxact:memoryMap>
)";
  const auto xr_res = sv::ir_rdl::ParseIpXactXml(xml_reg_overlap);
  TEST_CHECK(!xr_res.has_value());
  if (!xr_res.has_value()) {
    TEST_CHECK(xr_res.error().message.find("overlapping register offsets") != std::string::npos);
  }

  // 6. PluginRegistry dispatch must fail closed on both invalid .rdl and .xml.
  sv::plugin::PluginRegistry registry;
  TEST_CHECK(sv::ir_rdl::RegisterRdlPlugin(registry).has_value());
  sv::spine::DesignGraph g;
  TEST_CHECK(!registry.RunFrontend(".rdl", g, "bad.rdl", rdl_field_overlap).has_value());
  TEST_CHECK(!registry.RunFrontend(".xml", g, "bad.xml", xml_reg_overlap).has_value());
}

}  // namespace

int main() {
  TestSdcParsingAndMultiModeOverlays();
  TestSdcWildcardMatching();
  TestSystemRdlParsingAndGraphIngestion();
  TestIpXactXmlParsingAndGraphIngestion();
  TestRdlAndIpXactOverlapValidation();
  TestPluginRegistryDispatch();
  TestThreadSafety();

  if (g_failures != 0) {
    const std::string msg = sv::Format("sdc_rdl_test: {} failure(s)\n", g_failures);
    std::fputs(msg.c_str(), stderr);
    return 1;
  }
  std::fputs("sdc_rdl_test: ALL PASSED\n", stdout);
  return 0;
}
