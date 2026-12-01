#include "sv/ir_sc/systemc.hpp"

#include <algorithm>
#include <cstdio>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "sv/base/cancel.hpp"
#include "sv/base/error.hpp"
#include "sv/ir_rtl/lower.hpp"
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
    std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
    ++g_failures;
  }
}

#define TEST_CHECK(x) Check(static_cast<bool>(x), #x, __LINE__)

void TestSvNetlistSystemCRoundTrip() {
  const std::string sv_src = R"(
module counter_alu(
  input  logic       clk,
  input  logic       rst_n,
  input  logic       en,
  input  logic [7:0] step,
  output logic [7:0] count_out,
  output logic [3:0] low_nib
);
  logic [7:0] cnt;
  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) begin
      cnt <= 8'd0;
    end else if (en) begin
      cnt <= cnt + step;
    end
  end
  assign count_out = cnt;
  assign low_nib = cnt[3:0];
endmodule
)";

  sv::syntax::SourceManager sm;
  auto unit = sv::syntax::ParseSourceString(sm, "counter_alu.sv", sv_src);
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

  // Emit SystemC 3.0 `SC_MODULE`.
  sv::ir_sc::EmitSystemCOptions opts;
  opts.include_systemc_header = true;
  opts.emit_metadata = true;
  auto sc_text = sv::ir_sc::EmitSystemC(*nl, opts);
  TEST_CHECK(sc_text.has_value());
  if (!sc_text.has_value()) {
    return;
  }
  TEST_CHECK(sc_text->find("#include <systemc>") != std::string::npos);
  TEST_CHECK(sc_text->find("// @svlang.sc.module counter_alu") != std::string::npos);
  TEST_CHECK(sc_text->find("SC_MODULE(counter_alu)") != std::string::npos);
  TEST_CHECK(sc_text->find("sc_in<sc_uint<8>> step;") != std::string::npos);
  TEST_CHECK(sc_text->find("sc_out<sc_uint<8>> count_out;") != std::string::npos);
  TEST_CHECK(sc_text->find("sc_out<sc_uint<4>> low_nib;") != std::string::npos);
  TEST_CHECK(sc_text->find("SC_METHOD(eval_comb);") != std::string::npos);
  TEST_CHECK(sc_text->find("SC_METHOD(eval_seq);") != std::string::npos);
  TEST_CHECK(sc_text->find("sensitive << clk.pos();") != std::string::npos);

  // Parse emitted SystemC back into a verified `sv::ir_rtl::Netlist`.
  auto rt_nl = sv::ir_sc::ParseSystemCModule(*sc_text);
  TEST_CHECK(rt_nl.has_value());
  if (!rt_nl.has_value()) {
    return;
  }
  TEST_CHECK(rt_nl->top_name == "counter_alu");
  TEST_CHECK(rt_nl->ports.size() == nl->ports.size());
  TEST_CHECK(rt_nl->states.size() == nl->states.size());
  if (!rt_nl->states.empty()) {
    TEST_CHECK(rt_nl->states[0].clock.has_value());
    if (rt_nl->states[0].clock.has_value()) {
      TEST_CHECK(rt_nl->states[0].clock->edge == sv::ir_rtl::Edge::kPosedge);
    }
    TEST_CHECK(rt_nl->states[0].async_reset.has_value());
    if (rt_nl->states[0].async_reset.has_value()) {
      TEST_CHECK(!rt_nl->states[0].async_reset->active_high);
    }
  }

  // Emit SystemVerilog from the round-tripped Netlist and verify it re-parses cleanly!
  auto sv_rt = sv::ir_sc::EmitSystemVerilog(*rt_nl);
  TEST_CHECK(sv_rt.has_value());
  if (!sv_rt.has_value()) {
    return;
  }
  TEST_CHECK(sv_rt->find("module counter_alu (") != std::string::npos);
  TEST_CHECK(sv_rt->find("always_ff @(posedge ") != std::string::npos);
  TEST_CHECK(sv_rt->find("assign count_out =") != std::string::npos);
  TEST_CHECK(sv_rt->find("endmodule") != std::string::npos);

  sv::syntax::SourceManager sm2;
  auto re_unit = sv::syntax::ParseSourceString(sm2, "counter_alu_rt.sv", *sv_rt);
  TEST_CHECK(re_unit.has_value());
  if (re_unit.has_value()) {
    auto re_elab = sv::sema::Elaborate(*re_unit);
    TEST_CHECK(re_elab.has_value());
  }

  // Negative check: source without `SC_MODULE` returns an error.
  auto bad = sv::ir_sc::ParseSystemCModule("int not_a_module = 42;\n");
  TEST_CHECK(!bad.has_value());
  if (!bad.has_value()) {
    TEST_CHECK(bad.error().code == sv::ErrorCode::kElaboration);
  }
}

