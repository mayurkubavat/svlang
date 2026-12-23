// =============================================================================
// tests/gls_timing_sdf_ip_protect_test.cpp — C++23 SDK Verification Suite:
//   1. IEEE 1800-2023 §31.4 Timing-check notifier AST & sema validation
//   2. IEEE 1800-2023 §31.9 Negative timing-check delayed internal signals metadata
//   3. IEEE 1497-2001 SDF-to-ElaboratedDesign hierarchy scope resolution diagnostics
//   4. IEEE 1735-2014 Protected-envelope in-memory decryption & zero-leak redaction
// =============================================================================

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "sv/base/diagnostic.hpp"
#include "sv/base/error.hpp"
#include "sv/sema/elab.hpp"
#include "sv/sema/sdf_annotator.hpp"
#include "sv/syntax/ast.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/preprocessor.hpp"
#include "sv/syntax/protect.hpp"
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

#define EXPECT_EQ(a, b)                                                             \
  do {                                                                              \
    const auto lhs_val = (a);                                                       \
    const auto rhs_val = (b);                                                       \
    if (!(lhs_val == rhs_val)) {                                                    \
      std::fprintf(stderr, "FAIL [%s:%d]: %s != %s\n", __FILE__, __LINE__, #a, #b); \
      ++g_failures;                                                                 \
    }                                                                               \
  } while (0)

sv::Result<sv::sema::ElaboratedDesign> ParseAndElab(std::string src,
                                                    std::optional<std::string> top = std::nullopt,
                                                    sv::DiagnosticBag* diags = nullptr) {
  sv::syntax::SourceManager sm;
  SV_ASSIGN_OR_RETURN(sv::syntax::CompilationUnit cu,
                      sv::syntax::ParseSourceString(sm, "test.sv", std::move(src), {}, {}, diags));
  sv::sema::ElaborateOptions opts;
  opts.top_module = std::move(top);
  opts.sources = &sm;
  opts.diagnostics = diags;
  return sv::sema::Elaborate(cu, opts);
}

// =============================================================================
// 1. Timing-Check Notifier AST & Sema Preservation (IEEE 1800-2023 §31.4)
// =============================================================================
void TestTimingCheckNotifierAstAndSemaValidation() {
  const std::string valid_sv = R"(
module dff_tchk (
  input  logic clk,
  input  logic rst_n,
  input  logic d,
  output logic q
);
  reg notif;
  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) q <= 1'b0;
    else        q <= d;
  end
  specify
    (posedge clk => (q +: d)) = (1, 2);
    $setup(d, posedge clk, 3, notif);
    $hold(posedge clk, d, 2, notif);
    $setuphold(posedge clk, d, 3, 2, notif);
    $recovery(posedge rst_n, posedge clk, 4, notif);
    $removal(posedge rst_n, posedge clk, 1, notif);
    $recrem(posedge rst_n, posedge clk, 4, 1, notif);
    $width(posedge clk, 5, 0, notif);
    $period(posedge clk, 10, notif);
    $skew(posedge clk, posedge rst_n, 2, notif);
    $nochange(posedge clk, d, 1, 1, notif);
  endspecify
endmodule
)";

  sv::syntax::SourceManager sm;
  auto cu_res = sv::syntax::ParseSourceString(sm, "dff_tchk.sv", valid_sv);
  EXPECT_TRUE(cu_res.has_value());
  if (!cu_res.has_value()) {
    return;
  }

  // Verify AST preserves SpecifyBlockDecl and all 10 timing checks with notifier.
  size_t ast_checks = 0;
  for (const auto& item : cu_res->modules[0].items) {
    if (const auto* sb = std::get_if<sv::syntax::SpecifyBlockDecl>(&item.node); sb != nullptr) {
      ast_checks = sb->timing_checks.size();
      for (const auto& tc : sb->timing_checks) {
        EXPECT_EQ(tc.notifier, std::string("notif"));
      }
    }
  }
  EXPECT_EQ(ast_checks, size_t{10});

  sv::sema::ElaborateOptions opts;
  opts.sources = &sm;
  auto elab_res = sv::sema::Elaborate(*cu_res, opts);
  EXPECT_TRUE(elab_res.has_value());
  if (!elab_res.has_value()) {
    return;
  }
  EXPECT_EQ(elab_res->roots.size(), size_t{1});
  const auto& checks = elab_res->roots[0].TimingChecks();
  EXPECT_EQ(checks.size(), size_t{10});
  for (const auto& c : checks) {
    EXPECT_EQ(c.notifier, std::string("notif"));
    EXPECT_TRUE(c.notifier_valid);
  }

  // Negative 1: undeclared notifier must fail sema.
  const std::string undecl_notif = R"(
