#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>

#include "sv/base/diagnostic.hpp"
#include "sv/base/error.hpp"
#include "sv/base/waiver.hpp"

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
  if (!cond) {
    std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
    ++g_failures;
  }
}

#define EXPECT_TRUE(expr) Check(static_cast<bool>(expr), #expr, __LINE__)

void TestWaivabilityTaxonomyAndW3023() {
  const auto all_codes = sv::AllDiagnosticCodes();
  EXPECT_TRUE(all_codes.size() == 57u);

  size_t hard_count = 0;
  size_t relax_count = 0;
  size_t strict_warn_count = 0;
  size_t warn_count = 0;
  size_t note_count = 0;
  for (sv::DiagnosticCode c : all_codes) {
    const auto w = sv::DiagnosticCodeWaivability(c);
    switch (w) {
      case sv::DiagnosticWaivability::kHardError:
        ++hard_count;
        break;
      case sv::DiagnosticWaivability::kRelaxableError:
        ++relax_count;
        break;
      case sv::DiagnosticWaivability::kStrictIeeeWarning:
        ++strict_warn_count;
        break;
      case sv::DiagnosticWaivability::kWarning:
        ++warn_count;
        break;
      case sv::DiagnosticWaivability::kNote:
        ++note_count;
        break;
    }
  }
  EXPECT_TRUE(relax_count == 3u);
  EXPECT_TRUE(strict_warn_count == 1u);
  EXPECT_TRUE(warn_count == 10u);
  EXPECT_TRUE(note_count == 1u);
  EXPECT_TRUE(hard_count == 42u);

  EXPECT_TRUE(sv::DiagnosticWaivabilityName(sv::DiagnosticWaivability::kHardError) == "hard-error");
  EXPECT_TRUE(sv::DiagnosticWaivabilityName(sv::DiagnosticWaivability::kRelaxableError) ==
              "relaxable-error");
  EXPECT_TRUE(sv::DiagnosticWaivabilityName(sv::DiagnosticWaivability::kStrictIeeeWarning) ==
              "strict-ieee-warning");
  EXPECT_TRUE(sv::DiagnosticWaivabilityName(sv::DiagnosticWaivability::kWarning) == "warning");
  EXPECT_TRUE(sv::DiagnosticWaivabilityName(sv::DiagnosticWaivability::kNote) == "note");

  // Exact relaxable-error set.
  EXPECT_TRUE(sv::DiagnosticCodeWaivability(sv::DiagnosticCode::kElabDefaultNettypeNone) ==
              sv::DiagnosticWaivability::kRelaxableError);
  EXPECT_TRUE(sv::DiagnosticCodeWaivability(sv::DiagnosticCode::kElabAccessViolation) ==
              sv::DiagnosticWaivability::kRelaxableError);
  EXPECT_TRUE(sv::DiagnosticCodeWaivability(sv::DiagnosticCode::kElabRestrictedTypeParam) ==
              sv::DiagnosticWaivability::kRelaxableError);

  // Strict-IEEE warning tier.
  EXPECT_TRUE(sv::DiagnosticCodeWaivability(sv::DiagnosticCode::kElabBindUnmatchedWildcard) ==
              sv::DiagnosticWaivability::kStrictIeeeWarning);

  // Sample hard errors.
  EXPECT_TRUE(sv::DiagnosticCodeWaivability(sv::DiagnosticCode::kParseUnexpectedToken) ==
              sv::DiagnosticWaivability::kHardError);
  EXPECT_TRUE(sv::DiagnosticCodeWaivability(sv::DiagnosticCode::kElabInterfaceClassConformance) ==
              sv::DiagnosticWaivability::kHardError);
  EXPECT_TRUE(sv::DiagnosticCodeWaivability(sv::DiagnosticCode::kElabSeverityTask) ==
              sv::DiagnosticWaivability::kHardError);
  EXPECT_TRUE(sv::DiagnosticCodeWaivability(sv::DiagnosticCode::kIoError) ==
              sv::DiagnosticWaivability::kHardError);

  // W3023 full metadata.
  EXPECT_TRUE(sv::DiagnosticCodeId(sv::DiagnosticCode::kElabBindUnmatchedWildcard) == "W3023");
  EXPECT_TRUE(sv::DiagnosticCodeSlug(sv::DiagnosticCode::kElabBindUnmatchedWildcard) ==
              "bind-unmatched-wildcard");
  EXPECT_TRUE(sv::DiagnosticClause(sv::DiagnosticCode::kElabBindUnmatchedWildcard) ==
              "IEEE 1800-2023 §23.3.2.4");
  EXPECT_TRUE(sv::DiagnosticGroup(sv::DiagnosticCode::kElabBindUnmatchedWildcard) == "ports");
  EXPECT_TRUE(sv::DiagnosticCodeToErrorCode(sv::DiagnosticCode::kElabBindUnmatchedWildcard) ==
              sv::ErrorCode::kElaboration);

  // Target classification helpers.
  EXPECT_TRUE(sv::IsKnownDiagnosticTarget("W3023"));
  EXPECT_TRUE(!sv::IsKnownDiagnosticTarget("E3023"));
  EXPECT_TRUE(sv::IsKnownDiagnosticTarget("bind-unmatched-wildcard"));
  EXPECT_TRUE(sv::IsKnownDiagnosticTarget("ports"));
  EXPECT_TRUE(!sv::IsKnownDiagnosticTarget("bind"));
  EXPECT_TRUE(sv::IsKnownDiagnosticTarget("all"));
  EXPECT_TRUE(!sv::IsKnownDiagnosticTarget("nonexistent-target"));

  EXPECT_TRUE(!sv::TargetMatchesAnyRelaxableError("W3023"));
  EXPECT_TRUE(!sv::TargetMatchesAnyRelaxableError("bind-unmatched-wildcard"));
  EXPECT_TRUE(!sv::TargetMatchesAnyRelaxableError("ports"));
  EXPECT_TRUE(sv::TargetMatchesAnyRelaxableError("E3018"));
  EXPECT_TRUE(sv::TargetMatchesAnyRelaxableError("default-nettype-none"));
  EXPECT_TRUE(sv::TargetMatchesAnyRelaxableError("E3020"));
  EXPECT_TRUE(sv::TargetMatchesAnyRelaxableError("access-violation"));
  EXPECT_TRUE(sv::TargetMatchesAnyRelaxableError("E3021"));
  EXPECT_TRUE(sv::TargetMatchesAnyRelaxableError("restricted-type-param"));
  EXPECT_TRUE(sv::TargetMatchesAnyRelaxableError("all"));
  EXPECT_TRUE(!sv::TargetMatchesAnyRelaxableError("E2001"));
  EXPECT_TRUE(!sv::TargetMatchesAnyRelaxableError("width"));

  EXPECT_TRUE(sv::TargetMatchesOnlyHardError("E2001"));
  EXPECT_TRUE(sv::TargetMatchesOnlyHardError("unexpected-token"));
  EXPECT_TRUE(!sv::TargetMatchesOnlyHardError("W3023"));
  EXPECT_TRUE(!sv::TargetMatchesOnlyHardError("E3018"));
  EXPECT_TRUE(!sv::TargetMatchesOnlyHardError("ports"));
  EXPECT_TRUE(!sv::TargetMatchesOnlyHardError("width"));
  EXPECT_TRUE(!sv::TargetMatchesOnlyHardError("all"));
  EXPECT_TRUE(!sv::TargetMatchesOnlyHardError("nonexistent-target"));
}

