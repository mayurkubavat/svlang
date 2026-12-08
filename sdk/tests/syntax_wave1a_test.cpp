#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "sv/base/diagnostic.hpp"
#include "sv/base/vfs.hpp"
#include "sv/sema/elab.hpp"
#include "sv/syntax/ast.hpp"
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

// =============================================================================
// P1: O(1) incremental Scanner::MakeLoc + UTF-8 BOM handling
// =============================================================================

void TestP1LargeSnippetMakeLocAndBom() {
  // Build a 10,000-line snippet to verify incremental cursor MakeLoc stays linear and accurate.
  constexpr uint32_t kLines = 10'000;
  std::string big;
  big.reserve(size_t{kLines} * 14u);
  for (uint32_t i = 0; i < kLines; ++i) {
    big += "logic sig_";
    big += std::to_string(i);
    big += ";\n";
  }

  const sv::SourceLoc origin{.file = 1, .line = 1, .column = 1};
  const auto t0 = std::chrono::steady_clock::now();
  auto toks = sv::syntax::LexSnippet(big, origin);
  const auto elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
          .count();
  EXPECT_TRUE(toks.has_value());
  if (toks.has_value()) {
    // 3 tokens per line (`logic`, `sig_i`, `;`) + 1 EOF.
    EXPECT_TRUE(toks->size() == size_t{kLines} * 3u + 1u);
    EXPECT_TRUE((*toks)[0].loc.line == 1u);
    EXPECT_TRUE((*toks)[0].loc.column == 1u);
    EXPECT_TRUE((*toks)[1].loc.line == 1u);
    EXPECT_TRUE((*toks)[1].loc.column == 7u);
    const size_t last_line_tok = (size_t{kLines} - 1u) * 3u;
    EXPECT_TRUE((*toks)[last_line_tok].loc.line == kLines);
    EXPECT_TRUE((*toks)[last_line_tok].loc.column == 1u);
    EXPECT_TRUE((*toks)[last_line_tok + 1].loc.line == kLines);
    EXPECT_TRUE((*toks)[last_line_tok + 1].loc.column == 7u);
    // Sanity performance bound: linear scan of 10k lines should be well under 2 seconds even in
    // unoptimized Debug builds.
    EXPECT_TRUE(elapsed_ms < 2000);
  }

  // UTF-8 BOM lossless trivia round-trip + clean parsing with directive on line 1.
  const std::string bom = "\xEF\xBB\xBF";
  const std::string src_with_bom = bom + "module bom_mod;\n  logic a;\nendmodule\n";
  sv::syntax::SourceManager sm;
  const uint32_t fid = sm.AddBuffer("bom.sv", src_with_bom);

  // Without trivia capture: BOM skipped cleanly.
  auto lex_plain = sv::syntax::LexBuffer(sm, fid);
  EXPECT_TRUE(lex_plain.has_value());
  if (lex_plain.has_value()) {
    EXPECT_TRUE(!lex_plain->empty());
    EXPECT_TRUE((*lex_plain)[0].kind == sv::syntax::TokenKind::kKwModule);
  }

  // With trivia capture: BOM emitted as TriviaKind::kWhitespace and round-trips losslessly.
  auto lex_trivia = sv::syntax::LexBuffer(sm, fid, 0, 0, nullptr, {.capture_trivia = true});
  EXPECT_TRUE(lex_trivia.has_value());
  if (lex_trivia.has_value()) {
    EXPECT_TRUE(!lex_trivia->empty());
    EXPECT_TRUE(!(*lex_trivia)[0].leading_trivia.empty());
    EXPECT_TRUE((*lex_trivia)[0].leading_trivia[0].kind == sv::syntax::TriviaKind::kWhitespace);
    EXPECT_TRUE((*lex_trivia)[0].leading_trivia[0].text == bom);
    EXPECT_TRUE(sv::syntax::ReconstructSource(*lex_trivia) == src_with_bom);
  }

  // Full preprocess + parse when BOM precedes a directive on line 1.
  sv::syntax::SourceManager sm2;
  const std::string pp_bom = bom + "`define W 8\nmodule m; logic [`W-1:0] d; endmodule\n";
  auto cu = sv::syntax::ParseSourceString(sm2, "bom_pp.sv", pp_bom);
  EXPECT_TRUE(cu.has_value());
  if (cu.has_value()) {
    EXPECT_TRUE(cu->modules.size() == 1u);
    EXPECT_TRUE(cu->modules[0].name == "m");
  }
}

// =============================================================================
// P2: SourceManager VfsSnapshot, Path Dedup, and Include-Dir Cache
// =============================================================================

