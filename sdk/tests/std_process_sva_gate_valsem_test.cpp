// =============================================================================
// tests/std_process_sva_gate_valsem_test.cpp — C++23 SDK Verification Suite:
//   1. SV-10.9.1-DESCENDING-UNPACKED-PATTERN: descending unpacked array patterns
//   2. SV-10.4.2-ARRAY-DYN-SLICE-NBA: dynamic index + dynamic bit/part-select NBA
//   3. SV-11.4.3-WIDE-DIV-MOD-POW: >64-bit unsigned & signed /, %, ** parity
//   4. SV-9.7-STD-PROCESS: IEEE §9.7 std::process built-in class & state enum
//   5. SV-16.10-13-SVA-LOCAL-MULTICLK: SVA local vars, match items, multi-clock
//   6. SV-28-29-GATE-SWITCH-UDP-STRENGTH: UDP tables, NetKind, strengths, switches, alias
//   7. SV-30-31-SPECIFY-PULSE-TCHK: specparam/PATHPULSE$, paths, pulsestyle, 12 timing checks
//   8. SAFE-VALSEM-FP-CROSS-TIER: independent bit-accurate oracle + -ffp-contract=off
// =============================================================================

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "sv/base/diagnostic.hpp"
#include "sv/base/logic4.hpp"
#include "sv/base/valsem_oracle.hpp"
#include "sv/ir_rtl/lower.hpp"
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
#define EXPECT_FALSE(expr) Check(!static_cast<bool>(expr), "!(" #expr ")", __LINE__)

#define EXPECT_EQ(a, b)                                                             \
  do {                                                                              \
    const auto lhs_val = (a);                                                       \
    const auto rhs_val = (b);                                                       \
    if (!(lhs_val == rhs_val)) {                                                    \
      std::fprintf(stderr, "FAIL [%s:%d]: %s == %s\n", __FILE__, __LINE__, #a, #b); \
      ++g_failures;                                                                 \
    }                                                                               \
  } while (false)

struct ParsedDesign {
  sv::syntax::SourceManager sources;
  sv::DiagnosticBag diags;
  std::optional<sv::syntax::CompilationUnit> unit;
};

ParsedDesign ParseSv(std::string_view src, std::string_view path = "test.sv") {
  ParsedDesign pd;
  auto cu = sv::syntax::ParseSourceString(pd.sources, std::string(path), std::string(src), {}, {},
                                          &pd.diags);
  if (cu.has_value()) {
    pd.unit = std::move(*cu);
  }
  return pd;
}

struct ElabFixture {
  sv::syntax::SourceManager sources;
  sv::DiagnosticBag diags;
  std::optional<sv::syntax::CompilationUnit> unit;
  std::optional<sv::sema::ElaboratedDesign> design;

  [[nodiscard]] bool Ok() const noexcept {
    return unit.has_value() && design.has_value() && !design->roots.empty();
  }
  [[nodiscard]] const sv::sema::ElaboratedInstance& Root() const noexcept {
    return design->roots[0];
  }
};

ElabFixture ParseAndElab(std::string_view src, std::string_view top = "top") {
  ElabFixture f;
  auto cu = sv::syntax::ParseSourceString(f.sources, "test.sv", std::string(src), {}, {}, &f.diags);
  if (!cu.has_value()) {
    return f;
  }
  f.unit = std::move(*cu);
  sv::sema::ElaborateOptions opts;
  opts.top_module = std::string(top);
  opts.sources = &f.sources;
  opts.diagnostics = &f.diags;
  auto elab = sv::sema::Elaborate(*f.unit, opts);
  if (elab.has_value()) {
    f.design = std::move(*elab);
  }
  return f;
}

std::optional<int64_t> FindParamI64(const sv::sema::ElaboratedInstance& inst,
                                    std::string_view name) {
  auto it = inst.params.find(std::string(name));
  if (it == inst.params.end()) {
    return std::nullopt;
  }
  if (const auto* lv = std::get_if<sv::Logic4>(&it->second); lv != nullptr) {
    if (const auto u = lv->ToU64(); u.has_value()) {
      return static_cast<int64_t>(*u);
    }
  }
  return std::nullopt;
}

std::optional<sv::Logic4> FindParamLogic(const sv::sema::ElaboratedInstance& inst,
                                         std::string_view name) {
  auto it = inst.params.find(std::string(name));
  if (it == inst.params.end()) {
    return std::nullopt;
  }
  if (const auto* lv = std::get_if<sv::Logic4>(&it->second); lv != nullptr) {
    return *lv;
  }
  return std::nullopt;
}

// =============================================================================
// 1. SV-10.9.1-DESCENDING-UNPACKED-PATTERN
// =============================================================================

void TestDescendingUnpackedArrayPattern() {
  constexpr std::string_view kGood = R"sv(
module top;
  localparam int ARR[3:0] = '{10, 20, 30, 40};
  localparam int MAT[1:0][3:0] = '{'{100, 101, 102, 103}, '{200, 201, 202, 203}};
  localparam int KEYED[3:0] = '{3: 10, 0: 40, default: 7};

  localparam int P_A3  = ARR[3];
  localparam int P_A0  = ARR[0];
  localparam int P_M13 = MAT[1][3];
  localparam int P_M00 = MAT[0][0];
  localparam int P_K3  = KEYED[3];
  localparam int P_K2  = KEYED[2];
  localparam int P_K0  = KEYED[0];
endmodule
)sv";
  auto f = ParseAndElab(kGood);
  EXPECT_TRUE(f.Ok());
  EXPECT_FALSE(f.diags.HasErrors());
  if (f.Ok()) {
    EXPECT_EQ(FindParamI64(f.Root(), "P_A3"), std::optional<int64_t>(10));
    EXPECT_EQ(FindParamI64(f.Root(), "P_A0"), std::optional<int64_t>(40));
    EXPECT_EQ(FindParamI64(f.Root(), "P_M13"), std::optional<int64_t>(100));
    EXPECT_EQ(FindParamI64(f.Root(), "P_M00"), std::optional<int64_t>(203));
    EXPECT_EQ(FindParamI64(f.Root(), "P_K3"), std::optional<int64_t>(10));
    EXPECT_EQ(FindParamI64(f.Root(), "P_K2"), std::optional<int64_t>(7));
    EXPECT_EQ(FindParamI64(f.Root(), "P_K0"), std::optional<int64_t>(40));
  }

  // Negative 1: out-of-bounds index key `{4: 10, default: 0}` on `[3:0]`
  {
    constexpr std::string_view kBadOob = R"sv(
module top;
  localparam int BAD[3:0] = '{4: 10, default: 0};
endmodule
)sv";
    auto bad = ParseAndElab(kBadOob);
    EXPECT_FALSE(bad.Ok());
  }

  // Negative 2: excess positional elements on `[3:0]`
  {
    constexpr std::string_view kBadExcess = R"sv(
module top;
  localparam int BAD[3:0] = '{1, 2, 3, 4, 5};
endmodule
)sv";
    auto bad = ParseAndElab(kBadExcess);
    EXPECT_FALSE(bad.Ok());
  }

  // Negative 3: mixing positional and default elements
  {
    constexpr std::string_view kBadMix = R"sv(
module top;
  localparam int BAD[3:0] = '{10, 20, default: 0};
endmodule
)sv";
    auto bad = ParseAndElab(kBadMix);
    EXPECT_FALSE(bad.Ok());
  }
}