module bad_undecl (input logic clk, input logic d, output logic q);
  always_ff @(posedge clk) q <= d;
  specify
    $setup(d, posedge clk, 2, missing_notifier);
  endspecify
endmodule
)";
  auto bad1 = ParseAndElab(undecl_notif);
  EXPECT_TRUE(!bad1.has_value());
  if (!bad1.has_value()) {
    EXPECT_TRUE(bad1.error().message.find("missing_notifier") != std::string::npos);
  }

  // Negative 2: multi-bit notifier variable must fail sema.
  const std::string wide_notif = R"(
module bad_wide (input logic clk, input logic d, output logic q);
  logic [3:0] wide_n;
  always_ff @(posedge clk) q <= d;
  specify
    $hold(posedge clk, d, 2, wide_n);
  endspecify
endmodule
)";
  auto bad2 = ParseAndElab(wide_notif);
  EXPECT_TRUE(!bad2.has_value());
  if (!bad2.has_value()) {
    EXPECT_TRUE(bad2.error().message.find("1-bit") != std::string::npos);
  }

  // Negative 3: `wire` net notifier must fail sema (must be a 1-bit reg/var).
  const std::string wire_notif = R"(
module bad_wire (input logic clk, input logic d, output logic q);
  wire w_notif;
  always_ff @(posedge clk) q <= d;
  specify
    $setup(d, posedge clk, 2, w_notif);
  endspecify
endmodule
)";
  auto bad3 = ParseAndElab(wire_notif);
  EXPECT_TRUE(!bad3.has_value());
  if (!bad3.has_value()) {
    EXPECT_TRUE(bad3.error().message.find("not a net") != std::string::npos);
  }
}

// =============================================================================
// 2. Negative Timing-Check Delayed Internal Signals Metadata (IEEE 1800-2023 §31.9)
// =============================================================================
void TestNegativeTimingCheckDelayedSignalsMetadata() {
  const std::string neg_sv = R"(
module dff_neg_tchk (
  input  logic clk,
  input  logic rst_n,
  input  logic d,
  output logic q
);
  reg notif;
  wire d_clk;
  wire d_d;
  wire d_rst_n;
  always_ff @(posedge clk or negedge rst_n) begin
    if (!rst_n) q <= 1'b0;
    else        q <= d;
  end
  specify
    $setuphold(posedge clk, d, -2, 5, notif, , , d_clk, d_d);
    $recrem(posedge rst_n, posedge clk, -1, 4, notif, , , d_rst_n, d_clk);
  endspecify
endmodule
)";

  auto elab = ParseAndElab(neg_sv);
  EXPECT_TRUE(elab.has_value());
  if (!elab.has_value()) {
    return;
  }
  const auto& tcs = elab->roots[0].TimingChecks();
  EXPECT_EQ(tcs.size(), size_t{2});
  if (tcs.size() == 2) {
    EXPECT_EQ(tcs[0].kind, sv::syntax::TimingCheckKind::kSetuphold);
    EXPECT_TRUE(tcs[0].has_negative_limit);
    EXPECT_TRUE(tcs[0].limit1.has_value() && std::abs(*tcs[0].limit1 - (-2.0)) < 1e-9);
    EXPECT_TRUE(tcs[0].limit2.has_value() && std::abs(*tcs[0].limit2 - 5.0) < 1e-9);
    EXPECT_EQ(tcs[0].delayed_reference, std::string("d_clk"));
    EXPECT_EQ(tcs[0].delayed_data, std::string("d_d"));
    EXPECT_TRUE(tcs[0].has_delayed_signals);
    EXPECT_TRUE(tcs[0].notifier_valid);

    EXPECT_EQ(tcs[1].kind, sv::syntax::TimingCheckKind::kRecrem);
    EXPECT_TRUE(tcs[1].has_negative_limit);
    EXPECT_TRUE(tcs[1].limit1.has_value() && std::abs(*tcs[1].limit1 - (-1.0)) < 1e-9);
    EXPECT_TRUE(tcs[1].limit2.has_value() && std::abs(*tcs[1].limit2 - 4.0) < 1e-9);
    EXPECT_EQ(tcs[1].delayed_reference, std::string("d_rst_n"));
    EXPECT_EQ(tcs[1].delayed_data, std::string("d_clk"));
    EXPECT_TRUE(tcs[1].has_delayed_signals);
  }

  // Negative 1: negative limit on `$setup` (unsupported for negative limits).
  const std::string bad_neg_setup = R"(