void TestP2SourceManagerVfsDedupAndDirCache() {
  // 1. VFS overlay + path dedup + VFS snapshot replacement.
  sv::VfsOverlay overlay;
  overlay.SetFile("vproj/rtl/top.sv",
                  "`include \"local_defs.svh\"\n"
                  "`include \"inc_macros.svh\"\n"
                  "module vtop; logic [`LOCAL_W-1:0] x; logic [`INC_W-1:0] y; endmodule\n");
  overlay.SetFile("vproj/rtl/local_defs.svh", "`define LOCAL_W 16\n");
  overlay.SetFile("vproj/inc/inc_macros.svh", "`define INC_W 32\n");
  auto snap1 = overlay.Freeze(1);

  sv::syntax::SourceManager sm;
  sm.SetVfsSnapshot(snap1);
  sm.AddIncludeDir("vproj/inc");

  auto fid1 = sm.LoadFile("vproj/rtl/top.sv");
  auto fid2 = sm.LoadFile("./vproj/rtl/sub/../top.sv");
  EXPECT_TRUE(fid1.has_value());
  EXPECT_TRUE(fid2.has_value());
  if (fid1.has_value() && fid2.has_value()) {
    EXPECT_TRUE(*fid1 == *fid2);
    EXPECT_TRUE(sm.Files().size() == 1u);

    sv::syntax::Preprocessor pp(sm);
    auto pp_out = pp.PreprocessFiles({*fid1});
    EXPECT_TRUE(pp_out.has_value());
    if (pp_out.has_value()) {
      auto cu = sv::syntax::ParseTokens(*pp_out, {}, &sm);
      EXPECT_TRUE(cu.has_value());
      if (cu.has_value()) {
        EXPECT_TRUE(cu->modules.size() == 1u);
        EXPECT_TRUE(cu->modules[0].name == "vtop");
      }
    }
    // Reloading an already-included VFS header deduplicates to the same file_id.
    const size_t files_before = sm.Files().size();
    auto inc_again = sm.LoadInclude("local_defs.svh", *fid1, sv::SourceLoc::Unknown());
    EXPECT_TRUE(inc_again.has_value());
    EXPECT_TRUE(sm.Files().size() == files_before);
  }

  // Replacing the VFS snapshot invalidates path dedup and serves updated content.
  overlay.SetFile("vproj/rtl/local_defs.svh", "`define LOCAL_W 64\n", sv::Durability::kLow, 2);
  auto snap2 = overlay.Freeze(2);
  sm.SetVfsSnapshot(snap2);
  auto updated_fid = sm.LoadFile("vproj/rtl/local_defs.svh");
  EXPECT_TRUE(updated_fid.has_value());
  if (updated_fid.has_value()) {
    const auto* sf = sm.GetFile(*updated_fid);
    EXPECT_TRUE(sf != nullptr && sf->content.find("64") != std::string::npos);
  }

  // AddBuffer keeps appending distinct buffers as before.
  const uint32_t b1 = sm.AddBuffer("mem.sv", "module a; endmodule");
  const uint32_t b2 = sm.AddBuffer("mem.sv", "module b; endmodule");
  EXPECT_TRUE(b1 != b2);

  // 2. Disk include-dir cache + path dedup + non-existent include dir (no exceptions).
  const std::filesystem::path tmp_root =
      std::filesystem::temp_directory_path() / "svlang_wave1a_dir_cache_test";
  std::error_code ec;
  std::filesystem::remove_all(tmp_root, ec);
  std::filesystem::create_directories(tmp_root / "inc_a", ec);
  std::filesystem::create_directories(tmp_root / "inc_b", ec);
  {
    std::ofstream f(tmp_root / "inc_a" / "hdr_a.svh");
    f << "`define HDR_A 1\n";
  }
  {
    std::ofstream f(tmp_root / "inc_b" / "hdr_b.svh");
    f << "`define HDR_B 2\n";
  }

  sv::syntax::SourceManager disk_sm;
  disk_sm.AddIncludeDir(tmp_root / "nonexistent_dir");
  disk_sm.AddIncludeDir(tmp_root / "inc_a");
  disk_sm.AddIncludeDir(tmp_root / "inc_b");
  const uint32_t top_id = disk_sm.AddBuffer("top.sv", "");

  auto ha1 = disk_sm.LoadInclude("hdr_a.svh", top_id, sv::SourceLoc::Unknown());
  auto hb1 = disk_sm.LoadInclude("hdr_b.svh", top_id, sv::SourceLoc::Unknown());
  auto ha2 = disk_sm.LoadInclude("hdr_a.svh", top_id, sv::SourceLoc::Unknown());
  auto missing = disk_sm.LoadInclude("does_not_exist.svh", top_id, sv::SourceLoc::Unknown());
  EXPECT_TRUE(ha1.has_value());
  EXPECT_TRUE(hb1.has_value());
  EXPECT_TRUE(ha2.has_value());
  EXPECT_TRUE(!missing.has_value());
  if (ha1.has_value() && ha2.has_value()) {
    EXPECT_TRUE(*ha1 == *ha2);
  }
  EXPECT_TRUE(disk_sm.Files().size() == 3u);  // top.sv + hdr_a.svh + hdr_b.svh

  std::filesystem::remove_all(tmp_root, ec);
}

// =============================================================================
// P3: Gated VCS/Vera Wildcard Equality Operators (`=?=`, `!?=`)
// =============================================================================