// =============================================================================
// 2. SV-10.4.2-ARRAY-DYN-SLICE-NBA
// =============================================================================

void TestArrayDynamicIndexDynamicSliceNba() {
  constexpr std::string_view kSrc = R"sv(
module top(
  input  logic       clk,
  input  logic       we_bit,
  input  logic       we_nib,
  input  logic [1:0] idx,
  input  logic [2:0] b,
  input  logic [2:0] pos,
  input  logic       v,
  input  logic [3:0] nib,
  output logic [7:0] rdata
);
  logic [7:0] arr [0:3];
  always_ff @(posedge clk) begin
    if (we_bit) begin
      arr[idx][b] <= v;
    end
    if (we_nib) begin
      arr[idx][pos +: 4] <= nib;
    end
  end
  assign rdata = arr[idx];
endmodule
)sv";
  auto f = ParseAndElab(kSrc);
  EXPECT_TRUE(f.Ok());
  EXPECT_FALSE(f.diags.HasErrors());
  if (!f.Ok()) {
    return;
  }

  // Verify TypeResolver marks `arr[idx][b]` and `arr[idx][pos +: 4]` as valid lvalues with widths 1
  // and 4.
  const sv::sema::DesignIndex index = sv::sema::DesignIndex::Build(*f.unit);
  sv::sema::TypeResolver tr(index);
  const sv::sema::ModuleSymbol* top_mod = index.FindModule("top");
  EXPECT_TRUE(top_mod != nullptr);
  if (top_mod != nullptr) {
    const sv::sema::ScopeContext ctx = tr.MakeModuleScope(top_mod->id);
    int checked_nbas = 0;
    for (const auto& item : f.unit->modules[0].items) {
      if (const auto* proc = std::get_if<sv::syntax::ProcessDecl>(&item.node);
          proc != nullptr && proc->body != nullptr) {
        const auto* evs = std::get_if<sv::syntax::EventCtrlStmt>(&proc->body->node);
        const auto* blk = (evs != nullptr && evs->body != nullptr)
                              ? std::get_if<sv::syntax::BlockStmt>(&evs->body->node)
                              : nullptr;
        if (blk != nullptr) {
          for (const auto& st : blk->stmts) {
            if (const auto* ifs = std::get_if<sv::syntax::IfStmt>(&st->node);
                ifs != nullptr && ifs->then_branch != nullptr) {
              if (const auto* inner = std::get_if<sv::syntax::BlockStmt>(&ifs->then_branch->node);
                  inner != nullptr && !inner->stmts.empty()) {
                if (const auto* asg = std::get_if<sv::syntax::AssignStmt>(&inner->stmts[0]->node);
                    asg != nullptr && asg->lhs != nullptr) {
                  EXPECT_EQ(asg->kind, sv::syntax::AssignKind::kNonBlocking);
                  const auto ty = tr.TypeOf(*asg->lhs, ctx);
                  EXPECT_TRUE(ty.is_valid);
                  EXPECT_TRUE(ty.is_lvalue);
                  if (checked_nbas == 0) {
                    EXPECT_EQ(ty.type.width, 1u);
                  } else {
                    EXPECT_EQ(ty.type.width, 4u);
                  }
                  ++checked_nbas;
                }
              }
            }
          }
        }
      }
    }
    EXPECT_EQ(checked_nbas, 2);
  }

  // Verify RTL IR lowering succeeds and emits read-modify-write memory ports.
  auto nl = sv::ir_rtl::LowerToNetlist(*f.design);
  EXPECT_TRUE(nl.has_value());
  if (nl.has_value()) {
    EXPECT_EQ(nl->memories.size(), 1u);
    EXPECT_EQ(nl->memories[0].writes.size(), 2u);
  }
}