void TestEmitUvmTestbenchCraveFc4sc() {
  const std::string sv_tb = R"(
package axi_tb_pkg;
  typedef enum logic [1:0] {
    BURST_FIXED = 2'd0,
    BURST_INCR  = 2'd1,
    BURST_WRAP  = 2'd2
  } burst_t;

  class axi_txn extends uvm_sequence_item;
    rand  bit [31:0] addr;
    randc bit [7:0]  len;
    rand  bit        is_write;
    int              tag;

    constraint c_addr {
      addr inside {[32'h1000:32'h1FFF], 32'h4000};
      soft len <= 8'd16;
      is_write -> len > 8'd0;
    }

    covergroup cg_axi;
      cp_len: coverpoint len {
        bins single = {0};
        bins burst  = {[1:15]};
      }
      cp_rw: coverpoint is_write;
      cx_rw_len: cross cp_rw, cp_len;
    endgroup

    function void post_randomize();
    endfunction
  endclass
endpackage
)";

  sv::syntax::SourceManager sm;
  sv::syntax::FeatureFlags flags;
  flags.enable_crv = true;
  flags.enable_coverage = true;
  auto unit = sv::syntax::ParseSourceString(sm, "axi_tb_pkg.sv", sv_tb, {}, flags);
  TEST_CHECK(unit.has_value());
  if (!unit.has_value()) {
    return;
  }

  auto uvm_cpp = sv::ir_sc::EmitUvmTestbench(*unit);
  TEST_CHECK(uvm_cpp.has_value());
  if (!uvm_cpp.has_value()) {
    return;
  }
  TEST_CHECK(uvm_cpp->find("#include <uvm>") != std::string::npos);
  TEST_CHECK(uvm_cpp->find("#include <crave/ConstrainedRandom.hpp>") != std::string::npos);
  TEST_CHECK(uvm_cpp->find("#include <fc4sc.hpp>") != std::string::npos);
  TEST_CHECK(uvm_cpp->find("enum class burst_t : uint32_t") != std::string::npos);
  TEST_CHECK(
      uvm_cpp->find("class axi_txn : public uvm::uvm_sequence_item, public crave::rand_obj") !=
      std::string::npos);
  TEST_CHECK(uvm_cpp->find("UVM_OBJECT_UTILS(axi_txn);") != std::string::npos);
  TEST_CHECK(uvm_cpp->find("crave::randv<uint32_t> addr{this};") != std::string::npos);
  TEST_CHECK(uvm_cpp->find("/*randc*/ crave::randv<uint8_t> len{this};") != std::string::npos);
  TEST_CHECK(uvm_cpp->find("crave::soft_constraint(") != std::string::npos);
  TEST_CHECK(uvm_cpp->find("crave::if_then(") != std::string::npos);
  TEST_CHECK(uvm_cpp->find("class cg_axi : public fc4sc::covergroup") != std::string::npos);
  TEST_CHECK(uvm_cpp->find("fc4sc::coverpoint<uint64_t> cp_len") != std::string::npos);
  TEST_CHECK(uvm_cpp->find("fc4sc::interval(") != std::string::npos);
  TEST_CHECK(uvm_cpp->find("fc4sc::cross<uint64_t> cx_rw_len") != std::string::npos);
  TEST_CHECK(uvm_cpp->find("virtual void post_randomize()") != std::string::npos);

  // Verify disabling CRAVE & FC4SC strips their headers and wrappers cleanly.
  sv::ir_sc::EmitUvmOptions bare_opts;
  bare_opts.include_uvm_headers = false;
  bare_opts.emit_crave = false;
  bare_opts.emit_fc4sc = false;
  auto bare = sv::ir_sc::EmitUvmTestbench(*unit, bare_opts);
  TEST_CHECK(bare.has_value());
  if (bare.has_value()) {
    TEST_CHECK(bare->find("#include <uvm>") == std::string::npos);
    TEST_CHECK(bare->find("crave::") == std::string::npos);
    TEST_CHECK(bare->find("fc4sc::") == std::string::npos);
  }
}