void TestP3VcsCompatWildcardOps() {
  const std::string src = "a =?= b; c !?= d;";
  sv::syntax::SourceManager sm;
  const uint32_t fid = sm.AddBuffer("vcs_ops.sv", src);

  // Off by default (strict IEEE 1800).
  auto strict_toks = sv::syntax::LexBuffer(sm, fid);
  EXPECT_TRUE(strict_toks.has_value());
  if (strict_toks.has_value()) {
    bool saw_wildeq = false;
    bool saw_wildneq = false;
    for (const auto& t : *strict_toks) {
      if (t.kind == sv::syntax::TokenKind::kEqEqQ) {
        saw_wildeq = true;
      }
      if (t.kind == sv::syntax::TokenKind::kBangEqQ) {
        saw_wildneq = true;
      }
    }
    EXPECT_TRUE(!saw_wildeq);
    EXPECT_TRUE(!saw_wildneq);
  }

  // Enabled in LexBuffer.
  auto vcs_toks = sv::syntax::LexBuffer(sm, fid, 0, 0, nullptr, {.vcs_compat_ops = true});
  EXPECT_TRUE(vcs_toks.has_value());
  if (vcs_toks.has_value()) {
    bool saw_wildeq = false;
    bool saw_wildneq = false;
    for (const auto& t : *vcs_toks) {
      if (t.kind == sv::syntax::TokenKind::kEqEqQ && t.text == "=?=") {
        saw_wildeq = true;
      }
      if (t.kind == sv::syntax::TokenKind::kBangEqQ && t.text == "!?=") {
        saw_wildneq = true;
      }
    }
    EXPECT_TRUE(saw_wildeq);
    EXPECT_TRUE(saw_wildneq);
  }

  // End-to-end through Preprocessor + Parser.
  const std::string mod_src =
      "module vcs_m(input logic [3:0] a, b, output logic y);\n"
      "  assign y = (a =?= 4'b1x0z) && (b !?= 4'b00?\?);\n"
      "endmodule\n";
  sv::syntax::SourceManager sm_strict;
  auto strict_cu = sv::syntax::ParseSourceString(sm_strict, "strict.sv", mod_src);
  EXPECT_TRUE(!strict_cu.has_value());

  sv::syntax::SourceManager sm_vcs;
  sv::syntax::PreprocessOptions pp_opts;
  pp_opts.vcs_compat_ops = true;
  auto vcs_cu = sv::syntax::ParseSourceString(sm_vcs, "vcs.sv", mod_src, pp_opts);
  EXPECT_TRUE(vcs_cu.has_value());
  if (vcs_cu.has_value()) {
    EXPECT_TRUE(vcs_cu->modules.size() == 1u);
    EXPECT_TRUE(vcs_cu->modules[0].items.size() == 1u);
    const auto* ca =
        std::get_if<sv::syntax::ContinuousAssignDecl>(&vcs_cu->modules[0].items[0].node);
    EXPECT_TRUE(ca != nullptr);
    if (ca != nullptr) {
      const auto* top_and = std::get_if<sv::syntax::BinaryExpr>(&ca->rhs->node);
      EXPECT_TRUE(top_and != nullptr && top_and->op == sv::syntax::BinaryOp::kLogAnd);
      if (top_and != nullptr) {
        const auto* lhs_op = std::get_if<sv::syntax::BinaryExpr>(&top_and->lhs->node);
        const auto* rhs_op = std::get_if<sv::syntax::BinaryExpr>(&top_and->rhs->node);
        EXPECT_TRUE(lhs_op != nullptr && lhs_op->op == sv::syntax::BinaryOp::kWildEq);
        EXPECT_TRUE(rhs_op != nullptr && rhs_op->op == sv::syntax::BinaryOp::kWildNeq);
      }
    }
  }
}

// =============================================================================
// P4: ParseTokensRecovering()
// =============================================================================

void TestP4ParseTokensRecovering() {
  const std::string broken_src =
      "module first_ok;\n"
      "  logic a;\n"
      "endmodule\n"
      "\n"
      "module has_err;\n"
      "  logic before_err;\n"
      "  assign = ; // syntax error\n"
      "  logic after_err;\n"
      "endmodule\n"
      "\n"
      "package ok_pkg;\n"
      "  typedef logic [7:0] byte_t;\n"
      "endpackage\n"
      "\n"
      "module last_ok;\n"
      "  logic z;\n"
      "endmodule\n";

  sv::syntax::SourceManager sm;
  const uint32_t fid = sm.AddBuffer("recover.sv", broken_src);
  sv::syntax::Preprocessor pp(sm);
  auto pp_out = pp.PreprocessFiles({fid});
  EXPECT_TRUE(pp_out.has_value());
  if (!pp_out.has_value()) {
    return;
  }

  // Existing ParseTokens still returns std::unexpected on syntax errors.
  sv::DiagnosticBag legacy_diags;
  auto legacy_res = sv::syntax::ParseTokens(*pp_out, {}, &sm, &legacy_diags);
  EXPECT_TRUE(!legacy_res.has_value());
  EXPECT_TRUE(legacy_diags.HasErrors());

  // ParseTokensRecovering returns best-effort partial AST preserving sibling decls & modules.
  sv::DiagnosticBag rec_diags;
  sv::syntax::RecoveringParseResult rec =
      sv::syntax::ParseTokensRecovering(*pp_out, {}, &sm, rec_diags);
  EXPECT_TRUE(rec.had_errors);
  EXPECT_TRUE(rec_diags.HasErrors());
  EXPECT_TRUE(rec.unit.modules.size() == 3u);
  EXPECT_TRUE(rec.unit.packages.size() == 1u);
  if (rec.unit.modules.size() == 3u) {
    EXPECT_TRUE(rec.unit.modules[0].name == "first_ok");
    EXPECT_TRUE(rec.unit.modules[1].name == "has_err");
    EXPECT_TRUE(rec.unit.modules[1].items.size() == 2u);
    EXPECT_TRUE(rec.unit.modules[2].name == "last_ok");
  }
  if (rec.unit.packages.size() == 1u) {
    EXPECT_TRUE(rec.unit.packages[0].name == "ok_pkg");
    EXPECT_TRUE(rec.unit.packages[0].items.size() == 1u);
  }

  // Clean input returns had_errors == false.
  sv::syntax::SourceManager sm_ok;
  const uint32_t ok_fid = sm_ok.AddBuffer("ok.sv", "module clean; logic x; endmodule\n");
  sv::syntax::Preprocessor pp_ok(sm_ok);
  auto pp_ok_out = pp_ok.PreprocessFiles({ok_fid});
  EXPECT_TRUE(pp_ok_out.has_value());
  if (pp_ok_out.has_value()) {
    sv::DiagnosticBag clean_diags;
    auto clean_rec = sv::syntax::ParseTokensRecovering(*pp_ok_out, {}, &sm_ok, clean_diags);
    EXPECT_TRUE(!clean_rec.had_errors);
    EXPECT_TRUE(!clean_diags.HasErrors());
    EXPECT_TRUE(clean_rec.unit.modules.size() == 1u);
  }
}

