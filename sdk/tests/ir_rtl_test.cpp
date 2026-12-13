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
  const auto& arst0 = nl->states[0].async_reset;
  EXPECT_TRUE(arst0.has_value() && !arst0->active_high);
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

void TestForeachCastAndTypedPatternLowering() {
  // 1. Multi-dim packed `foreach` and sparse `foreach` lowering
  const auto nl_packed = CompileToNetlist(R"sv(
module md_packed (
  input  logic [1:0][3:0][7:0] a,
  output logic [7:0] sum,
  output logic [7:0] row0_sum
);
  always_comb begin
    sum = 8'd0;
    foreach (a[i, j]) begin
      sum += a[i][j];
    end
  end
  always_comb begin
    row0_sum = 8'd0;
    foreach (a[, j]) begin
      row0_sum += a[0][j];
    end
  end
endmodule
)sv");
  EXPECT_TRUE(nl_packed.has_value());
  if (nl_packed.has_value()) {
    bool saw_sum_nonconst = false;
    bool saw_row0_nonconst = false;
    for (const auto& p : nl_packed->ports) {
      if (p.name == "sum") {
        EXPECT_TRUE(p.width == 8u);
        saw_sum_nonconst =
            (nl_packed->values[p.value.Index()].kind != sv::ir_rtl::ValueKind::kConst);
      }
      if (p.name == "row0_sum") {
        EXPECT_TRUE(p.width == 8u);
        saw_row0_nonconst =
            (nl_packed->values[p.value.Index()].kind != sv::ir_rtl::ValueKind::kConst);
      }
    }
    EXPECT_TRUE(saw_sum_nonconst);
    EXPECT_TRUE(saw_row0_nonconst);
  }

  // 2. Multi-dim unpacked `foreach` lowering (`logic [7:0] mem [2][4]`)
  const auto nl_unpacked = CompileToNetlist(R"sv(
module md_unpacked (
  input  logic clk,
  input  logic we,
  input  logic [7:0] wdata,
  output logic [7:0] sum
);
  logic [7:0] mem [2][4];
  always_ff @(posedge clk) begin
    if (we) begin
      mem[0][1] <= wdata;
    end
  end
  always_comb begin
    sum = 8'd0;
    foreach (mem[i, j]) begin
      sum += mem[i][j];
    end
  end
endmodule
)sv");
  EXPECT_TRUE(nl_unpacked.has_value());
  if (nl_unpacked.has_value()) {
    bool saw_sum_nonconst = false;
    for (const auto& p : nl_unpacked->ports) {
      if (p.name == "sum") {
        EXPECT_TRUE(p.width == 8u);
        saw_sum_nonconst =
            (nl_unpacked->values[p.value.Index()].kind != sv::ir_rtl::ValueKind::kConst);
      }
    }
    EXPECT_TRUE(saw_sum_nonconst);
  }

  // 3. Typed assignment pattern + cast + wire pkg::type
  const auto nl_pat = CompileToNetlist(R"sv(
package rtl_pkg;
  typedef struct packed {
    logic [7:0] hi;
    logic [7:0] lo;
  } pair_t;
endpackage

module pat_cast #(parameter int W = 8) (
  input  logic [int'(W)-1:0] x,
  input  logic [unsigned'(W)-1:0] y,
  output wire rtl_pkg::pair_t p_out,
  output logic [7:0] ones_out
);
  assign p_out = rtl_pkg::pair_t'{hi: x, lo: y};
  assign ones_out = logic [7:0]'{default: 1'b1};
endmodule
)sv");
  EXPECT_TRUE(nl_pat.has_value());
  if (nl_pat.has_value()) {
    for (const auto& p : nl_pat->ports) {
      if (p.name == "p_out") {
        EXPECT_TRUE(p.width == 16u);
        EXPECT_TRUE(nl_pat->values[p.value.Index()].kind != sv::ir_rtl::ValueKind::kConst);
      }
      if (p.name == "ones_out") {
        EXPECT_TRUE(p.width == 8u);
        const auto& v = nl_pat->values[p.value.Index()];
        EXPECT_TRUE(v.kind == sv::ir_rtl::ValueKind::kConst && v.const_val.ToU64() == 0xFFu);
      }
    }
  }
}