void TestTlm2HierarchyExtraction() {
  const std::string tlm_src = R"(
#pragma once
#include <systemc>
#include <tlm>
#include <tlm_utils/simple_initiator_socket.h>
#include <tlm_utils/simple_target_socket.h>

// Comment with fake SC_MODULE(IgnoredMod) { sc_in<bool> fake; };
/* Multi-line comment with tlm::tlm_target_socket<64> ignored_sock; */

SC_MODULE(CpuCore) {
  sc_in<bool> clk{"clk"};
  sc_in<sc_dt::sc_uint<32>> irq_vec;
  sc_out<bool> halted;
  tlm_utils::simple_initiator_socket<CpuCore, 64> axi_m{"axi_m"};
  tlm::tlm_initiator_socket<32, tlm::tlm_base_protocol_types> dbg_m;

  sc_signal<sc_uint<32>> pc_sig;
  uint32_t local_counter = 0;
  sc_event step_ev;

  void fetch_thread();
  void eval_irq();

  SC_CTOR(CpuCore) {
    SC_THREAD(fetch_thread);
    SC_METHOD(eval_irq);
  }
};

struct SramCtrl : public sc_core::sc_module {
 public:
  sc_core::sc_in<bool> clk;
  sc_inout<sc_lv<16>> gpio_bus;
  tlm_utils::simple_target_socket<SramCtrl, 64> mem_s{"mem_s"};
  tlm::tlm_target_socket<> cfg_s;
  sc_signal<bool> busy_sig, ready_sig;
  std::vector<uint8_t> storage;

  explicit SramCtrl(sc_core::sc_module_name name) : sc_core::sc_module(name) {
    SC_METHOD(service_req);
  }
  void b_transport(tlm::tlm_generic_payload& trans, sc_core::sc_time& delay);
};

SC_MODULE(SocTop) {
  sc_in_clk sys_clk;
  sc_out<sc_uint<8>> status_leds;
  CpuCore u_cpu{"u_cpu"};
  SramCtrl* u_sram = nullptr;
  std::unique_ptr<DmaEngine> u_dma;
  sc_signal<bool> irq_line;

  SC_CTOR(SocTop) {
    SC_METHOD(monitor_proc);
  }
};
)";

  auto res = sv::ir_sc::ExtractSystemCHierarchy(tlm_src);
  TEST_CHECK(res.has_value());
  if (!res.has_value()) {
    return;
  }
  TEST_CHECK(res->size() == 3u);
  if (res->size() != 3u) {
    return;
  }

  // 1. CpuCore
  const auto& cpu = (*res)[0];
  TEST_CHECK(cpu.name == "CpuCore");
  TEST_CHECK(cpu.ports.size() == 3u);
  if (cpu.ports.size() == 3u) {
    TEST_CHECK(cpu.ports[0].name == "clk" && cpu.ports[0].direction == "in" &&
               cpu.ports[0].width == 1u);
    TEST_CHECK(cpu.ports[1].name == "irq_vec" && cpu.ports[1].direction == "in" &&
               cpu.ports[1].width == 32u);
    TEST_CHECK(cpu.ports[2].name == "halted" && cpu.ports[2].direction == "out" &&
               cpu.ports[2].width == 1u);
  }
  TEST_CHECK(cpu.sockets.size() == 2u);
  if (cpu.sockets.size() == 2u) {
    TEST_CHECK(cpu.sockets[0].name == "axi_m" && cpu.sockets[0].kind == "initiator" &&
               cpu.sockets[0].bus_width == "64");
    TEST_CHECK(cpu.sockets[1].name == "dbg_m" && cpu.sockets[1].kind == "initiator" &&
               cpu.sockets[1].bus_width == "32");
  }
  TEST_CHECK(cpu.signals.size() == 1u && cpu.signals[0] == "pc_sig");
  TEST_CHECK(cpu.processes.size() == 2u);
  if (cpu.processes.size() == 2u) {
    TEST_CHECK(std::ranges::find(cpu.processes, "fetch_thread") != cpu.processes.end());
    TEST_CHECK(std::ranges::find(cpu.processes, "eval_irq") != cpu.processes.end());
  }
  TEST_CHECK(cpu.sub_instances.empty());

  // 2. SramCtrl (`struct : public sc_core::sc_module`)
  const auto& sram = (*res)[1];
  TEST_CHECK(sram.name == "SramCtrl");
  TEST_CHECK(sram.ports.size() == 2u);
  if (sram.ports.size() == 2u) {
    TEST_CHECK(sram.ports[0].name == "clk" && sram.ports[0].direction == "in");
    TEST_CHECK(sram.ports[1].name == "gpio_bus" && sram.ports[1].direction == "inout" &&
               sram.ports[1].width == 16u);
  }
  TEST_CHECK(sram.sockets.size() == 2u);
  if (sram.sockets.size() == 2u) {
    TEST_CHECK(sram.sockets[0].name == "mem_s" && sram.sockets[0].kind == "target" &&
               sram.sockets[0].bus_width == "64");
    TEST_CHECK(sram.sockets[1].name == "cfg_s" && sram.sockets[1].kind == "target" &&
               sram.sockets[1].bus_width == "32");
  }
  TEST_CHECK(sram.signals.size() == 2u && sram.signals[0] == "busy_sig" &&
             sram.signals[1] == "ready_sig");
  TEST_CHECK(sram.processes.size() == 1u && sram.processes[0] == "service_req");
  TEST_CHECK(sram.sub_instances.empty());

  // 3. SocTop (child instances: direct, pointer, unique_ptr)
  const auto& top = (*res)[2];
  TEST_CHECK(top.name == "SocTop");
  TEST_CHECK(top.ports.size() == 2u);
  if (top.ports.size() == 2u) {
    TEST_CHECK(top.ports[0].name == "sys_clk" && top.ports[0].direction == "in" &&
               top.ports[0].width == 1u);
    TEST_CHECK(top.ports[1].name == "status_leds" && top.ports[1].direction == "out" &&
               top.ports[1].width == 8u);
  }
  TEST_CHECK(top.sub_instances.size() == 3u);
  if (top.sub_instances.size() == 3u) {
    TEST_CHECK(top.sub_instances[0].type_name == "CpuCore" &&
               top.sub_instances[0].inst_name == "u_cpu");
    TEST_CHECK(top.sub_instances[1].type_name == "SramCtrl" &&
               top.sub_instances[1].inst_name == "u_sram");
    TEST_CHECK(top.sub_instances[2].type_name == "DmaEngine" &&
               top.sub_instances[2].inst_name == "u_dma");
  }
  TEST_CHECK(top.signals.size() == 1u && top.signals[0] == "irq_line");
  TEST_CHECK(top.processes.size() == 1u && top.processes[0] == "monitor_proc");

  // Negative check: unterminated module returns kCompile error.
  auto unterminated = sv::ir_sc::ExtractSystemCHierarchy("SC_MODULE(Broken) { sc_in<bool> clk;\n");
  TEST_CHECK(!unterminated.has_value());
  if (!unterminated.has_value()) {
    TEST_CHECK(unterminated.error().code == sv::ErrorCode::kCompile);
  }
}

