// =============================================================================
// tests/sva_timescale_types_test.cpp — Standalone C++23 SDK Verification Suite:
//   1.  IEEE §16.17  Procedural `expect (property_spec) pass_stmt else fail_stmt`
//   2.  IEEE §17.3   Procedural-loop `checker` instantiation, `rand` free vars & untyped `let`
//   3.  IEEE §22.7   Mixed `` `timescale `` / `timeunit` / `timeprecision` & global min precision
//   4.  IEEE §3.12.1 `-mfcu` vs `-sfcu` `$unit` isolation & `` `resetall `` scoping
//   5.  IEEE §22.5   Macro token paste (```` `` ````), stringification (`` `" ``), `` `\`" ``,
//                    default args, empty actuals, and `` `line `` preservation
//   6.  IEEE §6.6.7  User-defined `nettype ... with <res_func>` signature type-checking
//   7.  IEEE §8.25   Parameterized static class properties & mutually recursive `typedef class`
//   8.  IEEE §8.15   Abstract `virtual class`, instance `const`, `super.new`, shallow copy,
//                    `$cast`, and `extern` out-of-block method validation
//   9.  IEEE §7.3.2  `tagged union`, `tagged Member expr`, and `case`/`if (... matches ...)`
//   10. IEEE §11.4.14 Streaming `{<<slice{}}` / `{>>slice{}}` with dynamic arrays, queues & structs
//   11. IEEE §7.12   Array locator, ordering, and reduction `with (item / item.index)` binding
// =============================================================================

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "sv/base/diagnostic.hpp"
#include "sv/base/error.hpp"
#include "sv/query/filelist.hpp"
#include "sv/sema/design_index.hpp"
#include "sv/sema/elab.hpp"
#include "sv/sema/type_resolver.hpp"
#include "sv/syntax/ast.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/preprocessor.hpp"
#include "sv/syntax/source.hpp"
#include "sv/syntax/workspace_driver.hpp"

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

sv::Result<sv::syntax::CompilationUnit> ParseOne(sv::syntax::SourceManager& sm, std::string path,
                                                 std::string src) {
  return sv::syntax::ParseSourceString(sm, std::move(path), std::move(src));
}

sv::Result<sv::sema::ElaboratedDesign> ParseAndElab(std::string src,
                                                    std::optional<std::string> top = std::nullopt,
                                                    bool allow_no_modules = false) {
  sv::syntax::SourceManager sm;
  SV_ASSIGN_OR_RETURN(sv::syntax::CompilationUnit cu, ParseOne(sm, "test.sv", std::move(src)));
  sv::sema::ElaborateOptions opts;
  opts.top_module = std::move(top);
  opts.allow_no_modules = allow_no_modules;
  opts.sources = &sm;
  return sv::sema::Elaborate(cu, opts);
}

const sv::sema::ElaboratedInstance* FindInstByPath(const sv::sema::ElaboratedInstance& inst,
                                                   std::string_view path) {
  if (inst.full_path == path) {
    return &inst;
  }
  for (const sv::sema::ElaboratedInstance& ch : inst.children) {
    if (const auto* found = FindInstByPath(ch, path); found != nullptr) {
      return found;
    }
  }
  return nullptr;
}

const sv::sema::ElaboratedInstance* FindInst(const sv::sema::ElaboratedDesign& d,
                                             std::string_view path) {
  for (const sv::sema::ElaboratedInstance& r : d.roots) {
    if (const auto* found = FindInstByPath(r, path); found != nullptr) {
      return found;
    }
  }
  return nullptr;
}

std::optional<int64_t> ParamI64(const sv::sema::ElaboratedInstance* inst, std::string_view name) {
  if (inst == nullptr) {
    return std::nullopt;
  }
  const auto* pv = inst->FindParam(std::string(name));
  if (pv == nullptr) {
    return std::nullopt;
  }
  const auto* lv = std::get_if<sv::Logic4>(pv);
  if (lv == nullptr) {
    return std::nullopt;
  }
  const auto u = lv->ToU64();
  if (!u.has_value()) {
    return std::nullopt;
  }
  return static_cast<int64_t>(*u);
}

// =============================================================================
// 1. IEEE §16.17 Procedural `expect (property_spec) pass_stmt else fail_stmt`
// =============================================================================
void TestExpectStatementAstAndSema() {
  const std::string src = R"(
module top(
  input logic clk,
  input logic req,
  input logic gnt
);
  int pass_cnt;
  int fail_cnt;

  initial begin
    pass_cnt = 0;
    fail_cnt = 0;
    expect (@(posedge clk) req |-> ##[1:2] gnt)
      pass_cnt = pass_cnt + 1;
    else
      fail_cnt = fail_cnt + 1;
  end
endmodule
)";
  sv::syntax::SourceManager sm;
  auto cu = ParseOne(sm, "expect_stmt.sv", src);
  EXPECT_TRUE(cu.has_value());
  if (!cu.has_value()) {
    return;
  }
  EXPECT_EQ(cu->modules.size(), 1u);

  const sv::syntax::ExpectStmt* found_expect = nullptr;
  for (const sv::syntax::ModuleItem& mi : cu->modules[0].items) {
    if (const auto* proc = std::get_if<sv::syntax::ProcessDecl>(&mi.node);
        proc != nullptr && proc->body != nullptr) {
      if (const auto* blk = std::get_if<sv::syntax::BlockStmt>(&proc->body->node); blk != nullptr) {
        for (const sv::syntax::StmtPtr& st : blk->stmts) {
          if (st != nullptr) {
            if (const auto* exp = std::get_if<sv::syntax::ExpectStmt>(&st->node); exp != nullptr) {
              found_expect = exp;
            }
          }
        }
      }
    }
  }
  EXPECT_TRUE(found_expect != nullptr);
  if (found_expect != nullptr) {
    EXPECT_TRUE(found_expect->prop != nullptr);
    EXPECT_TRUE(found_expect->pass_stmt != nullptr);
    EXPECT_TRUE(found_expect->fail_stmt != nullptr);
    if (found_expect->prop != nullptr) {
      EXPECT_TRUE(found_expect->prop->clock_event.has_value());
    }
  }

  sv::sema::ElaborateOptions opts;
  opts.top_module = "top";
  opts.sources = &sm;
  auto elab = sv::sema::Elaborate(*cu, opts);
  EXPECT_TRUE(elab.has_value());
}

