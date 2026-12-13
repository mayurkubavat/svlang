#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include "sv/base/arena.hpp"
#include "sv/base/cancel.hpp"
#include "sv/base/context.hpp"
#include "sv/base/diag_pragma.hpp"
#include "sv/base/diagnostic.hpp"
#include "sv/base/epoch_arena.hpp"
#include "sv/base/error.hpp"
#include "sv/base/ids.hpp"
#include "sv/base/logic4.hpp"
#include "sv/base/side_table.hpp"
#include "sv/base/work_pool.hpp"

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
  auto* n = ctx.GetArena().Alloc<TrivialNode>(TrivialNode{.a = 7, .b = 9});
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

void TestDiagnosticTaxonomyAndWarningGroups() {
  // Verify clause-indexed IEEE 1800-2023 semantic codes: ID, slug, clause, group, ErrorCode.
  EXPECT_TRUE(sv::DiagnosticCodeId(sv::DiagnosticCode::kElabEnumRangeIllegal) == "E3013");
  EXPECT_TRUE(sv::DiagnosticCodeSlug(sv::DiagnosticCode::kElabEnumRangeIllegal) ==
              "enum-range-illegal");
  EXPECT_TRUE(sv::DiagnosticClause(sv::DiagnosticCode::kElabEnumRangeIllegal) ==
              "IEEE 1800-2023 §6.19");
  EXPECT_TRUE(sv::DiagnosticGroup(sv::DiagnosticCode::kElabEnumRangeIllegal).empty());
  EXPECT_TRUE(sv::DiagnosticCodeToErrorCode(sv::DiagnosticCode::kElabEnumRangeIllegal) ==
              sv::ErrorCode::kElaboration);

  EXPECT_TRUE(sv::DiagnosticCodeId(sv::DiagnosticCode::kElabRefBindingIllegal) == "E3014");
  EXPECT_TRUE(sv::DiagnosticCodeSlug(sv::DiagnosticCode::kElabRefBindingIllegal) ==
              "ref-binding-illegal");
  EXPECT_TRUE(sv::DiagnosticClause(sv::DiagnosticCode::kElabRefBindingIllegal) ==
              "IEEE 1800-2023 §13.5.2");
  EXPECT_TRUE(sv::DiagnosticGroup(sv::DiagnosticCode::kElabRefBindingIllegal).empty());

  EXPECT_TRUE(sv::DiagnosticCodeId(sv::DiagnosticCode::kElabConfigBinding) == "E3015");
  EXPECT_TRUE(sv::DiagnosticCodeSlug(sv::DiagnosticCode::kElabConfigBinding) == "config-binding");
  EXPECT_TRUE(sv::DiagnosticClause(sv::DiagnosticCode::kElabConfigBinding) ==
              "IEEE 1800-2023 §33.4");
  EXPECT_TRUE(sv::DiagnosticGroup(sv::DiagnosticCode::kElabConfigBinding).empty());

  EXPECT_TRUE(sv::DiagnosticCodeId(sv::DiagnosticCode::kElabLrmEditionFeature) == "E3016");
  EXPECT_TRUE(sv::DiagnosticCodeSlug(sv::DiagnosticCode::kElabLrmEditionFeature) ==
              "lrm-edition-feature");
  EXPECT_TRUE(sv::DiagnosticClause(sv::DiagnosticCode::kElabLrmEditionFeature) ==
              "IEEE 1800-2023 §1.4");
  EXPECT_TRUE(sv::DiagnosticGroup(sv::DiagnosticCode::kElabLrmEditionFeature).empty());

  EXPECT_TRUE(sv::DiagnosticCodeId(sv::DiagnosticCode::kWarnWidthTruncation) == "W3504");
  EXPECT_TRUE(sv::DiagnosticCodeSlug(sv::DiagnosticCode::kWarnWidthTruncation) ==
              "width-truncation");
  EXPECT_TRUE(sv::DiagnosticClause(sv::DiagnosticCode::kWarnWidthTruncation) ==
              "IEEE 1800-2023 §10.7");
  EXPECT_TRUE(sv::DiagnosticGroup(sv::DiagnosticCode::kWarnWidthTruncation) == "width");

  EXPECT_TRUE(sv::DiagnosticCodeId(sv::DiagnosticCode::kWarnWidthExtension) == "W3505");
  EXPECT_TRUE(sv::DiagnosticCodeSlug(sv::DiagnosticCode::kWarnWidthExtension) == "width-extension");
  EXPECT_TRUE(sv::DiagnosticClause(sv::DiagnosticCode::kWarnWidthExtension) ==
              "IEEE 1800-2023 §10.7");
  EXPECT_TRUE(sv::DiagnosticGroup(sv::DiagnosticCode::kWarnWidthExtension) == "width");

  EXPECT_TRUE(sv::DiagnosticCodeId(sv::DiagnosticCode::kWarnSignedUnsignedMix) == "W3506");
  EXPECT_TRUE(sv::DiagnosticCodeSlug(sv::DiagnosticCode::kWarnSignedUnsignedMix) ==
              "signed-unsigned-mix");
  EXPECT_TRUE(sv::DiagnosticClause(sv::DiagnosticCode::kWarnSignedUnsignedMix) ==
              "IEEE 1800-2023 §11.8.1");
  EXPECT_TRUE(sv::DiagnosticGroup(sv::DiagnosticCode::kWarnSignedUnsignedMix) == "signedness");

  EXPECT_TRUE(sv::DiagnosticCodeId(sv::DiagnosticCode::kWarnPortWidthMismatch) == "W3507");
  EXPECT_TRUE(sv::DiagnosticCodeSlug(sv::DiagnosticCode::kWarnPortWidthMismatch) ==
              "port-width-mismatch");
  EXPECT_TRUE(sv::DiagnosticClause(sv::DiagnosticCode::kWarnPortWidthMismatch) ==
              "IEEE 1800-2023 §23.3.3.2");
  EXPECT_TRUE(sv::DiagnosticGroup(sv::DiagnosticCode::kWarnPortWidthMismatch) == "width");

  EXPECT_TRUE(sv::DiagnosticCodeId(sv::DiagnosticCode::kWarnShadowedDecl) == "W3508");
  EXPECT_TRUE(sv::DiagnosticCodeSlug(sv::DiagnosticCode::kWarnShadowedDecl) == "shadowed-decl");
  EXPECT_TRUE(sv::DiagnosticClause(sv::DiagnosticCode::kWarnShadowedDecl) ==
              "IEEE 1800-2023 §23.9");
  EXPECT_TRUE(sv::DiagnosticGroup(sv::DiagnosticCode::kWarnShadowedDecl) == "shadow");

  EXPECT_TRUE(sv::DiagnosticCodeId(sv::DiagnosticCode::kWarnDefparamDeprecated) == "W3509");
  EXPECT_TRUE(sv::DiagnosticCodeSlug(sv::DiagnosticCode::kWarnDefparamDeprecated) ==
              "defparam-deprecated");
  EXPECT_TRUE(sv::DiagnosticClause(sv::DiagnosticCode::kWarnDefparamDeprecated) ==
              "IEEE 1800-2023 §23.10.1");
  EXPECT_TRUE(sv::DiagnosticGroup(sv::DiagnosticCode::kWarnDefparamDeprecated) == "deprecated");

  // Existing warning groups and non-empty clauses for lexer/preprocessor/parser/semantic codes.
  EXPECT_TRUE(sv::DiagnosticGroup(sv::DiagnosticCode::kWarnUnusedSignal) == "unused");
  EXPECT_TRUE(sv::DiagnosticGroup(sv::DiagnosticCode::kWarnDuplicatePortConn) == "ports");
  EXPECT_TRUE(!sv::DiagnosticClause(sv::DiagnosticCode::kLexInvalidNumber).empty());
  EXPECT_TRUE(!sv::DiagnosticClause(sv::DiagnosticCode::kPpIncludeNotFound).empty());
  EXPECT_TRUE(!sv::DiagnosticClause(sv::DiagnosticCode::kParseUnexpectedToken).empty());

  // Generic I/O, CLI, runtime, watchdog, internal, and note codes carry empty clause & group.
  EXPECT_TRUE(sv::DiagnosticClause(sv::DiagnosticCode::kIoError).empty());
  EXPECT_TRUE(sv::DiagnosticClause(sv::DiagnosticCode::kCliUsage).empty());
  EXPECT_TRUE(sv::DiagnosticClause(sv::DiagnosticCode::kRuntimeError).empty());
  EXPECT_TRUE(sv::DiagnosticClause(sv::DiagnosticCode::kWatchdogError).empty());
  EXPECT_TRUE(sv::DiagnosticClause(sv::DiagnosticCode::kInternalError).empty());
  EXPECT_TRUE(sv::DiagnosticClause(sv::DiagnosticCode::kNote).empty());
  EXPECT_TRUE(sv::DiagnosticGroup(sv::DiagnosticCode::kIoError).empty());

  // SuppressGroup suppresses all warnings in the group without affecting other groups.
  {
    sv::DiagnosticBag bag;
    bag.SuppressGroup("width");
    bag.EmitWarning(sv::DiagnosticCode::kWarnWidthTruncation, "truncation");
    bag.EmitWarning(sv::DiagnosticCode::kWarnWidthExtension, "extension");
    bag.EmitWarning(sv::DiagnosticCode::kWarnPortWidthMismatch, "port mismatch");
    bag.EmitWarning(sv::DiagnosticCode::kWarnSignedUnsignedMix, "signed mix");
    EXPECT_TRUE(bag.SuppressedCount() == 3u);
    EXPECT_TRUE(bag.WarningCount() == 1u);
    EXPECT_TRUE(bag.ErrorCount() == 0u);
    EXPECT_TRUE(bag.Diagnostics()[0].code == sv::DiagnosticCode::kWarnSignedUnsignedMix);
  }

  // PromoteGroupToError promotes all warnings in the group while leaving others as warnings.
  {
    sv::DiagnosticBag bag;
    bag.PromoteGroupToError("width");
    bag.EmitWarning(sv::DiagnosticCode::kWarnWidthTruncation, "truncation");
    bag.EmitWarning(sv::DiagnosticCode::kWarnPortWidthMismatch, "port mismatch");
    bag.EmitWarning(sv::DiagnosticCode::kWarnShadowedDecl, "shadowed");
    EXPECT_TRUE(bag.ErrorCount() == 2u);
    EXPECT_TRUE(bag.WarningCount() == 1u);
    EXPECT_TRUE(bag.Diagnostics()[0].promoted_from_warning);
    EXPECT_TRUE(bag.Diagnostics()[1].promoted_from_warning);
    EXPECT_TRUE(!bag.Diagnostics()[2].promoted_from_warning);
  }

  // PromoteCodeToError supports both slug and code ID.
  {
    sv::DiagnosticBag bag;
    bag.PromoteCodeToError("port-width-mismatch");
    bag.PromoteCodeToError("W3506");
    bag.EmitWarning(sv::DiagnosticCode::kWarnPortWidthMismatch, "port mismatch");
    bag.EmitWarning(sv::DiagnosticCode::kWarnSignedUnsignedMix, "signed mix");
    bag.EmitWarning(sv::DiagnosticCode::kWarnWidthTruncation, "truncation");
    EXPECT_TRUE(bag.ErrorCount() == 2u);
    EXPECT_TRUE(bag.WarningCount() == 1u);
    EXPECT_TRUE(bag.Diagnostics()[0].severity == sv::DiagnosticSeverity::kError);
    EXPECT_TRUE(bag.Diagnostics()[1].severity == sv::DiagnosticSeverity::kError);
    EXPECT_TRUE(bag.Diagnostics()[2].severity == sv::DiagnosticSeverity::kWarning);
  }

  // ApplyWarningFlag: -Wno-width, -W<slug>, -Werror=<slug|group>, -Wno-all, -Werror, invalid flags.
  {
    sv::DiagnosticBag bag;
    EXPECT_TRUE(bag.ApplyWarningFlag("-Wno-width"));
    EXPECT_TRUE(bag.ApplyWarningFlag("-Wwidth-truncation"));
    EXPECT_TRUE(bag.ApplyWarningFlag("-Werror=port-width-mismatch"));
    EXPECT_TRUE(!bag.ApplyWarningFlag(""));
    EXPECT_TRUE(!bag.ApplyWarningFlag("-O2"));
    EXPECT_TRUE(!bag.ApplyWarningFlag("-W"));
    EXPECT_TRUE(!bag.ApplyWarningFlag("-Wno-"));
    EXPECT_TRUE(!bag.ApplyWarningFlag("-Werror="));
    EXPECT_TRUE(!bag.ApplyWarningFlag("-Wno-not-a-real-warning"));
    EXPECT_TRUE(!bag.ApplyWarningFlag("-Werror=not-a-real-warning"));
    EXPECT_TRUE(!bag.ApplyWarningFlag("-Wnot-a-real-warning"));

    bag.EmitWarning(sv::DiagnosticCode::kWarnWidthExtension, "ext suppressed");
    bag.EmitWarning(sv::DiagnosticCode::kWarnWidthTruncation, "trunc re-enabled");
    bag.EmitWarning(sv::DiagnosticCode::kWarnPortWidthMismatch, "port error");
    EXPECT_TRUE(bag.SuppressedCount() == 1u);
    EXPECT_TRUE(bag.WarningCount() == 1u);
    EXPECT_TRUE(bag.ErrorCount() == 1u);
    EXPECT_TRUE(bag.Diagnostics()[0].code == sv::DiagnosticCode::kWarnWidthTruncation);
    EXPECT_TRUE(bag.Diagnostics()[0].severity == sv::DiagnosticSeverity::kWarning);
    EXPECT_TRUE(bag.Diagnostics()[1].code == sv::DiagnosticCode::kWarnPortWidthMismatch);
    EXPECT_TRUE(bag.Diagnostics()[1].severity == sv::DiagnosticSeverity::kError);
    EXPECT_TRUE(bag.Diagnostics()[1].promoted_from_warning);
  }

  // ApplyWarningFlag: -Wno-all followed by selective -W<group>, and -Werror / -Wno-error=<group>.
  {
    sv::DiagnosticBag bag;
    EXPECT_TRUE(bag.ApplyWarningFlag("-Wno-all"));
    EXPECT_TRUE(bag.ApplyWarningFlag("-Wdeprecated"));
    bag.EmitWarning(sv::DiagnosticCode::kWarnUnusedSignal, "suppressed");
    bag.EmitWarning(sv::DiagnosticCode::kWarnDefparamDeprecated, "enabled");
    EXPECT_TRUE(bag.SuppressedCount() == 1u);
    EXPECT_TRUE(bag.WarningCount() == 1u);
    EXPECT_TRUE(bag.Diagnostics()[0].code == sv::DiagnosticCode::kWarnDefparamDeprecated);

    EXPECT_TRUE(bag.ApplyWarningFlag("-Wall"));
    EXPECT_TRUE(bag.ApplyWarningFlag("-Werror"));
    EXPECT_TRUE(bag.ApplyWarningFlag("-Wno-error=shadow"));
    bag.EmitWarning(sv::DiagnosticCode::kWarnShadowedDecl, "shadow warning");
    bag.EmitWarning(sv::DiagnosticCode::kWarnDuplicatePortConn, "port error");
    EXPECT_TRUE(bag.WarningCount() == 2u);
    EXPECT_TRUE(bag.ErrorCount() == 1u);
    EXPECT_TRUE(bag.Diagnostics().back().code == sv::DiagnosticCode::kWarnDuplicatePortConn);
    EXPECT_TRUE(bag.Diagnostics().back().severity == sv::DiagnosticSeverity::kError);
  }
}

