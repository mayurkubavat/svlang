#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

#include "sv/ir_rtl/emit.hpp"
#include "sv/ir_rtl/lower.hpp"
#include "sv/ir_rtl/netlist.hpp"
#include "sv/ir_rtl/pass_manager.hpp"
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

#define EXPECT_TRUE(expr) Check(static_cast<bool>(expr), #expr, __LINE__)

sv::Result<sv::ir_rtl::Netlist> CompileToNetlist(std::string src,
                                                 sv::ir_rtl::LowerOptions opts = {}) {
  sv::syntax::SourceManager sm;
  SV_ASSIGN_OR_RETURN(auto unit, sv::syntax::ParseSourceString(sm, "test.sv", std::move(src)));
  SV_ASSIGN_OR_RETURN(auto elab, sv::sema::Elaborate(unit));
  return sv::ir_rtl::LowerToNetlist(elab, opts);
}

void TestCounterWithAsyncResetAndEmitters() {
  const std::string src = R"sv(
module counter #(parameter int W = 4) (
  input  logic         clk,
  input  logic         rst_n,
  input  logic         en,
  output logic [W-1:0] cnt
);
  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) cnt <= '0;
    else if (en) cnt <= cnt + 4'd1;
  end
  assert property (cnt <= 4'd15);
endmodule
)sv";

  auto nl = CompileToNetlist(src);
  EXPECT_TRUE(nl.has_value());
  if (!nl.has_value()) {
    return;
  }
  EXPECT_TRUE(nl->VerifyTopology().has_value());
  EXPECT_TRUE(nl->states.size() == 1);
  EXPECT_TRUE(nl->states[0].async_reset.has_value());
  EXPECT_TRUE(!nl->states[0].async_reset->active_high);
  EXPECT_TRUE(nl->checks.size() == 1);

  const std::string dump1 = sv::ir_rtl::DumpNetlist(*nl);
  const std::string dump2 = sv::ir_rtl::DumpNetlist(*nl);
  EXPECT_TRUE(dump1 == dump2);
  EXPECT_TRUE(dump1.find("netlist counter") != std::string::npos);
  EXPECT_TRUE(dump1.find("errors 0") != std::string::npos);

  const auto btor = sv::ir_rtl::EmitBtor2(*nl);
  EXPECT_TRUE(btor.has_value());
  EXPECT_TRUE(btor->find("sort bitvec 4") != std::string::npos);
  EXPECT_TRUE(btor->find("state ") != std::string::npos);
  EXPECT_TRUE(btor->find("next ") != std::string::npos);
  EXPECT_TRUE(btor->find("bad ") != std::string::npos);

  const auto aig = sv::ir_rtl::EmitAigerAscii(*nl);
  EXPECT_TRUE(aig.has_value());
  EXPECT_TRUE(aig->starts_with("aag "));

  const auto yosys = sv::ir_rtl::EmitYosysJson(*nl);
  EXPECT_TRUE(yosys.has_value());
  EXPECT_TRUE(yosys->find("\"counter\"") != std::string::npos);
  EXPECT_TRUE(yosys->find("\"$dff\"") != std::string::npos);
}

void TestMemoryBlastAndPassManager() {
  const std::string src = R"sv(
module tiny_ram (
  input  logic       clk,
  input  logic       we,
  input  logic [1:0] waddr,
  input  logic [7:0] wdata,
  input  logic [1:0] raddr,
  output logic [7:0] rdata
);
  logic [7:0] mem [0:3];
  always_ff @(posedge clk) begin
    if (we) mem[waddr] <= wdata;
  end
  assign rdata = mem[raddr];
endmodule
)sv";

  // Without blasting: memory stays word-level.
  auto nl_mem = CompileToNetlist(src, {.blast_memories = 0});
  EXPECT_TRUE(nl_mem.has_value());
  if (!nl_mem.has_value()) {
    return;
  }
  EXPECT_TRUE(nl_mem->memories.size() == 1);
  EXPECT_TRUE(nl_mem->memories[0].depth == 4);
  EXPECT_TRUE(sv::ir_rtl::EmitBtor2(*nl_mem).has_value());
  EXPECT_TRUE(!sv::ir_rtl::EmitAigerAscii(*nl_mem).has_value());  // Must blast before AIGER.

  // With PassManager BlastMemoriesPass: expands into 4 flip-flops and AIGER succeeds!
  sv::ir_rtl::PassManager pm(/*verify_each=*/true);
  auto pres = pm.RunPipeline(*nl_mem, sv::ir_rtl::BlastMemoriesPass{.max_words = 16},
                             sv::ir_rtl::ConstantFoldPass{}, sv::ir_rtl::DeadCodeElimPass{});
  EXPECT_TRUE(pres.has_value());
  EXPECT_TRUE(nl_mem->memories.empty());
  EXPECT_TRUE(nl_mem->states.size() == 4);
  EXPECT_TRUE(sv::ir_rtl::EmitAigerAscii(*nl_mem).has_value());
}

void TestFailClosedChecks() {
  // 1. Combinational loop
  const auto loop_res = CompileToNetlist(R"sv(
module loop_m (output logic a);
  logic b;
  assign a = b;
  assign b = a;
endmodule
)sv");
  EXPECT_TRUE(!loop_res.has_value());
  EXPECT_TRUE(loop_res.error().message.find("combinational loop") != std::string::npos);

  // 2. Mixed continuous and procedural assignment to var
  const auto mix_res = CompileToNetlist(R"sv(
module mix_m (input logic d, output logic v);
  assign v = d;
  always_comb v = ~d;
endmodule
)sv");
  EXPECT_TRUE(!mix_res.has_value());
  EXPECT_TRUE(mix_res.error().message.find("cannot mix continuous and procedural") !=
              std::string::npos);

  // 3. Multiple continuous assignments to var
  const auto two_res = CompileToNetlist(R"sv(
module two_m (input logic a, input logic b, output logic v);
  assign v = a;
  assign v = b;
endmodule
)sv");
  EXPECT_TRUE(!two_res.has_value());
  EXPECT_TRUE(two_res.error().message.find("multiple continuous assignments") != std::string::npos);

  // 4. False immediate assert in initial block
  const auto init_res = CompileToNetlist(R"sv(
module init_fail (output logic y);
  initial assert (1 == 0);
  assign y = 1'b0;
endmodule
)sv");
  EXPECT_TRUE(!init_res.has_value());
  EXPECT_TRUE(init_res.error().message.find("initial block is false") != std::string::npos);

  // 5. $isunknown rejected by default, lowered to 0 with --isunknown-is-false
  const std::string isunk_src = R"sv(
module isunk_m (input logic a, output logic y);
  assign y = $isunknown(a);
endmodule
)sv";
  EXPECT_TRUE(!CompileToNetlist(isunk_src, {.isunknown_is_false = false}).has_value());
  EXPECT_TRUE(CompileToNetlist(isunk_src, {.isunknown_is_false = true}).has_value());
}

}  // namespace

int main() {
  TestCounterWithAsyncResetAndEmitters();
  TestMemoryBlastAndPassManager();
  TestFailClosedChecks();
  if (g_failures != 0) {
    std::fprintf(stderr, "sv_ir_rtl_test: %d failure(s)\n", g_failures);
    return EXIT_FAILURE;
  }
  std::printf("sv_ir_rtl_test: ALL PASSED\n");
  return EXIT_SUCCESS;
}
