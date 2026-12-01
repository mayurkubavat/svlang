#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include "sv/lint/linter.hpp"
#include "sv/lsp/server.hpp"

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
  if (!cond) {
    std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
    ++g_failures;
  }
}

#define TEST_CHECK(x) Check(static_cast<bool>(x), #x, __LINE__)

bool HasRule(const sv::lint::LintResult& r, std::string_view id) {
  for (const auto& f : r.findings) {
    if (f.rule_id == id) {
      return true;
    }
  }
  return false;
}

void TestRuleSelectorsAndWaiversAndFixIdempotency() {
  TEST_CHECK(sv::lint::RuleSelectorMatches("RTL-*", "RTL-SYN-007"));
  TEST_CHECK(!sv::lint::RuleSelectorMatches("RTL-*", "SVL-CON-001"));
  TEST_CHECK(sv::lint::RuleSelectorMatches("SVL-CON-001", "SVL-CON-001"));

  const std::string src = R"(
module m (input logic clk, input logic d, output reg q);
  always_ff @(posedge clk) begin
    q = d; // svlang-lint:waive RTL-BLK-001
  end
  // svlang-lint:off SVA-RST-*
  p_chk: assert property (@(posedge clk) q == d);
  // svlang-lint:on
endmodule
)";
  const auto res = sv::lint::LintBuffer("m.sv", src);
  TEST_CHECK(HasRule(res, "SVL-BAN-001"));
  TEST_CHECK(!HasRule(res, "RTL-BLK-001"));
  TEST_CHECK(!HasRule(res, "SVA-RST-001"));
  TEST_CHECK(res.waived_count == 2);

  // Safe `--fix` replaces `reg` with `logic` and is strictly idempotent.
  const std::string fixed = sv::lint::ApplySafeFixes(src, res.findings);
  TEST_CHECK(fixed.find("output logic q") != std::string::npos);
  const auto after = sv::lint::LintBuffer("m.sv", fixed);
  TEST_CHECK(!HasRule(after, "SVL-BAN-001"));
  const std::string fixed_twice = sv::lint::ApplySafeFixes(fixed, after.findings);
  TEST_CHECK(fixed == fixed_twice);
}

void TestRealTestdataRuleFixtures() {
  const std::filesystem::path repo = SVLANG_REPO_ROOT;
  struct FixtureCase {
    const char* rel_dir;
    const char* rule_id;
  };
  const FixtureCase cases[] = {
      {"testdata/rules/style/SVL-STY-001", "SVL-STY-001"},
      {"testdata/rules/concurrency/SVL-CON-001", "SVL-CON-001"},
      {"testdata/rules/concurrency/SVL-CON-002", "SVL-CON-002"},
      {"testdata/rules/concurrency/RTL-SYN-007", "RTL-SYN-007"},
  };
  for (const auto& c : cases) {
    const std::filesystem::path dir = repo / c.rel_dir;
    if (!std::filesystem::exists(dir / "bad.sv")) {
      continue;
    }
    sv::lint::LintOptions opts;
    opts.select = {c.rule_id};
    opts.include_dirs = {repo / "testdata/rules"};
    auto bad = sv::lint::LintFile(dir / "bad.sv", opts);
    auto good = sv::lint::LintFile(dir / "good.sv", opts);
    TEST_CHECK(bad.has_value());
    TEST_CHECK(good.has_value());
    if (bad.has_value()) {
      TEST_CHECK(HasRule(*bad, c.rule_id));
    }
    if (good.has_value()) {
      TEST_CHECK(!HasRule(*good, c.rule_id));
    }
  }
}

