// =============================================================================
// tests/analysis_test.cpp — End-to-End IEEE 1800-2023 Static Analysis Tests
// =============================================================================

#include <algorithm>
#include <cstdio>
#include <string>
#include <string_view>

#include "sv/analysis/manager.hpp"
#include "sv/base/cancel.hpp"
#include "sv/sema/elab.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/source.hpp"

namespace {

int g_failures = 0;

#define EXPECT_TRUE(cond)                                                    \
  do {                                                                       \
    if (!(cond)) {                                                           \
      std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
      ++g_failures;                                                          \
    }                                                                        \
  } while (0)

#define EXPECT_EQ(a, b)                                                             \
  do {                                                                              \
    const auto lhs_val = (a);                                                       \
    const auto rhs_val = (b);                                                       \
    if (!(lhs_val == rhs_val)) {                                                    \
      std::fprintf(stderr, "FAIL [%s:%d]: %s != %s\n", __FILE__, __LINE__, #a, #b); \
      ++g_failures;                                                                 \
    }                                                                               \
  } while (0)

size_t CountCode(const sv::analysis::AnalysisReport& rep, std::string_view code) {
  size_t n = 0u;
  for (const auto& f : rep.findings) {
    if (f.code == code) {
      ++n;
    }
  }
  return n;
}

sv::analysis::FullAnalysisOutput RunAnalysis(std::string_view sv_src,
                                             sv::analysis::AnalysisOptions opts = {}) {
  sv::syntax::SourceManager sm;
  auto unit = sv::syntax::ParseSourceString(sm, "test.sv", std::string(sv_src));
  EXPECT_TRUE(unit.has_value());
  if (!unit.has_value()) {
    return {};
  }
  auto elab = sv::sema::Elaborate(*unit, {.sources = &sm});
  EXPECT_TRUE(elab.has_value());
  if (!elab.has_value()) {
    return {};
  }
  sv::analysis::AnalysisManager mgr(opts);
  auto res = mgr.AnalyzeDetailed(*elab);
  EXPECT_TRUE(res.has_value());
  return res.has_value() ? std::move(*res) : sv::analysis::FullAnalysisOutput{};
}

void TestDriverTrackingBitSlicesAndMultiDriver() {
  constexpr std::string_view kSv = R"sv(
module top(
  input  logic [15:0] a,
  output logic [15:0] disjoint_bus,
  output logic [15:0] conflict_bus,
  output wire  [7:0]  resolved_net
);
  always_comb disjoint_bus[7:0]  = a[7:0];
  always_comb disjoint_bus[15:8] = a[15:8];

  always_comb conflict_bus[11:0] = a[11:0];
  always_comb conflict_bus[15:8] = a[15:8];

  assign resolved_net = a[7:0];
  assign resolved_net = a[15:8];
endmodule
)sv";
  auto out = RunAnalysis(kSv, {.flags = sv::analysis::kDriverTracking});
  EXPECT_EQ(CountCode(out.report, "ANL-DRV-001"), size_t{1u});
  EXPECT_EQ(CountCode(out.report, "ANL-DRV-002"), size_t{0u});
}

void TestProceduralWriteToNetError() {
  constexpr std::string_view kSv = R"sv(
module top(input logic a, output wire y);
  always_comb y = a;
endmodule
)sv";
  auto out = RunAnalysis(kSv, {.flags = sv::analysis::kDriverTracking});
  EXPECT_EQ(CountCode(out.report, "ANL-DRV-002"), size_t{1u});
}

void TestDataflowLatchAndPureFunctionSensitivity() {
  constexpr std::string_view kSv = R"sv(
module top(
  input  logic sel,
  input  logic a,
  input  logic b,
  input  logic ext_in,
  output logic latched_y,
  output logic clean_y,
  output logic fn_y
);
  function automatic logic combine(input logic x);
    return x ^ ext_in;
  endfunction

  always_comb begin
    if (sel) latched_y = a;
  end

  always_comb begin
    clean_y = 1'b0;
    if (sel) clean_y = a;
    else     clean_y = b;
  end

  always_comb begin
    logic uninit_tmp;
    fn_y = combine(uninit_tmp);
  end
endmodule
)sv";
  auto out = RunAnalysis(kSv, {.flags = sv::analysis::kLatchAndDataflow});
  EXPECT_EQ(CountCode(out.report, "ANL-LAT-001"), size_t{1u});
  EXPECT_EQ(CountCode(out.report, "ANL-DFW-001"), size_t{1u});
  EXPECT_EQ(out.dataflow_summaries.size(), size_t{1u});
  if (!out.dataflow_summaries.empty() && out.dataflow_summaries[0].procedures.size() == 3u) {
    const auto& fn_reads = out.dataflow_summaries[0].procedures[2].sensitivity_reads;
    const bool has_ext = std::ranges::find(fn_reads, "ext_in") != fn_reads.end();
    EXPECT_TRUE(has_ext);
  }
}

