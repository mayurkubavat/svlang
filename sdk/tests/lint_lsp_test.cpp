#include <array>
#include <cstdio>
#include <filesystem>
#include <fstream>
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
  const std::array<FixtureCase, 4> cases = {{
      {.rel_dir = "testdata/rules/style/SVL-STY-001", .rule_id = "SVL-STY-001"},
      {.rel_dir = "testdata/rules/concurrency/SVL-CON-001", .rule_id = "SVL-CON-001"},
      {.rel_dir = "testdata/rules/concurrency/SVL-CON-002", .rule_id = "SVL-CON-002"},
      {.rel_dir = "testdata/rules/concurrency/RTL-SYN-007", .rule_id = "RTL-SYN-007"},
  }};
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

void TestMultiFileUvmTlmAndUnreadProperty() {
  using namespace sv::lint;

  // 1. Multi-file UVM-TLM-001: `mon.ap.connect(scb.ap_imp)` in `env.sv` suppresses false positive
  //    on `mon.sv`'s `ap` while still flagging truly unconnected `orphan_ap`.
  const std::filesystem::path tmp_dir =
      std::filesystem::temp_directory_path() / "svlang_sdk_multifile_lint_test";
  std::error_code ec;
  std::filesystem::remove_all(tmp_dir, ec);
  std::filesystem::create_directories(tmp_dir, ec);

  const std::filesystem::path mon_path = tmp_dir / "mon.sv";
  const std::filesystem::path env_path = tmp_dir / "env.sv";
  {
    std::ofstream ofs(mon_path);
    ofs << "class my_mon extends uvm_monitor;\n"
        << "  uvm_analysis_port#(int) ap;\n"
        << "  uvm_analysis_port#(int) orphan_ap;\n"
        << "  function new(string name, uvm_component parent);\n"
        << "    super.new(name, parent);\n"
        << "  endfunction\n"
        << "endclass\n";
  }
  {
    std::ofstream ofs(env_path);
    ofs << "class my_env extends uvm_env;\n"
        << "  my_mon mon;\n"
        << "  my_scb scb;\n"
        << "  function void connect_phase(uvm_phase phase);\n"
        << "    mon.ap.connect(scb.ap_imp);\n"
        << "  endfunction\n"
        << "endclass\n";
  }

  LintOptions tlm_opts;
  tlm_opts.select = {"UVM-TLM-001"};
  const auto single_res = LintFile(mon_path, tlm_opts);
  TEST_CHECK(single_res.has_value());
  if (single_res.has_value()) {
    TEST_CHECK(single_res->findings.size() == 2);
  }
  const auto multi_res = LintFiles({mon_path, env_path}, tlm_opts);
  TEST_CHECK(multi_res.has_value());
  if (multi_res.has_value()) {
    TEST_CHECK(multi_res->findings.size() == 1);
    if (multi_res->findings.size() == 1) {
      TEST_CHECK(multi_res->findings[0].message.find("orphan_ap") != std::string::npos);
    }
  }

  // 2. SVL-DED-005 regressions: assoc-array reads, `return x + m_bias;`, package-scoped classes,
  //    unary `!flag`/`~mask`, comparisons `==`/`<=`, compound `+=`, public external `.prop` reads,
  //    and true-positive unread `local` field.
  const std::string ded_src = R"(
package ded_pkg;
  class pkg_unread_c;
    local int m_pkg_dead;
    int m_bias;
    int m_pending[int];
    bit m_flag;
    int m_mask;
    int m_acc;
    int m_cmp;

    function void update(int k, int v);
      m_pkg_dead = v;
      m_bias = 3;
      m_pending[k] = v;
      m_flag = 1'b1;
      m_mask = 8'hFF;
      m_acc = 0;
      m_acc += v;
      m_cmp = v;
    endfunction

    function int compute(int x, int k);
      if (!m_flag) return 0;
      if (m_cmp <= 5) return ~m_mask;
      if (m_pending[k] == 0) return x + m_bias;
      return m_pending[k];
    endfunction
  endclass
endpackage

class pub_holder;
  int pub_val;
  local int priv_dead;
  function void set(int v);
    pub_val = v;
    priv_dead = v;
  endfunction
endclass

class pub_reader;
  function int read_it(pub_holder h);
    return h.pub_val + h.priv_dead;
  endfunction
endclass
)";
  LintOptions ded_opts;
  ded_opts.select = {"SVL-DED-005"};
  const auto ded_res = LintBuffer("ded_reg.sv", ded_src, ded_opts);
  // Expect exactly 2 findings: `m_pkg_dead` (in package) and `priv_dead` (local, cannot be
  // suppressed by external `.priv_dead`).
  TEST_CHECK(ded_res.findings.size() == 2);
  bool saw_pkg_dead = false;
  bool saw_priv_dead = false;
  for (const auto& f : ded_res.findings) {
    if (f.message.find("m_pkg_dead") != std::string::npos) {
      saw_pkg_dead = true;
    }
    if (f.message.find("priv_dead") != std::string::npos) {
      saw_priv_dead = true;
    }
  }
  TEST_CHECK(saw_pkg_dead);
  TEST_CHECK(saw_priv_dead);

  // 3. Cross-file public property read via `LintFiles`.
  const std::filesystem::path prod_path = tmp_dir / "prod.sv";
  const std::filesystem::path cons_path = tmp_dir / "cons.sv";
  {
    std::ofstream ofs(prod_path);
    ofs << "class prod_c;\n"
        << "  int ext_pub;\n"
        << "  local int ext_priv_dead;\n"
        << "  function void write_both(int v);\n"
        << "    ext_pub = v;\n"
        << "    ext_priv_dead = v;\n"
        << "  endfunction\n"
        << "endclass\n";
  }
  {
    std::ofstream ofs(cons_path);
    ofs << "class cons_c;\n"
        << "  function int use_prod(prod_c p);\n"
        << "    return p.ext_pub;\n"
        << "  endfunction\n"
        << "endclass\n";
  }
  const auto xfile_ded = LintFiles({prod_path, cons_path}, ded_opts);
  TEST_CHECK(xfile_ded.has_value());
  if (xfile_ded.has_value()) {
    TEST_CHECK(xfile_ded->findings.size() == 1);
    if (xfile_ded->findings.size() == 1) {
      TEST_CHECK(xfile_ded->findings[0].message.find("ext_priv_dead") != std::string::npos);
    }
  }

  std::filesystem::remove_all(tmp_dir, ec);
}