void TestStrictIeeeWarningW3023Matrix() {
  // 1. Default W3023 is emitted as warning (whether via EmitWarning or EmitError).
  {
    sv::DiagnosticBag bag;
    bag.EmitWarning(sv::DiagnosticCode::kElabBindUnmatchedWildcard, "unmatched port 'clk'");
    bag.EmitError(sv::DiagnosticCode::kElabBindUnmatchedWildcard, "unmatched port 'rst'");
    EXPECT_TRUE(bag.ErrorCount() == 0u);
    EXPECT_TRUE(bag.WarningCount() == 2u);
    EXPECT_TRUE(bag.Diagnostics()[0].severity == sv::DiagnosticSeverity::kWarning);
    EXPECT_TRUE(bag.Diagnostics()[1].severity == sv::DiagnosticSeverity::kWarning);
    EXPECT_TRUE(!bag.Diagnostics()[0].promoted_from_warning);
    EXPECT_TRUE(!bag.Diagnostics()[0].demoted_from_error);
    EXPECT_TRUE(!bag.Diagnostics()[1].promoted_from_warning);
    EXPECT_TRUE(!bag.Diagnostics()[1].demoted_from_error);
    const std::string human = sv::RenderHuman(bag);
    EXPECT_TRUE(human.find("warning[W3023]: unmatched port 'clk' [-Wbind-unmatched-wildcard]") !=
                std::string::npos);
  }

  // 2. Suppression via -Wno-W3023, -Wno-bind-unmatched-wildcard, -Wno-ports, -Wno-all.
  for (std::string_view flag :
       {"-Wno-W3023", "-Wno-bind-unmatched-wildcard", "-Wno-ports", "-Wno-all"}) {
    sv::DiagnosticBag bag;
    EXPECT_TRUE(bag.ApplyWarningFlag(flag));
    EXPECT_TRUE(bag.Filter().IsSuppressed(sv::DiagnosticCode::kElabBindUnmatchedWildcard));
    EXPECT_TRUE(!bag.Filter().IsPromotedToError(sv::DiagnosticCode::kElabBindUnmatchedWildcard));
    bag.EmitWarning(sv::DiagnosticCode::kElabBindUnmatchedWildcard, "unmatched");
    EXPECT_TRUE(bag.ErrorCount() == 0u);
    EXPECT_TRUE(bag.WarningCount() == 0u);
    EXPECT_TRUE(bag.SuppressedCount() == 1u);
  }

  // 3. Promotion via -Werror, -Werror=W3023, -Werror=bind-unmatched-wildcard, -Werror=ports.
  for (std::string_view flag :
       {"-Werror", "-Werror=W3023", "-Werror=bind-unmatched-wildcard", "-Werror=ports"}) {
    sv::DiagnosticBag bag;
    EXPECT_TRUE(bag.ApplyWarningFlag(flag));
    EXPECT_TRUE(!bag.Filter().IsSuppressed(sv::DiagnosticCode::kElabBindUnmatchedWildcard));
    EXPECT_TRUE(bag.Filter().IsPromotedToError(sv::DiagnosticCode::kElabBindUnmatchedWildcard));
    bag.EmitWarning(sv::DiagnosticCode::kElabBindUnmatchedWildcard, "unmatched port 'p'");
    EXPECT_TRUE(bag.ErrorCount() == 1u);
    EXPECT_TRUE(bag.WarningCount() == 0u);
    EXPECT_TRUE(bag.Diagnostics()[0].promoted_from_warning);
    EXPECT_TRUE(!bag.Diagnostics()[0].demoted_from_error);
    const std::string human = sv::RenderHuman(bag);
    EXPECT_TRUE(human.find("error[W3023]: unmatched port 'p' [-Werror=bind-unmatched-wildcard]") !=
                std::string::npos);
  }

  // 4. -Werror=ports enforces both W3023 and W3002; -Wno-error=W3023 keeps W3023 as warning.
  {
    sv::DiagnosticBag bag;
    EXPECT_TRUE(bag.ApplyWarningFlag("-Werror=ports"));
    EXPECT_TRUE(bag.ApplyWarningFlag("-Wno-error=W3023"));
    bag.EmitWarning(sv::DiagnosticCode::kElabBindUnmatchedWildcard, "unmatched");
    bag.EmitWarning(sv::DiagnosticCode::kWarnDuplicatePortConn, "dup port");
    EXPECT_TRUE(bag.WarningCount() == 1u);
    EXPECT_TRUE(bag.ErrorCount() == 1u);
    EXPECT_TRUE(!bag.ApplyWarningFlag("-Wwarn=W3023"));
    EXPECT_TRUE(!bag.ApplyWarningFlag("-Wwarn=bind-unmatched-wildcard"));
  }

  // 5. Layer 2 TOML waiver & Layer 3 inline pragma waive W3023 when !strict_ieee.
  {
    const auto toml_waive = sv::ParseWaiverToml(
        "[[waiver]]\n"
        "code = \"W3023\"\n"
        "action = \"waive\"\n"
        "file = \"rtl/bind/*.sv\"\n");
    EXPECT_TRUE(toml_waive.has_value());
    sv::DiagnosticBag bag;
    EXPECT_TRUE(bag.ApplyWarningFlag("-Werror=ports"));
    if (toml_waive.has_value()) {
      bag.SetWaiverSet(std::make_shared<const sv::WaiverSet>(*toml_waive));
    }
    auto inline_tbl = std::make_shared<sv::InlineWaiverTable>();
    sv::ScanInlineWaivers("rtl/top.sv", "bind dut mon u_m(.*); // svlang:waive W3023\n",
                          *inline_tbl);
    bag.SetInlineWaivers(inline_tbl);

    bag.EmitWarning(sv::DiagnosticCode::kElabBindUnmatchedWildcard, "waived by toml",
                    sv::DiagnosticSpan{.file_path = "rtl/bind/b.sv", .line = 1u});
    bag.EmitWarning(sv::DiagnosticCode::kElabBindUnmatchedWildcard, "waived by inline",
                    sv::DiagnosticSpan{.file_path = "rtl/top.sv", .line = 1u});
    EXPECT_TRUE(bag.WaivedCount() == 2u);
    EXPECT_TRUE(bag.ErrorCount() == 0u);
    EXPECT_TRUE(bag.WarningCount() == 0u);
  }

  // 6. --strict-ieee promotes W3023 to a NON-WAIVABLE error (cannot be suppressed or waived!).
  {
    const auto parsed = sv::ParseWaiverToml(
        "[[waiver]]\n"
        "code = \"W3023\"\n"
        "action = \"waive\"\n"
        "reason = \"attempt waive\"\n"
        "[[waiver]]\n"
        "group = \"ports\"\n"
        "action = \"warn\"\n"
        "reason = \"attempt demote\"\n");
    EXPECT_TRUE(parsed.has_value());

    auto inline_tbl = std::make_shared<sv::InlineWaiverTable>();
    sv::ScanInlineWaivers("rtl/top.sv",
                          "bind dut mon u_m1(.*); // svlang:waive W3023\n"
                          "// svlang:off ports\n"
                          "bind dut mon u_m2(.*);\n",
                          *inline_tbl);

    sv::DiagnosticBag bag;
    EXPECT_TRUE(bag.ApplyWarningFlag("-Wno-all"));
    EXPECT_TRUE(bag.ApplyWarningFlag("-Wno-ports"));
    EXPECT_TRUE(bag.ApplyWarningFlag("-Wno-W3023"));
    EXPECT_TRUE(bag.ApplyWarningFlag("-Wno-bind-unmatched-wildcard"));
    EXPECT_TRUE(bag.ApplyWarningFlag("-Wno-error"));
    EXPECT_TRUE(bag.ApplyWarningFlag("--strict-ieee"));
    EXPECT_TRUE(!bag.Filter().IsSuppressed(sv::DiagnosticCode::kElabBindUnmatchedWildcard));
    EXPECT_TRUE(bag.Filter().IsPromotedToError(sv::DiagnosticCode::kElabBindUnmatchedWildcard));
    EXPECT_TRUE(!bag.Filter().IsDemotedToWarning(sv::DiagnosticCode::kElabBindUnmatchedWildcard));

    if (parsed.has_value()) {
      bag.SetWaiverSet(std::make_shared<const sv::WaiverSet>(*parsed));
      const auto probe =
          sv::Diagnostic::MakeWarning(sv::DiagnosticCode::kElabBindUnmatchedWildcard, "probe",
                                      sv::DiagnosticSpan{.file_path = "rtl/top.sv", .line = 1u});
      EXPECT_TRUE(!parsed->Match(probe, /*strict_ieee=*/true).has_value());
      EXPECT_TRUE(parsed->Match(probe, /*strict_ieee=*/false).has_value());
      EXPECT_TRUE(!inline_tbl->IsWaived(probe, /*strict_ieee=*/true));
      EXPECT_TRUE(inline_tbl->IsWaived(probe, /*strict_ieee=*/false));
    }
    bag.SetInlineWaivers(inline_tbl);

    bag.EmitWarning(sv::DiagnosticCode::kElabBindUnmatchedWildcard, "unmatched 1",
                    sv::DiagnosticSpan{.file_path = "rtl/top.sv", .line = 1u});
    bag.EmitWarning(sv::DiagnosticCode::kElabBindUnmatchedWildcard, "unmatched 2",
                    sv::DiagnosticSpan{.file_path = "rtl/top.sv", .line = 3u});
    EXPECT_TRUE(bag.ErrorCount() == 2u);
    EXPECT_TRUE(bag.WarningCount() == 0u);
    EXPECT_TRUE(bag.SuppressedCount() == 0u);
    EXPECT_TRUE(bag.WaivedCount() == 0u);
    EXPECT_TRUE(bag.WaiverHitCounts()[0] == 0u && bag.WaiverHitCounts()[1] == 0u);
    EXPECT_TRUE(!bag.Diagnostics()[0].promoted_from_warning);
    EXPECT_TRUE(!bag.Diagnostics()[0].demoted_from_error);
    const std::string human = sv::RenderHuman(bag);
    EXPECT_TRUE(human.find("error[W3023]: unmatched 1\n") != std::string::npos);
  }
}

