#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include "sv/base/arena.hpp"
#include "sv/base/context.hpp"
#include "sv/base/diagnostic.hpp"
#include "sv/base/error.hpp"
#include "sv/base/ids.hpp"
#include "sv/base/logic4.hpp"
#include "sv/base/side_table.hpp"

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
  if (!cond) {
    std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
    ++g_failures;
  }
}

#define EXPECT_TRUE(expr) Check(static_cast<bool>(expr), #expr, __LINE__)

sv::Result<int> HelperOk() {
  return 42;
}

sv::Result<int> HelperErr() {
  return std::unexpected(sv::Error::Make(sv::ErrorCode::kCompile, "bad token"));
}

sv::Result<int> HelperTryPropagate() {
  SV_TRY(HelperErr());
  return 1;
}

sv::Result<int> HelperAssignPropagate() {
  int val = 0;
  SV_ASSIGN_OR_RETURN(val, HelperOk());
  return val + 8;
}

void TestIdsAndSideTable() {
  const sv::SignalId invalid;
  EXPECT_TRUE(!invalid.IsValid());
  const sv::SignalId s0(0);
  const sv::SignalId s3(3);
  EXPECT_TRUE(s0.IsValid());
  EXPECT_TRUE(s0 < s3);

  std::unordered_map<sv::SignalId, int> map;
  map[s0] = 10;
  map[s3] = 30;
  EXPECT_TRUE(map[s0] == 10);
  EXPECT_TRUE(map[s3] == 30);

  sv::SideTable<sv::SignalId, int> tbl(8);
  EXPECT_TRUE(tbl.Empty());
  EXPECT_TRUE(!tbl.Contains(invalid));
  tbl.Set(s0, 100);
  tbl.Set(s3, 300);
  EXPECT_TRUE(tbl.Size() == 2);
  const int* v0 = tbl.Find(s0);
  EXPECT_TRUE(v0 != nullptr && *v0 == 100);
  EXPECT_TRUE(tbl.Find(sv::SignalId(1)) == nullptr);

  tbl.Erase(s0);
  EXPECT_TRUE(!tbl.Contains(s0));
  EXPECT_TRUE(tbl.Size() == 1);

  tbl.Clear();
  EXPECT_TRUE(tbl.Empty());
  EXPECT_TRUE(!tbl.Contains(s3));
  tbl.Set(s3, 999);
  EXPECT_TRUE(tbl.Size() == 1);
  const int* v3 = tbl.Find(s3);
  EXPECT_TRUE(v3 != nullptr && *v3 == 999);
}

void TestArenaAndContext() {
  sv::Context ctx(4096);
  struct TrivialNode {
    uint64_t a;
    uint32_t b;
  };
  TrivialNode* n = ctx.GetArena().Alloc<TrivialNode>(TrivialNode{.a = 7, .b = 9});
  EXPECT_TRUE(n->a == 7 && n->b == 9);

  const std::string_view interned = ctx.GetArena().AllocString("clk_i");
  EXPECT_TRUE(interned == "clk_i");
  EXPECT_TRUE(interned.data()[5] == '\0');

  const std::array<uint32_t, 4> vals = {1, 2, 3, 4};
  const auto span = ctx.GetArena().AllocSpan<uint32_t>(vals);
  EXPECT_TRUE(span.size() == 4 && span[3] == 4);

  // Concurrent read-only access to frozen arena & context (exercised under TSan).
  std::thread reader([&]() {
    EXPECT_TRUE(interned == "clk_i");
    EXPECT_TRUE(span[2] == 3);
  });
  reader.join();

  ctx.Diagnostics().EmitError(sv::DiagnosticCode::kParseUnexpectedToken, "unexpected ';'");
  EXPECT_TRUE(ctx.Diagnostics().HasErrors());
  ctx.Reset();
  EXPECT_TRUE(ctx.GetArena().BytesUsed() == 0);
  EXPECT_TRUE(ctx.Diagnostics().Empty());
}