void TestCmpErrImplicitStaticInit621() {
  using namespace sv::lint;
  LintOptions opts;
  opts.select = {"CMP-ERR-001"};

  const std::string bad_src =
      "module m;\n"
      "  int ok_mod = 1;\n"
      "  initial begin\n"
      "    static int ok_s = 1;\n"
      "    automatic int ok_a = 2;\n"
      "    int bad_x = 3;\n"
      "    for (int i = 0; i < 2; i++) ok_mod = i + ok_s + ok_a + bad_x;\n"
      "  end\n"
      "endmodule\n";
  const LintResult bad_res = LintBuffer("implicit_static_bad.sv", bad_src, opts);
  TEST_CHECK(bad_res.findings.size() == 1);
  if (bad_res.findings.size() == 1) {
    TEST_CHECK(bad_res.findings[0].rule_id == "CMP-ERR-001");
    TEST_CHECK(bad_res.findings[0].line == 6);
    TEST_CHECK(bad_res.findings[0].message.find("IEEE 1800-2023 §6.21") != std::string::npos);
  }

  const std::string good_src =
      "module automatic m_auto;\n"
      "  initial begin\n"
      "    int ok_auto = 1;\n"
      "    void'(ok_auto);\n"
      "  end\n"
      "endmodule\n";
  const LintResult good_res = LintBuffer("implicit_static_good.sv", good_src, opts);
  TEST_CHECK(good_res.findings.empty());
}

}  // namespace

int main() {
  TestRuleSelectorsAndWaiversAndFixIdempotency();
  TestRealTestdataRuleFixtures();
  TestLspServerEndToEndSession();
  TestFixEngineSafetyMacrosAndFixedPoint();
  TestMultiFileUvmTlmAndUnreadProperty();
  TestCmpErrImplicitStaticInit621();
  if (g_failures != 0) {
    std::fprintf(stderr, "sv_lint_lsp_test: %d failure(s)\n", g_failures);
    return 1;
  }
  std::puts("sv_lint_lsp_test: ALL PASSED");
  return 0;
}