void TestAsyncResetCondPolaritySoundness() {
  auto make_negedge_src = [](std::string_view cond) {
    std::string src = R"sv(
module dff_arst (
  input  logic       clk,
  input  logic       rst_n,
  input  logic       other,
  input  logic [7:0] d,
  output logic [7:0] q
);
  always_ff @(posedge clk or negedge rst_n) begin
    if ()sv";
    src.append(cond);
    src.append(R"sv() q <= 8'd0;
    else q <= d;
  end
endmodule
)sv");
    return src;
  };

  // Golden active-low async reset: must match fast path with active_high = false.
  const auto nl_golden = CompileToNetlist(make_negedge_src("!rst_n"));
  EXPECT_TRUE(nl_golden.has_value());
  if (!nl_golden.has_value()) {
    return;
  }
  EXPECT_TRUE(nl_golden->states.size() == 1u);
  const auto& arst_golden = nl_golden->states[0].async_reset;
  EXPECT_TRUE(arst_golden.has_value() && !arst_golden->active_high);
  const auto btor_golden = sv::ir_rtl::EmitBtor2(*nl_golden);
  EXPECT_TRUE(btor_golden.has_value());
  if (!btor_golden.has_value()) {
    return;
  }

  // Equivalent active-low idioms must match the same AsyncReset fast path.
  for (const std::string_view eq_cond : {"~rst_n", "rst_n == 1'b0", "1'b0 == rst_n",
                                         "rst_n === 1'b0", "rst_n != 1'b1", "1'b1 !== rst_n"}) {
    const auto nl_eq = CompileToNetlist(make_negedge_src(eq_cond));
    EXPECT_TRUE(nl_eq.has_value());
    if (nl_eq.has_value()) {
      EXPECT_TRUE(nl_eq->states.size() == 1u);
      const auto& arst_eq = nl_eq->states[0].async_reset;
      EXPECT_TRUE(arst_eq.has_value() && !arst_eq->active_high);
      const auto btor_eq = sv::ir_rtl::EmitBtor2(*nl_eq);
      EXPECT_TRUE(btor_eq.has_value() && *btor_eq == *btor_golden);
    }
  }

  // Polarity-flipped `if (rst_n)` under `negedge rst_n`: must NOT take AsyncReset fast path
  // and must produce a different BTOR2 output than golden.
  const auto nl_flipped = CompileToNetlist(make_negedge_src("rst_n"));
  EXPECT_TRUE(nl_flipped.has_value());
  if (nl_flipped.has_value()) {
    EXPECT_TRUE(nl_flipped->states.size() == 1u);
    EXPECT_TRUE(!nl_flipped->states[0].async_reset.has_value());
    const auto btor_flipped = sv::ir_rtl::EmitBtor2(*nl_flipped);
    EXPECT_TRUE(btor_flipped.has_value());
    EXPECT_TRUE(btor_flipped.has_value() && *btor_flipped != *btor_golden);
  }

  // Constant-forced `if (1'b1)` and `if (1'b0)` must produce distinct BTOR2 outputs from golden.
  const auto nl_const1 = CompileToNetlist(make_negedge_src("1'b1"));
  const auto nl_const0 = CompileToNetlist(make_negedge_src("1'b0"));
  EXPECT_TRUE(nl_const1.has_value());
  EXPECT_TRUE(nl_const0.has_value());
  if (nl_const1.has_value() && nl_const0.has_value()) {
    EXPECT_TRUE(!nl_const1->states[0].async_reset.has_value());
    EXPECT_TRUE(!nl_const0->states[0].async_reset.has_value());
    const auto btor_const1 = sv::ir_rtl::EmitBtor2(*nl_const1);
    const auto btor_const0 = sv::ir_rtl::EmitBtor2(*nl_const0);
    EXPECT_TRUE(btor_const1.has_value() && *btor_const1 != *btor_golden);
    EXPECT_TRUE(btor_const0.has_value() && *btor_const0 != *btor_golden);
    EXPECT_TRUE(btor_const1.has_value() && btor_const0.has_value() && *btor_const1 != *btor_const0);
  }

  // Unrelated signal `if (other)` must NOT hijack async reset.
  const auto nl_other = CompileToNetlist(make_negedge_src("other"));
  EXPECT_TRUE(nl_other.has_value());
  if (nl_other.has_value()) {
    EXPECT_TRUE(!nl_other->states[0].async_reset.has_value());
    const auto btor_other = sv::ir_rtl::EmitBtor2(*nl_other);
    EXPECT_TRUE(btor_other.has_value() && *btor_other != *btor_golden);
  }

  // Active-high `posedge rst` golden vs polarity-flipped `!rst`.
  const auto nl_pos_golden = CompileToNetlist(R"sv(
module dff_arst_hi (
  input  logic       clk,
  input  logic       rst,
  input  logic [7:0] d,
  output logic [7:0] q
);
  always_ff @(posedge clk or posedge rst) begin
    if (rst) q <= 8'd0;
    else q <= d;
  end
endmodule
)sv");
  const auto nl_pos_flipped = CompileToNetlist(R"sv(
module dff_arst_hi (
  input  logic       clk,
  input  logic       rst,
  input  logic [7:0] d,
  output logic [7:0] q
);
  always_ff @(posedge clk or posedge rst) begin
    if (!rst) q <= 8'd0;
    else q <= d;
  end
endmodule
)sv");
  EXPECT_TRUE(nl_pos_golden.has_value() && nl_pos_flipped.has_value());
  if (nl_pos_golden.has_value() && nl_pos_flipped.has_value()) {
    const auto& arst_pos = nl_pos_golden->states[0].async_reset;
    EXPECT_TRUE(arst_pos.has_value() && arst_pos->active_high);
    EXPECT_TRUE(!nl_pos_flipped->states[0].async_reset.has_value());
    const auto btor_pos_golden = sv::ir_rtl::EmitBtor2(*nl_pos_golden);
    const auto btor_pos_flipped = sv::ir_rtl::EmitBtor2(*nl_pos_flipped);
    EXPECT_TRUE(btor_pos_golden.has_value() && btor_pos_flipped.has_value() &&
                *btor_pos_golden != *btor_pos_flipped);
  }
}