// =============================================================================
// 2. IEEE §17.3 Procedural-loop `checker`, `rand` free vars & untyped `let`
// =============================================================================
void TestCheckerProcLoopRandAndLet() {
  const std::string src = R"(
checker lane_chk(
  event clk,
  logic req,
  logic gnt
);
  rand bit free_flag;
  let pair_sum(a, b) = (a + b);

  assert property (@(clk) req |-> ##1 gnt);
endchecker

module top(
  input logic       clk,
  input logic [3:0] req,
  input logic [3:0] gnt
);
  let add_untyped(x, y) = (x + y);
  logic [15:0] a16, b16;
  real r1, r2;
  logic [15:0] sum16;
  real sumr;

  always_ff @(posedge clk) begin
    for (int i = 0; i < 4; i++) begin
      lane_chk u_chk(posedge clk, req[i], gnt[i]);
    end
  end

  initial begin
    sum16 = add_untyped(a16, b16);
    sumr  = add_untyped(r1, r2);
  end
endmodule
)";
  sv::syntax::SourceManager sm;
  auto cu = sv::syntax::ParseSourceString(sm, "checker_proc_let.sv", src, {},
                                          sv::syntax::FeatureFlags{.enable_crv = true});
  if (!cu.has_value()) {
    std::fprintf(stderr, "  ParseSourceString error: %s (line %u)\n", cu.error().message.c_str(),
                 cu.error().loc.line);
  }
  EXPECT_TRUE(cu.has_value());
  if (!cu.has_value()) {
    return;
  }

  // Verify checker has `rand` free variable and `let` declaration.
  const sv::syntax::ModuleDecl* chk_mod = nullptr;
  const sv::syntax::ModuleDecl* top_mod = nullptr;
  for (const sv::syntax::ModuleDecl& m : cu->modules) {
    if (m.name == "lane_chk") {
      chk_mod = &m;
    } else if (m.name == "top") {
      top_mod = &m;
    }
  }
  EXPECT_TRUE(chk_mod != nullptr && chk_mod->is_checker);
  EXPECT_TRUE(top_mod != nullptr);
  if (chk_mod == nullptr || top_mod == nullptr) {
    return;
  }

  bool saw_rand_var = false;
  bool saw_let_decl = false;
  for (const sv::syntax::ModuleItem& mi : chk_mod->items) {
    if (const auto* vd = std::get_if<sv::syntax::VarDecl>(&mi.node);
        vd != nullptr && vd->name == "free_flag") {
      saw_rand_var = (vd->rand_qual == sv::syntax::AstRandQual::kRand);
    } else if (const auto* sub = std::get_if<sv::syntax::SubprogramDecl>(&mi.node);
               sub != nullptr && sub->name == "pair_sum") {
      saw_let_decl = sub->is_let;
    }
  }
  EXPECT_TRUE(saw_rand_var);
  EXPECT_TRUE(saw_let_decl);

  // Verify procedural-loop CheckerInstStmt exists inside top's ForStmt.
  const sv::syntax::CheckerInstStmt* found_cis = nullptr;
  const sv::syntax::Expr* call_vec = nullptr;
  const sv::syntax::Expr* call_real = nullptr;
  for (const sv::syntax::ModuleItem& mi : top_mod->items) {
    const auto* proc = std::get_if<sv::syntax::ProcessDecl>(&mi.node);
    if (proc == nullptr || proc->body == nullptr) {
      continue;
    }
    const sv::syntax::Stmt* body_stmt = proc->body.get();
    if (const auto* ecs = std::get_if<sv::syntax::EventCtrlStmt>(&body_stmt->node);
        ecs != nullptr && ecs->body != nullptr) {
      body_stmt = ecs->body.get();
    }
    const auto* blk = std::get_if<sv::syntax::BlockStmt>(&body_stmt->node);
    if (blk == nullptr) {
      continue;
    }
    for (const sv::syntax::StmtPtr& st : blk->stmts) {
      if (st == nullptr) {
        continue;
      }
      if (const auto* fs = std::get_if<sv::syntax::ForStmt>(&st->node);
          fs != nullptr && fs->body != nullptr) {
        if (const auto* fblk = std::get_if<sv::syntax::BlockStmt>(&fs->body->node);
            fblk != nullptr && !fblk->stmts.empty() && fblk->stmts[0] != nullptr) {
          found_cis = std::get_if<sv::syntax::CheckerInstStmt>(&fblk->stmts[0]->node);
        }
      } else if (const auto* as = std::get_if<sv::syntax::AssignStmt>(&st->node);
                 as != nullptr && as->lhs != nullptr && as->rhs != nullptr) {
        if (const auto* id = std::get_if<sv::syntax::IdentExpr>(&as->lhs->node); id != nullptr) {
          if (id->name == "sum16") {
            call_vec = as->rhs.get();
          } else if (id->name == "sumr") {
            call_real = as->rhs.get();
          }
        }
      }
    }
  }
  EXPECT_TRUE(found_cis != nullptr);
  if (found_cis != nullptr) {
    EXPECT_EQ(found_cis->checker_name, "lane_chk");
    EXPECT_EQ(found_cis->inst_name, "u_chk");
    EXPECT_EQ(found_cis->port_conns.size(), 3u);
  }

  // Verify untyped `let` substitution computes substituted expression types (`logic[15:0]` vs
  // `real`).
  const sv::sema::DesignIndex index = sv::sema::DesignIndex::Build(*cu);
  const sv::sema::TypeResolver resolver(index);
  const sv::sema::ModuleSymbol* top_sym = index.FindModule("top");
  EXPECT_TRUE(top_sym != nullptr);
  if (top_sym != nullptr && call_vec != nullptr && call_real != nullptr) {
    const sv::sema::ScopeContext mctx = resolver.MakeModuleScope(top_sym->id);
    const sv::sema::ExprTypeResult tv = resolver.TypeOf(*call_vec, mctx);
    EXPECT_TRUE(tv.is_valid);
    EXPECT_EQ(tv.type.width, 16u);
    const sv::sema::ExprTypeResult tr = resolver.TypeOf(*call_real, mctx);
    EXPECT_TRUE(tr.is_valid);
    EXPECT_EQ(tr.type.kind, sv::syntax::BaseTypeKind::kReal);
  }

  sv::sema::ElaborateOptions opts;
  opts.top_module = "top";
  opts.sources = &sm;
  auto elab = sv::sema::Elaborate(*cu, opts);
  EXPECT_TRUE(elab.has_value());
}

// =============================================================================
// 3. IEEE §22.7 Mixed `` `timescale `` / `timeunit` / `timeprecision` & min prec
// =============================================================================
void TestMixedTimescaleTimeunitAndGlobalPrecision() {
  const std::string src = R"(
`timescale 1ns / 1ps
module ip_fast(input logic a, output logic y);
  assign y = a;
endmodule

`timescale 1us / 1ns
module ip_precise(input logic a, output logic y);
  timeunit 10ns;
  timeprecision 100fs;
  assign y = a;
endmodule

module ip_combined(input logic a, output logic y);
  timeunit 100ps / 10ps;
  assign y = a;
endmodule

`timescale 10ns / 1ns
module top(input logic a, output logic y1, output logic y2, output logic y3);
  ip_fast     u_fast(.a(a), .y(y1));
  ip_precise  u_prec(.a(a), .y(y2));
  ip_combined u_comb(.a(a), .y(y3));
endmodule
)";
  auto elab = ParseAndElab(src, "top");
  EXPECT_TRUE(elab.has_value());
  if (!elab.has_value()) {
    return;
  }

  const auto* top = FindInst(*elab, "top");
  const auto* fast = FindInst(*elab, "top.u_fast");
  const auto* prec = FindInst(*elab, "top.u_prec");
  const auto* comb = FindInst(*elab, "top.u_comb");
  EXPECT_TRUE(top != nullptr && top->timescale.has_value());
  EXPECT_TRUE(fast != nullptr && fast->timescale.has_value());
  EXPECT_TRUE(prec != nullptr && prec->timescale.has_value());
  EXPECT_TRUE(comb != nullptr && comb->timescale.has_value());

  if (top != nullptr && top->timescale.has_value()) {
    EXPECT_EQ(top->timescale->unit_exp, -8);       // 10ns
    EXPECT_EQ(top->timescale->precision_exp, -9);  // 1ns
  }
  if (fast != nullptr && fast->timescale.has_value()) {
    EXPECT_EQ(fast->timescale->unit_exp, -9);        // 1ns
    EXPECT_EQ(fast->timescale->precision_exp, -12);  // 1ps
  }
  if (prec != nullptr && prec->timescale.has_value()) {
    EXPECT_EQ(prec->timescale->unit_exp, -8);        // 10ns
    EXPECT_EQ(prec->timescale->precision_exp, -13);  // 100fs
  }
  if (comb != nullptr && comb->timescale.has_value()) {
    EXPECT_EQ(comb->timescale->unit_exp, -10);       // 100ps
    EXPECT_EQ(comb->timescale->precision_exp, -11);  // 10ps
  }
  // Global minimum precision across all elaborated instances is 100fs (-13).
  EXPECT_TRUE(elab->global_time_precision.has_value());
  if (elab->global_time_precision.has_value()) {
    EXPECT_EQ(*elab->global_time_precision, -13);
  }
}

// =============================================================================
// 4. IEEE §3.12.1 Explicit `-mfcu` vs `-sfcu` `$unit` isolation & `` `resetall ``
// =============================================================================
void TestMfcuVsSfcuCompilationUnitAndResetall() {
  namespace fs = std::filesystem;
  const fs::path tmp = fs::temp_directory_path() / "svlang_sdk_mfcu_sfcu_test";
  std::error_code ec;
  fs::remove_all(tmp, ec);
  fs::create_directories(tmp, ec);

  auto write_file = [](const fs::path& p, std::string_view text) {
    std::ofstream ofs(p, std::ios::binary);
    ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
  };

  // 1. `-mfcu`: macros + `$unit` params/typedefs shared across files.
  const fs::path mfcu_a = tmp / "mfcu_a.sv";
  const fs::path mfcu_b = tmp / "mfcu_b.sv";
  write_file(mfcu_a,
             "`define SHARED_W 12\n"
             "localparam int UNIT_OFFSET = 5;\n"
             "typedef logic [`SHARED_W-1:0] shared_word_t;\n");
  write_file(mfcu_b,
             "module top(input shared_word_t a, output logic [`SHARED_W-1:0] y);\n"
             "  localparam int TOTAL = `SHARED_W + UNIT_OFFSET;\n"
             "  assign y = a + TOTAL;\n"
             "endmodule\n");

  const std::string mfcu_a_s = mfcu_a.string();
  const std::string mfcu_b_s = mfcu_b.string();
  const std::vector<std::string_view> mfcu_args{"-mfcu", mfcu_a_s, mfcu_b_s};
  auto fl_mfcu = sv::query::ParseFilelistArgs(mfcu_args);
  EXPECT_TRUE(fl_mfcu.has_value());
  if (fl_mfcu.has_value()) {
    EXPECT_EQ(fl_mfcu->compilation_unit_mode, sv::query::CompilationUnitMode::kMultiFile);
    sv::syntax::SourceManager sm;
    auto cu = sv::syntax::LoadCompilationUnitFromFilelist(*fl_mfcu, sm);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      sv::sema::ElaborateOptions opts;
      opts.top_module = "top";
      opts.sources = &sm;
      auto elab = sv::sema::Elaborate(*cu, opts);
      EXPECT_TRUE(elab.has_value());
      if (elab.has_value()) {
        EXPECT_EQ(ParamI64(FindInst(*elab, "top"), "TOTAL"), std::optional<int64_t>{17});
      }
    }
  }

  // 2. `-sfcu`: per-file isolated `$unit` scopes allow identical `$unit` names with distinct
  // values without cross-file leakage.
  const fs::path sfcu_a = tmp / "sfcu_a.sv";
  const fs::path sfcu_b = tmp / "sfcu_b.sv";
  write_file(sfcu_a,
             "localparam int UNIT_K = 10;\n"
             "module mod_a(output logic [7:0] y);\n"
             "  localparam int OUT_A = UNIT_K;\n"
             "  assign y = OUT_A[7:0];\n"
             "endmodule\n");
  write_file(sfcu_b,
             "localparam int UNIT_K = 25;\n"
             "module top(output logic [7:0] ya, output logic [7:0] yb);\n"
             "  localparam int OUT_B = UNIT_K;\n"
             "  mod_a u_a(.y(ya));\n"
             "  assign yb = OUT_B[7:0];\n"
             "endmodule\n");

  const std::string sfcu_a_s = sfcu_a.string();
  const std::string sfcu_b_s = sfcu_b.string();
  const std::vector<std::string_view> sfcu_args{"-sfcu", sfcu_a_s, sfcu_b_s};
  auto fl_sfcu = sv::query::ParseFilelistArgs(sfcu_args);
  EXPECT_TRUE(fl_sfcu.has_value());
  if (fl_sfcu.has_value()) {
    EXPECT_EQ(fl_sfcu->compilation_unit_mode, sv::query::CompilationUnitMode::kSingleFile);
    sv::syntax::SourceManager sm;
    auto cu = sv::syntax::LoadCompilationUnitFromFilelist(*fl_sfcu, sm);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      EXPECT_EQ(cu->isolated_unit_items.size(), 2u);
      sv::sema::ElaborateOptions opts;
      opts.top_module = "top";
      opts.sources = &sm;
      auto elab = sv::sema::Elaborate(*cu, opts);
      EXPECT_TRUE(elab.has_value());
      if (elab.has_value()) {
        EXPECT_EQ(ParamI64(FindInst(*elab, "top.u_a"), "OUT_A"), std::optional<int64_t>{10});
        EXPECT_EQ(ParamI64(FindInst(*elab, "top"), "OUT_B"), std::optional<int64_t>{25});
      }
    }
  }

  // 3. `` `resetall `` restores default_nettype, celldefine, and clears active timescale.
  sv::syntax::SourceManager sm_reset;
  const uint32_t fid = sm_reset.AddBuffer("reset.sv",
                                          "`timescale 1ns / 1ps\n"
                                          "`default_nettype none\n"
                                          "`celldefine\n"
                                          "module cell_m; endmodule\n"
                                          "`resetall\n"
                                          "module plain_m; endmodule\n");
  sv::syntax::Preprocessor pp(sm_reset);
  auto out = pp.PreprocessFiles({fid});
  EXPECT_TRUE(out.has_value());
  if (out.has_value()) {
    EXPECT_EQ(out->default_nettype, "wire");
    EXPECT_TRUE(!out->celldefines.empty() && !out->celldefines.back().second);
    EXPECT_TRUE(!out->timescales.empty() && !out->timescales.back().second.has_value());
  }

  fs::remove_all(tmp, ec);
}