void TestRelaxableAndHardErrorCliMatrix() {
  // 1. Default relaxable errors (E3018, E3020, E3021) are errors.
  {
    sv::DiagnosticBag bag;
    bag.EmitError(sv::DiagnosticCode::kElabDefaultNettypeNone, "implicit net under nettype none");
    bag.EmitError(sv::DiagnosticCode::kElabAccessViolation, "protected member access");
    bag.EmitError(sv::DiagnosticCode::kElabRestrictedTypeParam, "restricted type parameter");
    EXPECT_TRUE(bag.ErrorCount() == 3u);
    EXPECT_TRUE(bag.WarningCount() == 0u);
    EXPECT_TRUE(!bag.Diagnostics()[0].demoted_from_error);
    EXPECT_TRUE(!bag.Diagnostics()[0].promoted_from_warning);
  }

  // 2. -Wno-all and -Wno-E3018/-Wno-E3020/-Wno-E3021 alone MUST NOT suppress relaxable or hard
  // errors without prior -Wwarn= demotion.
  {
    sv::DiagnosticBag bag;
    EXPECT_TRUE(bag.ApplyWarningFlag("-Wno-all"));
    EXPECT_TRUE(bag.ApplyWarningFlag("-Wno-E3018"));
    EXPECT_TRUE(bag.ApplyWarningFlag("-Wno-default-nettype-none"));
    EXPECT_TRUE(bag.ApplyWarningFlag("-Wno-E3020"));
    EXPECT_TRUE(bag.ApplyWarningFlag("-Wno-E3021"));
    bag.EmitError(sv::DiagnosticCode::kElabDefaultNettypeNone, "implicit net");
    bag.EmitError(sv::DiagnosticCode::kElabAccessViolation, "access violation");
    bag.EmitError(sv::DiagnosticCode::kElabRestrictedTypeParam, "restricted param");
    bag.EmitError(sv::DiagnosticCode::kParseUnexpectedToken, "syntax err");
    EXPECT_TRUE(bag.ErrorCount() == 4u);
    EXPECT_TRUE(bag.SuppressedCount() == 0u);
  }

  // 3. -Wwarn= rejects hard errors, warning-only groups, W3023, and unknown targets.
  {
    sv::DiagnosticBag bag;
    EXPECT_TRUE(!bag.ApplyWarningFlag("-Wwarn=E2001"));
    EXPECT_TRUE(!bag.ApplyWarningFlag("-Wwarn=unexpected-token"));
    EXPECT_TRUE(!bag.ApplyWarningFlag("-Wwarn=width"));
    EXPECT_TRUE(!bag.ApplyWarningFlag("-Wwarn=W3023"));
    EXPECT_TRUE(!bag.ApplyWarningFlag("-Wwarn=unknown-code"));
    EXPECT_TRUE(bag.ApplyWarningFlag("-Wwarn=default-nettype-none"));
    EXPECT_TRUE(bag.ApplyWarningFlag("-Wwarn=access-violation"));
    EXPECT_TRUE(bag.ApplyWarningFlag("-Wwarn=restricted-type-param"));
    bag.EmitError(sv::DiagnosticCode::kElabDefaultNettypeNone, "implicit net 'w'");
    bag.EmitError(sv::DiagnosticCode::kElabAccessViolation, "local field 'x'");
    bag.EmitError(sv::DiagnosticCode::kElabRestrictedTypeParam, "struct param mismatch");
    EXPECT_TRUE(bag.ErrorCount() == 0u);
    EXPECT_TRUE(bag.WarningCount() == 3u);
    EXPECT_TRUE(bag.Diagnostics()[0].severity == sv::DiagnosticSeverity::kWarning);
    EXPECT_TRUE(bag.Diagnostics()[0].demoted_from_error);
    EXPECT_TRUE(!bag.Diagnostics()[0].promoted_from_warning);
    const std::string human = sv::RenderHuman(bag);
    EXPECT_TRUE(human.find("warning[E3018]: implicit net 'w' [-Wdefault-nettype-none]") !=
                std::string::npos);
  }

  // 4. -Wwarn=E3018 followed by -Wno-E3018 suppresses it cleanly.
  {
    sv::DiagnosticBag bag;
    EXPECT_TRUE(bag.ApplyWarningFlag("-Wwarn=E3018"));
    EXPECT_TRUE(bag.ApplyWarningFlag("-Wno-E3018"));
    bag.EmitError(sv::DiagnosticCode::kElabDefaultNettypeNone, "implicit net");
    EXPECT_TRUE(bag.ErrorCount() == 0u);
    EXPECT_TRUE(bag.WarningCount() == 0u);
    EXPECT_TRUE(bag.SuppressedCount() == 1u);
  }

  // 5. -Wwarn=E3020 + -Werror (in either order) promotes back to error.
  {
    sv::DiagnosticBag bag_a;
    EXPECT_TRUE(bag_a.ApplyWarningFlag("-Wwarn=E3020"));
    EXPECT_TRUE(bag_a.ApplyWarningFlag("-Werror"));
    bag_a.EmitError(sv::DiagnosticCode::kElabAccessViolation, "local access");
    EXPECT_TRUE(bag_a.ErrorCount() == 1u);
    EXPECT_TRUE(bag_a.WarningCount() == 0u);
    EXPECT_TRUE(bag_a.Diagnostics()[0].promoted_from_warning);
    EXPECT_TRUE(!bag_a.Diagnostics()[0].demoted_from_error);

    sv::DiagnosticBag bag_b;
    EXPECT_TRUE(bag_b.ApplyWarningFlag("-Werror"));
    EXPECT_TRUE(bag_b.ApplyWarningFlag("-Wwarn=E3020"));
    bag_b.EmitError(sv::DiagnosticCode::kElabAccessViolation, "local access");
    EXPECT_TRUE(bag_b.ErrorCount() == 1u);
    EXPECT_TRUE(bag_b.Diagnostics()[0].promoted_from_warning);

    // But suppressing after demotion still suppresses under -Werror.
    sv::DiagnosticBag bag_c;
    EXPECT_TRUE(bag_c.ApplyWarningFlag("-Werror"));
    EXPECT_TRUE(bag_c.ApplyWarningFlag("-Wwarn=E3021"));
    EXPECT_TRUE(bag_c.ApplyWarningFlag("-Wno-restricted-type-param"));
    bag_c.EmitError(sv::DiagnosticCode::kElabRestrictedTypeParam, "restricted param");
    EXPECT_TRUE(bag_c.ErrorCount() == 0u);
    EXPECT_TRUE(bag_c.SuppressedCount() == 1u);

    // And -Wno-error=E3020 keeps it as a warning even under -Werror.
    sv::DiagnosticBag bag_d;
    EXPECT_TRUE(bag_d.ApplyWarningFlag("-Werror"));
    EXPECT_TRUE(bag_d.ApplyWarningFlag("-Wwarn=E3020"));
    EXPECT_TRUE(bag_d.ApplyWarningFlag("-Wno-error=E3020"));
    bag_d.EmitError(sv::DiagnosticCode::kElabAccessViolation, "local access");
    EXPECT_TRUE(bag_d.ErrorCount() == 0u);
    EXPECT_TRUE(bag_d.WarningCount() == 1u);
    EXPECT_TRUE(bag_d.Diagnostics()[0].demoted_from_error);
  }

  // 6. --strict-ieee blocks -Wwarn=, TOML waivers, and inline pragmas for relaxable errors.
  {
    const auto parsed = sv::ParseWaiverToml(
        "[[waiver]]\n"
        "code = \"E3018\"\n"
        "action = \"waive\"\n"
        "reason = \"legacy nettype\"\n");
    EXPECT_TRUE(parsed.has_value());

    auto inline_tbl = std::make_shared<sv::InlineWaiverTable>();
    sv::ScanInlineWaivers("rtl/top.sv", "assign y = x; // svlang:waive E3018\n", *inline_tbl);

    sv::DiagnosticBag bag;
    EXPECT_TRUE(bag.ApplyWarningFlag("-Wwarn=E3018"));
    EXPECT_TRUE(bag.ApplyWarningFlag("--strict-ieee"));
    if (parsed.has_value()) {
      bag.SetWaiverSet(std::make_shared<const sv::WaiverSet>(*parsed));
    }
    bag.SetInlineWaivers(inline_tbl);

    bag.EmitError(sv::DiagnosticCode::kElabDefaultNettypeNone, "implicit net",
                  sv::DiagnosticSpan{.file_path = "rtl/top.sv", .line = 1, .column = 1});
    EXPECT_TRUE(bag.ErrorCount() == 1u);
    EXPECT_TRUE(bag.WarningCount() == 0u);
    EXPECT_TRUE(bag.WaivedCount() == 0u);
    EXPECT_TRUE(!bag.Diagnostics()[0].demoted_from_error);
  }
}