void TestLogic4() {
  const auto a = sv::Logic4::ParseSvLiteral("8'ha5");
  const auto b = sv::Logic4::ParseSvLiteral("8'h0f");
  EXPECT_TRUE(a.has_value() && b.has_value());
  if (!a.has_value() || !b.has_value()) {
    return;
  }
  EXPECT_TRUE(a->FormatCompactSv() == "8'ha5");
  EXPECT_TRUE(a->BitAnd(*b).ToU64() == 0x05u);
  EXPECT_TRUE(a->Add(*b).ToU64() == 0xb4u);

  const std::array<sv::Logic4, 2> drivers = {sv::Logic4::AllZ(4), sv::Logic4::FromU64(4, 0b1010)};
  const sv::Logic4 resolved = sv::Logic4::ResolveTri(drivers, 4, sv::NetKind::kWire);
  EXPECT_TRUE(resolved.ToU64() == 0b1010u);

  const std::array<sv::Logic4, 2> conflict = {sv::Logic4::FromU64(1, 0), sv::Logic4::FromU64(1, 1)};
  EXPECT_TRUE(sv::Logic4::ResolveTri(conflict, 1, sv::NetKind::kWire).HasX());
}

void TestLogic4MixedSignBitwiseExtension() {
  // IEEE 1800-2023 §11.8.2: when a narrow signed operand is paired with a wider unsigned
  // operand in a bitwise op, the combined context is unsigned so the narrow signed operand
  // must zero-extend rather than sign-extend.
  const auto s4_neg1 = sv::Logic4::ParseSvLiteral("4'sb1111");
  const auto u8_ff = sv::Logic4::ParseSvLiteral("8'hff");
  const auto u8_00 = sv::Logic4::ParseSvLiteral("8'h00");
  const auto s8_ff = sv::Logic4::ParseSvLiteral("8'shff");
  const auto s8_00 = sv::Logic4::ParseSvLiteral("8'sh00");
  EXPECT_TRUE(s4_neg1.has_value() && u8_ff.has_value() && u8_00.has_value() && s8_ff.has_value() &&
              s8_00.has_value());
  if (!s4_neg1.has_value() || !u8_ff.has_value() || !u8_00.has_value() || !s8_ff.has_value() ||
      !s8_00.has_value()) {
    return;
  }

  // Mixed signed/unsigned: zero-extend 4'sb1111 to 8'h0f, result unsigned.
  const sv::Logic4 and_lr = s4_neg1->BitAnd(*u8_ff);
  const sv::Logic4 and_rl = u8_ff->BitAnd(*s4_neg1);
  EXPECT_TRUE(and_lr.Width() == 8u && !and_lr.IsSigned() && and_lr.ToU64() == 0x0fu);
  EXPECT_TRUE(and_rl.Width() == 8u && !and_rl.IsSigned() && and_rl.ToU64() == 0x0fu);

  const sv::Logic4 or_lr = s4_neg1->BitOr(*u8_00);
  const sv::Logic4 or_rl = u8_00->BitOr(*s4_neg1);
  EXPECT_TRUE(or_lr.Width() == 8u && !or_lr.IsSigned() && or_lr.ToU64() == 0x0fu);
  EXPECT_TRUE(or_rl.Width() == 8u && !or_rl.IsSigned() && or_rl.ToU64() == 0x0fu);

  const sv::Logic4 xor_lr = s4_neg1->BitXor(*u8_00);
  const sv::Logic4 xor_rl = u8_00->BitXor(*s4_neg1);
  EXPECT_TRUE(xor_lr.Width() == 8u && !xor_lr.IsSigned() && xor_lr.ToU64() == 0x0fu);
  EXPECT_TRUE(xor_rl.Width() == 8u && !xor_rl.IsSigned() && xor_rl.ToU64() == 0x0fu);

  // Both signed: sign-extend 4'sb1111 to 8'hff, result signed.
  const sv::Logic4 s_and = s4_neg1->BitAnd(*s8_ff);
  const sv::Logic4 s_or = s4_neg1->BitOr(*s8_00);
  const sv::Logic4 s_xor = s4_neg1->BitXor(*s8_00);
  EXPECT_TRUE(s_and.Width() == 8u && s_and.IsSigned() && s_and.ToU64() == 0xffu);
  EXPECT_TRUE(s_or.Width() == 8u && s_or.IsSigned() && s_or.ToU64() == 0xffu);
  EXPECT_TRUE(s_xor.Width() == 8u && s_xor.IsSigned() && s_xor.ToU64() == 0xffu);
}