// =============================================================================
// 5. IEEE §22.5 Macro paste, stringify, escaped quotes, defaults, empty & `line
// =============================================================================
void TestPreprocessorPasteStringifyDefaultsAndLine() {
  sv::syntax::SourceManager sm;
  const std::string src = R"(
`define PASTE(a, b) a``_``b
`define DECL_OPT(pfx, name) logic pfx``name;
`define STR_QUOTE(msg) `"hello `\`"msg`\`"`"
`define DEF_ADD(x = 10, y = 20) ((x) + (y))

module m;
  logic `PASTE(sig, 0);
  `DECL_OPT(pre_, bus)
  `DECL_OPT(, bare_sig)
  localparam string S = `STR_QUOTE(world);
  localparam int A1 = `DEF_ADD();
  localparam int A2 = `DEF_ADD(5, );
  localparam int A3 = `DEF_ADD(, 7);
`line 500 "generated_rtl.sv" 0
  localparam string F = `__FILE__;
  localparam int    L = `__LINE__;
endmodule
)";
  const uint32_t fid = sm.AddBuffer("orig.sv", src);
  sv::syntax::Preprocessor pp(sm);
  auto out = pp.PreprocessFiles({fid});
  EXPECT_TRUE(out.has_value());
  if (!out.has_value()) {
    return;
  }

  auto has_tok = [&](std::string_view text) {
    for (const sv::syntax::Token& t : out->tokens) {
      if (t.text == text) {
        return true;
      }
    }
    return false;
  };
  EXPECT_TRUE(has_tok("sig_0"));
  EXPECT_TRUE(has_tok("pre_bus"));
  EXPECT_TRUE(has_tok("bare_sig"));
  EXPECT_TRUE(!has_tok("logicbare_sig"));
  EXPECT_TRUE(has_tok("hello \"world\""));
  EXPECT_TRUE(has_tok("generated_rtl.sv"));
  EXPECT_TRUE(has_tok("501"));
  EXPECT_EQ(out->line_directives.size(), 1u);
  if (!out->line_directives.empty()) {
    EXPECT_EQ(out->line_directives[0].line, 500u);
    EXPECT_EQ(out->line_directives[0].file, "generated_rtl.sv");
    EXPECT_EQ(out->line_directives[0].level, 0u);
  }

  // Also parse & elaborate to verify default-arg expressions evaluate to 30, 25, 17.
  auto cu = sv::syntax::ParseTokens(*out, {}, &sm);
  EXPECT_TRUE(cu.has_value());
  if (cu.has_value()) {
    sv::sema::ElaborateOptions opts;
    opts.top_module = "m";
    opts.sources = &sm;
    auto elab = sv::sema::Elaborate(*cu, opts);
    EXPECT_TRUE(elab.has_value());
    if (elab.has_value()) {
      const auto* m = FindInst(*elab, "m");
      EXPECT_EQ(ParamI64(m, "A1"), std::optional<int64_t>{30});
      EXPECT_EQ(ParamI64(m, "A2"), std::optional<int64_t>{25});
      EXPECT_EQ(ParamI64(m, "A3"), std::optional<int64_t>{17});
      EXPECT_EQ(ParamI64(m, "L"), std::optional<int64_t>{501});
    }
  }
}

// =============================================================================
// 6. IEEE §6.6.7 User-defined `nettype ... with <res_func>` signature checking
// =============================================================================
void TestNettypeRnmResolutionFunctionTypeCheck() {
  const std::string good = R"(
package rnm_pkg;
  typedef struct {
    real v;
    real r;
  } rnm_t;

  function automatic rnm_t resolve_rnm(input rnm_t drivers[]);
    rnm_t out;
    out.v = 0.0;
    out.r = 1.0;
    return out;
  endfunction
endpackage

module top;
  function automatic real resolve_real(input real d[]);
    return d[0];
  endfunction

  nettype real wreal_net with resolve_real;
  nettype rnm_pkg::rnm_t rnm_net with rnm_pkg::resolve_rnm;
  wreal_net a;
  rnm_net b;
endmodule
)";
  auto ok_elab = ParseAndElab(good, "top");
  EXPECT_TRUE(ok_elab.has_value());

  // Bad 1: return type mismatch (`int` instead of `real`).
  const std::string bad_ret = R"(
module top;
  function automatic int bad_ret(input real d[]);
    return 0;
  endfunction
  nettype real wreal_net with bad_ret;
endmodule
)";
  auto e1 = ParseAndElab(bad_ret, "top");
  EXPECT_TRUE(!e1.has_value());

  // Bad 2: argument element type mismatch (`int []` instead of `real []`).
  const std::string bad_arg_ty = R"(
module top;
  function automatic real bad_arg(input int d[]);
    return 0.0;
  endfunction
  nettype real wreal_net with bad_arg;
endmodule
)";
  auto e2 = ParseAndElab(bad_arg_ty, "top");
  EXPECT_TRUE(!e2.has_value());

  // Bad 3: scalar (non-dynamic-array) argument.
  const std::string bad_scalar = R"(
module top;
  function automatic real bad_scalar(input real d);
    return d;
  endfunction
  nettype real wreal_net with bad_scalar;
endmodule
)";
  auto e3 = ParseAndElab(bad_scalar, "top");
  EXPECT_TRUE(!e3.has_value());

  // Bad 4: non-input argument direction (`output`).
  const std::string bad_dir = R"(
module top;
  function automatic real bad_dir(output real d[]);
    return 0.0;
  endfunction
  nettype real wreal_net with bad_dir;
endmodule
)";
  auto e4 = ParseAndElab(bad_dir, "top");
  EXPECT_TRUE(!e4.has_value());
}

// =============================================================================
// 7. IEEE §8.25 Parameterized static class properties & forward `typedef class`
// =============================================================================
void TestParamClassStaticSpecializationsAndForwardTypedef() {
  const std::string src = R"(
package p_cls;
  typedef class NodeB;

  class NodeA;
    NodeB peer;
    int id;
  endclass

  class NodeB;
    NodeA peer;
    int id;
  endclass

  class Counter #(int W = 8);
    static int cnt = 0;
    logic [W-1:0] data;
  endclass
endpackage

module top;
  import p_cls::*;
  NodeA a;
  NodeB b;
  Counter#(8) c8;
  Counter#(16) c16;

  initial begin
    a = new();
    b = new();
    a.peer = b;
    b.peer = a;
    Counter#(8)::cnt = 1;
    Counter#(16)::cnt = 2;
  end
endmodule
)";
  auto elab = ParseAndElab(src, "top");
  EXPECT_TRUE(elab.has_value());
  if (!elab.has_value()) {
    return;
  }

  bool saw_c8 = false;
  bool saw_c16 = false;
  for (const auto& [mangled, spec] : elab->class_specializations) {
    if (spec.base_class_name == "Counter") {
      for (const auto& arg : spec.args) {
        if (!arg.is_type && (arg.param_name.empty() || arg.param_name == "W")) {
          if (arg.value_val.ToU64() == std::optional<uint64_t>{8u}) {
            saw_c8 = true;
          } else if (arg.value_val.ToU64() == std::optional<uint64_t>{16u}) {
            saw_c16 = true;
          }
        }
      }
    }
    (void)mangled;
  }
  EXPECT_TRUE(saw_c8);
  EXPECT_TRUE(saw_c16);
}

// =============================================================================
// 8. IEEE §8.15 Abstract class, instance `const`, `super.new`, copy, `$cast`, `extern`
// =============================================================================
void TestAbstractClassConstSuperCopyCastAndExtern() {
  const std::string good = R"(
virtual class Base;
  const int id;
  const int TAG = 7;

  function new(int init_id);
    this.id = init_id;
  endfunction

  pure virtual function int compute(input int x);
endclass

class Derived extends Base;
  int extra;

  function new(int init_id, int e);
    super.new(init_id);
    extra = e;
  endfunction

  extern virtual function int compute(input int x);
endclass

function int Derived::compute(input int x);
  return x + id + extra;
endfunction

module top;
  Base b;
  Derived d1, d2, d3;
  int ok;
  initial begin
    d1 = new(42, 3);
    b = d1;
    d2 = new d1;
    ok = $cast(d3, b);
  end
endmodule
)";
  auto ok_elab = ParseAndElab(good, "top");
  EXPECT_TRUE(ok_elab.has_value());

  // Bad 1: abstract `virtual class` direct instantiation.
  const std::string bad_abs = R"(
virtual class AbstractBase;
  int x;
endclass
module top;
  AbstractBase a;
  initial begin
    a = new();
  end
endmodule
)";
  auto e_abs = ParseAndElab(bad_abs, "top");
  EXPECT_TRUE(!e_abs.has_value());

  // Bad 2: global `const` class property assigned inside `new()`.
  const std::string bad_glob = R"(
class Holder;
  const int glob_c = 1;
  function new(int v);
    glob_c = v;
  endfunction
endclass
module top;
  Holder h;
endmodule
)";
  auto e_glob = ParseAndElab(bad_glob, "top");
  EXPECT_TRUE(!e_glob.has_value());

  // Bad 3: instance `const` class property assigned outside `new()`.
  const std::string bad_inst = R"(
class Holder;
  const int inst_c;
  function new(int v);
    inst_c = v;
  endfunction
  function void mutate(int v);
    this.inst_c = v;
  endfunction
endclass
module top;
  Holder h;
endmodule
)";
  auto e_inst = ParseAndElab(bad_inst, "top");
  EXPECT_TRUE(!e_inst.has_value());

  // Good 2: parameterized class with abstract default type parameter instantiating `T`
  // (e.g., UVM `uvm_object_registry` / `uvm_pool` pattern) is legal per IEEE §8.25.
  const std::string good_param_default_abs = R"(
virtual class AbsItem;
  function new(string name = "");
  endfunction
endclass

class ItemPool #(type K = string, type T = AbsItem);
  protected T pool[K];
endclass

class NamedItemPool #(type T = AbsItem) extends ItemPool #(string, T);
  function T get_or_create(string key);
    if (!pool.exists(key))
      pool[key] = new(key);
    return pool[key];
  endfunction
endclass

class FactoryProxy #(type T = AbsItem);
  function AbsItem create_obj(string name);
    T obj;
    obj = new(name);
    return obj;
  endfunction
endclass

class ConcreteItem extends AbsItem;
  function new(string name = "");
    super.new(name);
  endfunction
endclass

module top;
  FactoryProxy #(ConcreteItem) proxy;
  NamedItemPool #(ConcreteItem) pool;
endmodule
)";
  auto ok_param_abs = ParseAndElab(good_param_default_abs, "top");
  EXPECT_TRUE(ok_param_abs.has_value());

  // Bad 4: out-of-block `extern` method signature mismatch.
  const std::string bad_ext = R"(
class Svc;
  extern function int foo(input int a, output int b);
endclass
function int Svc::foo(input string a, input int b);
  return 0;
endfunction
module top;
  Svc s;
endmodule
)";
  auto e_ext = ParseAndElab(bad_ext, "top");
  EXPECT_TRUE(!e_ext.has_value());
}

// =============================================================================
// 9. IEEE §7.3.2 `tagged union`, `tagged Member expr`, and `matches` patterns
// =============================================================================
void TestTaggedUnionAndMatchesPatternSema() {
  const std::string good = R"(
module top(
  input  logic [15:0] din,
  output logic [15:0] dout,
  output bit          hit
);
  typedef union tagged packed {
    void         Invalid;
    logic [15:0] Valid;
  } opt16_t;

  opt16_t u;

  always_comb begin
    u = tagged Valid din;
    hit = (u matches tagged Valid .v &&& (v > 16'd10));
    case (u) matches
      tagged Invalid: dout = 16'd0;
      tagged Valid .x: dout = x;
    endcase
  end
endmodule
)";
  sv::syntax::SourceManager sm;
  auto cu = ParseOne(sm, "tagged_u.sv", good);
  EXPECT_TRUE(cu.has_value());
  if (!cu.has_value()) {
    return;
  }

  sv::sema::ElaborateOptions opts;
  opts.top_module = "top";
  opts.sources = &sm;
  auto elab = sv::sema::Elaborate(*cu, opts);
  EXPECT_TRUE(elab.has_value());

  // Verify MatchesExpr type-resolves to 1-bit 2-state `bit`.
  const sv::sema::DesignIndex index = sv::sema::DesignIndex::Build(*cu);
  const sv::sema::TypeResolver resolver(index);
  const sv::sema::ModuleSymbol* top_sym = index.FindModule("top");
  EXPECT_TRUE(top_sym != nullptr);
  if (top_sym != nullptr) {
    const sv::sema::ScopeContext mctx = resolver.MakeModuleScope(top_sym->id);
    bool checked_matches = false;
    for (const sv::syntax::ModuleItem& mi : cu->modules[0].items) {
      if (const auto* proc = std::get_if<sv::syntax::ProcessDecl>(&mi.node);
          proc != nullptr && proc->body != nullptr) {
        if (const auto* blk = std::get_if<sv::syntax::BlockStmt>(&proc->body->node);
            blk != nullptr) {
          for (const sv::syntax::StmtPtr& st : blk->stmts) {
            if (const auto* as = std::get_if<sv::syntax::AssignStmt>(&st->node);
                as != nullptr && as->rhs != nullptr) {
              const sv::syntax::Expr* target_match = nullptr;
              if (std::holds_alternative<sv::syntax::MatchesExpr>(as->rhs->node)) {
                target_match = as->rhs.get();
              } else if (const auto* be = std::get_if<sv::syntax::BinaryExpr>(&as->rhs->node);
                         be != nullptr && be->lhs != nullptr &&
                         std::holds_alternative<sv::syntax::MatchesExpr>(be->lhs->node)) {
                target_match = be->lhs.get();
              }
              if (target_match != nullptr) {
                const sv::sema::ExprTypeResult mr = resolver.TypeOf(*target_match, mctx);
                EXPECT_TRUE(mr.is_valid);
                EXPECT_EQ(mr.type.kind, sv::syntax::BaseTypeKind::kBit);
                EXPECT_EQ(mr.type.width, 1u);
                checked_matches = true;
              }
            }
          }
        }
      }
    }
    EXPECT_TRUE(checked_matches);
  }

  // Bad 1: unknown member in `tagged` expression.
  const std::string bad_mem = R"(
module top;
  typedef union tagged packed {
    void Invalid;
    logic [7:0] Valid;
  } opt8_t;
  opt8_t u;
  assign u = tagged Missing 8'd1;
endmodule
)";
  EXPECT_TRUE(!ParseAndElab(bad_mem, "top").has_value());

  // Bad 2: `void` member given a payload in `tagged` expression.
  const std::string bad_void = R"(
module top;
  typedef union tagged packed {
    void Invalid;
    logic [7:0] Valid;
  } opt8_t;
  opt8_t u;
  assign u = tagged Invalid 8'd1;
endmodule
)";
  EXPECT_TRUE(!ParseAndElab(bad_void, "top").has_value());

  // Bad 3: `void` member given a bind variable in `matches`.
  const std::string bad_match_void = R"(
module top(output bit hit);
  typedef union tagged packed {
    void Invalid;
    logic [7:0] Valid;
  } opt8_t;
  opt8_t u;
  assign hit = (u matches tagged Invalid .x);
endmodule
)";
  EXPECT_TRUE(!ParseAndElab(bad_match_void, "top").has_value());
}

// =============================================================================
// 10. IEEE §11.4.14 Streaming `{<<slice{}}` / `{>>slice{}}` dyn arrays/queues/structs
// =============================================================================
void TestStreamingSliceDynArrayQueueAndStructs() {
  const std::string good = R"(
module top;
  typedef struct {
    logic [7:0]  hdr;
    logic [15:0] payload;
  } inner_pkt_t;

  typedef struct {
    inner_pkt_t inner;
    logic [7:0] crc;
  } outer_pkt_t;

  logic [15:0] a, b;
  logic [31:0] rev32;
  byte dyn_arr[];
  byte q[$];
  outer_pkt_t pkt;
  bit bitstream[];

  initial begin
    rev32 = {<<8{a, b}};
    bitstream = {>>byte{pkt, dyn_arr, q}};
  end
endmodule
)";
  sv::syntax::SourceManager sm;
  auto cu = ParseOne(sm, "streaming.sv", good);
  EXPECT_TRUE(cu.has_value());
  if (!cu.has_value()) {
    return;
  }

  sv::sema::ElaborateOptions opts;
  opts.top_module = "top";
  opts.sources = &sm;
  auto elab = sv::sema::Elaborate(*cu, opts);
  EXPECT_TRUE(elab.has_value());

  const sv::sema::DesignIndex index = sv::sema::DesignIndex::Build(*cu);
  const sv::sema::TypeResolver resolver(index);
  const sv::sema::ModuleSymbol* top_sym = index.FindModule("top");
  EXPECT_TRUE(top_sym != nullptr);
  if (top_sym != nullptr) {
    const sv::sema::ScopeContext mctx = resolver.MakeModuleScope(top_sym->id);
    int checked_streams = 0;
    for (const sv::syntax::ModuleItem& mi : cu->modules[0].items) {
      if (const auto* proc = std::get_if<sv::syntax::ProcessDecl>(&mi.node);
          proc != nullptr && proc->body != nullptr) {
        if (const auto* blk = std::get_if<sv::syntax::BlockStmt>(&proc->body->node);
            blk != nullptr) {
          for (const sv::syntax::StmtPtr& st : blk->stmts) {
            if (const auto* as = std::get_if<sv::syntax::AssignStmt>(&st->node);
                as != nullptr && as->lhs != nullptr && as->rhs != nullptr &&
                std::holds_alternative<sv::syntax::StreamExpr>(as->rhs->node)) {
              const sv::sema::ExprTypeResult sr = resolver.TypeOf(*as->rhs, mctx);
              EXPECT_TRUE(sr.is_valid);
              if (const auto* id = std::get_if<sv::syntax::IdentExpr>(&as->lhs->node);
                  id != nullptr && id->name == "rev32") {
                EXPECT_EQ(sr.type.width, 32u);
                EXPECT_TRUE(sr.unpacked_dims.empty());
              } else if (id != nullptr && id->name == "bitstream") {
                EXPECT_TRUE(!sr.unpacked_dims.empty());
              }
              ++checked_streams;
            }
          }
        }
      }
    }
    EXPECT_EQ(checked_streams, 2);
  }

  // Bad: zero slice size `{<<0{a, b}}` must be rejected.
  const std::string bad_slice = R"(
module top;
  logic [15:0] a, b;
  logic [31:0] r;
  assign r = {<<0{a, b}};
endmodule
)";
  EXPECT_TRUE(!ParseAndElab(bad_slice, "top").has_value());
}

// =============================================================================
// 11. IEEE §7.12 Array locator, ordering, and reduction `with (item / item.index)`
// =============================================================================
void TestArrayLocatorOrderingAndReductionWithClause() {
  const std::string src = R"(
module top;
  int arr[4];
  int found[$];
  int idxs[$];
  int uniq[$];
  int total_sum;
  int total_prod;
  int bit_and;
  int bit_or;
  int bit_xor;

  initial begin
    found      = arr.find with (item > 2 && item.index < 4);
    idxs       = arr.find_index with (item == 3);
    uniq       = arr.unique with (item + item.index);
    arr.sort with (item);
    arr.rsort with (item);
    arr.shuffle();
    total_sum  = arr.sum with (item * item.index);
    total_prod = arr.product with (item + 1);
    bit_and    = arr.and with (item);
    bit_or     = arr.or with (item);
    bit_xor    = arr.xor with (item ^ item.index);
  end
endmodule
)";
  sv::syntax::SourceManager sm;
  auto cu = ParseOne(sm, "array_methods.sv", src);
  EXPECT_TRUE(cu.has_value());
  if (!cu.has_value()) {
    return;
  }

  sv::sema::ElaborateOptions opts;
  opts.top_module = "top";
  opts.sources = &sm;
  auto elab = sv::sema::Elaborate(*cu, opts);
  EXPECT_TRUE(elab.has_value());

  const sv::sema::DesignIndex index = sv::sema::DesignIndex::Build(*cu);
  const sv::sema::TypeResolver resolver(index);
  const sv::sema::ModuleSymbol* top_sym = index.FindModule("top");
  EXPECT_TRUE(top_sym != nullptr);
  if (top_sym != nullptr) {
    const sv::sema::ScopeContext mctx = resolver.MakeModuleScope(top_sym->id);
    int bound_calls = 0;
    for (const sv::syntax::ModuleItem& mi : cu->modules[0].items) {
      if (const auto* proc = std::get_if<sv::syntax::ProcessDecl>(&mi.node);
          proc != nullptr && proc->body != nullptr) {
        if (const auto* blk = std::get_if<sv::syntax::BlockStmt>(&proc->body->node);
            blk != nullptr) {
          for (const sv::syntax::StmtPtr& st : blk->stmts) {
            const sv::syntax::CallExpr* call = nullptr;
            if (const auto* as = std::get_if<sv::syntax::AssignStmt>(&st->node);
                as != nullptr && as->rhs != nullptr) {
              call = std::get_if<sv::syntax::CallExpr>(&as->rhs->node);
            } else if (const auto* es = std::get_if<sv::syntax::ExprStmt>(&st->node);
                       es != nullptr && es->expr != nullptr) {
              call = std::get_if<sv::syntax::CallExpr>(&es->expr->node);
            }
            if (call != nullptr) {
              const sv::sema::CallBinding cb = resolver.BindCall(*call, mctx);
              EXPECT_TRUE(cb.is_bound);
              ++bound_calls;
            }
          }
        }
      }
    }
    EXPECT_EQ(bound_calls, 11);
  }
}

// =============================================================================
// 12. Signed packed-array element mask (IEEE §7.4.1) & constant `$psprintf`
// =============================================================================
void TestSignedPackedArrayElemMaskAndPsprintf() {
  const std::string src = R"(
module top #(
  parameter int ID = 7,
  parameter string TAG = $psprintf("u_%0d_%02x", ID, 8'h2a)
);
  typedef logic signed [7:0] s8_t;
  typedef bit signed bit_t;

  s8_t [3:0] a;
  s8_t [1:0][3:0] b;
  logic signed [3:0][7:0] c;
  int [3:0] ia;
  byte [3:0] ba;
  struct packed signed { logic [7:0] x; } [3:0] sa;
  bit_t [3:0] s1a;

  type(a[0]) t_a0;
  type(a[2:1]) t_a_slice;
  type(a[2:1][0]) t_a_slice0;
  type(b[0]) t_b0;
  type(b[0][1]) t_b01;
  type(ia[0]) t_ia0;
  type(ba[0]) t_ba0;
  type(sa[0]) t_sa0;
  type(s1a[0]) t_s1a0;
  type(s1a[2:1][0]) t_s1a_slice0;

  localparam s8_t [3:0] LP_A = '{8'shf0, 8'sh05, -8'sd16, 8'sh01};
  localparam bit LP_ELEM_NEG = (0 >= LP_A[1]);
  localparam bit LP_SLICE_ELEM_NEG = (0 >= LP_A[2:1][0]);

  logic sink;
  initial begin
    sink = (a[0] < 0) ^ (a[2:1][0] < 0) ^ (c[0] < 0) ^
           (ia[0] < 0) ^ (sa[0] < 0) ^ (s1a[0] < 0) ^ (s1a[2:1][0] < 0);
  end
endmodule
)";
  sv::syntax::SourceManager sm;
  auto cu = ParseOne(sm, "packed_elem_signed.sv", src);
  EXPECT_TRUE(cu.has_value());
  if (!cu.has_value()) {
    return;
  }

  sv::sema::ElaborateOptions opts;
  opts.top_module = "top";
  opts.sources = &sm;
  auto elab = sv::sema::Elaborate(*cu, opts);
  EXPECT_TRUE(elab.has_value());
  if (!elab.has_value() || elab->roots.empty()) {
    return;
  }
  const auto& root = elab->roots[0];
  auto find_sig = [&](std::string_view name) -> const sv::sema::ElaboratedSignal* {
    for (const auto& s : root.Signals()) {
      if (s.name == name) {
        return &s;
      }
    }
    return nullptr;
  };

  // Parameter `$psprintf`
  const auto* tag_p = root.FindParam("TAG");
  EXPECT_TRUE(tag_p != nullptr && std::holds_alternative<std::string>(*tag_p));
  if (tag_p != nullptr && std::holds_alternative<std::string>(*tag_p)) {
    EXPECT_EQ(std::get<std::string>(*tag_p), "u_7_2a");
  }
  const auto* lp_neg = root.FindParam("LP_ELEM_NEG");
  EXPECT_TRUE(lp_neg != nullptr && std::holds_alternative<sv::Logic4>(*lp_neg) &&
              std::get<sv::Logic4>(*lp_neg).ToU64().value_or(0) == 1u);
  const auto* lp_sneg = root.FindParam("LP_SLICE_ELEM_NEG");
  EXPECT_TRUE(lp_sneg != nullptr && std::holds_alternative<sv::Logic4>(*lp_sneg) &&
              std::get<sv::Logic4>(*lp_sneg).ToU64().value_or(0) == 1u);

  // Outer packed arrays of signed elements must be unsigned with mask bit set.
  if (const auto* s = find_sig("ia")) {
    EXPECT_TRUE(!s->type.is_signed);
    EXPECT_EQ(s->type.packed_elem_signed_mask, 1ULL);
  } else {
    EXPECT_TRUE(false);
  }
  if (const auto* s = find_sig("ba")) {
    EXPECT_TRUE(!s->type.is_signed);
    EXPECT_EQ(s->type.packed_elem_signed_mask, 1ULL);
  } else {
    EXPECT_TRUE(false);
  }
  if (const auto* s = find_sig("sa")) {
    EXPECT_TRUE(!s->type.is_signed);
    EXPECT_EQ(s->type.packed_elem_signed_mask, 1ULL);
  } else {
    EXPECT_TRUE(false);
  }
  if (const auto* s = find_sig("s1a")) {
    EXPECT_TRUE(!s->type.is_signed);
    EXPECT_EQ(s->type.packed_elem_signed_mask, 1ULL);
  } else {
    EXPECT_TRUE(false);
  }
  if (const auto* s = find_sig("c")) {
    EXPECT_TRUE(s->type.is_signed);
    EXPECT_EQ(s->type.packed_elem_signed_mask, 0ULL);
  } else {
    EXPECT_TRUE(false);
  }

  // `type(...)` checks via InferExprTypeWithUnpackedElab
  auto check_sig = [&](std::string_view n, uint32_t w, bool sgn, uint64_t mask) {
    const auto* s = find_sig(n);
    EXPECT_TRUE(s != nullptr);
    if (s != nullptr) {
      EXPECT_EQ(s->type.width, w);
      EXPECT_EQ(s->type.is_signed, sgn);
      EXPECT_EQ(s->type.packed_elem_signed_mask, mask);
    }
  };
  check_sig("t_a0", 8u, true, 0ULL);
  check_sig("t_a_slice", 16u, false, 1ULL);
  check_sig("t_a_slice0", 8u, true, 0ULL);
  check_sig("t_b0", 32u, false, 1ULL);
  check_sig("t_b01", 8u, true, 0ULL);
  check_sig("t_ia0", 32u, true, 0ULL);
  check_sig("t_ba0", 8u, true, 0ULL);
  check_sig("t_sa0", 8u, true, 0ULL);
  check_sig("t_s1a0", 1u, true, 0ULL);
  check_sig("t_s1a_slice0", 1u, true, 0ULL);

  // TypeResolver::TypeOf checks on IndexExpr / SliceExpr
  const sv::sema::DesignIndex index = sv::sema::DesignIndex::Build(*cu);
  const sv::sema::TypeResolver resolver(index);
  const sv::sema::ModuleSymbol* top_sym = index.FindModule("top");
  EXPECT_TRUE(top_sym != nullptr);
  if (top_sym != nullptr) {
    const sv::sema::ScopeContext mctx = resolver.MakeModuleScope(top_sym->id);
    auto find_lt_lhs = [&](auto&& self, const sv::syntax::Expr* e,
                           std::vector<const sv::syntax::Expr*>& out) -> void {
      if (e == nullptr)
        return;
      if (const auto* bin = std::get_if<sv::syntax::BinaryExpr>(&e->node)) {
        if (bin->op == sv::syntax::BinaryOp::kLt) {
          out.push_back(bin->lhs.get());
          return;
        }
        self(self, bin->lhs.get(), out);
        self(self, bin->rhs.get(), out);
      }
    };
    std::vector<const sv::syntax::Expr*> exprs;
    for (const auto& mi : cu->modules[0].items) {
      if (const auto* proc = std::get_if<sv::syntax::ProcessDecl>(&mi.node); proc && proc->body) {
        if (const auto* blk = std::get_if<sv::syntax::BlockStmt>(&proc->body->node)) {
          for (const auto& st : blk->stmts) {
            if (const auto* as = std::get_if<sv::syntax::AssignStmt>(&st->node); as && as->rhs) {
              find_lt_lhs(find_lt_lhs, as->rhs.get(), exprs);
            }
          }
        }
      }
    }
    EXPECT_EQ(exprs.size(), 7u);
    if (exprs.size() == 7u) {
      // a[0], a[2:1][0], c[0], ia[0], sa[0], s1a[0], s1a[2:1][0]
      const std::pair<uint32_t, bool> expected[7] = {
          {8u, true}, {8u, true}, {8u, false}, {32u, true}, {8u, true}, {1u, true}, {1u, true},
      };
      for (size_t i = 0; i < 7u; ++i) {
        const auto tr = resolver.TypeOf(*exprs[i], mctx);
        EXPECT_TRUE(tr.is_valid);
        EXPECT_EQ(tr.type.width, expected[i].first);
        EXPECT_EQ(tr.type.is_signed, expected[i].second);
      }
    }
  }

  // Diagnostic for invalid `$psprintf` should report `$psprintf`, not `$sformatf`.
  const std::string bad_psprintf = R"(
module top;
  localparam string BAD = $psprintf("%q", 1);
endmodule
)";
  auto bad_res = ParseAndElab(bad_psprintf, "top");
  EXPECT_TRUE(!bad_res.has_value());
  if (!bad_res.has_value()) {
    EXPECT_TRUE(bad_res.error().message.find("$psprintf") != std::string::npos);
  }
}

// =============================================================================
// 13. IEEE §16.12 Table 16-1 SVA Precedence, Nested-Paren Fallback & Keyword Guard
// =============================================================================
void TestSvaPrecedenceNestedParenAndKeywordGuard() {
  const std::string src = R"sv(
module m_sva_prec (
  input logic clk,
  input logic a,
  input logic b,
  input logic c,
  input logic d
);
  p_dbl_impl:   assert property (@(posedge clk) ((a |-> b)));
  p_and_impls:  assert property (@(posedge clk) ((a |-> b) and (c |-> d)));
  p_seq_and_im: assert property (@(posedge clk) ((a) and (c |-> d)));
  p_bare_and_i: assert property (@(posedge clk) a and (b |-> c));
  p_and_not:    assert property (@(posedge clk) a and not b);
  p_and_alw:    assert property (@(posedge clk) a and always b);
  p_and_sev:    assert property (@(posedge clk) (a and s_eventually b));
  p_and_sevp:   assert property (@(posedge clk) (a and s_eventually(b)));
  p_and_strp:   assert property (@(posedge clk) (a and strong(b)));
  p_str_until:  assert property (@(posedge clk) strong(a) until b);
  p_not_until:  assert property (@(posedge clk) not a until b);
  p_and_until:  assert property (@(posedge clk) (a |-> b) and c until d);
  p_iff_rassoc: assert property (@(posedge clk) a iff b iff c);
  p_seq_and_im2:assert property (@(posedge clk) a and b |-> c);
  p_seq_or_im:  assert property (@(posedge clk) a or b |-> c);
  p_seq_and_d:  assert property (@(posedge clk) a and b ##1 c |-> d);
  p_pseq_and_d: assert property (@(posedge clk) ((a and b) ##1 c) |-> d);
  p_or_and_im:  assert property (@(posedge clk) a or b and (c |-> d));
  p_not_and:    assert property (@(posedge clk) not a and b);
  p_not_or:     assert property (@(posedge clk) not a or b);
  p_nxt_and:    assert property (@(posedge clk) nexttime a and b);
  p_snxt_or:    assert property (@(posedge clk) s_nexttime a or b);
  p_im_and_or:  assert property (@(posedge clk) (a |-> b) and c or d);
  p_im_and_and: assert property (@(posedge clk) (a |-> b) and c and d);
  p_and_weak:   assert property (@(posedge clk) a and weak(b));
endmodule
)sv";
  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto cu = sv::syntax::ParseSourceString(sm, "sva_prec.sv", src, {}, {}, &diags);
  if (!cu.has_value()) {
    std::fprintf(stderr, "  ParseSourceString error: %s (line %u)\n", cu.error().message.c_str(),
                 cu.error().loc.line);
  }
  EXPECT_TRUE(cu.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!cu.has_value() || cu->modules.empty()) {
    return;
  }

  using Kind = sv::syntax::SvaPropExpr::Kind;
  using SeqKind = sv::syntax::SvaSeqExpr::Kind;
  auto find_prop = [&](std::string_view label) -> const sv::syntax::SvaPropExpr* {
    for (const auto& item : cu->modules[0].items) {
      if (const auto* ca = std::get_if<sv::syntax::ConcurrentAssertDecl>(&item.node);
          ca != nullptr && ca->label == label) {
        return ca->prop.root_prop.get();
      }
    }
    return nullptr;
  };

  // ((a |-> b))
  if (const auto* p = find_prop("p_dbl_impl"); EXPECT_TRUE(p != nullptr), p != nullptr) {
    EXPECT_EQ(p->kind, Kind::kOverlapImpl);
  }

  // ((a |-> b) and (c |-> d))
  if (const auto* p = find_prop("p_and_impls"); EXPECT_TRUE(p != nullptr), p != nullptr) {
    EXPECT_EQ(p->kind, Kind::kAnd);
    EXPECT_TRUE(p->lhs != nullptr && p->lhs->kind == Kind::kOverlapImpl);
    EXPECT_TRUE(p->rhs != nullptr && p->rhs->kind == Kind::kOverlapImpl);
  }

  // ((a) and (c |-> d))
  if (const auto* p = find_prop("p_seq_and_im"); EXPECT_TRUE(p != nullptr), p != nullptr) {
    EXPECT_EQ(p->kind, Kind::kAnd);
    EXPECT_TRUE(p->lhs != nullptr && p->lhs->kind == Kind::kSequence);
    EXPECT_TRUE(p->rhs != nullptr && p->rhs->kind == Kind::kOverlapImpl);
  }

  // a and (b |-> c)
  if (const auto* p = find_prop("p_bare_and_i"); EXPECT_TRUE(p != nullptr), p != nullptr) {
    EXPECT_EQ(p->kind, Kind::kAnd);
    EXPECT_TRUE(p->lhs != nullptr && p->lhs->kind == Kind::kSequence);
    EXPECT_TRUE(p->rhs != nullptr && p->rhs->kind == Kind::kOverlapImpl);
  }

  // a and not b
  if (const auto* p = find_prop("p_and_not"); EXPECT_TRUE(p != nullptr), p != nullptr) {
    EXPECT_EQ(p->kind, Kind::kAnd);
    EXPECT_TRUE(p->lhs != nullptr && p->lhs->kind == Kind::kSequence);
    EXPECT_TRUE(p->rhs != nullptr && p->rhs->kind == Kind::kNot);
  }

  // a and always b
  if (const auto* p = find_prop("p_and_alw"); EXPECT_TRUE(p != nullptr), p != nullptr) {
    EXPECT_EQ(p->kind, Kind::kAnd);
    EXPECT_TRUE(p->lhs != nullptr && p->lhs->kind == Kind::kSequence);
    EXPECT_TRUE(p->rhs != nullptr && p->rhs->kind == Kind::kAlways);
  }

  // (a and s_eventually b)
  if (const auto* p = find_prop("p_and_sev"); EXPECT_TRUE(p != nullptr), p != nullptr) {
    EXPECT_EQ(p->kind, Kind::kAnd);
    EXPECT_TRUE(p->lhs != nullptr && p->lhs->kind == Kind::kSequence);
    EXPECT_TRUE(p->rhs != nullptr && p->rhs->kind == Kind::kSEventually);
  }

  // (a and s_eventually(b)) — must NOT be misparsed as CallExpr("s_eventually", b)!
  if (const auto* p = find_prop("p_and_sevp"); EXPECT_TRUE(p != nullptr), p != nullptr) {
    EXPECT_EQ(p->kind, Kind::kAnd);
    EXPECT_TRUE(p->lhs != nullptr && p->lhs->kind == Kind::kSequence);
    EXPECT_TRUE(p->rhs != nullptr && p->rhs->kind == Kind::kSEventually);
    if (p->rhs != nullptr && p->rhs->lhs != nullptr) {
      EXPECT_EQ(p->rhs->lhs->kind, Kind::kSequence);
      EXPECT_TRUE(p->rhs->lhs->seq != nullptr && p->rhs->lhs->seq->kind == SeqKind::kBool &&
                  p->rhs->lhs->seq->expr != nullptr);
      if (p->rhs->lhs->seq != nullptr && p->rhs->lhs->seq->expr != nullptr) {
        EXPECT_TRUE(!std::holds_alternative<sv::syntax::CallExpr>(p->rhs->lhs->seq->expr->node));
        const auto* id = std::get_if<sv::syntax::IdentExpr>(&p->rhs->lhs->seq->expr->node);
        EXPECT_TRUE(id != nullptr && id->name == "b");
      }
    }
  }

  // (a and strong(b)) — must NOT be misparsed as CallExpr("strong", b)!
  if (const auto* p = find_prop("p_and_strp"); EXPECT_TRUE(p != nullptr), p != nullptr) {
    EXPECT_EQ(p->kind, Kind::kAnd);
    EXPECT_TRUE(p->rhs != nullptr && p->rhs->kind == Kind::kSequence && p->rhs->is_strong);
    if (p->rhs != nullptr && p->rhs->seq != nullptr && p->rhs->seq->expr != nullptr) {
      EXPECT_TRUE(!std::holds_alternative<sv::syntax::CallExpr>(p->rhs->seq->expr->node));
    }
  }

  // strong(a) until b
  if (const auto* p = find_prop("p_str_until"); EXPECT_TRUE(p != nullptr), p != nullptr) {
    EXPECT_EQ(p->kind, Kind::kUntil);
    EXPECT_TRUE(p->lhs != nullptr && p->lhs->kind == Kind::kSequence && p->lhs->is_strong);
    EXPECT_TRUE(p->rhs != nullptr && p->rhs->kind == Kind::kSequence);
  }

  // not a until b  ==>  (not a) until b
  if (const auto* p = find_prop("p_not_until"); EXPECT_TRUE(p != nullptr), p != nullptr) {
    EXPECT_EQ(p->kind, Kind::kUntil);
    EXPECT_TRUE(p->lhs != nullptr && p->lhs->kind == Kind::kNot);
    EXPECT_TRUE(p->rhs != nullptr && p->rhs->kind == Kind::kSequence);
  }

  // (a |-> b) and c until d  ==>  ((a |-> b) and c) until d
  if (const auto* p = find_prop("p_and_until"); EXPECT_TRUE(p != nullptr), p != nullptr) {
    EXPECT_EQ(p->kind, Kind::kUntil);
    EXPECT_TRUE(p->lhs != nullptr && p->lhs->kind == Kind::kAnd);
    if (p->lhs != nullptr) {
      EXPECT_TRUE(p->lhs->lhs != nullptr && p->lhs->lhs->kind == Kind::kOverlapImpl);
      EXPECT_TRUE(p->lhs->rhs != nullptr && p->lhs->rhs->kind == Kind::kSequence);
    }
    EXPECT_TRUE(p->rhs != nullptr && p->rhs->kind == Kind::kSequence);
  }

  // a iff b iff c  ==>  a iff (b iff c) (right-associative per IEEE Table 16-1)
  if (const auto* p = find_prop("p_iff_rassoc"); EXPECT_TRUE(p != nullptr), p != nullptr) {
    EXPECT_EQ(p->kind, Kind::kIff);
    EXPECT_TRUE(p->lhs != nullptr && p->lhs->kind == Kind::kSequence);
    EXPECT_TRUE(p->rhs != nullptr && p->rhs->kind == Kind::kIff);
  }

  // a and b |-> c  ==>  (a and b) |-> c (sequence `and` binds tighter than `|->`)
  if (const auto* p = find_prop("p_seq_and_im2"); EXPECT_TRUE(p != nullptr), p != nullptr) {
    EXPECT_EQ(p->kind, Kind::kOverlapImpl);
    EXPECT_TRUE(p->seq != nullptr && p->seq->kind == SeqKind::kAnd);
  }

  // a or b and (c |-> d)  ==>  a or (b and (c |-> d))
  if (const auto* p = find_prop("p_or_and_im"); EXPECT_TRUE(p != nullptr), p != nullptr) {
    EXPECT_EQ(p->kind, Kind::kOr);
    EXPECT_TRUE(p->lhs != nullptr && p->lhs->kind == Kind::kSequence);
    EXPECT_TRUE(p->rhs != nullptr && p->rhs->kind == Kind::kAnd);
    if (p->rhs != nullptr) {
      EXPECT_TRUE(p->rhs->rhs != nullptr && p->rhs->rhs->kind == Kind::kOverlapImpl);
    }
  }

  // a or b |-> c  ==>  (a or b) |-> c
  if (const auto* p = find_prop("p_seq_or_im"); EXPECT_TRUE(p != nullptr), p != nullptr) {
    EXPECT_EQ(p->kind, Kind::kOverlapImpl);
    EXPECT_TRUE(p->seq != nullptr && p->seq->kind == SeqKind::kOr);
  }

  // a and b ##1 c |-> d  ==>  (a and (b ##1 c)) |-> d
  if (const auto* p = find_prop("p_seq_and_d"); EXPECT_TRUE(p != nullptr), p != nullptr) {
    EXPECT_EQ(p->kind, Kind::kOverlapImpl);
    EXPECT_TRUE(p->seq != nullptr && p->seq->kind == SeqKind::kAnd);
    if (p->seq != nullptr) {
      EXPECT_TRUE(p->seq->lhs != nullptr && p->seq->lhs->kind == SeqKind::kBool);
      EXPECT_TRUE(p->seq->rhs != nullptr && p->seq->rhs->kind == SeqKind::kConcat);
    }
  }

  // ((a and b) ##1 c) |-> d
  if (const auto* p = find_prop("p_pseq_and_d"); EXPECT_TRUE(p != nullptr), p != nullptr) {
    EXPECT_EQ(p->kind, Kind::kOverlapImpl);
    EXPECT_TRUE(p->seq != nullptr && p->seq->kind == SeqKind::kConcat);
    if (p->seq != nullptr) {
      EXPECT_TRUE(p->seq->lhs != nullptr && p->seq->lhs->kind == SeqKind::kAnd);
      EXPECT_TRUE(p->seq->rhs != nullptr && p->seq->rhs->kind == SeqKind::kBool);
    }
  }

  // not a and b  ==>  (not a) and b  (NOT `not (a and b)`)
  if (const auto* p = find_prop("p_not_and"); EXPECT_TRUE(p != nullptr), p != nullptr) {
    EXPECT_EQ(p->kind, Kind::kAnd);
    EXPECT_TRUE(p->lhs != nullptr && p->lhs->kind == Kind::kNot);
    EXPECT_TRUE(p->rhs != nullptr && p->rhs->kind == Kind::kSequence);
  }

  // not a or b  ==>  (not a) or b
  if (const auto* p = find_prop("p_not_or"); EXPECT_TRUE(p != nullptr), p != nullptr) {
    EXPECT_EQ(p->kind, Kind::kOr);
    EXPECT_TRUE(p->lhs != nullptr && p->lhs->kind == Kind::kNot);
    EXPECT_TRUE(p->rhs != nullptr && p->rhs->kind == Kind::kSequence);
  }

  // nexttime a and b  ==>  (nexttime a) and b
  if (const auto* p = find_prop("p_nxt_and"); EXPECT_TRUE(p != nullptr), p != nullptr) {
    EXPECT_EQ(p->kind, Kind::kAnd);
    EXPECT_TRUE(p->lhs != nullptr && p->lhs->kind == Kind::kNexttime);
    EXPECT_TRUE(p->rhs != nullptr && p->rhs->kind == Kind::kSequence);
  }

  // s_nexttime a or b  ==>  (s_nexttime a) or b
  if (const auto* p = find_prop("p_snxt_or"); EXPECT_TRUE(p != nullptr), p != nullptr) {
    EXPECT_EQ(p->kind, Kind::kOr);
    EXPECT_TRUE(p->lhs != nullptr && p->lhs->kind == Kind::kSNexttime);
    EXPECT_TRUE(p->rhs != nullptr && p->rhs->kind == Kind::kSequence);
  }

  // (a |-> b) and c or d  ==>  ((a |-> b) and c) or d
  if (const auto* p = find_prop("p_im_and_or"); EXPECT_TRUE(p != nullptr), p != nullptr) {
    EXPECT_EQ(p->kind, Kind::kOr);
    EXPECT_TRUE(p->lhs != nullptr && p->lhs->kind == Kind::kAnd);
    if (p->lhs != nullptr) {
      EXPECT_TRUE(p->lhs->lhs != nullptr && p->lhs->lhs->kind == Kind::kOverlapImpl);
      EXPECT_TRUE(p->lhs->rhs != nullptr && p->lhs->rhs->kind == Kind::kSequence);
    }
    EXPECT_TRUE(p->rhs != nullptr && p->rhs->kind == Kind::kSequence);
  }

  // (a |-> b) and c and d  ==>  ((a |-> b) and c) and d (left-associative)
  if (const auto* p = find_prop("p_im_and_and"); EXPECT_TRUE(p != nullptr), p != nullptr) {
    EXPECT_EQ(p->kind, Kind::kAnd);
    EXPECT_TRUE(p->lhs != nullptr && p->lhs->kind == Kind::kAnd);
    if (p->lhs != nullptr) {
      EXPECT_TRUE(p->lhs->lhs != nullptr && p->lhs->lhs->kind == Kind::kOverlapImpl);
      EXPECT_TRUE(p->lhs->rhs != nullptr && p->lhs->rhs->kind == Kind::kSequence);
    }
    EXPECT_TRUE(p->rhs != nullptr && p->rhs->kind == Kind::kSequence);
  }

  // a and weak(b) — explicit `weak(...)` wrapper must not fold into `SvaSeqExpr::kAnd`
  if (const auto* p = find_prop("p_and_weak"); EXPECT_TRUE(p != nullptr), p != nullptr) {
    EXPECT_EQ(p->kind, Kind::kAnd);
    EXPECT_TRUE(p->lhs != nullptr && p->lhs->kind == Kind::kSequence &&
                !p->lhs->has_explicit_strength);
    EXPECT_TRUE(p->rhs != nullptr && p->rhs->kind == Kind::kSequence &&
                p->rhs->has_explicit_strength && !p->rhs->is_strong);
  }
}

}  // namespace

int main() {
  TestExpectStatementAstAndSema();
  TestCheckerProcLoopRandAndLet();
  TestMixedTimescaleTimeunitAndGlobalPrecision();
  TestMfcuVsSfcuCompilationUnitAndResetall();
  TestPreprocessorPasteStringifyDefaultsAndLine();
  TestNettypeRnmResolutionFunctionTypeCheck();
  TestParamClassStaticSpecializationsAndForwardTypedef();
  TestAbstractClassConstSuperCopyCastAndExtern();
  TestTaggedUnionAndMatchesPatternSema();
  TestStreamingSliceDynArrayQueueAndStructs();
  TestArrayLocatorOrderingAndReductionWithClause();
  TestSignedPackedArrayElemMaskAndPsprintf();
  TestSvaPrecedenceNestedParenAndKeywordGuard();

  if (g_failures > 0) {
    std::fprintf(stderr, "sv_sva_timescale_types_test: %d failure(s)\n", g_failures);
    return 1;
  }
  std::printf("sv_sva_timescale_types_test: all 13 suites PASSED\n");
  return 0;
}