void TestCaseDecisionAndAssertionsAndCompare() {
  constexpr std::string_view kSv = R"sv(
module top(
  input  logic       clk,
  input  logic [1:0] sel,
  input  logic [3:0] cnt,
  output logic       y,
  output logic       y_plain
);
  always_comb begin
    unique casez (sel)
      2'b1?: y = 1'b1;
      2'b10: y = 1'b0;
    endcase
  end

  always_comb begin
    y_plain = 1'b0;
    case (sel)
      2'b00: y_plain = 1'b1;
    endcase
  end

  logic taut;
  assign taut = (cnt == 5'd20);

  assert property (@(posedge clk) sel != 2'b11);
  assert property (sel != 2'b00);
endmodule
)sv";
  auto out =
      RunAnalysis(kSv, {.flags = sv::analysis::kCaseDecision | sv::analysis::kAssertionAndCompare});
  EXPECT_EQ(CountCode(out.report, "ANL-CAS-001"), size_t{1u});
  EXPECT_EQ(CountCode(out.report, "ANL-CAS-002"), size_t{1u});
  EXPECT_EQ(CountCode(out.report, "ANL-CMP-002"), size_t{1u});
  EXPECT_EQ(CountCode(out.report, "ANL-CLK-001"), size_t{1u});

  // Plain unqualified `case` / `casez` must NOT emit ANL-CAS-001 or ANL-CAS-002,
  // while exact duplicate arms (ANL-CAS-003) remain active.
  constexpr std::string_view kPlainSv = R"sv(
module top(input logic [1:0] sel, output logic y, output logic z);
  always_comb begin
    y = 1'b0;
    casez (sel)
      2'b1?: y = 1'b1;
      2'b10: y = 1'b0;
    endcase
  end
  always_comb begin
    z = 1'b0;
    case (sel)
      2'b00: z = 1'b1;
      2'b00: z = 1'b0;
    endcase
  end
endmodule
)sv";
  auto plain_out = RunAnalysis(kPlainSv, {.flags = sv::analysis::kCaseDecision});
  EXPECT_EQ(CountCode(plain_out.report, "ANL-CAS-001"), size_t{0u});
  EXPECT_EQ(CountCode(plain_out.report, "ANL-CAS-002"), size_t{0u});
  EXPECT_EQ(CountCode(plain_out.report, "ANL-CAS-003"), size_t{1u});

  // `unique0` checks overlap only (ANL-CAS-001, no ANL-CAS-002);
  // `priority` checks completeness only (ANL-CAS-002, no ANL-CAS-001).
  constexpr std::string_view kQualSv = R"sv(
module top(input logic [1:0] sel, output logic a, output logic b);
  always_comb begin
    a = 1'b0;
    unique0 casez (sel)
      2'b1?: a = 1'b1;
      2'b10: a = 1'b0;
    endcase
  end
  always_comb begin
    b = 1'b0;
    priority casez (sel)
      2'b1?: b = 1'b1;
      2'b10: b = 1'b0;
    endcase
  end
endmodule
)sv";
  auto qual_out = RunAnalysis(kQualSv, {.flags = sv::analysis::kCaseDecision});
  EXPECT_EQ(CountCode(qual_out.report, "ANL-CAS-001"), size_t{1u});
  EXPECT_EQ(CountCode(qual_out.report, "ANL-CAS-002"), size_t{1u});
}