void TestWorkPoolInlineSingleThread() {
  EXPECT_TRUE(sv::WorkPool::DefaultWorkerCount() >= 1u);

  sv::WorkPool pool(1u);
  EXPECT_TRUE(pool.WorkerCount() == 1u);

  // Empty and single-item edge cases.
  const sv::Status empty_st = pool.ParallelFor(0u, nullptr, [](size_t) {});
  EXPECT_TRUE(empty_st.has_value());
  const auto empty_map = pool.ParallelMap<int>(
      0u, nullptr, [](size_t i) -> sv::Result<int> { return static_cast<int>(i); });
  EXPECT_TRUE(empty_map.has_value() && empty_map->empty());

  const std::thread::id caller_tid = std::this_thread::get_id();
  std::vector<size_t> order;
  order.reserve(32u);
  const sv::Status st = pool.ParallelFor(32u, nullptr, [&](size_t i) {
    EXPECT_TRUE(std::this_thread::get_id() == caller_tid);
    order.push_back(i);
  });
  EXPECT_TRUE(st.has_value());
  EXPECT_TRUE(order.size() == 32u);
  for (size_t i = 0u; i < 32u; ++i) {
    EXPECT_TRUE(order[i] == i);
  }

  // Move-only, non-default-constructible return type in ParallelMap.
  struct NonDefaultMoveOnly {
    explicit NonDefaultMoveOnly(size_t v) : value(v) {}
    NonDefaultMoveOnly(const NonDefaultMoveOnly&) = delete;
    NonDefaultMoveOnly& operator=(const NonDefaultMoveOnly&) = delete;
    NonDefaultMoveOnly(NonDefaultMoveOnly&&) noexcept = default;
    NonDefaultMoveOnly& operator=(NonDefaultMoveOnly&&) noexcept = default;
    size_t value;
  };
  const auto mapped = pool.ParallelMap<NonDefaultMoveOnly>(
      16u, nullptr,
      [](size_t i) -> sv::Result<NonDefaultMoveOnly> { return NonDefaultMoveOnly(i * 3u + 1u); });
  EXPECT_TRUE(mapped.has_value() && mapped->size() == 16u);
  for (size_t i = 0u; i < 16u; ++i) {
    EXPECT_TRUE((*mapped)[i].value == i * 3u + 1u);
  }
}

