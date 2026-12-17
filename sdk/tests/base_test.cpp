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

void TestLogic4XPropAndEdgePrimitives() {
  // 1. Exhaustive 16-entry truth table for Logic4::TMerge (0/0->0, 1/1->1, else canonical X).
  constexpr std::array<sv::Bit4, 4> kBits = {sv::Bit4::kZero, sv::Bit4::kOne, sv::Bit4::kX,
                                             sv::Bit4::kZ};
  for (sv::Bit4 a : kBits) {
    for (sv::Bit4 b : kBits) {
      sv::Logic4 la(1u, false);
      sv::Logic4 lb(1u, false);
      la.SetBit(0u, a);
      lb.SetBit(0u, b);
      const sv::Logic4 m = sv::Logic4::TMerge(la, lb);
      EXPECT_TRUE(m.Width() == 1u && !m.IsSigned());
      if (a == sv::Bit4::kZero && b == sv::Bit4::kZero) {
        EXPECT_TRUE(m.Bit(0u) == sv::Bit4::kZero);
      } else if (a == sv::Bit4::kOne && b == sv::Bit4::kOne) {
        EXPECT_TRUE(m.Bit(0u) == sv::Bit4::kOne);
      } else {
        EXPECT_TRUE(m.Bit(0u) == sv::Bit4::kX && m.HasX() && !m.HasZ());
      }
    }
  }

  // TMerge width resizing and combined signedness (`lhs.IsSigned() && rhs.IsSigned()`).
  {
    // Both signed: 4'sb1101 (-3) sign-extends to 8'b1111_1101; merged with 8'sb1111_0101 ->
    // 8'b1111_x101.
    const auto a = sv::Logic4::ParseSvLiteral("4'sb1101");
    const auto b = sv::Logic4::ParseSvLiteral("8'sb11110101");
    EXPECT_TRUE(a.has_value() && b.has_value());
    if (a.has_value() && b.has_value()) {
      const sv::Logic4 m = sv::Logic4::TMerge(*a, *b);
      EXPECT_TRUE(m.Width() == 8u && m.IsSigned());
      EXPECT_TRUE(m.UnknownBitCount() == 1u);
      EXPECT_TRUE(m.Bit(3u) == sv::Bit4::kX);
      EXPECT_TRUE(m.Bit(7u) == sv::Bit4::kOne && m.Bit(4u) == sv::Bit4::kOne);
      EXPECT_TRUE(m.Bit(2u) == sv::Bit4::kOne && m.Bit(1u) == sv::Bit4::kZero &&
                  m.Bit(0u) == sv::Bit4::kOne);
    }

    // Mixed signed/unsigned: result is unsigned, so narrow signed 4'sb1101 zero-extends to
    // 8'b0000_1101.
    const auto c = sv::Logic4::ParseSvLiteral("8'b00001101");
    EXPECT_TRUE(a.has_value() && c.has_value());
    if (a.has_value() && c.has_value()) {
      const sv::Logic4 m = sv::Logic4::TMerge(*a, *c);
      EXPECT_TRUE(m.Width() == 8u && !m.IsSigned());
      EXPECT_TRUE(m.IsKnown() && m.ToU64() == 0x0du);
    }

    // Multi-word (>128 bits, heap-backed) TMerge.
    sv::Logic4 wide_a = sv::Logic4::Zero(160u, false);
    sv::Logic4 wide_b = sv::Logic4::Zero(160u, false);
    wide_a.SetBit(159u, sv::Bit4::kOne);
    wide_b.SetBit(159u, sv::Bit4::kOne);
    wide_a.SetBit(130u, sv::Bit4::kZ);
    wide_b.SetBit(130u, sv::Bit4::kZ);
    wide_a.SetBit(65u, sv::Bit4::kOne);
    wide_b.SetBit(65u, sv::Bit4::kZero);
    const sv::Logic4 wide_m = sv::Logic4::TMerge(wide_a, wide_b);
    EXPECT_TRUE(wide_m.Width() == 160u);
    EXPECT_TRUE(wide_m.Bit(159u) == sv::Bit4::kOne);
    EXPECT_TRUE(wide_m.Bit(130u) == sv::Bit4::kX);
    EXPECT_TRUE(wide_m.Bit(65u) == sv::Bit4::kX);
    EXPECT_TRUE(wide_m.UnknownBitCount() == 2u);
  }

  // 2. UnknownBitCount across inline and multi-word widths.
  {
    EXPECT_TRUE(sv::Logic4::Zero(1u).UnknownBitCount() == 0u);
    EXPECT_TRUE(sv::Logic4::AllX(1u).UnknownBitCount() == 1u);
    EXPECT_TRUE(sv::Logic4::AllZ(5u).UnknownBitCount() == 5u);
    EXPECT_TRUE(sv::Logic4::AllX(33u).UnknownBitCount() == 33u);
    EXPECT_TRUE(sv::Logic4::AllZ(130u).UnknownBitCount() == 130u);
    const auto mixed = sv::Logic4::ParseSvLiteral("8'b10xz_01x0");
    EXPECT_TRUE(mixed.has_value() && mixed->UnknownBitCount() == 3u);
  }

  // 3. MatchesKnownBits: known match/mismatch, wildcard X/Z, signed vs unsigned extension (>64b).
  {
    const auto pat = sv::Logic4::ParseSvLiteral("8'b1x0z_01x1");
    EXPECT_TRUE(pat.has_value());
    if (pat.has_value()) {
      // Known bits: b7=1, b5=0, b3=0, b2=1, b0=1 -> 0b1?0?_01?1
      EXPECT_TRUE(pat->MatchesKnownBits(0b1000'0101));
      EXPECT_TRUE(pat->MatchesKnownBits(0b1101'0111));
      EXPECT_TRUE(!pat->MatchesKnownBits(0b0000'0101));  // b7 differs
      EXPECT_TRUE(!pat->MatchesKnownBits(0b1010'0101));  // b5 differs
      EXPECT_TRUE(!pat->MatchesKnownBits(0b1000'0100));  // b0 differs
    }

    // All-X matches any int64_t.
    EXPECT_TRUE(sv::Logic4::AllX(12u, false).MatchesKnownBits(0));
    EXPECT_TRUE(sv::Logic4::AllX(12u, true).MatchesKnownBits(-1));

    // Signed 100-bit vector: negative int64_t sign-extends 1s into bits 64..99.
    sv::Logic4 s100 = sv::Logic4::FromI64(100u, -5, true);
    s100.SetBit(2u, sv::Bit4::kX);
    s100.SetBit(90u, sv::Bit4::kZ);
    EXPECT_TRUE(s100.MatchesKnownBits(-5));
    EXPECT_TRUE(s100.MatchesKnownBits(-1));  // bit 2 is X, bits 0..1=1, bit 3..99=1
    EXPECT_TRUE(!s100.MatchesKnownBits(5));  // upper bits are 1 vs 0

    // Unsigned 100-bit vector: negative int64_t zero-extends 0s into bits 64..99.
    sv::Logic4 u100 = sv::Logic4::FromU64(100u, ~uint64_t{0}, false);
    EXPECT_TRUE(u100.MatchesKnownBits(-1));
    u100.SetBit(70u, sv::Bit4::kOne);
    EXPECT_TRUE(!u100.MatchesKnownBits(-1));
    u100.SetBit(70u, sv::Bit4::kX);
    EXPECT_TRUE(u100.MatchesKnownBits(-1));
  }

  // 4. MatchesEdge & IsAmbiguousEdge (IEEE 1800-2023 §9.4.2 Table 9-2, constexpr verified).
  static_assert(sv::MatchesEdge(sv::EdgeKind::kPosedge, sv::Bit4::kZero, sv::Bit4::kOne));
  static_assert(sv::MatchesEdge(sv::EdgeKind::kPosedge, sv::Bit4::kZero, sv::Bit4::kX));
  static_assert(sv::MatchesEdge(sv::EdgeKind::kPosedge, sv::Bit4::kZero, sv::Bit4::kZ));
  static_assert(sv::MatchesEdge(sv::EdgeKind::kPosedge, sv::Bit4::kX, sv::Bit4::kOne));
  static_assert(sv::MatchesEdge(sv::EdgeKind::kPosedge, sv::Bit4::kZ, sv::Bit4::kOne));
  static_assert(!sv::MatchesEdge(sv::EdgeKind::kPosedge, sv::Bit4::kX, sv::Bit4::kZ));
  static_assert(!sv::MatchesEdge(sv::EdgeKind::kPosedge, sv::Bit4::kZ, sv::Bit4::kX));
  static_assert(!sv::MatchesEdge(sv::EdgeKind::kPosedge, sv::Bit4::kOne, sv::Bit4::kZero));

  static_assert(sv::MatchesEdge(sv::EdgeKind::kNegedge, sv::Bit4::kOne, sv::Bit4::kZero));
  static_assert(sv::MatchesEdge(sv::EdgeKind::kNegedge, sv::Bit4::kOne, sv::Bit4::kX));
  static_assert(sv::MatchesEdge(sv::EdgeKind::kNegedge, sv::Bit4::kOne, sv::Bit4::kZ));
  static_assert(sv::MatchesEdge(sv::EdgeKind::kNegedge, sv::Bit4::kX, sv::Bit4::kZero));
  static_assert(sv::MatchesEdge(sv::EdgeKind::kNegedge, sv::Bit4::kZ, sv::Bit4::kZero));
  static_assert(!sv::MatchesEdge(sv::EdgeKind::kNegedge, sv::Bit4::kX, sv::Bit4::kZ));
  static_assert(!sv::MatchesEdge(sv::EdgeKind::kNegedge, sv::Bit4::kZ, sv::Bit4::kX));

  // kEdge must NOT fire on X->Z or Z->X!
  static_assert(!sv::MatchesEdge(sv::EdgeKind::kEdge, sv::Bit4::kX, sv::Bit4::kZ));
  static_assert(!sv::MatchesEdge(sv::EdgeKind::kEdge, sv::Bit4::kZ, sv::Bit4::kX));
  static_assert(sv::MatchesEdge(sv::EdgeKind::kEdge, sv::Bit4::kZero, sv::Bit4::kOne));
  static_assert(sv::MatchesEdge(sv::EdgeKind::kEdge, sv::Bit4::kOne, sv::Bit4::kZero));

  // IsAmbiguousEdge checks.
  static_assert(!sv::IsAmbiguousEdge(sv::EdgeKind::kPosedge, sv::Bit4::kZero, sv::Bit4::kOne));
  static_assert(sv::IsAmbiguousEdge(sv::EdgeKind::kPosedge, sv::Bit4::kZero, sv::Bit4::kX));
  static_assert(sv::IsAmbiguousEdge(sv::EdgeKind::kPosedge, sv::Bit4::kZ, sv::Bit4::kOne));
  static_assert(!sv::IsAmbiguousEdge(sv::EdgeKind::kPosedge, sv::Bit4::kX, sv::Bit4::kZ));
  static_assert(!sv::IsAmbiguousEdge(sv::EdgeKind::kNegedge, sv::Bit4::kOne, sv::Bit4::kZero));
  static_assert(sv::IsAmbiguousEdge(sv::EdgeKind::kNegedge, sv::Bit4::kOne, sv::Bit4::kZ));
  static_assert(sv::IsAmbiguousEdge(sv::EdgeKind::kNegedge, sv::Bit4::kX, sv::Bit4::kZero));
  static_assert(!sv::IsAmbiguousEdge(sv::EdgeKind::kEdge, sv::Bit4::kX, sv::Bit4::kZ));
  static_assert(!sv::IsAmbiguousEdge(sv::EdgeKind::kEdge, sv::Bit4::kZ, sv::Bit4::kX));

  for (sv::Bit4 old_b : kBits) {
    for (sv::Bit4 new_b : kBits) {
      const bool pos = sv::MatchesEdge(sv::EdgeKind::kPosedge, old_b, new_b);
      const bool neg = sv::MatchesEdge(sv::EdgeKind::kNegedge, old_b, new_b);
      const bool edg = sv::MatchesEdge(sv::EdgeKind::kEdge, old_b, new_b);
      const bool lvl = sv::MatchesEdge(sv::EdgeKind::kLevel, old_b, new_b);
      EXPECT_TRUE(edg == (pos || neg));
      EXPECT_TRUE(lvl == (old_b != new_b));
      const bool any_xz = (old_b == sv::Bit4::kX || old_b == sv::Bit4::kZ ||
                           new_b == sv::Bit4::kX || new_b == sv::Bit4::kZ);
      EXPECT_TRUE(sv::IsAmbiguousEdge(sv::EdgeKind::kPosedge, old_b, new_b) == (pos && any_xz));
      EXPECT_TRUE(sv::IsAmbiguousEdge(sv::EdgeKind::kNegedge, old_b, new_b) == (neg && any_xz));
      EXPECT_TRUE(sv::IsAmbiguousEdge(sv::EdgeKind::kEdge, old_b, new_b) == (edg && any_xz));
      EXPECT_TRUE(sv::IsAmbiguousEdge(sv::EdgeKind::kLevel, old_b, new_b) == (lvl && any_xz));
    }
  }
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
  TestLogic4XPropAndEdgePrimitives();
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