// =============================================================================
// P5: Standalone `begin [: label] ... end` Generate Blocks & `int`/`integer` Loop Vars
// =============================================================================

void TestP5GenerateBlocksAndIntGenvar() {
  const std::string src =
      "module gen_m;\n"
      "  begin\n"
      "    logic u0;\n"
      "  end\n"
      "  begin : blk_a\n"
      "    logic a0;\n"
      "  end : blk_a\n"
      "  blk_b : begin\n"
      "    logic b0;\n"
      "  end : blk_b\n"
      "  for (int i = 0; i < 2; i++) begin : g_int\n"
      "    logic x;\n"
      "  end\n"
      "  for (integer j = 0; j < 2; j = j + 1) begin : g_integer\n"
      "    logic y;\n"
      "  end\n"
      "  for (genvar k = 0; k < 2; k++) begin : g_genvar\n"
      "    logic z;\n"
      "  end\n"
      "endmodule\n";

  sv::syntax::SourceManager sm;
  auto cu = sv::syntax::ParseSourceString(sm, "gen.sv", src);
  EXPECT_TRUE(cu.has_value());
  if (!cu.has_value()) {
    return;
  }
  EXPECT_TRUE(cu->modules.size() == 1u);
  const auto& items = cu->modules[0].items;
  EXPECT_TRUE(items.size() == 6u);
  if (items.size() == 6u) {
    const auto* g0 = std::get_if<sv::syntax::GenerateIfDecl>(&items[0].node);
    const auto* g1 = std::get_if<sv::syntax::GenerateIfDecl>(&items[1].node);
    const auto* g2 = std::get_if<sv::syntax::GenerateIfDecl>(&items[2].node);
    const auto* f0 = std::get_if<sv::syntax::GenerateForDecl>(&items[3].node);
    const auto* f1 = std::get_if<sv::syntax::GenerateForDecl>(&items[4].node);
    const auto* f2 = std::get_if<sv::syntax::GenerateForDecl>(&items[5].node);
    EXPECT_TRUE(g0 != nullptr && g0->then_label.empty() && g0->then_items.size() == 1u);
    EXPECT_TRUE(g1 != nullptr && g1->then_label == "blk_a" && g1->then_items.size() == 1u);
    EXPECT_TRUE(g2 != nullptr && g2->then_label == "blk_b" && g2->then_items.size() == 1u);
    EXPECT_TRUE(f0 != nullptr && f0->var_name == "i" && f0->block_label == "g_int");
    EXPECT_TRUE(f1 != nullptr && f1->var_name == "j" && f1->block_label == "g_integer");
    EXPECT_TRUE(f2 != nullptr && f2->var_name == "k" && f2->block_label == "g_genvar");
  }

  // Verify elaboration succeeds cleanly on standalone generate blocks and int/integer genvars.
  sv::sema::ElaborateOptions elab_opts;
  elab_opts.top_module = "gen_m";
  auto elab = sv::sema::Elaborate(*cu, elab_opts);
  EXPECT_TRUE(elab.has_value());
}

// =============================================================================
// P6: 6 IEEE 1800 Verification Grammar Additions
// =============================================================================