void TestWorkPoolMultiThreadOrdering() {
  sv::WorkPool pool(4u);
  EXPECT_TRUE(pool.WorkerCount() == 4u);

  constexpr size_t kForCount = 4096u;
  std::vector<uint32_t> hits(kForCount, 0u);
  const sv::Status for_st = pool.ParallelFor(kForCount, nullptr, [&](size_t i) { hits[i] += 1u; });
  EXPECT_TRUE(for_st.has_value());
  for (size_t i = 0u; i < kForCount; ++i) {
    EXPECT_TRUE(hits[i] == 1u);
  }

  // Deterministic index order for ParallelMap (both Result<T> and direct T).
  constexpr size_t kMapCount = 2048u;
  const auto mapped_res = pool.ParallelMap<std::string>(
      kMapCount, nullptr,
      [](size_t i) -> sv::Result<std::string> { return "item_" + std::to_string(i); });
  EXPECT_TRUE(mapped_res.has_value() && mapped_res->size() == kMapCount);
  for (size_t i = 0u; i < kMapCount; ++i) {
    EXPECT_TRUE((*mapped_res)[i] == "item_" + std::to_string(i));
  }

  const auto mapped_direct = pool.ParallelMap<uint64_t>(
      kMapCount, nullptr, [](size_t i) -> uint64_t { return static_cast<uint64_t>(i) * 7u + 5u; });
  EXPECT_TRUE(mapped_direct.has_value() && mapped_direct->size() == kMapCount);
  for (size_t i = 0u; i < kMapCount; ++i) {
    EXPECT_TRUE((*mapped_direct)[i] == static_cast<uint64_t>(i) * 7u + 5u);
  }

  // Concurrent external callers sharing the same WorkPool (exercised under TSan).
  std::vector<std::thread> callers;
  callers.reserve(4u);
  std::atomic<uint32_t> caller_ok{0u};
  for (uint32_t c = 0u; c < 4u; ++c) {
    callers.emplace_back([&pool, &caller_ok, c]() {
      const auto res = pool.ParallelMap<uint64_t>(256u, nullptr, [c](size_t i) -> uint64_t {
        return static_cast<uint64_t>(c) * 1000u + static_cast<uint64_t>(i);
      });
      bool ok = res.has_value() && res->size() == 256u;
      if (ok) {
        for (size_t i = 0u; i < 256u; ++i) {
          if ((*res)[i] != static_cast<uint64_t>(c) * 1000u + static_cast<uint64_t>(i)) {
            ok = false;
            break;
          }
        }
      }
      if (ok) {
        caller_ok.fetch_add(1u, std::memory_order_relaxed);
      }
    });
  }
  for (auto& t : callers) {
    t.join();
  }
  EXPECT_TRUE(caller_ok.load(std::memory_order_acquire) == 4u);
}