void TestRtlShiftWidthSignAndWildcardEq() {
  // 1. Shift width (LHS width, not max(LHS, RHS)) and signed >>> vs unsigned >>>.
  const auto nl_sh = CompileToNetlist(R"sv(
module shift_ops (
  input  logic [7:0]        a,
  input  logic signed [7:0] s,
  input  logic [2:0]        shamt,
  input  logic signed [3:0] ssh,
  output logic [7:0]        shl_const1,
  output logic [7:0]        shl_then_shr,
  output logic signed [7:0] ashr_signed,
  output logic [7:0]        ashr_unsigned
);
  assign shl_const1    = a << 1;
  assign shl_then_shr  = (a << 1) >> 1;
  assign ashr_signed   = s >>> shamt;
  assign ashr_unsigned = a >>> ssh;
endmodule
)sv",
                                      {.run_opt_passes = false});
  EXPECT_TRUE(nl_sh.has_value());
  if (nl_sh.has_value()) {
    bool saw_8bit_shl = false;
    bool saw_32bit_shl = false;
    bool saw_8bit_ashr_signed = false;
    bool saw_8bit_lshr_unsigned = false;
    for (const auto& v : nl_sh->values) {
      if (v.kind != sv::ir_rtl::ValueKind::kOp) {
        continue;
      }
      if (v.op == sv::ir_rtl::NetOp::kShl) {
        if (v.width == 8u) {
          saw_8bit_shl = true;
        }
        if (v.width == 32u) {
          saw_32bit_shl = true;
        }
      }
      if (v.op == sv::ir_rtl::NetOp::kAShr && v.width == 8u && v.is_signed) {
        saw_8bit_ashr_signed = true;
      }
      if (v.op == sv::ir_rtl::NetOp::kLShr && v.width == 8u && !v.is_signed) {
        saw_8bit_lshr_unsigned = true;
      }
    }
    EXPECT_TRUE(saw_8bit_shl);
    EXPECT_TRUE(!saw_32bit_shl);
    EXPECT_TRUE(saw_8bit_ashr_signed);
    EXPECT_TRUE(saw_8bit_lshr_unsigned);

    // Check `ashr_signed` port directly points to an 8-bit signed `kAShr` node.
    for (const auto& p : nl_sh->ports) {
      if (p.name == "ashr_signed") {
        const auto& vn = nl_sh->values[p.value.Index()];
        EXPECT_TRUE(vn.kind == sv::ir_rtl::ValueKind::kOp && vn.op == sv::ir_rtl::NetOp::kAShr &&
                    vn.width == 8u && vn.is_signed);
      }
      if (p.name == "ashr_unsigned") {
        const auto& vn = nl_sh->values[p.value.Index()];
        EXPECT_TRUE(vn.kind == sv::ir_rtl::ValueKind::kOp && vn.op == sv::ir_rtl::NetOp::kLShr &&
                    vn.width == 8u && !vn.is_signed);
      }
      if (p.name == "shl_const1") {
        const auto& vn = nl_sh->values[p.value.Index()];
        EXPECT_TRUE(vn.kind == sv::ir_rtl::ValueKind::kOp && vn.op == sv::ir_rtl::NetOp::kShl &&
                    vn.width == 8u);
      }
    }

    const auto btor = sv::ir_rtl::EmitBtor2(*nl_sh);
    EXPECT_TRUE(btor.has_value());
    if (btor.has_value()) {
      EXPECT_TRUE(btor->find(" sra ") != std::string::npos);
      EXPECT_TRUE(btor->find(" sll ") != std::string::npos);
      EXPECT_TRUE(btor->find(" srl ") != std::string::npos);
    }
  }

  // 2. Wildcard equality `==?` / `!=?` constant folding and dynamic LHS masking.
  const auto nl_wild = CompileToNetlist(R"sv(
module wild_ops (
  input  logic [3:0] a,
  output logic       c_eq_hit,
  output logic       c_eq_miss,
  output logic       c_neq_hit,
  output logic       c_neq_miss,
  output logic       c_all_wild_eq,
  output logic       c_all_wild_neq,
  output logic       dyn_eq,
  output logic       dyn_neq
);
  assign c_eq_hit       = (4'b1001 ==? 4'b10??);
  assign c_eq_miss      = (4'b1101 ==? 4'b10??);
  assign c_neq_hit      = (4'b1101 !=? 4'b10??);
  assign c_neq_miss     = (4'b1001 !=? 4'b10??);
  assign c_all_wild_eq  = (4'b0101 ==? 4'b????);
  assign c_all_wild_neq = (4'b0101 !=? 4'b????);
  assign dyn_eq         = (a ==? 4'b1x0z);
  assign dyn_neq        = (a !=? 4'b01?1);
endmodule
)sv");
  EXPECT_TRUE(nl_wild.has_value());
  if (nl_wild.has_value()) {
    auto get_port_const = [&](std::string_view name) -> std::optional<uint64_t> {
      for (const auto& p : nl_wild->ports) {
        if (p.name == name) {
          const auto& vn = nl_wild->values[p.value.Index()];
          if (vn.kind == sv::ir_rtl::ValueKind::kConst) {
            return vn.const_val.ToU64();
          }
        }
      }
      return std::nullopt;
    };
    EXPECT_TRUE(get_port_const("c_eq_hit") == 1u);
    EXPECT_TRUE(get_port_const("c_eq_miss") == 0u);
    EXPECT_TRUE(get_port_const("c_neq_hit") == 1u);
    EXPECT_TRUE(get_port_const("c_neq_miss") == 0u);
    EXPECT_TRUE(get_port_const("c_all_wild_eq") == 1u);
    EXPECT_TRUE(get_port_const("c_all_wild_neq") == 0u);

    // Dynamic `dyn_eq` (`a ==? 4'b1x0z`) must mask care bits (`4'b1010`) before `kEq`.
    for (const auto& p : nl_wild->ports) {
      if (p.name == "dyn_eq") {
        const auto& eq_n = nl_wild->values[p.value.Index()];
        EXPECT_TRUE(eq_n.kind == sv::ir_rtl::ValueKind::kOp && eq_n.op == sv::ir_rtl::NetOp::kEq &&
                    eq_n.args.size() == 2u);
        const auto& masked = nl_wild->values[eq_n.args[0].Index()];
        EXPECT_TRUE(masked.kind == sv::ir_rtl::ValueKind::kOp &&
                    masked.op == sv::ir_rtl::NetOp::kBitAnd);
        const auto& mask_c = nl_wild->values[masked.args[1].Index()];
        const auto& exp_c = nl_wild->values[eq_n.args[1].Index()];
        EXPECT_TRUE(mask_c.kind == sv::ir_rtl::ValueKind::kConst &&
                    mask_c.const_val.ToU64() == 0b1010u);
        EXPECT_TRUE(exp_c.kind == sv::ir_rtl::ValueKind::kConst &&
                    exp_c.const_val.ToU64() == 0b1000u);
      }
    }
    EXPECT_TRUE(sv::ir_rtl::EmitBtor2(*nl_wild).has_value());
    EXPECT_TRUE(sv::ir_rtl::EmitAigerAscii(*nl_wild).has_value());
  }

  // 3. Non-constant RHS on `==?` / `!=?` must fail closed cleanly.
  const auto bad_weq = CompileToNetlist(R"sv(
module wild_dyn_rhs (
  input  logic [3:0] a,
  input  logic [3:0] b,
  output logic       y
);
  assign y = (a ==? b);
endmodule
)sv");
  EXPECT_TRUE(!bad_weq.has_value());
  EXPECT_TRUE(bad_weq.error().message.find("wildcard equality") != std::string::npos);

  const auto bad_wneq = CompileToNetlist(R"sv(
module wild_dyn_rhs_neq (
  input  logic [3:0] a,
  input  logic [3:0] b,
  output logic       y
);
  assign y = (a !=? b);
endmodule
)sv");
  EXPECT_TRUE(!bad_wneq.has_value());
}

void TestRtlProcSliceStructConcatLhs() {
  // 1. Procedural part-select, indexed part-select, struct member, and concat LHS in
  //    both combinational and sequential processes, verifying constant-folded exact values
  //    and non-const dynamic propagation.
  const auto nl_const = CompileToNetlist(R"sv(
typedef struct packed {
  logic [3:0] hi;
  logic [3:0] lo;
} byte_pair_t;

module proc_lhs_const (
  output logic [7:0] slice_out,
  output logic [7:0] idx_slice_out,
  output byte_pair_t struct_out,
  output logic [3:0] cat_hi,
  output logic [3:0] cat_lo,
  output logic [7:0] mixed_out
);
  always_comb begin
    slice_out = 8'h00;
    slice_out[7:4] = 4'hA;
    slice_out[3:0] = 4'h5;
  end

  always_comb begin
    idx_slice_out = 8'h00;
    idx_slice_out[4 +: 4] = 4'hC;
    idx_slice_out[3 -: 4] = 4'h3;
  end

  always_comb begin
    struct_out = 8'h00;
    struct_out.hi = 4'h7;
    struct_out.lo = 4'hE;
  end

  always_comb begin
    {cat_hi, cat_lo} = 8'h96;
  end

  byte_pair_t tmp_p;
  always_comb begin
    tmp_p = 8'h00;
    mixed_out = 8'h00;
    {mixed_out[7:4], tmp_p.lo} = 8'hD4;
    mixed_out[3:0] = tmp_p.lo;
  end
endmodule
)sv");
  EXPECT_TRUE(nl_const.has_value());
  if (nl_const.has_value()) {
    auto port_u64 = [&](std::string_view name) -> std::optional<uint64_t> {
      for (const auto& p : nl_const->ports) {
        if (p.name == name) {
          const auto& vn = nl_const->values[p.value.Index()];
          if (vn.kind == sv::ir_rtl::ValueKind::kConst) {
            return vn.const_val.ToU64();
          }
        }
      }
      return std::nullopt;
    };
    EXPECT_TRUE(port_u64("slice_out") == 0xA5u);
    EXPECT_TRUE(port_u64("idx_slice_out") == 0xC3u);
    EXPECT_TRUE(port_u64("struct_out") == 0x7Eu);
    EXPECT_TRUE(port_u64("cat_hi") == 0x9u);
    EXPECT_TRUE(port_u64("cat_lo") == 0x6u);
    EXPECT_TRUE(port_u64("mixed_out") == 0xD4u);
  }

  // 2. Dynamic inputs across `always_ff` with slice, struct member, and concat LHS.
  const auto nl_seq = CompileToNetlist(R"sv(
typedef struct packed {
  logic [3:0] hi;
  logic [3:0] lo;
} pair_t;

module proc_lhs_seq (
  input  logic       clk,
  input  logic [7:0] din,
  output logic [7:0] q_slice,
  output pair_t      q_struct,
  output logic [3:0] q_hi,
  output logic [3:0] q_lo
);
  always_ff @(posedge clk) begin
    q_slice[7:4] <= din[3:0];
    q_slice[3:0] <= din[7:4];
    q_struct.hi  <= din[7:4];
    q_struct.lo  <= din[3:0];
    {q_hi, q_lo} <= din;
  end
endmodule
)sv");
  EXPECT_TRUE(nl_seq.has_value());
  if (nl_seq.has_value()) {
    EXPECT_TRUE(nl_seq->states.size() == 4u);
    for (const auto& st : nl_seq->states) {
      // Every state must have a real next-state expression (not silently dropped hold-self).
      EXPECT_TRUE(st.next != st.value_id);
    }
    EXPECT_TRUE(sv::ir_rtl::EmitBtor2(*nl_seq).has_value());
  }

  // 3. Unknown struct member on procedural LHS must fail closed rather than silently drop.
  const auto bad_mem = CompileToNetlist(R"sv(
typedef struct packed {
  logic [3:0] hi;
  logic [3:0] lo;
} pair_t;

module bad_struct_lhs (
  input  logic [3:0] x,
  output pair_t      p
);
  always_comb begin
    p = 8'h00;
    p.missing = x;
  end
endmodule
)sv");
  EXPECT_TRUE(!bad_mem.has_value());
}

void TestRtlCaseDefaultLocalVar() {
  const auto nl = CompileToNetlist(R"sv(
module case_default_local (
  input  logic [1:0] sel,
  input  logic [7:0] a,
  output logic [7:0] y,
  output logic [7:0] y_const_def,
  output logic [7:0] y_const_hit
);
  always_comb begin
    case (sel)
      2'd0: begin
        automatic logic [7:0] b0 = a + 8'd1;
        y = b0;
      end
      2'd1: y = a ^ 8'h0f;
      default: begin
        automatic logic [7:0] tmp = a ^ 8'h5a;
        y = tmp;
      end
    endcase
  end

  always_comb begin
    case (2'd3)
      2'd0: y_const_def = 8'h11;
      default: begin
        automatic logic [7:0] dtmp = 8'hAA ^ 8'h0F;
        y_const_def = dtmp;
      end
    endcase
  end

  always_comb begin
    case (2'd0)
      2'd0: y_const_hit = 8'h33;
      default: begin
        automatic logic [7:0] dtmp = 8'hFF;
        y_const_hit = dtmp;
      end
    endcase
  end
endmodule
)sv");
  EXPECT_TRUE(nl.has_value());
  if (nl.has_value()) {
    for (const auto& p : nl->ports) {
      if (p.name == "y") {
        EXPECT_TRUE(p.width == 8u);
        EXPECT_TRUE(nl->values[p.value.Index()].kind != sv::ir_rtl::ValueKind::kConst);
      }
      if (p.name == "y_const_def") {
        const auto& vn = nl->values[p.value.Index()];
        EXPECT_TRUE(vn.kind == sv::ir_rtl::ValueKind::kConst && vn.const_val.ToU64() == 0xA5u);
      }
      if (p.name == "y_const_hit") {
        const auto& vn = nl->values[p.value.Index()];
        EXPECT_TRUE(vn.kind == sv::ir_rtl::ValueKind::kConst && vn.const_val.ToU64() == 0x33u);
      }
    }
    EXPECT_TRUE(sv::ir_rtl::EmitBtor2(*nl).has_value());
  }
}

}  // namespace

int main() {
  TestCounterWithAsyncResetAndEmitters();
  TestMemoryBlastAndPassManager();
  TestFailClosedChecks();
  TestForeachCastAndTypedPatternLowering();
  TestAsyncResetCondPolaritySoundness();
  TestRtlShiftWidthSignAndWildcardEq();
  TestRtlProcSliceStructConcatLhs();
  TestRtlCaseDefaultLocalVar();
  if (g_failures != 0) {
    std::fprintf(stderr, "sv_ir_rtl_test: %d failure(s)\n", g_failures);
    return EXIT_FAILURE;
  }
  std::printf("sv_ir_rtl_test: ALL PASSED\n");
  return EXIT_SUCCESS;
}