void TestLspServerEndToEndSession() {
  sv::lsp::LspServer srv;

  // 1. Initialize
  auto init_resp =
      srv.HandleJsonRpc(R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{}})");
  TEST_CHECK(init_resp.size() == 1);
  TEST_CHECK(init_resp[0].find("svlang-cpp") != std::string::npos);
  TEST_CHECK(init_resp[0].find("definitionProvider") != std::string::npos);

  // 2. Open document with a fixable lint issue (`reg`) and a module + class
  auto open_notifs = srv.HandleJsonRpc(
      R"({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":"file:///a.sv","version":1,"text":"module alu(input logic a, output reg y);\n  assign y = a;\nendmodule\n"}}})");
  TEST_CHECK(srv.OpenDocumentCount() == 1);
  TEST_CHECK(open_notifs.size() == 1);
  TEST_CHECK(open_notifs[0].find("publishDiagnostics") != std::string::npos);
  TEST_CHECK(open_notifs[0].find("SVL-BAN-001") != std::string::npos);

  // 3. Document symbols
  auto syms = srv.HandleJsonRpc(
      R"({"jsonrpc":"2.0","id":2,"method":"textDocument/documentSymbol","params":{"textDocument":{"uri":"file:///a.sv"}}})");
  TEST_CHECK(syms.size() == 1 && syms[0].find("\"alu\"") != std::string::npos);

  // 4. Go-to-definition & hover on `alu` (line 0, char 8)
  auto def = srv.HandleJsonRpc(
      R"({"jsonrpc":"2.0","id":3,"method":"textDocument/definition","params":{"textDocument":{"uri":"file:///a.sv"},"position":{"line":0,"character":8}}})");
  TEST_CHECK(def.size() == 1 && def[0].find("file:///a.sv") != std::string::npos);

  auto hov = srv.HandleJsonRpc(
      R"({"jsonrpc":"2.0","id":4,"method":"textDocument/hover","params":{"textDocument":{"uri":"file:///a.sv"},"position":{"line":0,"character":8}}})");
  TEST_CHECK(hov.size() == 1 && hov[0].find("module alu") != std::string::npos);

  // 5. Code action returns safe quickfix (`Replace 'reg' with 'logic'`)
  auto acts = srv.HandleJsonRpc(
      R"({"jsonrpc":"2.0","id":5,"method":"textDocument/codeAction","params":{"textDocument":{"uri":"file:///a.sv"}}})");
  TEST_CHECK(acts.size() == 1 && acts[0].find("quickfix") != std::string::npos);
  TEST_CHECK(acts[0].find("\"newText\":\"logic\"") != std::string::npos);

  // 6. Custom `svlang/status` + clean shutdown/exit
  auto status =
      srv.HandleJsonRpc(R"({"jsonrpc":"2.0","id":6,"method":"svlang/status","params":{}})");
  TEST_CHECK(status.size() == 1 && status[0].find("svlang/c++") != std::string::npos);

  auto sd = srv.HandleJsonRpc(R"({"jsonrpc":"2.0","id":7,"method":"shutdown"})");
  TEST_CHECK(sd.size() == 1);
  (void)srv.HandleJsonRpc(R"({"jsonrpc":"2.0","method":"exit"})");
  TEST_CHECK(srv.ShouldExit());
}

void TestFixEngineSafetyMacrosAndFixedPoint() {
  using namespace sv::lint;

  // 1. Macro-call preservation guard (`DropsMacroCall` + `ApplyFixes`).
  const std::string macro_src = "module m; initial `MY_MAC(a); endmodule\n";
  TEST_CHECK(DropsMacroCall(macro_src, 18, 11, "foo(a);"));
  TEST_CHECK(!DropsMacroCall(macro_src, 18, 11, "`MY_MAC(a)"));
  TEST_CHECK(!DropsMacroCall(macro_src, 28, 1, ""));  // removing trailing `;` keeps `` `MY_MAC ``

  LintFinding drop_finding;
  drop_finding.rule_id = "SVL-STY-001";
  drop_finding.fix = LintFix{
      .title = "Drop macro",
      .safe = true,
      .safety = FixSafety::kSafe,
      .edits = {TextEdit{.byte_offset = 18, .byte_length = 11, .replacement = "foo(a);"}},
  };
  const auto macro_res = ApplyFixes(macro_src, "m.sv", {drop_finding});
  TEST_CHECK(macro_res.skipped_macro == 1);
  TEST_CHECK(macro_res.content == macro_src);

  // 2. Safe vs Unsafe vs DisplayOnly gating + unified diff.
  const std::string casex_src = R"(module m(input logic [1:0] s, output logic y);
  always_comb begin
    casex (s)
      2'b1?: y = 1'b1;
      default: y = 1'b0;
    endcase
  end
endmodule
)";
  LintOptions casex_opts;
  casex_opts.select = {"RTL-DAT-002"};
  const auto casex_lr = LintBuffer("m.sv", casex_src, casex_opts);
  TEST_CHECK(HasRule(casex_lr, "RTL-DAT-002"));

  const auto safe_only = ApplyFixes(casex_src, "m.sv", casex_lr.findings, {.unsafe_ok = false});
  TEST_CHECK(safe_only.applied == 0);
  TEST_CHECK(safe_only.skipped_unsafe == 1);
  TEST_CHECK(safe_only.content == casex_src);
  TEST_CHECK(safe_only.unified_diff.empty());

  const auto with_unsafe = ApplyFixes(casex_src, "m.sv", casex_lr.findings, {.unsafe_ok = true});
  TEST_CHECK(with_unsafe.applied == 1);
  TEST_CHECK(with_unsafe.content.find("casez (s)") != std::string::npos);
  TEST_CHECK(with_unsafe.unified_diff.find("--- a/m.sv") != std::string::npos);
  TEST_CHECK(with_unsafe.unified_diff.find("+    casez (s)") != std::string::npos);

  // 3. Multi-pass fixed-point convergence (3 statements on one line -> 1 per line in 1 call).
  const std::string multi_src =
      R"(module m(input logic a, output logic b, output logic c, output logic d);
  always_comb begin
    b = a; c = a; d = a;
  end
endmodule
)";
  LintOptions multi_opts;
  multi_opts.select = {"SVL-STY-009"};
  uint32_t passes = 0;
  const std::string converged =
      ApplyFixesToFixedPoint("m.sv", multi_src, multi_opts, {.unsafe_ok = false}, 10, &passes);
  TEST_CHECK(passes >= 2);
  TEST_CHECK(!HasRule(LintBuffer("m.sv", converged, multi_opts), "SVL-STY-009"));
  uint32_t passes2 = 0;
  const std::string converged2 =
      ApplyFixesToFixedPoint("m.sv", converged, multi_opts, {.unsafe_ok = false}, 10, &passes2);
  TEST_CHECK(passes2 == 0);
  TEST_CHECK(converged == converged2);

  // 4. Compile-error guard: never modify a buffer with `CMP-ERR-001`.
  const std::string broken_src = "module broken(input logic a; output reg y; endmodule\n";
  LintOptions dep_opts;
  dep_opts.select = {"SVL-DEP-007"};
  const std::string untouched =
      ApplyFixesToFixedPoint("broken.sv", broken_src, dep_opts, {.unsafe_ok = true}, 10);
  TEST_CHECK(untouched == broken_src);
}

}  // namespace

int main() {
  TestRuleSelectorsAndWaiversAndFixIdempotency();
  TestRealTestdataRuleFixtures();
  TestLspServerEndToEndSession();
  TestFixEngineSafetyMacrosAndFixedPoint();
  if (g_failures != 0) {
    std::fprintf(stderr, "sv_lint_lsp_test: %d failure(s)\n", g_failures);
    return 1;
  }
  std::puts("sv_lint_lsp_test: ALL PASSED");
  return 0;
}