void TestDesignGraphIngestionAndExplain() {
  const std::string sc_src = R"(
SC_MODULE(LeafIp) {
  sc_in<bool> clk;
  tlm::tlm_target_socket<64> axi_s;
  SC_CTOR(LeafIp) { SC_METHOD(tick); }
};

SC_MODULE(TopSubsys) {
  sc_in<bool> clk;
  sc_out<sc_uint<16>> status;
  tlm_utils::simple_initiator_socket<TopSubsys, 128> mem_init;
  sc_signal<sc_uint<16>> internal_bus;
  LeafIp u_leaf;
  SC_CTOR(TopSubsys) { SC_THREAD(run_main); }
};
)";

  sv::spine::DesignGraph graph;
  auto st = sv::ir_sc::IngestSystemCToGraph(graph, "rtl/top_subsys.sc.h", sc_src);
  TEST_CHECK(st.has_value());
  if (!st.has_value()) {
    return;
  }

  // Verify entity kinds for all 6 entity categories.
  const auto top_id = graph.FindByPath("/TopSubsys");
  const auto port_id = graph.FindByPath("/TopSubsys/status");
  const auto init_sock_id = graph.FindByPath("/TopSubsys/mem_init");
  const auto targ_sock_id = graph.FindByPath("/LeafIp/axi_s");
  const auto sig_id = graph.FindByPath("/TopSubsys/internal_bus");
  const auto proc_id = graph.FindByPath("/TopSubsys/run_main");
  const auto inst_id = graph.FindByPath("/TopSubsys/u_leaf");

  TEST_CHECK(top_id.has_value());
  TEST_CHECK(port_id.has_value());
  TEST_CHECK(init_sock_id.has_value());
  TEST_CHECK(targ_sock_id.has_value());
  TEST_CHECK(sig_id.has_value());
  TEST_CHECK(proc_id.has_value());
  TEST_CHECK(inst_id.has_value());

  if (top_id.has_value()) {
    const auto* e = graph.GetEntity(*top_id);
    TEST_CHECK(e != nullptr && e->kind == sv::spine::EntityKind::kScModule);
  }
  if (port_id.has_value()) {
    const auto* e = graph.GetEntity(*port_id);
    TEST_CHECK(e != nullptr && e->kind == sv::spine::EntityKind::kPort && e->width == 16u);
  }
  if (sig_id.has_value()) {
    const auto* e = graph.GetEntity(*sig_id);
    TEST_CHECK(e != nullptr && e->kind == sv::spine::EntityKind::kVar);
  }
  if (proc_id.has_value()) {
    const auto* e = graph.GetEntity(*proc_id);
    TEST_CHECK(e != nullptr && e->kind == sv::spine::EntityKind::kProcess);
  }
  if (inst_id.has_value()) {
    const auto* e = graph.GetEntity(*inst_id);
    TEST_CHECK(e != nullptr && e->kind == sv::spine::EntityKind::kInstance);
  }

  // Verify `"sc.object"` Applied Domain Overlay opinions and `ExplainValueSource`.
  if (init_sock_id.has_value()) {
    const auto* e = graph.GetEntity(*init_sock_id);
    TEST_CHECK(e != nullptr && e->kind == sv::spine::EntityKind::kScSocket && e->width == 128u);
    TEST_CHECK(graph.Overlays().HasSchema(*init_sock_id, "sc.object"));

    const auto role_exp =
        graph.Overlays().ExplainValueSource(*init_sock_id, "sc.object", "socket_role");
    TEST_CHECK(role_exp.winner.has_value());
    if (role_exp.winner.has_value()) {
      TEST_CHECK(role_exp.winner->precedence == sv::spine::LayerPrecedence::kFunctionalDefault);
      TEST_CHECK(std::get<std::string>(role_exp.winner->value) == "initiator");
    }
    TEST_CHECK(role_exp.shadowed.empty());

    const auto bw = graph.Overlays().GetValue(*init_sock_id, "sc.object", "bus_width");
    TEST_CHECK(bw.has_value() && std::get<std::string>(*bw) == "128");
    const auto uri = graph.Overlays().GetValue(*init_sock_id, "sc.object", "source_uri");
    TEST_CHECK(uri.has_value() && std::get<std::string>(*uri) == "rtl/top_subsys.sc.h");

    // Apply a higher-precedence what-if override and confirm provenance shadows
    // `kFunctionalDefault`.
    const sv::LayerId whatif = graph.Overlays().AddLayer(
        "eco_override", sv::spine::LayerPrecedence::kWhatIfOverride, "eco.json");
    graph.Overlays().ApplyOpinion(whatif, *init_sock_id, "sc.object", "socket_role",
                                  std::string("bidirectional"));
    const auto role_after =
        graph.Overlays().ExplainValueSource(*init_sock_id, "sc.object", "socket_role");
    TEST_CHECK(role_after.winner.has_value());
    if (role_after.winner.has_value()) {
      TEST_CHECK(std::get<std::string>(role_after.winner->value) == "bidirectional");
    }
    TEST_CHECK(role_after.shadowed.size() == 1u);
    if (role_after.shadowed.size() == 1u) {
      TEST_CHECK(role_after.shadowed[0].precedence ==
                 sv::spine::LayerPrecedence::kFunctionalDefault);
      TEST_CHECK(std::get<std::string>(role_after.shadowed[0].value) == "initiator");
    }
  }

  if (targ_sock_id.has_value()) {
    const auto role_exp =
        graph.Overlays().ExplainValueSource(*targ_sock_id, "sc.object", "socket_role");
    TEST_CHECK(role_exp.winner.has_value());
    if (role_exp.winner.has_value()) {
      TEST_CHECK(std::get<std::string>(role_exp.winner->value) == "target");
    }
  }

  // Verify `"instantiates"` edge links `/TopSubsys/u_leaf` -> `/LeafIp`.
  const auto leaf_mod_id = graph.FindByPath("/LeafIp");
  bool found_inst_edge = false;
  if (inst_id.has_value() && leaf_mod_id.has_value()) {
    for (const auto& edge : graph.Edges()) {
      if (edge.src == *inst_id && edge.dst == *leaf_mod_id && edge.kind == "instantiates") {
        found_inst_edge = true;
      }
    }
  }
  TEST_CHECK(found_inst_edge);

  // Cooperative cancellation check.
  sv::CancellationSource csrc;
  csrc.Cancel(sv::CancelReason::kUserRequested);
  sv::spine::DesignGraph cancelled_graph;
  auto cancel_st =
      sv::ir_sc::IngestSystemCToGraph(cancelled_graph, "cancel.sc.h", sc_src, csrc.Token());
  TEST_CHECK(!cancel_st.has_value());
  if (!cancel_st.has_value()) {
    TEST_CHECK(cancel_st.error().code == sv::ErrorCode::kCancelled);
  }
}