module bad_neg_setup (input logic clk, input logic d, output logic q);
  reg notif;
  always_ff @(posedge clk) q <= d;
  specify
    $setup(d, posedge clk, -2, notif);
  endspecify
endmodule
)";
  EXPECT_TRUE(!ParseAndElab(bad_neg_setup).has_value());

  // Negative 2: invalid negative timing window (`limit1 + limit2 <= 0`) on `$setuphold`.
  const std::string bad_window = R"(
module bad_window (input logic clk, input logic d, output logic q);
  reg notif;
  always_ff @(posedge clk) q <= d;
  specify
    $setuphold(posedge clk, d, -5, 4, notif, , , d_clk, d_d);
  endspecify
endmodule
)";
  auto bw = ParseAndElab(bad_window);
  EXPECT_TRUE(!bw.has_value());
  if (!bw.has_value()) {
    EXPECT_TRUE(bw.error().message.find("limit1 + limit2 > 0") != std::string::npos);
  }
}

// =============================================================================
// 3. SDF-to-Elaborated-Hierarchy Scope Resolution Diagnostics (IEEE 1497-2001)
// =============================================================================
void TestSdfHierarchyScopeResolutionDiagnostics() {
  const std::string design_sv = R"(
module dff_neg (
  input  logic clk,
  input  logic d,
  output logic q
);
  reg notif;
  always_ff @(posedge clk) q <= d;
  specify
    $setuphold(posedge clk, d, -1, 4, notif, , , d_clk, d_d);
  endspecify
endmodule

module dff_plain (
  input  logic clk,
  input  logic d,
  output logic q
);
  reg notif;
  always_ff @(posedge clk) q <= d;
  specify
    $setuphold(posedge clk, d, 2, 2, notif);
  endspecify
endmodule

module sub_bus (
  input  logic clk,
  input  logic d,
  output logic q0,
  output logic q1
);
  dff_neg   u_ff_neg   (.clk(clk), .d(d), .q(q0));
  dff_plain u_ff_plain (.clk(clk), .d(d), .q(q1));
endmodule

module top (
  input  logic clk,
  input  logic d,
  output logic y0,
  output logic y1
);
  sub_bus \u_bus[0] (.clk(clk), .d(d), .q0(y0), .q1(y1));
endmodule
)";

  auto design = ParseAndElab(design_sv, "top");
  EXPECT_TRUE(design.has_value());
  if (!design.has_value()) {
    return;
  }

  // Positive SDF: matches escaped identifier `\u_bus[0]` with `/` divider AND valid negative limit.
  const std::string ok_sdf = R"(
(DELAYFILE
  (SDFVERSION "4.0")
  (DIVIDER /)
  (CELL
    (CELLTYPE "dff_neg")
    (INSTANCE \u_bus[0]/u_ff_neg)
    (DELAY
      (ABSOLUTE
        (IOPATH (posedge clk) q (0.1:0.2:0.3) (0.1:0.2:0.3))
      )
    )
    (TIMINGCHECK
      (SETUPHOLD d (posedge clk) (-0.5:-0.5:-0.5) (2.0:2.0:2.0))
    )
  )
)
)";
  auto parsed_ok = sv::sema::ParseSdfText(ok_sdf);
  EXPECT_TRUE(parsed_ok.has_value());
  if (parsed_ok.has_value()) {
    sv::DiagnosticBag bag;
    const auto match = sv::sema::MatchSdfToDesign(*parsed_ok, *design, "top", &bag);
    EXPECT_EQ(match.matched_cells.size(), size_t{1});
    EXPECT_TRUE(!match.HasDiagnostics());
    EXPECT_TRUE(!bag.HasErrors());
  }

  // Also test `.` hierarchy divider with escaped brackets `u_bus\[0\]`.
  const std::string dot_sdf = R"(