void TestLrmEditionGatingAndStructuredDefparamConfig() {
  using sv::DiagnosticBag;
  using sv::DiagnosticCode;
  using sv::syntax::CaseQualifier;
  using sv::syntax::CaseStmt;
  using sv::syntax::ConfigRuleDecl;
  using sv::syntax::DefparamDecl;
  using sv::syntax::FeatureFlags;
  using sv::syntax::IntLiteralExpr;
  using sv::syntax::LrmEdition;
  using sv::syntax::ProcessDecl;

  // 1. LrmEdition gating: `nettype`, `interconnect`, `interface class` require >= 1800-2012.
  {
    sv::syntax::SourceManager sm;
    DiagnosticBag diags;
    auto res = sv::syntax::ParseSourceString(sm, "ed_nettype.sv",
                                             "module m; nettype real rnet; endmodule\n", {},
                                             FeatureFlags{.edition = LrmEdition::kSv2005}, &diags);
    EXPECT_TRUE(!res.has_value());
    EXPECT_TRUE(diags.HasErrors());
    if (!diags.Diagnostics().empty()) {
      EXPECT_EQ(diags.Diagnostics()[0].code, DiagnosticCode::kParseUnsupportedConstruct);
      EXPECT_TRUE(diags.Diagnostics()[0].message.find("IEEE 1800-2012") != std::string::npos);
    }
  }
  {
    sv::syntax::SourceManager sm;
    DiagnosticBag diags;
    auto res = sv::syntax::ParseSourceString(sm, "ed_interconnect.sv",
                                             "module m; interconnect w; endmodule\n", {},
                                             FeatureFlags{.edition = LrmEdition::kSv2005}, &diags);
    EXPECT_TRUE(!res.has_value());
    EXPECT_TRUE(diags.HasErrors());
    if (!diags.Diagnostics().empty()) {
      EXPECT_EQ(diags.Diagnostics()[0].code, DiagnosticCode::kParseUnsupportedConstruct);
      EXPECT_TRUE(diags.Diagnostics()[0].message.find("IEEE 1800-2012") != std::string::npos);
    }
  }
  {
    sv::syntax::SourceManager sm;
    DiagnosticBag diags;
    auto res = sv::syntax::ParseSourceString(sm, "ed_icls.sv", "interface class ic; endclass\n", {},
                                             FeatureFlags{.edition = LrmEdition::kSv2005}, &diags);
    EXPECT_TRUE(!res.has_value());
    EXPECT_TRUE(diags.HasErrors());
    if (!diags.Diagnostics().empty()) {
      EXPECT_EQ(diags.Diagnostics()[0].code, DiagnosticCode::kParseUnsupportedConstruct);
      EXPECT_TRUE(diags.Diagnostics()[0].message.find("IEEE 1800-2012") != std::string::npos);
    }
  }
  {
    sv::syntax::SourceManager sm;
    DiagnosticBag diags;
    auto res = sv::syntax::ParseSourceString(
        sm, "ed_icls_ok.sv",
        "interface class ic; endclass\nmodule m; nettype real rnet; interconnect w; endmodule\n",
        {}, FeatureFlags{.edition = LrmEdition::kSv2012}, &diags);
    EXPECT_TRUE(res.has_value());
    EXPECT_TRUE(!diags.HasErrors());
  }
  // Triple-quoted strings require >= IEEE 1800-2023.
  {
    sv::syntax::SourceManager sm;
    DiagnosticBag diags;
    constexpr std::string_view kTriple =
        "module m; initial begin string s = \"\"\"hello\nworld\"\"\"; end endmodule\n";
    auto res17 =
        sv::syntax::ParseSourceString(sm, "ed_triple17.sv", std::string(kTriple), {},
                                      FeatureFlags{.edition = LrmEdition::kSv2017}, &diags);
    EXPECT_TRUE(!res17.has_value());
    EXPECT_TRUE(diags.HasErrors());
    if (!diags.Diagnostics().empty()) {
      EXPECT_EQ(diags.Diagnostics()[0].code, DiagnosticCode::kParseUnsupportedConstruct);
      EXPECT_TRUE(diags.Diagnostics()[0].message.find("IEEE 1800-2023") != std::string::npos);
    }

    DiagnosticBag diags23;
    auto res23 =
        sv::syntax::ParseSourceString(sm, "ed_triple23.sv", std::string(kTriple), {},
                                      FeatureFlags{.edition = LrmEdition::kSv2023}, &diags23);
    EXPECT_TRUE(res23.has_value());
    EXPECT_TRUE(!diags23.HasErrors());
  }

  // 2. Structured DefparamDecl + ConfigDecl + CaseQualifier AST checks.
  {
    constexpr std::string_view kStructSv = R"sv(
module sub #(parameter int W = 8, parameter int D = 2) ();
endmodule

module top(input logic [1:0] sel, output logic y);
  sub u_c();
  defparam u_a.u_b.W = 16, u_c.D = 4;
  always_comb begin
    priority case (sel)
      2'b00: y = 1'b0;
      default: y = 1'b1;
    endcase
  end
endmodule

config cfg_top;
  design top;
  default liblist work;
  instance top.u0 use alt_lib.fast_alu;
  instance top.u1 liblist gate_lib std_lib;
  cell alu use fast_alu;
  cell rtl_lib.fifo liblist sram_lib;
endconfig
)sv";
    sv::syntax::SourceManager sm;
    DiagnosticBag diags;
    auto cu =
        sv::syntax::ParseSourceString(sm, "struct.sv", std::string(kStructSv), {}, {}, &diags);
    EXPECT_TRUE(cu.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (!cu.has_value()) {
      return;
    }

    // Verify DefparamDecl and CaseQualifier inside `top`.
    const sv::syntax::ModuleDecl* top_mod = nullptr;
    for (const auto& m : cu->modules) {
      if (m.name == "top") {
        top_mod = &m;
      }
    }
    EXPECT_TRUE(top_mod != nullptr);
    if (top_mod != nullptr) {
      const DefparamDecl* dp = nullptr;
      CaseQualifier seen_qual = CaseQualifier::kNone;
      for (const auto& item : top_mod->items) {
        if (const auto* d = std::get_if<DefparamDecl>(&item.node); d != nullptr) {
          dp = d;
        } else if (const auto* proc = std::get_if<ProcessDecl>(&item.node);
                   proc != nullptr && proc->body != nullptr) {
          if (const auto* blk = std::get_if<sv::syntax::BlockStmt>(&proc->body->node);
              blk != nullptr && !blk->stmts.empty()) {
            if (const auto* cs = std::get_if<CaseStmt>(&blk->stmts[0]->node); cs != nullptr) {
              seen_qual = cs->qualifier;
            }
          }
        }
      }
      EXPECT_TRUE(dp != nullptr);
      EXPECT_EQ(seen_qual, CaseQualifier::kPriority);
      if (dp != nullptr) {
        EXPECT_EQ(dp->overrides.size(), size_t{2u});
        if (dp->overrides.size() == 2u) {
          EXPECT_EQ(dp->overrides[0].target_path, std::string("u_a.u_b.W"));
          EXPECT_TRUE(dp->overrides[0].value != nullptr);
          if (dp->overrides[0].value != nullptr) {
            const auto* lit = std::get_if<IntLiteralExpr>(&dp->overrides[0].value->node);
            const bool is_16 = (lit != nullptr && lit->raw == "16");
            EXPECT_TRUE(is_16);
          }
          EXPECT_EQ(dp->overrides[1].target_path, std::string("u_c.D"));
          EXPECT_TRUE(dp->overrides[1].value != nullptr);
          if (dp->overrides[1].value != nullptr) {
            const auto* lit = std::get_if<IntLiteralExpr>(&dp->overrides[1].value->node);
            const bool is_4 = (lit != nullptr && lit->raw == "4");
            EXPECT_TRUE(is_4);
          }
        }
      }
    }

    // Verify ConfigDecl in CompilationUnit::configs.
    EXPECT_EQ(cu->configs.size(), size_t{1u});
    if (cu->configs.size() == 1u) {
      const auto& cfg = cu->configs[0];
      EXPECT_EQ(cfg.name, std::string("cfg_top"));
      EXPECT_EQ(cfg.design_cells.size(), size_t{1u});
      if (cfg.design_cells.size() == 1u) {
        EXPECT_EQ(cfg.design_cells[0].first, std::string(""));
        EXPECT_EQ(cfg.design_cells[0].second, std::string("top"));
      }
      EXPECT_EQ(cfg.rules.size(), size_t{5u});
      if (cfg.rules.size() == 5u) {
        EXPECT_EQ(cfg.rules[0].kind, ConfigRuleDecl::Kind::kDefaultLiblist);
        EXPECT_EQ(cfg.rules[0].liblist.size(), size_t{1u});
        if (!cfg.rules[0].liblist.empty()) {
          EXPECT_EQ(cfg.rules[0].liblist[0], std::string("work"));
        }

        EXPECT_EQ(cfg.rules[1].kind, ConfigRuleDecl::Kind::kInstanceUse);
        EXPECT_EQ(cfg.rules[1].target, std::string("top.u0"));
        EXPECT_EQ(cfg.rules[1].use_lib, std::string("alt_lib"));
        EXPECT_EQ(cfg.rules[1].use_cell, std::string("fast_alu"));

        EXPECT_EQ(cfg.rules[2].kind, ConfigRuleDecl::Kind::kInstanceLiblist);
        EXPECT_EQ(cfg.rules[2].target, std::string("top.u1"));
        EXPECT_EQ(cfg.rules[2].liblist.size(), size_t{2u});

        EXPECT_EQ(cfg.rules[3].kind, ConfigRuleDecl::Kind::kCellUse);
        EXPECT_EQ(cfg.rules[3].target, std::string("alu"));
        EXPECT_EQ(cfg.rules[3].use_lib, std::string(""));
        EXPECT_EQ(cfg.rules[3].use_cell, std::string("fast_alu"));

        EXPECT_EQ(cfg.rules[4].kind, ConfigRuleDecl::Kind::kCellLiblist);
        EXPECT_EQ(cfg.rules[4].target, std::string("rtl_lib.fifo"));
        EXPECT_EQ(cfg.rules[4].liblist.size(), size_t{1u});
      }
    }
  }
}