void TestGlobMatching() {
  EXPECT_TRUE(sv::GlobMatchPath("*.sv", "top.sv"));
  EXPECT_TRUE(sv::GlobMatchPath("*.sv", "rtl/sub/top.sv"));
  EXPECT_TRUE(!sv::GlobMatchPath("*.sv", "rtl/sub/top.v"));
  EXPECT_TRUE(sv::GlobMatchPath("rtl/*.sv", "rtl/top.sv"));
  EXPECT_TRUE(!sv::GlobMatchPath("rtl/*.sv", "rtl/sub/top.sv"));
  EXPECT_TRUE(sv::GlobMatchPath("rtl/**/*.sv", "rtl/top.sv"));
  EXPECT_TRUE(sv::GlobMatchPath("rtl/**/*.sv", "rtl/a/b/top.sv"));
  EXPECT_TRUE(sv::GlobMatchPath("**/legacy/*.sv", "legacy/fifo.sv"));
  EXPECT_TRUE(sv::GlobMatchPath("**/legacy/*.sv", "/proj/rtl/legacy/fifo.sv"));
  EXPECT_TRUE(sv::GlobMatchPath("rtl/legacy/?.sv", "rtl/legacy/a.sv"));
  EXPECT_TRUE(!sv::GlobMatchPath("rtl/legacy/?.sv", "rtl/legacy/ab.sv"));
  EXPECT_TRUE(sv::GlobMatchPath("rtl/sub/*.sv", "/abs/workspace/rtl/sub/unit.sv"));
  EXPECT_TRUE(sv::GlobMatchPath("rtl\\sub\\*.sv", "rtl/sub/unit.sv"));
  // Mid-segment `**/` must NOT elide the literal `/` (e.g. `a**/foo.sv` must not match `afoo.sv`).
  EXPECT_TRUE(!sv::GlobMatchPath("a**/foo.sv", "afoo.sv"));
  EXPECT_TRUE(sv::GlobMatchPath("a**/foo.sv", "a/foo.sv"));
  EXPECT_TRUE(sv::GlobMatchPath("a**/foo.sv", "abc/sub/foo.sv"));
}