// =============================================================================
// 3. SV-11.4.3-WIDE-DIV-MOD-POW
// =============================================================================

void TestWideDivModPow() {
  // Direct Logic4 96-bit and 128-bit unsigned & signed /, %, ** verification.
  const auto a128 = sv::Logic4::ParseSvLiteral("128'h0001_0000_0000_0000_0000_0000_0000_0007");
  const auto b128 = sv::Logic4::ParseSvLiteral("128'h0000_0000_0000_0001_0000_0000_0000_0000");
  EXPECT_TRUE(a128.has_value() && b128.has_value());
  if (a128.has_value() && b128.has_value()) {
    const sv::Logic4 q = a128->Div(*b128);
    const sv::Logic4 r = a128->Mod(*b128);
    EXPECT_EQ(q, sv::Logic4::FromU64(128u, 0x0001'0000'0000'0000ULL, false));
    EXPECT_EQ(r, sv::Logic4::FromU64(128u, 7ULL, false));
  }

  // Signed 96-bit division & modulo: -((1<<80) + 19) / (1<<64) == -(1<<16), rem == -19.
  const auto pos96 = sv::Logic4::ParseSvLiteral("96'sh0001_0000_0000_0000_0000_0013");
  const auto div96 = sv::Logic4::ParseSvLiteral("96'sh0000_0001_0000_0000_0000_0000");
  EXPECT_TRUE(pos96.has_value() && div96.has_value());
  if (pos96.has_value() && div96.has_value()) {
    const sv::Logic4 neg96 = sv::Logic4::Zero(96u, true).Sub(*pos96);
    const sv::Logic4 sq = neg96.Div(*div96);
    const sv::Logic4 sr = neg96.Mod(*div96);
    EXPECT_EQ(sq, sv::Logic4::FromI64(96u, -(1LL << 16), true));
    EXPECT_EQ(sr, sv::Logic4::FromI64(96u, -19, true));
  }

  // Wide exponentiation: 2 ** 80 in 128 bits == 1 << 80.
  const sv::Logic4 two128 = sv::Logic4::FromU64(128u, 2ULL, false);
  const sv::Logic4 exp80 = sv::Logic4::FromU64(128u, 80ULL, false);
  const sv::Logic4 p2_80 = two128.Pow(exp80);
  EXPECT_EQ(p2_80, sv::Logic4::FromU64(128u, 1ULL, false).Shl(80u));

  // Verify end-to-end elaboration const-eval for >64-bit /, %, **!
  constexpr std::string_view kSv = R"sv(
module top;
  localparam logic [127:0] NUM  = 128'h0000_0005_0000_0000_0000_0000_0000_002a;
  localparam logic [127:0] DEN  = 128'h0000_0000_0000_0001_0000_0000_0000_0000;
  localparam logic [127:0] QUOT = NUM / DEN;
  localparam logic [127:0] REM  = NUM % DEN;
  localparam logic [127:0] POW2 = 128'd2 ** 128'd80;
  localparam logic signed [95:0] SNUM = -(96'sh0001_0000_0000_0000_0000_0005);
  localparam logic signed [95:0] SDEN = 96'sh0000_0001_0000_0000_0000_0000;
  localparam logic signed [95:0] SQUOT = SNUM / SDEN;
  localparam logic signed [95:0] SREM  = SNUM % SDEN;
endmodule
)sv";
  auto f = ParseAndElab(kSv);
  EXPECT_TRUE(f.Ok());
  EXPECT_FALSE(f.diags.HasErrors());
  if (f.Ok()) {
    const auto q = FindParamLogic(f.Root(), "QUOT");
    const auto r = FindParamLogic(f.Root(), "REM");
    const auto p = FindParamLogic(f.Root(), "POW2");
    const auto sq = FindParamLogic(f.Root(), "SQUOT");
    const auto sr = FindParamLogic(f.Root(), "SREM");
    EXPECT_TRUE(q.has_value() && r.has_value() && p.has_value() && sq.has_value() &&
                sr.has_value());
    if (q && r && p && sq && sr) {
      EXPECT_EQ(*q, sv::Logic4::FromU64(128u, 0x0000'0005'0000'0000ULL, false));
      EXPECT_EQ(*r, sv::Logic4::FromU64(128u, 0x2aULL, false));
      EXPECT_EQ(*p, sv::Logic4::FromU64(128u, 1ULL, false).Shl(80u));
      EXPECT_EQ(*sq, sv::Logic4::FromI64(96u, -(1LL << 16), true));
      EXPECT_EQ(*sr, sv::Logic4::FromI64(96u, -5, true));
    }
  }
}

// =============================================================================
// 4. SV-9.7-STD-PROCESS
// =============================================================================

void TestStdProcessBuiltinSemanticModel() {
  constexpr std::string_view kSrc = R"sv(
module top;
  localparam int S_FIN  = std::process::FINISHED;
  localparam int S_RUN  = process::RUNNING;
  localparam int S_WAIT = std::process::WAITING;
  localparam int S_SUSP = process::SUSPENDED;
  localparam int S_KILL = std::process::KILLED;

  initial begin
    std::process p1;
    process p2;
    std::process::state st1;
    process::state st2;
    string rstate;
    p1 = std::process::self();
    p2 = process::self();
    st1 = p1.status();
    st2 = p2.status();
    if (st1 == std::process::RUNNING || st2 == process::WAITING) begin
      p1.srandom(42);
      rstate = p1.get_randstate();
      p2.set_randstate(rstate);
      p2.suspend();
      p2.resume();
      p2.await();
      p2.kill();
    end
  end
endmodule
)sv";
  auto f = ParseAndElab(kSrc);
  EXPECT_TRUE(f.Ok());
  EXPECT_FALSE(f.diags.HasErrors());
  if (!f.Ok()) {
    return;
  }

  const sv::sema::DesignIndex index = sv::sema::DesignIndex::Build(*f.unit);

  // Verify `std::process` class, its `state` enum typedef, all 5 enumerators, and all 9 methods
  // exist in DesignIndex!
  const sv::sema::PackageSymbol* std_pkg = index.FindPackage("std");
  EXPECT_TRUE(std_pkg != nullptr);
  const auto proc_sym = index.LookupScopedSymbol("std", "process");
  EXPECT_EQ(proc_sym.kind, sv::sema::ScopedSymbolResult::Kind::kClass);
  EXPECT_TRUE(proc_sym.class_sym != nullptr);
  if (proc_sym.class_sym != nullptr) {
    const sv::sema::ClassSymbol& pc = *proc_sym.class_sym;
    EXPECT_TRUE(pc.typedefs_by_name.contains("state"));
    for (const char* m : {"self", "status", "kill", "await", "suspend", "resume", "srandom",
                          "get_randstate", "set_randstate"}) {
      EXPECT_TRUE(pc.methods_by_name.contains(m));
    }
    for (const char* e : {"FINISHED", "RUNNING", "WAITING", "SUSPENDED", "KILLED"}) {
      EXPECT_TRUE(pc.enum_consts_by_name.contains(e));
    }
  }

  // Verify elaboration evaluates all 5 enum literals to 0..4 without errors.
  EXPECT_EQ(FindParamI64(f.Root(), "S_FIN"), std::optional<int64_t>(0));
  EXPECT_EQ(FindParamI64(f.Root(), "S_RUN"), std::optional<int64_t>(1));
  EXPECT_EQ(FindParamI64(f.Root(), "S_WAIT"), std::optional<int64_t>(2));
  EXPECT_EQ(FindParamI64(f.Root(), "S_SUSP"), std::optional<int64_t>(3));
  EXPECT_EQ(FindParamI64(f.Root(), "S_KILL"), std::optional<int64_t>(4));
}

// =============================================================================
// 5. SV-16.10-13-SVA-LOCAL-MULTICLK
// =============================================================================

void TestSvaLocalVarsMatchItemsAndMultiClock() {
  constexpr std::string_view kGood = R"sv(
module top(
  input logic clk_a,
  input logic clk_b,
  input logic req,
  input logic ack,
  input logic [7:0] din,
  input logic [7:0] dout
);
  sequence s_local_pipe;
    logic [7:0] v;
    (req, v = din, $display("req=%0h", v)) ##2 (ack && dout == v);
  endsequence

  sequence s_multiclk;
    @(posedge clk_a) req ##1 @(posedge clk_b) ack;
  endsequence

  property p_multiclk_imp;
    @(posedge clk_a) req |-> @(posedge clk_b) ack;
  endproperty

  assert property (@(posedge clk_a) s_local_pipe);
  assert property (s_multiclk);
  assert property (p_multiclk_imp);
endmodule
)sv";
  auto f = ParseAndElab(kGood);
  EXPECT_TRUE(f.Ok());
  EXPECT_FALSE(f.diags.HasErrors());
  if (f.Ok()) {
    EXPECT_EQ(f.Root().sva_decls.size(), 3u);
    const sv::syntax::SvaNamedDecl* s_local = f.Root().sva_decls[0];
    EXPECT_TRUE(s_local->is_sequence);
    EXPECT_EQ(s_local->local_vars.size(), 1u);
    EXPECT_EQ(s_local->local_vars[0].name, "v");
    EXPECT_TRUE(s_local->body.root_seq != nullptr);
    if (s_local->body.root_seq != nullptr && s_local->body.root_seq->lhs != nullptr) {
      const auto* mi = s_local->body.root_seq->lhs.get();
      EXPECT_EQ(mi->kind, sv::syntax::SvaSeqExpr::Kind::kMatchItem);
      EXPECT_EQ(mi->match_items.size(), 1u);
      EXPECT_EQ(mi->match_calls.size(), 1u);
    }

    // Verify multi-clock sequence and property AST preserve inner clock_event nodes.
    const sv::syntax::SvaNamedDecl* s_mc = f.Root().sva_decls[1];
    EXPECT_TRUE(s_mc->body.clock_event.has_value());
    EXPECT_TRUE(s_mc->body.root_seq != nullptr && s_mc->body.root_seq->rhs != nullptr &&
                s_mc->body.root_seq->rhs->kind == sv::syntax::SvaSeqExpr::Kind::kClocked);

    const sv::syntax::SvaNamedDecl* p_mc = f.Root().sva_decls[2];
    EXPECT_TRUE(p_mc->body.clock_event.has_value());
    EXPECT_TRUE(p_mc->body.root_prop != nullptr && p_mc->body.root_prop->rhs != nullptr &&
                p_mc->body.root_prop->rhs->kind == sv::syntax::SvaPropExpr::Kind::kClocked);
  }

  // Negative 1: illegal multi-clock `##0` between distinct clocks
  {
    constexpr std::string_view kBadMc0 = R"sv(
module top(input logic clk_a, input logic clk_b, input logic a, input logic b);
  assert property (@(posedge clk_a) a ##0 @(posedge clk_b) b);
endmodule
)sv";
    auto bad = ParseAndElab(kBadMc0);
    EXPECT_TRUE(!bad.Ok() || bad.diags.HasErrors());
  }

  // Negative 2: SVA local variable read before assignment
  {
    constexpr std::string_view kBadUninit = R"sv(
module top(input logic clk, input logic req, input logic ack, input logic [7:0] din);
  sequence s_bad;
    logic [7:0] v;
    (req && v == 8'h00) ##1 (ack, v = din);
  endsequence
endmodule
)sv";
    auto bad = ParseAndElab(kBadUninit);
    EXPECT_TRUE(!bad.Ok() || bad.diags.HasErrors());
  }

  // Negative 3: match-item target is not a declared SVA local variable
  {
    constexpr std::string_view kBadTarget = R"sv(
module top(input logic clk, input logic req, input logic [7:0] din);
  sequence s_bad;
    (req, undecl_v = din);
  endsequence
endmodule
)sv";
    auto bad = ParseAndElab(kBadTarget);
    EXPECT_TRUE(!bad.Ok() || bad.diags.HasErrors());
  }
}

// =============================================================================
// 6. SV-28-29-GATE-SWITCH-UDP-STRENGTH
// =============================================================================

void TestGateSwitchUdpStrengthAndAlias() {
  constexpr std::string_view kSrc = R"sv(
primitive udp_mux2(output y, input s, input a, input b);
  table
    0 0 ? : 0;
    0 1 ? : 1;
    1 ? 0 : 0;
    1 ? 1 : 1;
  endtable
endprimitive

primitive udp_dff(output reg q, input clk, input d);
  initial q = 1'b0;
  table
    (01) 0 : ? : 0;
    (01) 1 : ? : 1;
    (1?) ? : ? : -;
    ?    * : ? : -;
  endtable
endprimitive

module top(
  input  wire a,
  input  wire b,
  input  wire en,
  output wire y_and,
  output wire y_nmos,
  output wire y_cmos
);
  supply0 gnd;
  supply1 vdd;
  wand wa;
  wor  wo;
  triand ta;
  trior  to_net;
  trireg (large) cap_net;
  wire (strong0, weak1) str_net = a;
  wire al_a, al_b;
  alias al_a = al_b;

  assign (pull1, weak0) wa = a;
  and (strong1, pull0) u_and (y_and, a, b);
  nmos u_n (y_nmos, a, en);
  pmos u_p (y_nmos, b, en);
  cmos u_c (y_cmos, a, en, ~en);
  rnmos u_rn (cap_net, a, en);
  rpmos u_rp (cap_net, b, en);
  rcmos u_rc (cap_net, a, en, ~en);
  tran u_t (al_a, al_b);
  rtran u_rt (al_a, al_b);
  tranif0 u_t0 (al_a, al_b, en);
  tranif1 u_t1 (al_a, al_b, en);
  rtranif0 u_rt0 (al_a, al_b, en);
  rtranif1 u_rt1 (al_a, al_b, en);
endmodule
)sv";
  auto pd = ParseSv(kSrc, "gate_udp.sv");
  EXPECT_TRUE(pd.unit.has_value());
  EXPECT_FALSE(pd.diags.HasErrors());
  if (!pd.unit.has_value()) {
    return;
  }

  // Verify UDP tables are preserved (not token-skipped!).
  EXPECT_EQ(pd.unit->modules.size(), 3u);
  const auto& u_mux = pd.unit->modules[0];
  EXPECT_TRUE(u_mux.is_primitive);
  EXPECT_TRUE(u_mux.udp.has_value());
  EXPECT_FALSE(u_mux.udp->is_sequential);
  EXPECT_EQ(u_mux.udp->rows.size(), 4u);

  const auto& u_dff = pd.unit->modules[1];
  EXPECT_TRUE(u_dff.is_primitive);
  EXPECT_TRUE(u_dff.udp.has_value());
  EXPECT_TRUE(u_dff.udp->is_sequential);
  EXPECT_EQ(u_dff.udp->initial_value, std::optional<char>('0'));
  EXPECT_EQ(u_dff.udp->rows.size(), 4u);
  EXPECT_EQ(u_dff.udp->rows[0].inputs[0], "(01)");
  EXPECT_EQ(u_dff.udp->rows[2].output, "-");

  // Verify elaboration preserves net kinds, drive/charge strengths, gates/switches, and alias.
  auto f = ParseAndElab(kSrc);
  EXPECT_TRUE(f.Ok());
  EXPECT_FALSE(f.diags.HasErrors());
  if (f.Ok()) {
    auto find_sig = [&](std::string_view nm) -> const sv::sema::ElaboratedSignal* {
      for (const auto& s : f.Root().signals) {
        if (s.name == nm) {
          return &s;
        }
      }
      return nullptr;
    };
    EXPECT_EQ(find_sig("gnd")->type.net_kind, sv::syntax::NetKind::kSupply0);
    EXPECT_EQ(find_sig("vdd")->type.net_kind, sv::syntax::NetKind::kSupply1);
    EXPECT_EQ(find_sig("wa")->type.net_kind, sv::syntax::NetKind::kWand);
    EXPECT_EQ(find_sig("wo")->type.net_kind, sv::syntax::NetKind::kWor);
    EXPECT_EQ(find_sig("ta")->type.net_kind, sv::syntax::NetKind::kTriand);
    EXPECT_EQ(find_sig("to_net")->type.net_kind, sv::syntax::NetKind::kTrior);
    EXPECT_EQ(find_sig("cap_net")->type.net_kind, sv::syntax::NetKind::kTrireg);
    EXPECT_EQ(find_sig("cap_net")->type.charge_strength, sv::syntax::ChargeStrength::kLarge);
    EXPECT_EQ(find_sig("str_net")->type.drive_strength.strength0,
              sv::syntax::DriveStrength::kStrong0);
    EXPECT_EQ(find_sig("str_net")->type.drive_strength.strength1,
              sv::syntax::DriveStrength::kWeak1);
    EXPECT_EQ(f.Root().aliases.size(), 1u);
    EXPECT_EQ(f.Root().gates.size(), 13u);
    EXPECT_EQ(f.Root().gates[0]->drive_strength.strength1, sv::syntax::DriveStrength::kStrong1);
    EXPECT_EQ(f.Root().gates[0]->drive_strength.strength0, sv::syntax::DriveStrength::kPull0);
    // `wire (strong0, weak1) str_net = a;` + `assign (pull1, weak0) wa = a;`
    bool found_pull1_weak0_assign = false;
    for (const auto* ca : f.Root().assigns) {
      if (ca->drive_strength.strength1 == sv::syntax::DriveStrength::kPull1 &&
          ca->drive_strength.strength0 == sv::syntax::DriveStrength::kWeak0) {
        found_pull1_weak0_assign = true;
      }
    }
    EXPECT_TRUE(found_pull1_weak0_assign);
  }

  // Verify sv::Logic4::ResolveTri wired/supply net resolution (`wand`, `wor`, `supply0`,
  // `supply1`).
  const sv::Logic4 v0 = sv::Logic4::FromU64(4u, 0b1010u, false);
  const sv::Logic4 v1 = sv::Logic4::FromU64(4u, 0b1100u, false);
  const std::vector<sv::Logic4> drvs{v0, v1};
  EXPECT_EQ(sv::Logic4::ResolveTri(drvs, 4u, sv::NetKind::kWand),
            sv::Logic4::FromU64(4u, 0b1000u, false));
  EXPECT_EQ(sv::Logic4::ResolveTri(drvs, 4u, sv::NetKind::kWor),
            sv::Logic4::FromU64(4u, 0b1110u, false));
  EXPECT_EQ(sv::Logic4::ResolveTri(drvs, 4u, sv::NetKind::kSupply0),
            sv::Logic4::FromU64(4u, 0b0000u, false));
  EXPECT_EQ(sv::Logic4::ResolveTri(drvs, 4u, sv::NetKind::kSupply1),
            sv::Logic4::FromU64(4u, 0b1111u, false));

  // Negative: illegal `(highz0, highz1)` drive strength pair rejected.
  auto bad_pd = ParseSv(
      "module m(input wire a, input wire b, output wire y); and (highz0, highz1) u(y, a, b); "
      "endmodule");
  EXPECT_FALSE(bad_pd.unit.has_value());
}