void TestP6VerificationGrammarAdditions() {
  const std::string src =
      "package my_pkg;\n"
      "  typedef int cfg_t;\n"
      "  class key_c #(type T = int); endclass\n"
      "  class box_c #(type A = int, type B = int); endclass\n"
      "endpackage\n"
      "\n"
      "class verif_c;\n"
      "  import my_pkg::*;\n"
      "  import my_pkg::cfg_t, my_pkg::key_c;\n"
      "\n"
      "  // (b) Scoped parameterized types inside ParseClassParamArgs\n"
      "  my_pkg::box_c #(my_pkg::key_c#(int), .B(my_pkg::key_c#(logic [7:0]))) boxed;\n"
      "\n"
      "  // (c) Parameterized associative-array keys\n"
      "  int map_local [key_c#(cfg_t)];\n"
      "  logic [7:0] map_scoped [my_pkg::key_c#(int)];\n"
      "\n"
      "  rand int x, y, z, w, a, b;\n"
      "  bit en;\n"
      "  int valid_q[$];\n"
      "\n"
      "  // (d) Parenthesized dist constraints\n"
      "  constraint c_dist {\n"
      "    (x dist { 1 := 10, [2:5] :/ 20 });\n"
      "    soft (y dist { 0 := 1, 1 := 3 });\n"
      "    en -> (z dist { 4 := 2, 8 := 6 });\n"
      "    ((a + b) dist { [0:15] := 1 });\n"
      "    ((w dist { 1 := 5, 2 := 5 }));\n"
      "  }\n"
      "\n"
      "  // (e) Set-expression coverpoint bin RHS & (f) Comma-separated transition steps\n"
      "  covergroup cg;\n"
      "    cp_x: coverpoint x {\n"
      "      bins q_bins[] = valid_q;\n"
      "      bins fn_bins[4] = valid_q with (item > 0) iff (en);\n"
      "      bins range_with[] = {[0:15]} with (item % 2 == 0);\n"
      "      bins t1 = (1, 2 => 3);\n"
      "      bins t2 = (1, 2 => 3, 4), (5, [6:7] => 8[*2]);\n"
      "    }\n"
      "  endgroup\n"
      "endclass\n";

  sv::syntax::SourceManager sm;
  sv::syntax::FeatureFlags flags{.enable_crv = true, .enable_coverage = true};
  auto cu = sv::syntax::ParseSourceString(sm, "p6.sv", src, {}, flags);
  EXPECT_TRUE(cu.has_value());
  if (!cu.has_value()) {
    return;
  }

  EXPECT_TRUE(cu->unit_items.size() == 1u);
  const auto* cls = std::get_if<sv::syntax::ClassDecl>(&cu->unit_items[0].node);
  EXPECT_TRUE(cls != nullptr);
  if (cls == nullptr) {
    return;
  }

  // (a) Class-body imports
  EXPECT_TRUE(cls->imports.size() == 3u);
  if (cls->imports.size() == 3u) {
    EXPECT_TRUE(cls->imports[0].package_name == "my_pkg" && cls->imports[0].symbol_name == "*");
    EXPECT_TRUE(cls->imports[1].package_name == "my_pkg" && cls->imports[1].symbol_name == "cfg_t");
    EXPECT_TRUE(cls->imports[2].package_name == "my_pkg" && cls->imports[2].symbol_name == "key_c");
  }

  // (b) Scoped parameterized type args on `boxed`
  EXPECT_TRUE(cls->fields.size() >= 3u);
  if (cls->fields.size() >= 3u) {
    const auto& boxed = cls->fields[0];
    EXPECT_TRUE(boxed.name == "boxed");
    EXPECT_TRUE(boxed.type.class_param_args.size() == 2u);
    if (boxed.type.class_param_args.size() == 2u) {
      EXPECT_TRUE(boxed.type.class_param_args[0].is_type);
      EXPECT_TRUE(boxed.type.class_param_args[0].type_val != nullptr);
      EXPECT_TRUE(boxed.type.class_param_args[0].type_val->package_name == "my_pkg");
      EXPECT_TRUE(boxed.type.class_param_args[0].type_val->type_name == "key_c");
      EXPECT_TRUE(boxed.type.class_param_args[1].param_name == "B");
      EXPECT_TRUE(boxed.type.class_param_args[1].is_type);
      EXPECT_TRUE(boxed.type.class_param_args[1].type_val != nullptr);
      EXPECT_TRUE(boxed.type.class_param_args[1].type_val->package_name == "my_pkg");
      EXPECT_TRUE(boxed.type.class_param_args[1].type_val->type_name == "key_c");
    }

    // (c) Parameterized associative-array keys
    const auto& m1 = cls->fields[1];
    EXPECT_TRUE(m1.name == "map_local");
    EXPECT_TRUE(m1.unpacked_dims.size() == 1u);
    if (m1.unpacked_dims.size() == 1u) {
      EXPECT_TRUE(m1.unpacked_dims[0].kind == sv::syntax::RangeDim::Kind::kAssociative);
      EXPECT_TRUE(m1.unpacked_dims[0].assoc_key_type == "key_c");
    }
    const auto& m2 = cls->fields[2];
    EXPECT_TRUE(m2.name == "map_scoped");
    EXPECT_TRUE(m2.unpacked_dims.size() == 1u);
    if (m2.unpacked_dims.size() == 1u) {
      EXPECT_TRUE(m2.unpacked_dims[0].kind == sv::syntax::RangeDim::Kind::kAssociative);
      EXPECT_TRUE(m2.unpacked_dims[0].assoc_key_type == "my_pkg::key_c");
    }
  }

  // (d) Parenthesized dist constraints
  EXPECT_TRUE(cls->constraints.size() == 1u);
  if (cls->constraints.size() == 1u) {
    const auto& citems = cls->constraints[0].items;
    EXPECT_TRUE(citems.size() == 5u);
    if (citems.size() == 5u) {
      const auto* d0 = std::get_if<sv::syntax::AstDistConstraint>(&citems[0].node);
      const auto* d1 = std::get_if<sv::syntax::AstDistConstraint>(&citems[1].node);
      const auto* imp = std::get_if<sv::syntax::AstImplicationConstraint>(&citems[2].node);
      const auto* d3 = std::get_if<sv::syntax::AstDistConstraint>(&citems[3].node);
      const auto* d4 = std::get_if<sv::syntax::AstDistConstraint>(&citems[4].node);
      EXPECT_TRUE(d0 != nullptr && !d0->is_soft && d0->items.size() == 2u);
      EXPECT_TRUE(d1 != nullptr && d1->is_soft && d1->items.size() == 2u);
      EXPECT_TRUE(imp != nullptr && imp->body.size() == 1u &&
                  std::holds_alternative<sv::syntax::AstDistConstraint>(imp->body[0].node));
      EXPECT_TRUE(d3 != nullptr && d3->items.size() == 1u);
      EXPECT_TRUE(d4 != nullptr && d4->items.size() == 2u);
    }
  }

  // (e) Set-expression coverpoint bin RHS & (f) Comma-separated transition steps
  EXPECT_TRUE(cls->covergroups.size() == 1u);
  if (cls->covergroups.size() == 1u && cls->covergroups[0].coverpoints.size() == 1u) {
    const auto& bins = cls->covergroups[0].coverpoints[0].bins;
    EXPECT_TRUE(bins.size() == 5u);
    if (bins.size() == 5u) {
      // q_bins
      EXPECT_TRUE(bins[0].name == "q_bins" && bins[0].set_expr != nullptr &&
                  bins[0].ranges.empty());
      // fn_bins
      EXPECT_TRUE(bins[1].name == "fn_bins" && bins[1].set_expr != nullptr &&
                  bins[1].with_expr != nullptr && bins[1].iff_expr != nullptr);
      // range_with
      EXPECT_TRUE(bins[2].name == "range_with" && bins[2].set_expr == nullptr &&
                  !bins[2].ranges.empty() && bins[2].with_expr != nullptr);
      // t1: (1, 2 => 3)
      EXPECT_TRUE(bins[3].name == "t1" && bins[3].transitions.size() == 1u);
      if (bins[3].transitions.size() == 1u) {
        EXPECT_TRUE(bins[3].transitions[0].size() == 2u);
        EXPECT_TRUE(bins[3].transitions[0][0].values.size() == 2u);
        EXPECT_TRUE(bins[3].transitions[0][1].values.size() == 1u);
      }
      // t2: (1, 2 => 3, 4), (5, [6:7] => 8[*2])
      EXPECT_TRUE(bins[4].name == "t2" && bins[4].transitions.size() == 2u);
      if (bins[4].transitions.size() == 2u) {
        EXPECT_TRUE(bins[4].transitions[0].size() == 2u);
        EXPECT_TRUE(bins[4].transitions[0][0].values.size() == 2u);
        EXPECT_TRUE(bins[4].transitions[0][1].values.size() == 2u);
        EXPECT_TRUE(bins[4].transitions[1].size() == 2u);
        EXPECT_TRUE(bins[4].transitions[1][0].values.size() == 2u);
        EXPECT_TRUE(bins[4].transitions[1][1].repeat_kind == 1u);
      }
    }
  }
}