void TestSystemCPluginRegistrationAndRunFrontend() {
  sv::plugin::PluginRegistry registry;
  TEST_CHECK(registry.RegisterCoreBuiltins().has_value());
  TEST_CHECK(sv::ir_sc::RegisterSystemCPlugin(registry).has_value());

  // Duplicate registration must fail cleanly.
  TEST_CHECK(!sv::ir_sc::RegisterSystemCPlugin(registry).has_value());

  const auto* desc = registry.FindById("svlang.frontend.systemc");
  TEST_CHECK(desc != nullptr);
  if (desc != nullptr) {
    TEST_CHECK(sv::plugin::HasCapability(desc->manifest.capabilities,
                                         sv::plugin::PluginCapability::kFrontend));
    TEST_CHECK(sv::plugin::HasCapability(desc->manifest.capabilities,
                                         sv::plugin::PluginCapability::kOverlaySchema));
    TEST_CHECK(desc->manifest.overlay_schemas.size() == 1u &&
               desc->manifest.overlay_schemas[0] == "sc.object");
  }
  TEST_CHECK(registry.FindFrontendForExtension(".sc.h") == desc);
  TEST_CHECK(registry.FindFrontendForExtension(".sc.hpp") == desc);
  TEST_CHECK(registry.FindFrontendForExtension(".sysc.h") == desc);

  const std::string dma_sc = R"(
SC_MODULE(DmaEngine) {
  sc_in<bool> clk;
  tlm::tlm_initiator_socket<64> dma_m;
  tlm::tlm_target_socket<32> csr_s;
  sc_signal<bool> irq_pending;
  SC_CTOR(DmaEngine) { SC_THREAD(transfer_loop); }
};
)";

  sv::spine::DesignGraph graph;
  auto run_st = registry.RunFrontend(".sc.h", graph, "ip/dma.sc.h", dma_sc);
  TEST_CHECK(run_st.has_value());
  if (!run_st.has_value()) {
    return;
  }

  const auto mod_id = graph.FindByPath("/DmaEngine");
  const auto init_id = graph.FindByPath("/DmaEngine/dma_m");
  const auto targ_id = graph.FindByPath("/DmaEngine/csr_s");
  const auto sig_id = graph.FindByPath("/DmaEngine/irq_pending");
  const auto proc_id = graph.FindByPath("/DmaEngine/transfer_loop");

  TEST_CHECK(mod_id.has_value());
  TEST_CHECK(init_id.has_value());
  TEST_CHECK(targ_id.has_value());
  TEST_CHECK(sig_id.has_value());
  TEST_CHECK(proc_id.has_value());

  if (init_id.has_value()) {
    const auto exp = graph.Overlays().ExplainValueSource(*init_id, "sc.object", "socket_role");
    TEST_CHECK(exp.winner.has_value());
    if (exp.winner.has_value()) {
      TEST_CHECK(std::get<std::string>(exp.winner->value) == "initiator");
      TEST_CHECK(exp.winner->precedence == sv::spine::LayerPrecedence::kFunctionalDefault);
    }
    const auto bw = graph.Overlays().GetValue(*init_id, "sc.object", "bus_width");
    TEST_CHECK(bw.has_value() && std::get<std::string>(*bw) == "64");
  }
  if (targ_id.has_value()) {
    const auto exp = graph.Overlays().ExplainValueSource(*targ_id, "sc.object", "socket_role");
    TEST_CHECK(exp.winner.has_value());
    if (exp.winner.has_value()) {
      TEST_CHECK(std::get<std::string>(exp.winner->value) == "target");
    }
  }
}

}  // namespace

int main() {
  TestSvNetlistSystemCRoundTrip();
  TestEmitUvmTestbenchCraveFc4sc();
  TestTlm2HierarchyExtraction();
  TestDesignGraphIngestionAndExplain();
  TestSystemCPluginRegistrationAndRunFrontend();

  if (g_failures != 0) {
    std::fprintf(stderr, "sv_systemc_test: %d failure(s)\n", g_failures);
    return 1;
  }
  std::puts("sv_systemc_test: ALL PASSED");
  return 0;
}