// =============================================================================
// 7. SV-30-31-SPECIFY-PULSE-TCHK
// =============================================================================

void TestSpecifyPathsSpecparamPulsestyleAndAll12TimingChecks() {
  constexpr std::string_view kSrc = R"sv(
module top(
  input  wire clk,
  input  wire rst_n,
  input  wire en,
  input  wire d,
  output reg  q,
  output wire y
);
  reg notif;
  assign y = d & en;

  specify
    specparam t_pd = 3;
    specparam PATHPULSE$d$y = (1, 2);
    specparam PATHPULSE$ = (1:2:3, 2:3:4);

    pulsestyle_onevent y;
    pulsestyle_ondetect q;

    (d => y) = (1, 2);
    (d, en *> q) = 2:3:4;
    if (en) (d => y) = (2, 3);
    (posedge clk => (q +: d)) = (1, 2);

    $setup(d, posedge clk &&& en, 2, notif);
    $hold(posedge clk, d, 1, notif);
    $setuphold(posedge clk, d, -1, 3, notif);
    $recovery(posedge rst_n, posedge clk, 2, notif);
    $removal(posedge rst_n, posedge clk, 1, notif);
    $recrem(posedge rst_n, posedge clk, -1, 2, notif);
    $width(posedge clk, 4, 0, notif);
    $period(posedge clk, 10, notif);
    $skew(posedge clk, posedge rst_n, 2, notif);
    $timeskew(posedge clk, posedge rst_n, 3, notif, 0, 1);
    $fullskew(posedge clk, posedge rst_n, 2, 3, notif, 0, 1);
    $nochange(posedge clk, d, 0, 0, notif);
  endspecify
endmodule
)sv";
  auto f = ParseAndElab(kSrc);
  EXPECT_TRUE(f.Ok());
  EXPECT_FALSE(f.diags.HasErrors());
  if (!f.Ok()) {
    return;
  }

  const sv::syntax::SpecifyBlockDecl* sb = nullptr;
  for (const auto& item : f.Root().decl->items) {
    if (const auto* s = std::get_if<sv::syntax::SpecifyBlockDecl>(&item.node); s != nullptr) {
      sb = s;
      break;
    }
  }
  EXPECT_TRUE(sb != nullptr);
  if (sb == nullptr) {
    return;
  }

  EXPECT_EQ(sb->specparams.size(), 3u);
  EXPECT_EQ(sb->specparams[0].name, "t_pd");
  EXPECT_FALSE(sb->specparams[0].is_pathpulse);
  EXPECT_TRUE(sb->specparams[1].is_pathpulse);
  EXPECT_EQ(sb->specparams[1].name, "PATHPULSE$d$y");
  EXPECT_TRUE(sb->specparams[2].is_pathpulse);

  EXPECT_EQ(sb->pulse_styles.size(), 2u);
  EXPECT_EQ(sb->pulse_styles[0].kind, sv::syntax::PulseStyleDecl::Kind::kOnevent);
  EXPECT_EQ(sb->pulse_styles[1].kind, sv::syntax::PulseStyleDecl::Kind::kOndetect);

  EXPECT_EQ(sb->paths.size(), 4u);
  EXPECT_FALSE(sb->paths[0].is_full);
  EXPECT_TRUE(sb->paths[1].is_full);
  EXPECT_EQ(sb->paths[2].condition, "en");
  EXPECT_EQ(sb->paths[3].edge, sv::syntax::TimingCheckEvent::Edge::kPosedge);
  EXPECT_TRUE(sb->paths[3].polarity.find("+:") != std::string::npos);

  EXPECT_EQ(sb->timing_checks.size(), 12u);
  EXPECT_EQ(f.Root().timing_checks.size(), 12u);
  const sv::syntax::TimingCheckKind kExpected[12] = {
      sv::syntax::TimingCheckKind::kSetup,     sv::syntax::TimingCheckKind::kHold,
      sv::syntax::TimingCheckKind::kSetuphold, sv::syntax::TimingCheckKind::kRecovery,
      sv::syntax::TimingCheckKind::kRemoval,   sv::syntax::TimingCheckKind::kRecrem,
      sv::syntax::TimingCheckKind::kWidth,     sv::syntax::TimingCheckKind::kPeriod,
      sv::syntax::TimingCheckKind::kSkew,      sv::syntax::TimingCheckKind::kTimeskew,
      sv::syntax::TimingCheckKind::kFullskew,  sv::syntax::TimingCheckKind::kNochange,
  };
  for (size_t i = 0; i < 12u; ++i) {
    EXPECT_EQ(sb->timing_checks[i].kind, kExpected[i]);
    EXPECT_TRUE(f.Root().timing_checks[i].notifier_valid);
  }
  EXPECT_TRUE(f.Root().timing_checks[2].has_negative_limit);
  EXPECT_TRUE(f.Root().timing_checks[5].has_negative_limit);
}