void TestErrorsAndDidYouMean() {
  const auto ok = HelperAssignPropagate();
  EXPECT_TRUE(ok.has_value() && *ok == 50);

  const auto err = HelperTryPropagate();
  EXPECT_TRUE(!err.has_value());
  EXPECT_TRUE(err.error().code == sv::ErrorCode::kCompile);
  EXPECT_TRUE(err.error().CliExitCode() == sv::ExitCode::kCompile);

  const std::array<std::string_view, 3> cands = {"clk_i", "rst_ni", "valid_o"};
  const auto hints = sv::DidYouMean("clk_o", cands, 2);
  EXPECT_TRUE(!hints.empty() && hints[0] == "clk_i");
}

void TestDiagnosticsAndRenderers() {
  sv::DiagnosticFilter filter;
  filter.warnings_as_errors = true;
  filter.AddSuppress("W3001");

  sv::DiagnosticBag bag(filter);
  bag.EmitWarning(sv::DiagnosticCode::kWarnUnusedSignal, "unused wire");
  EXPECT_TRUE(bag.SuppressedCount() == 1);
  EXPECT_TRUE(bag.Empty());

  bag.EmitWarning(sv::DiagnosticCode::kWarnEmptyModule, "empty module",
                  sv::DiagnosticSpan{
                      .file_id = 1,
                      .file_path = "top.sv",
                      .line = 1,
                      .column = 8,
                      .length = 3,
                  });
  EXPECT_TRUE(bag.ErrorCount() == 1);
  EXPECT_TRUE(bag.Diagnostics()[0].promoted_from_warning);

  sv::SourceLookup src{
      .file_path = [](uint32_t) -> std::string_view { return "top.sv"; },
      .line_text = [](uint32_t, uint32_t) -> std::string_view { return "module top; endmodule"; },
  };
  const std::string human = sv::RenderHuman(bag, src, false);
  EXPECT_TRUE(human.find("error[W3003]: empty module [-Werror=empty-module]") != std::string::npos);
  EXPECT_TRUE(human.find("~~^") != std::string::npos);

  const std::string json = sv::RenderJson(bag, src, "sv.diagnostics/1");
  EXPECT_TRUE(json.find("\"schema\":\"sv.diagnostics/1\"") != std::string::npos);
  EXPECT_TRUE(json.find("\"promoted_from_warning\":true") != std::string::npos);

  const std::string sarif = sv::RenderSarif(bag, src, "0.6.2", "svlang");
  EXPECT_TRUE(sarif.find("\"version\":\"2.1.0\"") != std::string::npos);
  EXPECT_TRUE(sarif.find("\"ruleId\":\"W3003\"") != std::string::npos);
}

void TestLogic4() {
  const auto a = sv::Logic4::ParseSvLiteral("8'ha5");
  const auto b = sv::Logic4::ParseSvLiteral("8'h0f");
  EXPECT_TRUE(a.has_value() && b.has_value());
  EXPECT_TRUE(a->FormatCompactSv() == "8'ha5");
  EXPECT_TRUE(a->BitAnd(*b).ToU64() == 0x05u);
  EXPECT_TRUE(a->Add(*b).ToU64() == 0xb4u);

  const std::array<sv::Logic4, 2> drivers = {sv::Logic4::AllZ(4), sv::Logic4::FromU64(4, 0b1010)};
  const sv::Logic4 resolved = sv::Logic4::ResolveTri(drivers, 4, sv::NetKind::kWire);
  EXPECT_TRUE(resolved.ToU64() == 0b1010u);

  const std::array<sv::Logic4, 2> conflict = {sv::Logic4::FromU64(1, 0), sv::Logic4::FromU64(1, 1)};
  EXPECT_TRUE(sv::Logic4::ResolveTri(conflict, 1, sv::NetKind::kWire).HasX());
}

}  // namespace

int main() {
  TestIdsAndSideTable();
  TestArenaAndContext();
  TestErrorsAndDidYouMean();
  TestDiagnosticsAndRenderers();
  TestLogic4();
  if (g_failures != 0) {
    std::fprintf(stderr, "sv_base_test: %d failure(s)\n", g_failures);
    return EXIT_FAILURE;
  }
  std::printf("sv_base_test: ALL PASSED\n");
  return EXIT_SUCCESS;
}
