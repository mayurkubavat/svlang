#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "sv/base/diagnostic.hpp"
#include "sv/sema/elab.hpp"
#include "sv/syntax/lexer.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/preprocessor.hpp"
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

void TestLosslessTriviaRoundTrip() {
  const std::string src =
      "// Leading file comment\n"
      "/* Block comment\n"
      "   across lines */\n"
      "(* keep = \"true\" *) module top #(\n"
      "  parameter int W = 8'h a5 // spaced based literal\n"
      ") (\n"
      "  input  logic [W-1:0] \\bus.in[0] ,\n"
      "  output logic [W-1:0] out_o\n"
      ");\n"
      "  localparam string MSG = \"hello\\nworld\";\n"
      "  assign out_o = \\bus.in[0] ;\n"
      "endmodule // trailing comment without newline";

  sv::syntax::SourceManager sm;
  const uint32_t fid = sm.AddBuffer("lossless.sv", src);
  auto lexed = sv::syntax::LexBuffer(sm, fid, 0, 0, nullptr, {.capture_trivia = true});
  EXPECT_TRUE(lexed.has_value());
  if (!lexed.has_value()) {
    return;
  }

  const std::string reconstructed = sv::syntax::ReconstructSource(*lexed);
  EXPECT_TRUE(reconstructed == src);

  // Verify token byte spans and trivia kinds are populated.
  EXPECT_TRUE(!lexed->empty());
  EXPECT_TRUE(!(*lexed)[0].leading_trivia.empty());
  EXPECT_TRUE((*lexed)[0].leading_trivia[0].kind == sv::syntax::TriviaKind::kLineComment);
  EXPECT_TRUE(lexed->back().IsEof());
  EXPECT_TRUE(!lexed->back().leading_trivia.empty());
}

void TestPreprocessParseAndElaborate() {
  const std::string src = R"sv(
`define WIDTH 8
package my_pkg;
  typedef struct packed {
    logic [3:0] hi;
    logic [3:0] lo;
  } nibble_pair_t;
endpackage

module leaf #(parameter int N = `WIDTH) (
  input  logic [N-1:0] d_i,
  output logic [N-1:0] q_o
);
  assign q_o = d_i;
endmodule

module top;
  import my_pkg::*;
  nibble_pair_t pair_r;
  logic [`WIDTH-1:0] bus_a, bus_b;
  generate
    for (genvar i = 0; i < 2; i = i + 1) begin : g_lane
      leaf #(.N(8)) u_leaf (.d_i(bus_a), .q_o(bus_b));
    end
  endgenerate
endmodule
)sv";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  sv::syntax::FeatureFlags flags{.enable_crv = true, .enable_coverage = true};
  auto unit = sv::syntax::ParseSourceString(sm, "top.sv", src, {}, flags, &diags);
  EXPECT_TRUE(unit.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!unit.has_value()) {
    return;
  }

  sv::sema::ElaborateOptions opts;
  opts.top_module = "top";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*unit, opts);
  EXPECT_TRUE(elab.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!elab.has_value()) {
    return;
  }

  EXPECT_TRUE(elab->roots.size() == 1);
  EXPECT_TRUE(elab->TotalInstances() == 3);  // top + 2 generated u_leaf instances
  EXPECT_TRUE(elab->roots[0].children.size() == 2);

  // Concurrent read-only stress check on frozen ElaboratedDesign & SourceManager (TSan).
  std::vector<std::thread> readers;
  readers.reserve(4);
  for (int t = 0; t < 4; ++t) {
    readers.emplace_back([&]() {
      for (int iter = 0; iter < 50; ++iter) {
        EXPECT_TRUE(elab->TotalInstances() == 3);
        EXPECT_TRUE(elab->roots[0].full_path == "top");
        EXPECT_TRUE(!sm.LineText(1, 2).empty());
      }
    });
  }
  for (std::thread& th : readers) {
    th.join();
  }
}

void TestStrictElabPortAndParamDiagnostics() {
  const std::string src = R"sv(
module child #(parameter int WIDTH = 4) (
  input logic [WIDTH-1:0] data_i
);
endmodule

module top;
  logic [3:0] x;
  child #(.WIDHT(8)) u_bad (.dat_i(x));
endmodule
)sv";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto unit = sv::syntax::ParseSourceString(sm, "bad.sv", src, {}, {}, &diags);
  EXPECT_TRUE(unit.has_value());
  if (!unit.has_value()) {
    return;
  }
  sv::sema::ElaborateOptions opts;
  opts.top_module = "top";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*unit, opts);
  EXPECT_TRUE(!elab.has_value() || diags.HasErrors());
  EXPECT_TRUE(diags.ErrorCount() >= 2);
}

}  // namespace

int main() {
  TestLosslessTriviaRoundTrip();
  TestPreprocessParseAndElaborate();
  TestStrictElabPortAndParamDiagnostics();
  if (g_failures != 0) {
    std::fprintf(stderr, "sv_syntax_sema_test: %d failure(s)\n", g_failures);
    return EXIT_FAILURE;
  }
  std::printf("sv_syntax_sema_test: ALL PASSED\n");
  return EXIT_SUCCESS;
}