// =============================================================================
// 8. SAFE-VALSEM-FP-CROSS-TIER
// =============================================================================

void TestValsemBitAccurateOracleAndFpContractOff() {
  using namespace sv;
  using namespace sv::valsem;

  // Cross-check arbitrary-width Logic4 arithmetic & bitwise/shift/compare ops against independent
  // per-bit BitVec4 reference oracle across 8, 32, 64, 96, and 128-bit signed & unsigned vectors!
  struct PairCase {
    const char* a_lit;
    const char* b_lit;
    uint32_t shift;
  };
  const PairCase kCases[] = {
      {"8'h5a", "8'h07", 3u},
      {"8'sh85", "8'sh03", 2u},
      {"32'hdead_beef", "32'h0001_0003", 5u},
      {"64'hfedc_ba98_7654_3210", "64'h0000_0001_2345_6789", 17u},
      {"96'h1234_5678_9abc_def0_1122_3344", "96'h0000_0000_0001_0000_0000_0007", 35u},
      {"96'shf000_0000_0000_0000_0000_0005", "96'sh0000_0000_0000_0000_0000_0003", 41u},
      {"128'h0001_2345_6789_abcd_ef01_2345_6789_abcd",
       "128'h0000_0000_0000_0000_0000_0001_0000_0005", 65u},
      {"128'shffff_ffff_ffff_ffff_0000_0000_0000_0001",
       "128'sh0000_0000_0000_0000_0000_0000_0000_0007", 73u},
      {"16'h5x3z", "16'h3z51", 4u},
  };

  for (const PairCase& tc : kCases) {
    const auto a = Logic4::ParseSvLiteral(tc.a_lit);
    const auto b = Logic4::ParseSvLiteral(tc.b_lit);
    EXPECT_TRUE(a.has_value() && b.has_value());
    if (!a || !b) {
      continue;
    }
    const BitVec4 ra = BitVec4::FromLogic4(*a);
    const BitVec4 rb = BitVec4::FromLogic4(*b);
    const BitVec4 rsh = BitVec4::FromLogic4(Logic4::FromU64(32u, tc.shift, false));

    EXPECT_EQ(a->BitNot(), RefBitNot(ra).ToLogic4());
    EXPECT_EQ(a->BitAnd(*b), RefBitAnd(ra, rb).ToLogic4());
    EXPECT_EQ(a->BitOr(*b), RefBitOr(ra, rb).ToLogic4());
    EXPECT_EQ(a->BitXor(*b), RefBitXor(ra, rb).ToLogic4());
    EXPECT_EQ(a->Add(*b), RefAdd(ra, rb).ToLogic4());
    EXPECT_EQ(a->Sub(*b), RefSub(ra, rb).ToLogic4());
    EXPECT_EQ(a->Mul(*b), RefMul(ra, rb).ToLogic4());
    EXPECT_EQ(a->Div(*b), RefDiv(ra, rb).ToLogic4());
    EXPECT_EQ(a->Mod(*b), RefMod(ra, rb).ToLogic4());
    EXPECT_EQ(a->Shl(tc.shift), RefShl(ra, rsh).ToLogic4());
    EXPECT_EQ(a->Shr(tc.shift), RefShr(ra, rsh).ToLogic4());
    EXPECT_EQ(a->AShr(tc.shift), RefAShr(ra, rsh).ToLogic4());
  }

  // Wide exponentiation parity against independent BitVec4::RefPow (including negative exp rules).
  {
    const Logic4 b128 = Logic4::FromU64(128u, 3u, false);
    const Logic4 e128 = Logic4::FromU64(128u, 70u, false);
    EXPECT_EQ(b128.Pow(e128),
              RefPow(BitVec4::FromLogic4(b128), BitVec4::FromLogic4(e128)).ToLogic4());

    const Logic4 neg1 = Logic4::FromI64(96u, -1, true);
    const Logic4 neg3 = Logic4::FromI64(96u, -3, true);
    EXPECT_EQ(neg1.Pow(neg3),
              RefPow(BitVec4::FromLogic4(neg1), BitVec4::FromLogic4(neg3)).ToLogic4());
  }

  // IEEE 754 `real` / `shortreal` bit-pattern and `-ffp-contract=off` non-contraction verification!
  // Choose `a = 1.0 + 2^-52`, `b = 1.0 + 2^-52`, `c = -(1.0 + 2^-51)`:
  //   - Exact `std::fma(a, b, c) == 2^-104` (non-zero!)
  //   - Strictly uncontracted `(a * b) + c` rounds `a * b` to `1.0 + 2^-51` first, so `(a * b) + c
  //   == 0.0`!
  volatile double va = 1.0 + std::ldexp(1.0, -52);
  volatile double vb = 1.0 + std::ldexp(1.0, -52);
  volatile double vc = -(1.0 + std::ldexp(1.0, -51));
  const double uncontracted_d = UncontractedMulAddReal(va, vb, vc);
  const double fused_d =
      std::fma(static_cast<double>(va), static_cast<double>(vb), static_cast<double>(vc));
  EXPECT_EQ(RealToBits(uncontracted_d), 0x0000'0000'0000'0000ULL);
  EXPECT_TRUE(RealToBits(fused_d) != 0ULL);

  // Same FMA non-contraction check for 32-bit IEEE 754 `shortreal` (`float`):
  volatile float fa = 1.0f + std::ldexp(1.0f, -23);
  volatile float fb = 1.0f + std::ldexp(1.0f, -23);
  volatile float fc = -(1.0f + std::ldexp(1.0f, -22));
  const float uncontracted_f = UncontractedMulAddShortReal(fa, fb, fc);
  const float fused_f =
      std::fma(static_cast<float>(fa), static_cast<float>(fb), static_cast<float>(fc));
  EXPECT_EQ(ShortRealToBits(uncontracted_f), 0x0000'0000U);
  EXPECT_TRUE(ShortRealToBits(fused_f) != 0U);

  // Exact IEEE 754 special values round-trip (-0.0, subnormal min, +Inf, -Inf).
  EXPECT_EQ(RealToBits(-0.0), 0x8000'0000'0000'0000ULL);
  EXPECT_EQ(ShortRealToBits(-0.0f), 0x8000'0000U);
  EXPECT_EQ(RealToBits(std::numeric_limits<double>::denorm_min()), 0x0000'0000'0000'0001ULL);
  EXPECT_EQ(ShortRealToBits(std::numeric_limits<float>::denorm_min()), 0x0000'0001U);
  EXPECT_EQ(RealToBits(std::numeric_limits<double>::infinity()), 0x7FF0'0000'0000'0000ULL);
  EXPECT_EQ(ShortRealToBits(std::numeric_limits<float>::infinity()), 0x7F80'0000U);
}

}  // namespace

int main() {
  TestDescendingUnpackedArrayPattern();
  TestArrayDynamicIndexDynamicSliceNba();
  TestWideDivModPow();
  TestStdProcessBuiltinSemanticModel();
  TestSvaLocalVarsMatchItemsAndMultiClock();
  TestGateSwitchUdpStrengthAndAlias();
  TestSpecifyPathsSpecparamPulsestyleAndAll12TimingChecks();
  TestValsemBitAccurateOracleAndFpContractOff();

  if (g_failures != 0) {
    std::fprintf(stderr, "FAILED: %d failure(s)\n", g_failures);
    return 1;
  }
  std::printf("ALL 8 C++23 SDK suites passed.\n");
  return 0;
}