void TestTomlWaiversAndReports() {
  const std::string toml =
      "# Project waivers\n"
      "[[waiver]]\n"
      "code = \"E3018\"\n"
      "action = \"warn\"\n"
      "file = \"rtl/**/*.sv\"\n"
      "reason = \"demote implicit net in rtl\"\n"
      "owner = \"dv-team\"\n"
      "\n"
      "[[waiver]]\n"
      "slug = \"default-nettype-none\"\n"
      "action = \"waive\"\n"
      "file = \"rtl/legacy/*.sv\"\n"
      "lines = \"10-20\"\n"
      "message = \"legacy_sig\"\n"
      "reason = \"known legacy wrapper \\\"v1\\\"\"\n"
      "owner = \"ip-owner\"\n"
      "\n"
      "[[waiver]]\n"
      "group = \"ports\"\n"
      "action = \"error\"\n"
      "file = 'rtl/strict/*.sv'\n"
      "lines = \"42\"\n"
      "\n"
      "[[waiver]]\n"
      "code = \"W3001\"\n"
      "action = \"waive\"\n"
      "reason = \"unused rule for report\"\n";

  const auto parsed = sv::ParseWaiverToml(toml, "waivers.toml");
  EXPECT_TRUE(parsed.has_value());
  if (!parsed.has_value()) {
    return;
  }
  EXPECT_TRUE(parsed->Size() == 4u);
  EXPECT_TRUE(parsed->Rules()[1].reason == "known legacy wrapper \"v1\"");

  sv::DiagnosticBag bag;
  bag.SetWaiverSet(std::make_shared<const sv::WaiverSet>(*parsed));
  bag.SetSourceLookup(sv::SourceLookup{
      .file_path = [](uint32_t fid) -> std::string_view {
        if (fid == 10u) {
          return "rtl/legacy/old.sv";
        }
        if (fid == 11u) {
          return "rtl/core/new.sv";
        }
        if (fid == 12u) {
          return "rtl/strict/alu.sv";
        }
        return "";
      },
      .line_text = {},
  });

  // Rule 1 (warn) matches, then Rule 2 (waive) also matches -> last matching rule wins (waive)!
  bag.EmitError(sv::DiagnosticCode::kElabDefaultNettypeNone, "implicit net legacy_sig",
                sv::DiagnosticSpan{.file_id = 10u, .line = 15u, .column = 1u});
  EXPECT_TRUE(bag.WaivedCount() == 1u);
  EXPECT_TRUE(bag.ErrorCount() == 0u);
  EXPECT_TRUE(bag.WarningCount() == 0u);

  // Rule 1 (warn) matches rtl/core/new.sv -> demoted to warning.
  bag.EmitError(sv::DiagnosticCode::kElabDefaultNettypeNone, "implicit net sig_a",
                sv::DiagnosticSpan{.file_id = 11u, .line = 5u, .column = 1u});
  EXPECT_TRUE(bag.ErrorCount() == 0u);
  EXPECT_TRUE(bag.WarningCount() == 1u);
  EXPECT_TRUE(bag.Diagnostics()[0].demoted_from_error);

  // Rule 3 (error) promotes W3023 (group "ports") at line 42 in rtl/strict/alu.sv.
  bag.EmitWarning(sv::DiagnosticCode::kElabBindUnmatchedWildcard, "unmatched wildcard",
                  sv::DiagnosticSpan{.file_id = 12u, .line = 42u, .column = 1u});
  EXPECT_TRUE(bag.ErrorCount() == 1u);
  EXPECT_TRUE(bag.Diagnostics().back().promoted_from_warning);

  // Line 43 does NOT match Rule 3 -> remains warning.
  bag.EmitWarning(sv::DiagnosticCode::kElabBindUnmatchedWildcard, "unmatched wildcard",
                  sv::DiagnosticSpan{.file_id = 12u, .line = 43u, .column = 1u});
  EXPECT_TRUE(bag.WarningCount() == 2u);

  // Hard error immunity even when a rule targets `all`.
  {
    const auto all_waiver =
        sv::ParseWaiverToml("[[waiver]]\ntarget = \"all\"\naction = \"waive\"\n");
    EXPECT_TRUE(all_waiver.has_value());
    sv::DiagnosticBag hbag;
    hbag.SetWaiverSet(std::make_shared<const sv::WaiverSet>(*all_waiver));
    hbag.EmitError(sv::DiagnosticCode::kParseUnexpectedToken, "hard syntax error",
                   sv::DiagnosticSpan{.file_path = "a.sv", .line = 1u});
    EXPECT_TRUE(hbag.ErrorCount() == 1u);
    EXPECT_TRUE(hbag.WaivedCount() == 0u);
  }

  // Hit counts & reports.
  const auto hits = bag.WaiverHitCounts();
  EXPECT_TRUE(hits.size() == 4u);
  EXPECT_TRUE(hits[0] == 1u);
  EXPECT_TRUE(hits[1] == 1u);
  EXPECT_TRUE(hits[2] == 1u);
  EXPECT_TRUE(hits[3] == 0u);

  const std::string rep_h = sv::FormatWaiverReportHuman(*bag.GetWaiverSet(), hits);
  EXPECT_TRUE(rep_h.find("4 rules (3 matched, 1 unused, 3 total hits)") != std::string::npos);
  EXPECT_TRUE(rep_h.find("UNUSED target=W3001") != std::string::npos);

  const std::string rep_j = sv::FormatWaiverReportJson(*bag.GetWaiverSet(), hits);
  EXPECT_TRUE(rep_j.find("\"schema\":\"sv.waiver_report/1\"") != std::string::npos);
  EXPECT_TRUE(rep_j.find("\"unused_rules\":1") != std::string::npos);
  EXPECT_TRUE(rep_j.find("\"total_hits\":3") != std::string::npos);

  // W3023 accepts waive, warn, and error actions in TOML.
  EXPECT_TRUE(
      sv::ParseWaiverToml("[[waiver]]\ncode = \"W3023\"\naction = \"waive\"\n").has_value());
  EXPECT_TRUE(sv::ParseWaiverToml("[[waiver]]\ncode = \"W3023\"\naction = \"warn\"\n").has_value());
  EXPECT_TRUE(
      sv::ParseWaiverToml("[[waiver]]\ncode = \"W3023\"\naction = \"error\"\n").has_value());

  // Malformed TOML & hard-error rejection checks.
  EXPECT_TRUE(!sv::ParseWaiverToml("code = \"W3001\"\n").has_value());
  EXPECT_TRUE(!sv::ParseWaiverToml("[bad]\ncode = \"W3001\"\n").has_value());
  EXPECT_TRUE(!sv::ParseWaiverToml("[[waiver]]\naction = \"waive\"\n").has_value());
  EXPECT_TRUE(!sv::ParseWaiverToml("[[waiver]]\ncode = \"UNKNOWN\"\n").has_value());
  EXPECT_TRUE(!sv::ParseWaiverToml("[[waiver]]\ncode = \"E3023\"\n").has_value());
  EXPECT_TRUE(
      !sv::ParseWaiverToml("[[waiver]]\ncode = \"E2001\"\naction = \"waive\"\n").has_value());
  EXPECT_TRUE(
      !sv::ParseWaiverToml("[[waiver]]\ncode = \"E2001\"\naction = \"warn\"\n").has_value());
  EXPECT_TRUE(
      !sv::ParseWaiverToml("[[waiver]]\ncode = \"W3001\"\naction = \"bogus\"\n").has_value());
  EXPECT_TRUE(
      !sv::ParseWaiverToml("[[waiver]]\ncode = \"W3001\"\nlines = \"20-10\"\n").has_value());
  EXPECT_TRUE(!sv::ParseWaiverToml("[[waiver]]\ncode = \"W3001\"\nlines = \"0\"\n").has_value());
  EXPECT_TRUE(!sv::ParseWaiverToml("[[waiver]]\ncode = \"W3001\"\nfoo = \"bar\"\n").has_value());
  EXPECT_TRUE(!sv::ParseWaiverToml("[[waiver]]\ncode = \"W3001\n").has_value());
  // Duplicate non-target keys within one `[[waiver]]` block must be rejected.
  EXPECT_TRUE(
      !sv::ParseWaiverToml("[[waiver]]\ncode = \"W3001\"\nfile = \"a.sv\"\nfile = \"b.sv\"\n")
           .has_value());
  EXPECT_TRUE(
      !sv::ParseWaiverToml("[[waiver]]\ncode = \"W3001\"\naction = \"waive\"\naction = \"warn\"\n")
           .has_value());
  EXPECT_TRUE(
      !sv::ParseWaiverToml("[[waiver]]\ncode = \"W3001\"\nreason = \"r1\"\nreason = \"r2\"\n")
           .has_value());

  // LoadWaiverFile disk round-trip + missing file error.
  namespace fs = std::filesystem;
  std::error_code ec;
  const fs::path tmp_dir =
      fs::temp_directory_path(ec) /
      ("sv_waiver_test_" +
       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  fs::create_directories(tmp_dir, ec);
  const fs::path toml_path = tmp_dir / "w.toml";
  {
    std::ofstream ofs(toml_path);
    ofs << "[[waiver]]\ncode = \"W3001\"\naction = \"waive\"\n";
  }
  const auto loaded = sv::LoadWaiverFile(toml_path);
  EXPECT_TRUE(loaded.has_value() && loaded->Size() == 1u);
  const auto missing = sv::LoadWaiverFile(tmp_dir / "does_not_exist.toml");
  EXPECT_TRUE(!missing.has_value() && missing.error().code == sv::ErrorCode::kIo);
  fs::remove_all(tmp_dir, ec);
}

void TestInlinePragmas() {
  // Fast-path skip when "svlang:" is absent.
  {
    sv::InlineWaiverTable tbl;
    sv::ScanInlineWaivers("rtl/clean.sv", "module m; logic a; endmodule\n", tbl);
    EXPECT_TRUE(tbl.Empty());
  }

  // String literal immunity: "// svlang:waive all" inside string literal MUST NOT match.
  {
    sv::InlineWaiverTable tbl;
    sv::ScanInlineWaivers("rtl/str.sv",
                          "module m;\n"
                          "  localparam string s = \"// svlang:waive all\";\n"
                          "  logic unused_sig;\n"
                          "endmodule\n",
                          tbl);
    EXPECT_TRUE(tbl.Empty());
  }

  // Full pragma forms: waive, waive-next-line, off/on, unclosed off, block comment, message filter.
  const std::string src =
      "module m;\n"                                      // line 1
      "  logic a; // svlang:waive W3001 \"unused a\"\n"  // line 2
      "  // svlang:waive-next-line width, signedness\n"  // line 3
      "  assign x = y;\n"                                // line 4
      "  // svlang:off W3023, W3003\n"                   // line 5
      "  bind dut mon u_m(.*);\n"                        // line 6
      "  // svlang:on W3023\n"                           // line 7
      "  bind dut mon u_m2(.*);\n"                       // line 8
      "  logic b; /* svlang:waive unused-signal */\n"    // line 9
      "endmodule\n";                                     // line 10

  auto tbl = std::make_shared<sv::InlineWaiverTable>();
  sv::ScanInlineWaivers("rtl/m.sv", src, *tbl);
  EXPECT_TRUE(!tbl->Empty());

  sv::DiagnosticBag bag;
  EXPECT_TRUE(bag.ApplyWarningFlag("-Werror"));
  bag.SetInlineWaivers(tbl);

  // Line 2: message matches "unused a" -> waived even with -Werror.
  bag.EmitWarning(sv::DiagnosticCode::kWarnUnusedSignal, "unused a signal",
                  sv::DiagnosticSpan{.file_path = "rtl/m.sv", .line = 2u});
  EXPECT_TRUE(bag.WaivedCount() == 1u && bag.ErrorCount() == 0u);

  // Line 2: message does NOT match "unused a" -> promoted to error by -Werror!
  bag.EmitWarning(sv::DiagnosticCode::kWarnUnusedSignal, "unused b signal",
                  sv::DiagnosticSpan{.file_path = "rtl/m.sv", .line = 2u});
  EXPECT_TRUE(bag.ErrorCount() == 1u);

  // Line 4: waive-next-line from line 3 waives width & signedness.
  bag.EmitWarning(sv::DiagnosticCode::kWarnWidthTruncation, "trunc",
                  sv::DiagnosticSpan{.file_path = "rtl/m.sv", .line = 4u});
  bag.EmitWarning(sv::DiagnosticCode::kWarnSignedUnsignedMix, "mix",
                  sv::DiagnosticSpan{.file_path = "rtl/m.sv", .line = 4u});
  EXPECT_TRUE(bag.WaivedCount() == 3u && bag.ErrorCount() == 1u);

  // Line 6: inside off W3023..on W3023 -> waived.
  bag.EmitWarning(sv::DiagnosticCode::kElabBindUnmatchedWildcard, "unmatched",
                  sv::DiagnosticSpan{.file_path = "/abs/rtl/m.sv", .line = 6u});
  EXPECT_TRUE(bag.WaivedCount() == 4u && bag.ErrorCount() == 1u);

  // Line 8: W3023 was turned back ON at line 7 -> promoted to error by -Werror!
  bag.EmitWarning(sv::DiagnosticCode::kElabBindUnmatchedWildcard, "unmatched",
                  sv::DiagnosticSpan{.file_path = "rtl/m.sv", .line = 8u});
  EXPECT_TRUE(bag.ErrorCount() == 2u);

  // Line 8: W3003 was NOT turned back on at line 7 -> still waived to EOF!
  bag.EmitWarning(sv::DiagnosticCode::kWarnEmptyModule, "empty",
                  sv::DiagnosticSpan{.file_path = "rtl/m.sv", .line = 8u});
  EXPECT_TRUE(bag.WaivedCount() == 5u && bag.ErrorCount() == 2u);

  // Line 9: single-line block comment pragma waives unused-signal.
  bag.EmitWarning(sv::DiagnosticCode::kWarnUnusedSignal, "unused b",
                  sv::DiagnosticSpan{.file_path = "rtl/m.sv", .line = 9u});
  EXPECT_TRUE(bag.WaivedCount() == 6u && bag.ErrorCount() == 2u);

  // Hard error cannot be waived by inline pragma.
  auto all_tbl = std::make_shared<sv::InlineWaiverTable>();
  sv::ScanInlineWaivers("rtl/h.sv", "bad; // svlang:waive all\n", *all_tbl);
  sv::DiagnosticBag hbag;
  hbag.SetInlineWaivers(all_tbl);
  hbag.EmitError(sv::DiagnosticCode::kParseUnexpectedToken, "hard syntax error",
                 sv::DiagnosticSpan{.file_path = "rtl/h.sv", .line = 1u});
  EXPECT_TRUE(hbag.ErrorCount() == 1u && hbag.WaivedCount() == 0u);
}

void TestRenderersAndCatalog() {
  sv::DiagnosticBag bag;
  EXPECT_TRUE(bag.ApplyWarningFlag("-Wwarn=default-nettype-none"));

  const auto w = sv::ParseWaiverToml("[[waiver]]\ncode = \"W3001\"\naction = \"waive\"\n");
  EXPECT_TRUE(w.has_value());
  bag.SetWaiverSet(std::make_shared<const sv::WaiverSet>(*w));

  bag.EmitWarning(sv::DiagnosticCode::kWarnUnusedSignal, "waived wire",
                  sv::DiagnosticSpan{.file_path = "top.sv", .line = 1u});
  bag.EmitWarning(sv::DiagnosticCode::kElabBindUnmatchedWildcard, "unmatched wildcard",
                  sv::DiagnosticSpan{.file_path = "top.sv", .line = 5u, .column = 3u});
  bag.EmitError(sv::DiagnosticCode::kElabDefaultNettypeNone, "implicit net",
                sv::DiagnosticSpan{.file_path = "top.sv", .line = 6u, .column = 1u});
  EXPECT_TRUE(bag.WaivedCount() == 1u);
  EXPECT_TRUE(bag.WarningCount() == 2u);

  const std::string json = sv::RenderJson(bag);
  EXPECT_TRUE(json.find("\"waived_count\":1") != std::string::npos);
  EXPECT_TRUE(json.find("\"code\":\"W3023\"") != std::string::npos);
  EXPECT_TRUE(json.find("\"waivability\":\"strict-ieee-warning\"") != std::string::npos);
  EXPECT_TRUE(json.find("\"clause\":\"IEEE 1800-2023 §23.3.2.4\"") != std::string::npos);
  EXPECT_TRUE(json.find("\"group\":\"ports\"") != std::string::npos);
  EXPECT_TRUE(json.find("\"waivability\":\"relaxable-error\"") != std::string::npos);
  EXPECT_TRUE(json.find("\"demoted_from_error\":true") != std::string::npos);

  const std::string sarif = sv::RenderSarif(bag);
  EXPECT_TRUE(sarif.find("\"properties\":{\"waivability\":\"strict-ieee-warning\"") !=
              std::string::npos);
  EXPECT_TRUE(sarif.find("\"clause\":\"IEEE 1800-2023 §23.3.2.4\"") != std::string::npos);
  EXPECT_TRUE(sarif.find("\"group\":\"ports\"") != std::string::npos);

  const std::string cat_h = sv::FormatDiagnosticCatalogHuman();
  EXPECT_TRUE(cat_h.find("W3023") != std::string::npos);
  EXPECT_TRUE(cat_h.find("E3023") == std::string::npos);
  EXPECT_TRUE(cat_h.find("bind-unmatched-wildcard") != std::string::npos);
  EXPECT_TRUE(cat_h.find("strict-ieee-warning") != std::string::npos);
  EXPECT_TRUE(cat_h.find("IEEE 1800-2023 §23.3.2.4") != std::string::npos);

  const std::string cat_j = sv::FormatDiagnosticCatalogJson();
  EXPECT_TRUE(cat_j.find("\"schema\":\"sv.diagnostic_catalog/1\"") != std::string::npos);
  EXPECT_TRUE(cat_j.find("\"count\":57") != std::string::npos);
  EXPECT_TRUE(cat_j.find("\"code\":\"W3023\",\"slug\":\"bind-unmatched-wildcard\","
                         "\"default_severity\":\"warning\","
                         "\"waivability\":\"strict-ieee-warning\",\"group\":\"ports\"") !=
              std::string::npos);
}

void TestReviewRegressionFixes() {
  // MUST-FIX #1: MergeFrom preserves --strict-ieee, avoids dual-flag corruption, and propagates
  // suppressed/waived/hit counts without double-counting shared waiver sets (for both
  // kRelaxableError and kStrictIeeeWarning).
  {
    const auto waivers_res = sv::ParseWaiverToml(
        "[[waiver]]\n"
        "code = \"W3001\"\n"
        "action = \"waive\"\n"
        "[[waiver]]\n"
        "code = \"E3018\"\n"
        "action = \"warn\"\n");
    EXPECT_TRUE(waivers_res.has_value());
    const auto shared_waivers = std::make_shared<const sv::WaiverSet>(*waivers_res);

    sv::DiagnosticBag child;
    EXPECT_TRUE(child.ApplyWarningFlag("-Wno-empty-module"));
    child.SetWaiverSet(shared_waivers);
    child.EmitWarning(sv::DiagnosticCode::kWarnEmptyModule, "suppressed empty");
    child.EmitWarning(sv::DiagnosticCode::kWarnUnusedSignal, "waived unused");
    child.EmitError(sv::DiagnosticCode::kElabDefaultNettypeNone, "demoted nettype");
    child.EmitWarning(sv::DiagnosticCode::kElabBindUnmatchedWildcard, "default warn bind");
    EXPECT_TRUE(child.SuppressedCount() == 1u);
    EXPECT_TRUE(child.WaivedCount() == 1u);
    EXPECT_TRUE(child.WarningCount() == 2u && child.ErrorCount() == 0u);
    EXPECT_TRUE(child.Diagnostics()[0].demoted_from_error);

    // Merging into a --strict-ieee parent MUST enforce BOTH E3018 and W3023 as non-waivable errors
    // (no bypass, no dual flags).
    sv::DiagnosticBag strict_parent;
    EXPECT_TRUE(strict_parent.ApplyWarningFlag("--strict-ieee"));
    strict_parent.SetWaiverSet(shared_waivers);
    strict_parent.MergeFrom(child);
    EXPECT_TRUE(strict_parent.ErrorCount() == 2u);
    EXPECT_TRUE(strict_parent.WarningCount() == 0u);
    EXPECT_TRUE(!strict_parent.Diagnostics()[0].demoted_from_error);
    EXPECT_TRUE(!strict_parent.Diagnostics()[0].promoted_from_warning);
    EXPECT_TRUE(!strict_parent.Diagnostics()[1].demoted_from_error);
    EXPECT_TRUE(!strict_parent.Diagnostics()[1].promoted_from_warning);
    EXPECT_TRUE(strict_parent.SuppressedCount() == 1u);
    EXPECT_TRUE(strict_parent.WaivedCount() == 1u);
    EXPECT_TRUE(strict_parent.WaiverHitCounts()[0] == 1u);
    EXPECT_TRUE(strict_parent.WaiverHitCounts()[1] == 1u);

    // Merging a strict-IEEE W3023 error back into a default parent normalizes it to a warning.
    sv::DiagnosticBag default_parent;
    default_parent.MergeFrom(strict_parent);
    EXPECT_TRUE(default_parent.ErrorCount() == 1u);    // E3018 remains error
    EXPECT_TRUE(default_parent.WarningCount() == 1u);  // W3023 normalized back to warning
    EXPECT_TRUE(default_parent.Diagnostics()[1].code ==
                sv::DiagnosticCode::kElabBindUnmatchedWildcard);
    EXPECT_TRUE(default_parent.Diagnostics()[1].severity == sv::DiagnosticSeverity::kWarning);
    EXPECT_TRUE(!default_parent.Diagnostics()[1].promoted_from_warning);
    EXPECT_TRUE(!default_parent.Diagnostics()[1].demoted_from_error);

    // Merging into a -Wwarn=E3018 -Werror parent with shared Layer-2 kWarn rule keeps E3018 as
    // warning (NOT double-counting shared kWarn rule hit) and promotes W3023 to error.
    sv::DiagnosticBag werror_parent;
    EXPECT_TRUE(werror_parent.ApplyWarningFlag("-Wwarn=E3018"));
    EXPECT_TRUE(werror_parent.ApplyWarningFlag("-Werror"));
    werror_parent.SetWaiverSet(shared_waivers);
    werror_parent.MergeFrom(child);
    EXPECT_TRUE(werror_parent.WarningCount() == 1u && werror_parent.ErrorCount() == 1u);
    EXPECT_TRUE(werror_parent.Diagnostics()[0].demoted_from_error);
    EXPECT_TRUE(!werror_parent.Diagnostics()[0].promoted_from_warning);
    EXPECT_TRUE(werror_parent.Diagnostics()[1].promoted_from_warning);
    EXPECT_TRUE(!werror_parent.Diagnostics()[1].demoted_from_error);
    EXPECT_TRUE(werror_parent.WaiverHitCounts()[0] == 1u);
    EXPECT_TRUE(werror_parent.WaiverHitCounts()[1] == 1u);  // NOT 2!

    // Merging a demoted E3018 into a -Wwarn=E3018 -Werror parent (without Layer 2 warn override)
    // promotes to error with promoted_from_warning=true and demoted_from_error=false (no dual
    // flags).
    sv::DiagnosticBag werror_only_parent;
    EXPECT_TRUE(werror_only_parent.ApplyWarningFlag("-Wwarn=E3018"));
    EXPECT_TRUE(werror_only_parent.ApplyWarningFlag("-Werror"));
    werror_only_parent.MergeFrom(child);
    EXPECT_TRUE(werror_only_parent.ErrorCount() == 2u && werror_only_parent.WarningCount() == 0u);
    EXPECT_TRUE(werror_only_parent.Diagnostics()[0].promoted_from_warning);
    EXPECT_TRUE(!werror_only_parent.Diagnostics()[0].demoted_from_error);
    EXPECT_TRUE(werror_only_parent.Diagnostics()[1].promoted_from_warning);
    EXPECT_TRUE(!werror_only_parent.Diagnostics()[1].demoted_from_error);

    // Warning promoted by -Werror in child merged into Layer-2 kError parent keeps
    // promoted_from_warning=true.
    sv::DiagnosticBag w_child;
    EXPECT_TRUE(w_child.ApplyWarningFlag("-Werror"));
    w_child.EmitWarning(sv::DiagnosticCode::kWarnWidthTruncation, "trunc");
    EXPECT_TRUE(w_child.ErrorCount() == 1u && w_child.Diagnostics()[0].promoted_from_warning);

    const auto err_w = sv::ParseWaiverToml("[[waiver]]\ngroup = \"width\"\naction = \"error\"\n");
    EXPECT_TRUE(err_w.has_value());
    sv::DiagnosticBag w_parent;
    w_parent.SetWaiverSet(std::make_shared<const sv::WaiverSet>(*err_w));
    w_parent.MergeFrom(w_child);
    EXPECT_TRUE(w_parent.ErrorCount() == 1u);
    EXPECT_TRUE(w_parent.Diagnostics()[0].promoted_from_warning);
    EXPECT_TRUE(!w_parent.Diagnostics()[0].demoted_from_error);
  }

  // MUST-FIX #2: Inline pragma trailing prose (`-- all unused ports tied off`) MUST NOT add
  // `"all"`, `"unused"`, or `"ports"` as targets!
  {
    auto tbl = std::make_shared<sv::InlineWaiverTable>();
    sv::ScanInlineWaivers("rtl/prose.sv",
                          "logic x; // svlang:waive W3001 -- all unused ports tied off\n", *tbl);
    EXPECT_TRUE(tbl->Size() == 1u);
    EXPECT_TRUE(tbl->Entries()[0].targets.size() == 1u && tbl->Entries()[0].targets[0] == "W3001");

    sv::DiagnosticBag bag;
    bag.SetInlineWaivers(tbl);
    bag.EmitWarning(sv::DiagnosticCode::kWarnUnusedSignal, "unused x",
                    sv::DiagnosticSpan{.file_path = "rtl/prose.sv", .line = 1u});
    bag.EmitWarning(sv::DiagnosticCode::kWarnDuplicatePortConn, "dup port",
                    sv::DiagnosticSpan{.file_path = "rtl/prose.sv", .line = 1u});
    bag.EmitError(sv::DiagnosticCode::kElabDefaultNettypeNone, "implicit net",
                  sv::DiagnosticSpan{.file_path = "rtl/prose.sv", .line = 1u});
    EXPECT_TRUE(bag.WaivedCount() == 1u);
    EXPECT_TRUE(bag.WarningCount() == 1u);
    EXPECT_TRUE(bag.ErrorCount() == 1u);
  }

  // MUST-FIX #4: `// svlang:off W3023` closed by slug alias `// svlang:on bind-unmatched-wildcard`
  // or enclosing group `// svlang:on ports`.
  {
    const std::string src =
        "module t;\n"                                // line 1
        "  // svlang:off W3023\n"                    // line 2
        "  bind dut mon u1(.*);\n"                   // line 3
        "  // svlang:on bind-unmatched-wildcard\n"   // line 4
        "  bind dut mon u2(.*);\n"                   // line 5
        "  // svlang:off bind-unmatched-wildcard\n"  // line 6
        "  bind dut mon u3(.*);\n"                   // line 7
        "  // svlang:on ports\n"                     // line 8
        "  bind dut mon u4(.*);\n"                   // line 9
        "endmodule\n";                               // line 10
    auto tbl = std::make_shared<sv::InlineWaiverTable>();
    sv::ScanInlineWaivers("rtl/alias.sv", src, *tbl);

    sv::DiagnosticBag bag;
    bag.SetInlineWaivers(tbl);
    bag.EmitWarning(sv::DiagnosticCode::kElabBindUnmatchedWildcard, "u1",
                    sv::DiagnosticSpan{.file_path = "rtl/alias.sv", .line = 3u});
    bag.EmitWarning(sv::DiagnosticCode::kElabBindUnmatchedWildcard, "u2",
                    sv::DiagnosticSpan{.file_path = "rtl/alias.sv", .line = 5u});
    bag.EmitWarning(sv::DiagnosticCode::kElabBindUnmatchedWildcard, "u3",
                    sv::DiagnosticSpan{.file_path = "rtl/alias.sv", .line = 7u});
    bag.EmitWarning(sv::DiagnosticCode::kElabBindUnmatchedWildcard, "u4",
                    sv::DiagnosticSpan{.file_path = "rtl/alias.sv", .line = 9u});
    EXPECT_TRUE(bag.WaivedCount() == 2u);
    EXPECT_TRUE(bag.WarningCount() == 2u);
  }

  // Unterminated single-line `/* svlang:waive W3001` at EOF without `*/` MUST be ignored.
  {
    sv::InlineWaiverTable tbl;
    sv::ScanInlineWaivers("rtl/unterm.sv", "logic a; /* svlang:waive W3001", tbl);
    EXPECT_TRUE(tbl.Empty());
  }

  // Filter predicates return false for kNote and hard errors; -Wno-<hard-error> rejected.
  {
    sv::DiagnosticBag bag;
    EXPECT_TRUE(!bag.ApplyWarningFlag("-Wno-E2001"));
    EXPECT_TRUE(!bag.ApplyWarningFlag("-Wno-unexpected-token"));
    EXPECT_TRUE(bag.ApplyWarningFlag("-Werror"));
    EXPECT_TRUE(bag.ApplyWarningFlag("-Wno-all"));
    EXPECT_TRUE(!bag.Filter().IsSuppressed(sv::DiagnosticCode::kNote));
    EXPECT_TRUE(!bag.Filter().IsPromotedToError(sv::DiagnosticCode::kNote));
    EXPECT_TRUE(!bag.Filter().IsSuppressed(sv::DiagnosticCode::kParseUnexpectedToken));
    EXPECT_TRUE(!bag.Filter().IsPromotedToError(sv::DiagnosticCode::kParseUnexpectedToken));
  }
}

}  // namespace

int main() {
  TestWaivabilityTaxonomyAndW3023();
  TestStrictIeeeWarningW3023Matrix();
  TestRelaxableAndHardErrorCliMatrix();
  TestGlobMatching();
  TestTomlWaiversAndReports();
  TestInlinePragmas();
  TestRenderersAndCatalog();
  TestReviewRegressionFixes();

  if (g_failures != 0) {
    std::fprintf(stderr, "sv_waiver_diag_test: %d failure(s)\n", g_failures);
    return EXIT_FAILURE;
  }
  std::printf("sv_waiver_diag_test: ALL PASSED\n");
  return EXIT_SUCCESS;
}