// =============================================================================
// P7: Preserve `interface class`, Multiple Bases, & `implements` on `ClassDecl`
// =============================================================================

void TestP7InterfaceClassAndImplements() {
  const std::string src =
      "interface class BaseA; endclass\n"
      "interface class BaseB #(type T = int); endclass\n"
      "interface class BaseC #(int W = 8); endclass\n"
      "interface class Combined extends BaseA, pkg::BaseB#(logic [7:0]), BaseC#(16);\n"
      "  pure virtual function void run();\n"
      "endclass\n"
      "virtual class AbstractParent #(int N = 4); endclass\n"
      "class Concrete extends AbstractParent#(8) implements Combined, pkg::BaseB#(int);\n"
      "  virtual function void run(); endfunction\n"
      "endclass\n";

  sv::syntax::SourceManager sm;
  auto cu = sv::syntax::ParseSourceString(sm, "p7.sv", src);
  EXPECT_TRUE(cu.has_value());
  if (!cu.has_value()) {
    return;
  }
  EXPECT_TRUE(cu->unit_items.size() == 6u);
  if (cu->unit_items.size() != 6u) {
    return;
  }

  const auto* combined = std::get_if<sv::syntax::ClassDecl>(&cu->unit_items[3].node);
  const auto* vparent = std::get_if<sv::syntax::ClassDecl>(&cu->unit_items[4].node);
  const auto* concrete = std::get_if<sv::syntax::ClassDecl>(&cu->unit_items[5].node);
  EXPECT_TRUE(combined != nullptr && vparent != nullptr && concrete != nullptr);
  if (combined == nullptr || vparent == nullptr || concrete == nullptr) {
    return;
  }

  EXPECT_TRUE(combined->is_interface_class);
  EXPECT_TRUE(combined->is_virtual);
  EXPECT_TRUE(combined->base_name == "BaseA");
  EXPECT_TRUE(combined->extra_bases.size() == 2u);
  if (combined->extra_bases.size() == 2u) {
    EXPECT_TRUE(combined->extra_bases[0].name == "pkg::BaseB");
    EXPECT_TRUE(combined->extra_bases[0].param_args.size() == 1u);
    EXPECT_TRUE(combined->extra_bases[1].name == "BaseC");
    EXPECT_TRUE(combined->extra_bases[1].param_args.size() == 1u);
  }

  EXPECT_TRUE(!vparent->is_interface_class);
  EXPECT_TRUE(vparent->is_virtual);

  EXPECT_TRUE(!concrete->is_interface_class);
  EXPECT_TRUE(!concrete->is_virtual);
  EXPECT_TRUE(concrete->base_name == "AbstractParent");
  EXPECT_TRUE(concrete->implements_list.size() == 2u);
  if (concrete->implements_list.size() == 2u) {
    EXPECT_TRUE(concrete->implements_list[0].name == "Combined");
    EXPECT_TRUE(concrete->implements_list[0].param_args.empty());
    EXPECT_TRUE(concrete->implements_list[1].name == "pkg::BaseB");
    EXPECT_TRUE(concrete->implements_list[1].param_args.size() == 1u);
  }
}