void TestWorkPoolCancellationUnwind() {
  sv::WorkPool pool(4u);

  // Pre-cancelled token executes zero items.
  {
    sv::CancellationSource src;
    src.Cancel(sv::CancelReason::kPendingWrite);
    const sv::CancellationToken tok = src.Token();
    std::atomic<size_t> ran{0u};
    const sv::Status st =
        pool.ParallelFor(512u, &tok, [&](size_t) { ran.fetch_add(1u, std::memory_order_relaxed); });
    EXPECT_TRUE(!st.has_value());
    EXPECT_TRUE(st.error().code == sv::ErrorCode::kCancelled);
    EXPECT_TRUE(ran.load(std::memory_order_acquire) == 0u);

    const auto map_res = pool.ParallelMap<int>(512u, &tok, [&](size_t i) -> sv::Result<int> {
      ran.fetch_add(1u, std::memory_order_relaxed);
      return static_cast<int>(i);
    });
    EXPECT_TRUE(!map_res.has_value());
    EXPECT_TRUE(map_res.error().code == sv::ErrorCode::kCancelled);
    EXPECT_TRUE(ran.load(std::memory_order_acquire) == 0u);
  }

  // Mid-flight cooperative cancellation unwind in ParallelFor.
  {
    sv::CancellationSource src;
    const sv::CancellationToken tok = src.Token();
    std::atomic<size_t> completed{0u};
    constexpr size_t kTotal = 20000u;
    const sv::Status st = pool.ParallelFor(kTotal, &tok, [&](size_t) {
      const size_t n = completed.fetch_add(1u, std::memory_order_relaxed) + 1u;
      if (n == 64u) {
        src.Cancel(sv::CancelReason::kUserRequested);
      }
    });
    EXPECT_TRUE(!st.has_value());
    EXPECT_TRUE(st.error().code == sv::ErrorCode::kCancelled);
    EXPECT_TRUE(completed.load(std::memory_order_acquire) < kTotal);
  }

  // Mid-flight cooperative cancellation unwind in ParallelMap.
  {
    sv::CancellationSource src;
    const sv::CancellationToken tok = src.Token();
    std::atomic<size_t> completed{0u};
    constexpr size_t kTotal = 20000u;
    const auto res = pool.ParallelMap<size_t>(kTotal, &tok, [&](size_t i) -> sv::Result<size_t> {
      const size_t n = completed.fetch_add(1u, std::memory_order_relaxed) + 1u;
      if (n == 64u) {
        src.Cancel(sv::CancelReason::kBudgetExceeded);
      }
      return i;
    });
    EXPECT_TRUE(!res.has_value());
    EXPECT_TRUE(res.error().code == sv::ErrorCode::kCancelled);
    EXPECT_TRUE(completed.load(std::memory_order_acquire) < kTotal);
  }
}