void TestParallelDeterminismAndCancellation() {
  std::string sv_src = R"sv(
module leaf(input logic a, input logic sel, output logic y);
  always_comb begin
    if (sel) y = a;
  end
endmodule
module top(input logic a, input logic sel, output logic [15:0] y);
)sv";
  for (int i = 0; i < 16; ++i) {
    sv_src +=
        "  leaf u_" + std::to_string(i) + "(.a(a), .sel(sel), .y(y[" + std::to_string(i) + "]));\n";
  }
  sv_src += "endmodule\n";

  sv::syntax::SourceManager sm;
  auto unit = sv::syntax::ParseSourceString(sm, "par.sv", sv_src);
  EXPECT_TRUE(unit.has_value());
  auto elab = sv::sema::Elaborate(*unit, {.sources = &sm});
  EXPECT_TRUE(elab.has_value());

  sv::analysis::AnalysisManager serial_mgr({.worker_count = 1u});
  sv::analysis::AnalysisManager parallel_mgr({.worker_count = 4u});
  auto r1 = serial_mgr.Analyze(*elab);
  auto r4 = parallel_mgr.Analyze(*elab);
  EXPECT_TRUE(r1.has_value() && r4.has_value());
  if (r1.has_value() && r4.has_value()) {
    EXPECT_EQ(r1->instances_analyzed, size_t{17u});
    EXPECT_EQ(r1->findings.size(), r4->findings.size());
    for (size_t i = 0; i < r1->findings.size() && i < r4->findings.size(); ++i) {
      EXPECT_EQ(r1->findings[i].code, r4->findings[i].code);
      EXPECT_EQ(r1->findings[i].instance_path, r4->findings[i].instance_path);
      EXPECT_EQ(r1->findings[i].symbol_name, r4->findings[i].symbol_name);
    }
  }

  sv::CancellationSource cancel_src;
  cancel_src.Cancel(sv::CancelReason::kUserRequested);
  auto tok = cancel_src.Token();
  sv::analysis::AnalysisManager cancel_mgr({.worker_count = 4u, .cancel = &tok});
  auto rc = cancel_mgr.Analyze(*elab);
  EXPECT_TRUE(!rc.has_value());
  if (!rc.has_value()) {
    EXPECT_EQ(rc.error().code, sv::ErrorCode::kCancelled);
  }
}

}  // namespace

int main() {
  TestDriverTrackingBitSlicesAndMultiDriver();
  TestProceduralWriteToNetError();
  TestDataflowLatchAndPureFunctionSensitivity();
  TestCaseDecisionAndAssertionsAndCompare();
  TestLrmEditionGatingAndStructuredDefparamConfig();
  TestParallelDeterminismAndCancellation();
  if (g_failures > 0) {
    std::fprintf(stderr, "sv_analysis_test: %d FAILURES\n", g_failures);
    return 1;
  }
  std::printf("sv_analysis_test: ALL PASSED\n");
  return 0;
}