// =============================================================================
// A2: Preprocessor Scale Budgets, VfsSnapshot, Provenance Metadata & ResolveCallSiteLoc
// =============================================================================

void TestA2PreprocessorBudgetsMetadataAndCallSite() {
  // 1. Scale budget defaults and 0 = unlimited.
  sv::syntax::PreprocessOptions default_opts;
  EXPECT_TRUE(default_opts.max_macro_expansions == 2'000'000u);
  EXPECT_TRUE(default_opts.max_expanded_bytes == size_t{256} * size_t{1024} * size_t{1024});

  {
    sv::syntax::SourceManager sm;
    const uint32_t fid = sm.AddBuffer("unlim.sv", "`define A 1\nmodule m; int x = `A; endmodule\n");
    sv::syntax::PreprocessOptions unlim;
    unlim.max_macro_expansions = 0;
    unlim.max_expanded_bytes = 0;
    sv::syntax::Preprocessor pp(sm, unlim);
    auto out = pp.PreprocessFiles({fid});
    EXPECT_TRUE(out.has_value());
    if (out.has_value()) {
      // record_metadata defaults to false -> metadata vectors stay empty.
      EXPECT_TRUE(out->macro_defs.empty());
      EXPECT_TRUE(out->macro_refs.empty());
      EXPECT_TRUE(out->inactive_ranges.empty());
    }
  }

  // 2. PreprocessOptions::vfs without mutating caller's SourceManager VFS permanently.
  {
    sv::VfsOverlay overlay;
    overlay.SetFile("inc_vfs.svh", "`define FROM_VFS 42\n");
    auto snap = overlay.Freeze(1);

    sv::syntax::SourceManager sm;
    EXPECT_TRUE(sm.GetVfsSnapshot() == nullptr);
    const uint32_t fid = sm.AddBuffer(
        "top.sv", "`include \"inc_vfs.svh\"\nmodule m; int v = `FROM_VFS; endmodule\n");
    sv::syntax::PreprocessOptions opts;
    opts.vfs = snap;
    sv::syntax::Preprocessor pp(sm, opts);
    auto out = pp.PreprocessFiles({fid});
    EXPECT_TRUE(out.has_value());
    EXPECT_TRUE(sm.GetVfsSnapshot() == nullptr);
  }

  // 3. record_metadata = true: macro_defs, macro_refs (with args), inactive_ranges, and
  //    SourceManager::ResolveCallSiteLoc (direct, single-level, nested).
  const std::string src =
      "`define INNER(v) ((v) + 1)\n"           // line 1
      "`define OUTER(a, b) (`INNER(a) + b)\n"  // line 2
      "`define ENABLE_LIVE\n"                  // line 3
      "module meta_m;\n"                       // line 4
      "`ifdef NOT_DEFINED\n"                   // line 5
      "  int dead_1;\n"                        // line 6
      "  `ifdef ALSO_NOT_DEFINED\n"            // line 7
      "    int dead_nested;\n"                 // line 8
      "  `endif\n"                             // line 9
      "`elsif ENABLE_LIVE\n"                   // line 10
      "  int live_val = `OUTER(10, 20);\n"     // line 11
      "`else\n"                                // line 12
      "  int dead_else;\n"                     // line 13
      "`endif\n"                               // line 14
      "endmodule\n";                           // line 15

  sv::syntax::SourceManager sm;
  const uint32_t fid = sm.AddBuffer("meta.sv", src);
  sv::syntax::PreprocessOptions meta_opts;
  meta_opts.record_metadata = true;
  sv::syntax::Preprocessor pp(sm, meta_opts);
  auto out = pp.PreprocessFiles({fid});
  EXPECT_TRUE(out.has_value());
  if (!out.has_value()) {
    return;
  }

  // macro_defs
  EXPECT_TRUE(out->macro_defs.size() == 3u);
  if (out->macro_defs.size() == 3u) {
    EXPECT_TRUE(out->macro_defs[0].name == "INNER" && out->macro_defs[0].def_loc.line == 1u);
    EXPECT_TRUE(out->macro_defs[1].name == "OUTER" && out->macro_defs[1].def_loc.line == 2u);
    EXPECT_TRUE(out->macro_defs[2].name == "ENABLE_LIVE" && out->macro_defs[2].def_loc.line == 3u);
  }

  // macro_refs (OUTER on line 11 with args ["10", "20"], plus INNER expanded inside OUTER)
  EXPECT_TRUE(out->macro_refs.size() == 2u);
  if (out->macro_refs.size() == 2u) {
    const auto& outer_ref = out->macro_refs[0];
    EXPECT_TRUE(outer_ref.name == "OUTER");
    EXPECT_TRUE(outer_ref.call_loc.file == fid && outer_ref.call_loc.line == 11u);
    EXPECT_TRUE(outer_ref.call_end_loc.file == fid && outer_ref.call_end_loc.line == 11u);
    EXPECT_TRUE(outer_ref.call_end_loc.column > outer_ref.call_loc.column);
    EXPECT_TRUE(outer_ref.def_loc.file == fid && outer_ref.def_loc.line == 2u);
    EXPECT_TRUE(outer_ref.args.size() == 2u && outer_ref.args[0] == "10" &&
                outer_ref.args[1] == "20");

    const auto& inner_ref = out->macro_refs[1];
    EXPECT_TRUE(inner_ref.name == "INNER");
    EXPECT_TRUE(inner_ref.def_loc.file == fid && inner_ref.def_loc.line == 1u);
    EXPECT_TRUE(inner_ref.args.size() == 1u && inner_ref.args[0] == "10");
  }

  // inactive_ranges: [6..9] (first untaken branch including nested ifdef) and [13..13] (else)
  EXPECT_TRUE(out->inactive_ranges.size() == 2u);
  if (out->inactive_ranges.size() == 2u) {
    const auto& r0 = out->inactive_ranges[0];
    EXPECT_TRUE(r0.file_id == fid);
    EXPECT_TRUE(r0.start_line == 6u && r0.end_line == 9u);
    EXPECT_TRUE(r0.start_offset < r0.end_offset);
    const std::string_view slice0 =
        std::string_view(src).substr(r0.start_offset, r0.end_offset - r0.start_offset);
    EXPECT_TRUE(slice0.find("dead_1") != std::string_view::npos);
    EXPECT_TRUE(slice0.find("dead_nested") != std::string_view::npos);
    EXPECT_TRUE(slice0.find("live_val") == std::string_view::npos);

    const auto& r1 = out->inactive_ranges[1];
    EXPECT_TRUE(r1.file_id == fid);
    EXPECT_TRUE(r1.start_line == 13u && r1.end_line == 13u);
    EXPECT_TRUE(r1.start_offset < r1.end_offset);
    const std::string_view slice1 =
        std::string_view(src).substr(r1.start_offset, r1.end_offset - r1.start_offset);
    EXPECT_TRUE(slice1.find("dead_else") != std::string_view::npos);
  }

  // SourceManager::ResolveCallSiteLoc on non-macro token and nested-macro token
  bool checked_direct = false;
  bool checked_nested = false;
  for (const auto& tok : out->tokens) {
    if (tok.text == "live_val") {
      const sv::SourceLoc resolved = sm.ResolveCallSiteLoc(tok.loc);
      EXPECT_TRUE(resolved == tok.loc);
      EXPECT_TRUE(resolved.file == fid && resolved.line == 11u);
      checked_direct = true;
    }
    if (tok.text == "10") {
      // Token `10` came from nested `INNER` inside `OUTER` called on line 11.
      EXPECT_TRUE(tok.loc.HasExpansion());
      const sv::SourceLoc resolved = sm.ResolveCallSiteLoc(tok.loc);
      EXPECT_TRUE(resolved.file == fid);
      EXPECT_TRUE(resolved.line == 11u);
      EXPECT_TRUE(resolved.column == out->macro_refs[0].call_loc.column);
      EXPECT_TRUE(resolved.expansion_file == 0u && resolved.expansion_line == 0u);
      checked_nested = true;
    }
  }
  EXPECT_TRUE(checked_direct);
  EXPECT_TRUE(checked_nested);
}

}  // namespace

int main() {
  TestP1LargeSnippetMakeLocAndBom();
  TestP2SourceManagerVfsDedupAndDirCache();
  TestP3VcsCompatWildcardOps();
  TestP4ParseTokensRecovering();
  TestP5GenerateBlocksAndIntGenvar();
  TestP6VerificationGrammarAdditions();
  TestP7InterfaceClassAndImplements();
  TestA2PreprocessorBudgetsMetadataAndCallSite();

  if (g_failures != 0) {
    std::fprintf(stderr, "sv_syntax_wave1a_test FAILED (%d failures)\n", g_failures);
    return 1;
  }
  std::printf("sv_syntax_wave1a_test PASSED\n");
  return 0;
}