void TestWorkPoolFirstErrorDeterminism() {
  sv::WorkPool pool(4u);

  // Lower failing index (17) performs slightly more work than higher failing indices
  // (42, 103, 512) to stress out-of-order completion; result must always be index 17.
  for (int iter = 0; iter < 20; ++iter) {
    const auto map_res =
        pool.ParallelMap<size_t>(1024u, nullptr, [](size_t i) -> sv::Result<size_t> {
          if (i == 17u) {
            std::this_thread::yield();
            return std::unexpected(sv::Error::Make(sv::ErrorCode::kCompile, "error at 17"));
          }
          if (i == 42u || i == 103u || i == 512u) {
            return std::unexpected(
                sv::Error::Make(sv::ErrorCode::kCompile, "error at " + std::to_string(i)));
          }
          return i * 2u;
        });
    EXPECT_TRUE(!map_res.has_value());
    EXPECT_TRUE(map_res.error().code == sv::ErrorCode::kCompile);
    EXPECT_TRUE(map_res.error().message == "error at 17");
  }

  // Status-returning ParallelFor also returns the lowest-index error deterministically.
  for (int iter = 0; iter < 10; ++iter) {
    const sv::Status st = pool.ParallelFor(512u, nullptr, [](size_t i) -> sv::Status {
      if (i == 9u) {
        std::this_thread::yield();
        return std::unexpected(sv::Error::Make(sv::ErrorCode::kElaboration, "fail 9"));
      }
      if (i == 33u || i == 200u) {
        return std::unexpected(
            sv::Error::Make(sv::ErrorCode::kElaboration, "fail " + std::to_string(i)));
      }
      return sv::OkStatus();
    });
    EXPECT_TRUE(!st.has_value());
    EXPECT_TRUE(st.error().code == sv::ErrorCode::kElaboration);
    EXPECT_TRUE(st.error().message == "fail 9");
  }
}