(DELAYFILE
  (DIVIDER .)
  (CELL
    (CELLTYPE "dff_plain")
    (INSTANCE top.u_bus\[0\].u_ff_plain)
    (TIMINGCHECK
      (SETUPHOLD d (posedge clk) (1.0:1.0:1.0) (1.0:1.0:1.0))
    )
  )
)
)";
  auto parsed_dot = sv::sema::ParseSdfText(dot_sdf);
  EXPECT_TRUE(parsed_dot.has_value());
  if (parsed_dot.has_value()) {
    const auto match = sv::sema::MatchSdfToDesign(*parsed_dot, *design);
    EXPECT_EQ(match.matched_cells.size(), size_t{1});
    EXPECT_TRUE(!match.HasDiagnostics());
  }

  // Negative SDF exercising all 4 diagnostic kinds:
  //   1. Unannotated cell (nonexistent instance)
  //   2. Celltype mismatch
  //   3. Missing port (`no_such_port`)
  //   4. Negative-limit conflicts: missing delayed signals on `dff_plain` AND `limit1 + limit2 <=
  //   0`
  const std::string bad_sdf = R"(
(DELAYFILE
  (DIVIDER /)
  (CELL
    (CELLTYPE "dff_neg")
    (INSTANCE \u_bus[0]/u_ghost_ff)
  )
  (CELL
    (CELLTYPE "wrong_cell_type")
    (INSTANCE \u_bus[0]/u_ff_neg)
  )
  (CELL
    (CELLTYPE "dff_plain")
    (INSTANCE \u_bus[0]/u_ff_plain)
    (DELAY
      (ABSOLUTE
        (IOPATH no_such_port q (0.1:0.1:0.1))
      )
    )
    (TIMINGCHECK
      (SETUPHOLD d (posedge clk) (-0.5:-0.5:-0.5) (2.0:2.0:2.0))
    )
  )
  (CELL
    (CELLTYPE "dff_neg")
    (INSTANCE \u_bus[0]/u_ff_neg)
    (TIMINGCHECK
      (SETUPHOLD d (posedge clk) (-3.0:-3.0:-3.0) (2.0:2.0:2.0))
    )
  )
)
)";
  auto parsed_bad = sv::sema::ParseSdfText(bad_sdf);
  EXPECT_TRUE(parsed_bad.has_value());
  if (parsed_bad.has_value()) {
    sv::DiagnosticBag bag;
    const auto match = sv::sema::MatchSdfToDesign(*parsed_bad, *design, "top", &bag);
    EXPECT_TRUE(bag.HasErrors());
    bool saw_unannotated = false;
    bool saw_celltype = false;
    bool saw_missing_port = false;
    size_t neg_conflicts = 0;
    for (const auto& d : match.diagnostics) {
      switch (d.kind) {
        case sv::sema::SdfDiagKind::kUnannotatedCell:
          saw_unannotated = true;
          break;
        case sv::sema::SdfDiagKind::kCellTypeMismatch:
          saw_celltype = true;
          break;
        case sv::sema::SdfDiagKind::kMissingPort:
          saw_missing_port = true;
          break;
        case sv::sema::SdfDiagKind::kNegativeLimitConflict:
          ++neg_conflicts;
          break;
      }
    }
    EXPECT_TRUE(saw_unannotated);
    EXPECT_TRUE(saw_celltype);
    EXPECT_TRUE(saw_missing_port);
    EXPECT_EQ(neg_conflicts, size_t{2});
  }
}