void TestWorkPoolReentrantDeadlockFreedom() {
  sv::WorkPool pool(4u);

  constexpr size_t kOuter = 16u;
  constexpr size_t kInner = 16u;
  std::vector<uint64_t> matrix(kOuter * kInner, 0u);

  // Nested ParallelFor inside ParallelFor (including 3rd-level ParallelMap) must never deadlock.
  std::atomic<uint32_t> inner_failures{0u};
  const sv::Status outer_st = pool.ParallelFor(kOuter, nullptr, [&](size_t r) {
    const sv::Status inner_st = pool.ParallelFor(kInner, nullptr, [&](size_t c) {
      const auto sub = pool.ParallelMap<uint64_t>(4u, nullptr, [&](size_t k) -> uint64_t {
        return static_cast<uint64_t>(r) * 100u + static_cast<uint64_t>(c) +
               static_cast<uint64_t>(k);
      });
      if (!sub.has_value()) {
        inner_failures.fetch_add(1u, std::memory_order_relaxed);
        return;
      }
      uint64_t sum = 0u;
      for (uint64_t v : *sub) {
        sum += v;
      }
      matrix[r * kInner + c] = sum;
    });
    if (!inner_st.has_value()) {
      inner_failures.fetch_add(1u, std::memory_order_relaxed);
    }
  });
  EXPECT_TRUE(outer_st.has_value());
  EXPECT_TRUE(inner_failures.load(std::memory_order_acquire) == 0u);

  for (size_t r = 0u; r < kOuter; ++r) {
    for (size_t c = 0u; c < kInner; ++c) {
      const uint64_t expected = 4u * static_cast<uint64_t>(r * 100u + c) + 6u;
      EXPECT_TRUE(matrix[r * kInner + c] == expected);
    }
  }
}

void TestScopedDiagPragma() {
  // Verify SV_DIAG_PUSH/IGNORE/POP compiles cleanly under strict -Werror
  // while keeping project-wide warning enforcement intact outside the scope.
  int signed_val = 42;
  SV_DIAG_PUSH()
  SV_DIAG_IGNORE_CLANG("-Wsign-conversion")
  SV_DIAG_IGNORE_GCC("-Wsign-conversion")
  SV_DIAG_IGNORE_MSVC(4365)
  const uint32_t narrowed = signed_val;
  SV_DIAG_POP()
  EXPECT_TRUE(narrowed == 42u);
}

}  // namespace

int main() {
  TestIdsAndSideTable();
  TestArenaAndContext();
  TestErrorsAndDidYouMean();
  TestDiagnosticsAndRenderers();
  TestDiagnosticTaxonomyAndWarningGroups();
  TestLogic4();
  TestLogic4MixedSignBitwiseExtension();
  TestWorkPoolInlineSingleThread();
  TestWorkPoolMultiThreadOrdering();
  TestWorkPoolCancellationUnwind();
  TestWorkPoolFirstErrorDeterminism();
  TestWorkPoolReentrantDeadlockFreedom();
  TestScopedDiagPragma();
  if (g_failures != 0) {
    std::fprintf(stderr, "sv_base_test: %d failure(s)\n", g_failures);
    return EXIT_FAILURE;
  }
  std::printf("sv_base_test: ALL PASSED\n");
  return EXIT_SUCCESS;
}