// =============================================================================
// 4. IEEE 1735-2014 Protected-Envelope Decryption & Zero-Leak Redaction
// =============================================================================
void TestIp1735ProtectedEnvelopeDecryptionAndRedaction() {
  const std::vector<uint8_t> aes_key = {0x03, 0x0e, 0x19, 0x24, 0x2f, 0x3a, 0x45, 0x50,
                                        0x5b, 0x66, 0x71, 0x7c, 0x87, 0x92, 0x9d, 0xa8};
  const std::vector<uint8_t> xor_key = {'s', 'v', 'l', 'a', 'n', 'g', '_', 'k', 'e', 'y', '2', '4'};
  const std::array<uint8_t, 16> iv = {0x10, 0x21, 0x32, 0x43, 0x54, 0x65, 0x76, 0x87,
                                      0x98, 0xa9, 0xba, 0xcb, 0xdc, 0xed, 0xfe, 0x0f};

  const std::string secret_sv = R"(
module secret_ip (
  input  logic       clk,
  input  logic [7:0] din,
  output logic [7:0] dout
);
  logic [7:0] secret_cipher_round_reg_99;
  always_ff @(posedge clk) begin
    secret_cipher_round_reg_99 <= din ^ 8'h5A;
    dout <= secret_cipher_round_reg_99;
  end
endmodule
)";

  sv::syntax::ProtectRights locked_rights;
  locked_rights.error_handling = sv::syntax::ProtectErrorHandling::kRedacted;
  locked_rights.debug_allowed = false;
  locked_rights.viewports = {{"dout", "read"}};
  locked_rights.decrypt_license = "ip_aes_license";

  auto aes_env = sv::syntax::EncryptProtectEnvelope("acme_ip", "k_aes128", "aes128-cbc",
                                                    sv::syntax::ProtectEncoding::kBase64, aes_key,
                                                    iv, locked_rights, secret_sv);
  EXPECT_TRUE(aes_env.has_value());

  auto xor_env = sv::syntax::EncryptProtectEnvelope("acme_ip", "k_xor_raw", "xor-cbc",
                                                    sv::syntax::ProtectEncoding::kRaw, xor_key, iv,
                                                    sv::syntax::ProtectRights{}, secret_sv);
  EXPECT_TRUE(xor_env.has_value());
  if (!aes_env.has_value() || !xor_env.has_value()) {
    return;
  }

  auto make_store = [&](bool grant_license) {
    auto store = std::make_shared<sv::syntax::ProtectKeyStore>();
    store->resolve_key =
        [aes_key,
         xor_key](const sv::syntax::ProtectKeyRequest& req) -> std::optional<std::vector<uint8_t>> {
      if (req.key_owner == "acme_ip" && req.key_name == "k_aes128") {
        return aes_key;
      }
      if (req.key_owner == "acme_ip" && req.key_name == "k_xor_raw") {
        return xor_key;
      }
      return std::nullopt;
    };
    store->check_license = [grant_license](std::string_view lic) {
      return grant_license && lic == "ip_aes_license";
    };
    return store;
  };

  // 1. Positive AES-128-CBC (Base64) in-memory decryption: parses & elaborates with zero plaintext
  //    retained in `SourceManager`.
  {
    sv::syntax::SourceManager sm;
    const uint32_t fid = sm.AddBuffer("secret_aes.sv", *aes_env);
    sv::syntax::PreprocessOptions pp_opts;
    pp_opts.protect_key_store = make_store(true);
    sv::syntax::Preprocessor pp(sm, pp_opts);
    auto pp_out = pp.PreprocessFiles({fid});
    EXPECT_TRUE(pp_out.has_value());
    if (pp_out.has_value()) {
      EXPECT_EQ(pp_out->protected_regions.size(), size_t{1});
      EXPECT_TRUE(pp_out->protected_regions[0].decrypted);
      EXPECT_TRUE(pp_out->protected_regions[0].rights.HasViewport("dout", "read"));
      EXPECT_TRUE(
          !pp_out->protected_regions[0].rights.HasViewport("secret_cipher_round_reg_99", "read"));
      // Verify SourceManager never contains decrypted plaintext.
      const sv::syntax::SourceFile* sf = sm.GetFile(fid);
      EXPECT_TRUE(sf != nullptr);
      EXPECT_TRUE(sf->content.find("secret_cipher_round_reg_99") == std::string::npos);

      auto cu = sv::syntax::ParseTokens(*pp_out, {}, &sm);
      EXPECT_TRUE(cu.has_value());
      if (cu.has_value()) {
        auto elab = sv::sema::Elaborate(*cu);
        EXPECT_TRUE(elab.has_value());
        if (elab.has_value()) {
          EXPECT_EQ(elab->roots[0].module_name, std::string("secret_ip"));
        }
      }
    }
  }

  // 2. Positive XOR-CBC (Raw) in-memory decryption.
  {
    sv::syntax::SourceManager sm;
    sv::syntax::PreprocessOptions pp_opts;
    pp_opts.protect_key_store = make_store(true);
    auto cu = sv::syntax::ParseSourceString(sm, "secret_xor.sv", *xor_env, pp_opts);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      EXPECT_EQ(cu->modules[0].name, std::string("secret_ip"));
    }
  }

  // 3. Negative license check: denied license blocks decryption and emits redacted diagnostic.
  {
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag bag;
    sv::syntax::PreprocessOptions pp_opts;
    pp_opts.protect_key_store = make_store(false);
    pp_opts.diagnostics = &bag;
    auto cu = sv::syntax::ParseSourceString(sm, "unlic.sv", *aes_env, pp_opts, {}, &bag);
    EXPECT_TRUE(!cu.has_value());
    EXPECT_TRUE(bag.HasErrors());
    for (const auto& d : bag.Diagnostics()) {
      EXPECT_EQ(d.message, std::string(sv::syntax::kRedactedProtectedDiag));
      EXPECT_TRUE(d.message.find("ip_aes_license") == std::string::npos);
    }
  }

  // 4. Zero-leak security test: syntax error inside protected IP MUST redact diagnostic message,
  //    column, notes, suggestions, and `RenderHuman` snippet when rights forbid disclosure.
  const std::string buggy_secret = R"(
module secret_broken (
  input logic clk
);
  logic secret_cipher_round_reg_99 = ???;
endmodule
)";
  auto buggy_env = sv::syntax::EncryptProtectEnvelope("acme_ip", "k_aes128", "aes128-cbc",
                                                      sv::syntax::ProtectEncoding::kBase64, aes_key,
                                                      iv, locked_rights, buggy_secret);
  EXPECT_TRUE(buggy_env.has_value());
  if (buggy_env.has_value()) {
    sv::syntax::SourceManager sm;
    const uint32_t fid = sm.AddBuffer("buggy_ip.sv", *buggy_env);
    sv::DiagnosticBag bag;
    sv::syntax::PreprocessOptions pp_opts;
    pp_opts.protect_key_store = make_store(true);
    pp_opts.diagnostics = &bag;
    sv::syntax::Preprocessor pp(sm, pp_opts);
    auto pp_out = pp.PreprocessFiles({fid});
    EXPECT_TRUE(pp_out.has_value());
    if (pp_out.has_value()) {
      auto cu = sv::syntax::ParseTokens(*pp_out, {}, &sm, &bag);
      EXPECT_TRUE(!cu.has_value() || bag.HasErrors());
      if (!cu.has_value()) {
        EXPECT_EQ(cu.error().message, std::string(sv::syntax::kRedactedProtectedDiag));
        EXPECT_TRUE(cu.error().message.find("secret_cipher_round_reg_99") == std::string::npos);
      }
      for (const auto& d : bag.Diagnostics()) {
        EXPECT_EQ(d.message, std::string(sv::syntax::kRedactedProtectedDiag));
        EXPECT_EQ(d.span.column, uint32_t{0});
        EXPECT_TRUE(d.message.find("secret_cipher_round_reg_99") == std::string::npos);
      }
      sv::SourceLookup lookup =
          sv::syntax::MakeProtectedSourceLookup(sm.MakeSourceLookup(), pp_out->protected_regions);
      const std::string rendered = sv::RenderHuman(bag, lookup, false);
      EXPECT_TRUE(rendered.find("secret_cipher_round_reg_99") == std::string::npos);
      EXPECT_TRUE(rendered.find("???") == std::string::npos);
    }
  }

  // 5. Explicit `debug = true` + `error_handling = "plain"` discloses diagnostic details.
  sv::syntax::ProtectRights plain_rights;
  plain_rights.error_handling = sv::syntax::ProtectErrorHandling::kPlain;
  plain_rights.debug_allowed = true;
  auto plain_env = sv::syntax::EncryptProtectEnvelope("acme_ip", "k_aes128", "aes128-cbc",
                                                      sv::syntax::ProtectEncoding::kBase64, aes_key,
                                                      iv, plain_rights, buggy_secret);
  EXPECT_TRUE(plain_env.has_value());
  if (plain_env.has_value()) {
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag bag;
    sv::syntax::PreprocessOptions pp_opts;
    pp_opts.protect_key_store = make_store(true);
    auto cu = sv::syntax::ParseSourceString(sm, "plain_ip.sv", *plain_env, pp_opts, {}, &bag);
    EXPECT_TRUE(!cu.has_value());
    EXPECT_TRUE(bag.HasErrors());
    bool has_non_redacted = false;
    for (const auto& d : bag.Diagnostics()) {
      if (d.message != sv::syntax::kRedactedProtectedDiag) {
        has_non_redacted = true;
      }
    }
    EXPECT_TRUE(has_non_redacted);
  }
}

}  // namespace

int main() {
  TestTimingCheckNotifierAstAndSemaValidation();
  TestNegativeTimingCheckDelayedSignalsMetadata();
  TestSdfHierarchyScopeResolutionDiagnostics();
  TestIp1735ProtectedEnvelopeDecryptionAndRedaction();

  if (g_failures != 0) {
    std::fprintf(stderr, "sv_gls_timing_sdf_ip_protect_test: %d failure(s)\n", g_failures);
    return 1;
  }
  std::printf("sv_gls_timing_sdf_ip_protect_test: all tests passed\n");
  return 0;
}
