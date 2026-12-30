#include <array>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "sv/base/cancel.hpp"
#include "sv/base/diagnostic.hpp"
#include "sv/base/error.hpp"
#include "sv/base/vfs.hpp"
#include "sv/query/filelist.hpp"
#include "sv/query/host.hpp"
#include "sv/query/workspace.hpp"
#include "sv/syntax/ast.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/source.hpp"
#include "sv/syntax/workspace_driver.hpp"

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
  if (!cond) {
    std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
    ++g_failures;
  }
}

#define EXPECT_TRUE(expr) Check(static_cast<bool>(expr), #expr, __LINE__)

[[nodiscard]] std::string_view SliceOf(std::string_view src, const sv::SourceSpan& sp) {
  if (sp.start_offset > src.size() || sp.end_offset > src.size() ||
      sp.end_offset < sp.start_offset) {
    return {};
  }
  return src.substr(sp.start_offset, sp.ByteLength());
}

[[nodiscard]] bool ContainsStr(const std::vector<std::string>& vec, std::string_view target) {
  for (const auto& s : vec) {
    if (s == target) {
      return true;
    }
  }
  return false;
}

// =============================================================================
// 1. A1 — SourceSpan on Declarations, Statements, and Expressions
// =============================================================================

void TestAstSourceSpans() {
  const std::string src =
      "package my_pkg;\n"
      "  typedef logic [7:0] byte_t;\n"
      "  class box;\n"
      "    int val;\n"
      "    extern function int get_val();\n"
      "    function void set_val(int v);\n"
      "      val = v;\n"
      "    endfunction : set_val\n"
      "  endclass\n"
      "endpackage : my_pkg\n"
      "interface bus_if;\n"
      "  logic req;\n"
      "endinterface\n"
      "module top(input logic [7:0] a, b, c, input logic sel, output logic [7:0] y);\n"
      "  logic [7:0] tmp = 8'h00;\n"
      "  always_comb begin : blk\n"
      "    if (sel) begin\n"
      "      tmp = (~a) + b * c;\n"
      "    end else begin\n"
      "      tmp = sel ? {a[3:0], b[3:0]} : 8'(c);\n"
      "    end\n"
      "    y = my_fn(tmp, a);\n"
      "  end\n"
      "  function automatic logic [7:0] my_fn(input logic [7:0] x, input logic [7:0] z);\n"
      "    for (int i = 0; i < 2; i++) begin\n"
      "      x = x + z;\n"
      "    end\n"
      "    return x;\n"
      "  endfunction\n"
      "endmodule : top\n";

  sv::syntax::SourceManager sm;
  auto cu = sv::syntax::ParseSourceString(sm, "spans.sv", src);
  EXPECT_TRUE(cu.has_value());
  if (!cu.has_value()) {
    return;
  }

  // PackageDecl
  EXPECT_TRUE(cu->packages.size() == 1u);
  const auto& pkg = cu->packages[0];
  EXPECT_TRUE(pkg.span.IsKnown());
  EXPECT_TRUE(pkg.loc == pkg.span.start);
  EXPECT_TRUE(pkg.EndLoc() == pkg.span.end);
  EXPECT_TRUE(SliceOf(src, pkg.span) == src.substr(0, pkg.span.ByteLength()));
  EXPECT_TRUE(SliceOf(src, pkg.span).starts_with("package my_pkg;"));
  EXPECT_TRUE(SliceOf(src, pkg.span).ends_with("endpackage : my_pkg"));

  // ClassDecl + Field VarDecl + SubprogramDecl (extern + body)
  const auto* cls = std::get_if<sv::syntax::ClassDecl>(&pkg.items[1].node);
  EXPECT_TRUE(cls != nullptr);
  if (cls != nullptr) {
    EXPECT_TRUE(cls->span.IsKnown());
    EXPECT_TRUE(cls->loc == cls->span.start);
    EXPECT_TRUE(SliceOf(src, cls->span).starts_with("class box;"));
    EXPECT_TRUE(SliceOf(src, cls->span).ends_with("endclass"));

    EXPECT_TRUE(cls->fields.size() == 1u);
    EXPECT_TRUE(cls->fields[0].span.IsKnown());
    EXPECT_TRUE(cls->fields[0].loc == cls->fields[0].span.start);
    EXPECT_TRUE(SliceOf(src, cls->fields[0].span) == "val");

    EXPECT_TRUE(cls->methods.size() == 2u);
    // extern prototype ends at `;`
    EXPECT_TRUE(cls->methods[0].span.IsKnown());
    EXPECT_TRUE(cls->methods[0].loc == cls->methods[0].span.start);
    EXPECT_TRUE(SliceOf(src, cls->methods[0].span) == "function int get_val();");

    // full method ends at `endfunction : set_val`
    EXPECT_TRUE(cls->methods[1].span.IsKnown());
    EXPECT_TRUE(cls->methods[1].loc == cls->methods[1].span.start);
    EXPECT_TRUE(SliceOf(src, cls->methods[1].span).starts_with("function void set_val"));
    EXPECT_TRUE(SliceOf(src, cls->methods[1].span).ends_with("endfunction : set_val"));
  }

  // InterfaceDecl + ModuleDecl
  EXPECT_TRUE(cu->modules.size() == 2u);
  const auto& iface = cu->modules[0];
  EXPECT_TRUE(iface.is_interface);
  EXPECT_TRUE(iface.span.IsKnown());
  EXPECT_TRUE(iface.loc == iface.span.start);
  EXPECT_TRUE(SliceOf(src, iface.span).starts_with("interface bus_if;"));
  EXPECT_TRUE(SliceOf(src, iface.span).ends_with("endinterface"));

  const auto& mod = cu->modules[1];
  EXPECT_TRUE(!mod.is_interface);
  EXPECT_TRUE(mod.span.IsKnown());
  EXPECT_TRUE(mod.loc == mod.span.start);
  EXPECT_TRUE(SliceOf(src, mod.span).starts_with("module top("));
  EXPECT_TRUE(SliceOf(src, mod.span).ends_with("endmodule : top"));

  // VarDecl with initializer
  const auto* tmp_var = std::get_if<sv::syntax::VarDecl>(&mod.items[0].node);
  EXPECT_TRUE(tmp_var != nullptr);
  if (tmp_var != nullptr) {
    EXPECT_TRUE(tmp_var->span.IsKnown());
    EXPECT_TRUE(tmp_var->loc == tmp_var->span.start);
    EXPECT_TRUE(SliceOf(src, tmp_var->span) == "tmp = 8'h00");
    EXPECT_TRUE(tmp_var->init != nullptr);
    EXPECT_TRUE(SliceOf(src, tmp_var->init->span) == "8'h00");
  }

  // ProcessDecl -> BlockStmt -> IfStmt -> AssignStmt -> Expressions
  const auto* proc = std::get_if<sv::syntax::ProcessDecl>(&mod.items[1].node);
  EXPECT_TRUE(proc != nullptr && proc->body != nullptr);
  if (proc != nullptr && proc->body != nullptr) {
    const auto& blk_stmt = *proc->body;
    EXPECT_TRUE(blk_stmt.span.IsKnown());
    EXPECT_TRUE(blk_stmt.loc == blk_stmt.span.start);
    EXPECT_TRUE(SliceOf(src, blk_stmt.span).starts_with("begin : blk"));
    EXPECT_TRUE(SliceOf(src, blk_stmt.span).ends_with("end"));

    const auto* blk = std::get_if<sv::syntax::BlockStmt>(&blk_stmt.node);
    EXPECT_TRUE(blk != nullptr && blk->stmts.size() == 2u);
    if (blk != nullptr && blk->stmts.size() == 2u) {
      const auto& if_s = *blk->stmts[0];
      EXPECT_TRUE(if_s.span.IsKnown());
      EXPECT_TRUE(if_s.loc == if_s.span.start);
      EXPECT_TRUE(SliceOf(src, if_s.span).starts_with("if (sel)"));
      EXPECT_TRUE(SliceOf(src, if_s.span).ends_with("end"));

      const auto* ifs = std::get_if<sv::syntax::IfStmt>(&if_s.node);
      EXPECT_TRUE(ifs != nullptr && ifs->then_branch != nullptr && ifs->else_branch != nullptr);
      if (ifs != nullptr) {
        EXPECT_TRUE(SliceOf(src, ifs->cond->span) == "sel");
        const auto* then_blk = std::get_if<sv::syntax::BlockStmt>(&ifs->then_branch->node);
        EXPECT_TRUE(then_blk != nullptr && then_blk->stmts.size() == 1u);
        if (then_blk != nullptr && !then_blk->stmts.empty()) {
          const auto& assign_s = *then_blk->stmts[0];
          EXPECT_TRUE(assign_s.loc == assign_s.span.start);
          EXPECT_TRUE(SliceOf(src, assign_s.span) == "tmp = (~a) + b * c;");
          const auto* as = std::get_if<sv::syntax::AssignStmt>(&assign_s.node);
          EXPECT_TRUE(as != nullptr && as->rhs != nullptr);
          if (as != nullptr && as->rhs != nullptr) {
            EXPECT_TRUE(as->rhs->loc == as->rhs->span.start);
            EXPECT_TRUE(SliceOf(src, as->rhs->span) == "(~a) + b * c");
            const auto* add_e = std::get_if<sv::syntax::BinaryExpr>(&as->rhs->node);
            EXPECT_TRUE(add_e != nullptr);
            if (add_e != nullptr) {
              EXPECT_TRUE(SliceOf(src, add_e->lhs->span) == "~a");
              EXPECT_TRUE(SliceOf(src, add_e->rhs->span) == "b * c");
            }
          }
        }

        const auto* else_blk = std::get_if<sv::syntax::BlockStmt>(&ifs->else_branch->node);
        EXPECT_TRUE(else_blk != nullptr && else_blk->stmts.size() == 1u);
        if (else_blk != nullptr && !else_blk->stmts.empty()) {
          const auto* as2 = std::get_if<sv::syntax::AssignStmt>(&else_blk->stmts[0]->node);
          EXPECT_TRUE(as2 != nullptr && as2->rhs != nullptr);
          if (as2 != nullptr && as2->rhs != nullptr) {
            EXPECT_TRUE(SliceOf(src, as2->rhs->span) == "sel ? {a[3:0], b[3:0]} : 8'(c)");
            const auto* tern = std::get_if<sv::syntax::TernaryExpr>(&as2->rhs->node);
            EXPECT_TRUE(tern != nullptr);
            if (tern != nullptr) {
              EXPECT_TRUE(SliceOf(src, tern->then_expr->span) == "{a[3:0], b[3:0]}");
              EXPECT_TRUE(SliceOf(src, tern->else_expr->span) == "8'(c)");
            }
          }
        }
      }

      // CallExpr: y = my_fn(tmp, a);
      const auto* call_assign = std::get_if<sv::syntax::AssignStmt>(&blk->stmts[1]->node);
      EXPECT_TRUE(call_assign != nullptr && call_assign->rhs != nullptr);
      if (call_assign != nullptr && call_assign->rhs != nullptr) {
        EXPECT_TRUE(SliceOf(src, call_assign->rhs->span) == "my_fn(tmp, a)");
      }
    }
  }

  // SubprogramDecl in module: ForStmt + ReturnStmt
  const auto* fn = std::get_if<sv::syntax::SubprogramDecl>(&mod.items[2].node);
  EXPECT_TRUE(fn != nullptr && fn->body.size() == 2u);
  if (fn != nullptr && fn->body.size() == 2u) {
    EXPECT_TRUE(fn->span.IsKnown());
    EXPECT_TRUE(fn->loc == fn->span.start);
    EXPECT_TRUE(SliceOf(src, fn->span).starts_with("function automatic"));
    EXPECT_TRUE(SliceOf(src, fn->span).ends_with("endfunction"));

    const auto& for_s = *fn->body[0];
    EXPECT_TRUE(SliceOf(src, for_s.span).starts_with("for (int i = 0; i < 2; i++)"));
    EXPECT_TRUE(SliceOf(src, for_s.span).ends_with("end"));

    const auto* fs = std::get_if<sv::syntax::ForStmt>(&for_s.node);
    EXPECT_TRUE(fs != nullptr && fs->init_vars.size() == 1u && fs->step_stmts.size() == 1u);
    if (fs != nullptr && !fs->init_vars.empty() && !fs->step_stmts.empty()) {
      EXPECT_TRUE(SliceOf(src, fs->init_vars[0].span) == "i = 0");
      EXPECT_TRUE(SliceOf(src, fs->step_stmts[0]->span) == "i++");
    }

    EXPECT_TRUE(SliceOf(src, fn->body[1]->span) == "return x;");
  }
}

// =============================================================================
// 2. A4 (Layer 0) — FilelistParser
// =============================================================================

void TestFilelistParser() {
  sv::VfsOverlay overlay;
  overlay.SetFile("proj/top.f",
                  "// line comment\n"
                  "# hash comment\n"
                  "/* multi\n"
                  "   line comment */\n"
                  "-uvm\n"
                  "-timescale 1ns/1ps\n"
                  "-top top_mod\n"
                  "--top alt_top\n"
                  "-G WIDTH=16\n"
                  "+define+SIM+DEPTH=8\n"
                  "-D FAST_MODE=1\n"
                  "+incdir+$ROOT_INC+${ROOT_INC}/sub\n"
                  "-I local_inc\n"
                  "-incdir extra_inc\n"
                  "-v libs/cells.v\n"
                  "-y libs/ip_dir\n"
                  "+libext+.sv+.v\n"
                  "-C rtl\n"
                  "\"quoted file.sv\"\n"
                  "-F ../sub/child.f\n"
                  "-f flat.f\n");
  overlay.SetFile("proj/sub/child.f",
                  "+incdir+child_inc\n"
                  "pkg_b.sv\n");
  overlay.SetFile("proj/rtl/flat.f", "flat_unit.sv\n");

  // Cycle and depth test filelists.
  overlay.SetFile("cyc/a.f", "-f cyc/b.f\na.sv\n");
  overlay.SetFile("cyc/b.f", "-f cyc/a.f\nb.sv\n");
  overlay.SetFile("dep/l0.f", "-f dep/l1.f\n");
  overlay.SetFile("dep/l1.f", "-f dep/l2.f\n");
  overlay.SetFile("dep/l2.f", "leaf.sv\n");

  const auto snap = overlay.Freeze(1);

  sv::query::FilelistParseOptions opts;
  opts.base_dir = "proj";
  opts.vfs = snap.get();
  opts.env_lookup = [](std::string_view key) -> std::optional<std::string> {
    if (key == "ROOT_INC") {
      return std::string("inc_root");
    }
    return std::nullopt;
  };

  auto res = sv::query::ParseFilelistFile("top.f", /*relative_to_filelist=*/false, opts);
  EXPECT_TRUE(res.has_value());
  if (res.has_value()) {
    EXPECT_TRUE(res->diagnostics.empty());
    EXPECT_TRUE(res->enable_uvm);
    EXPECT_TRUE(res->timescale.has_value() && *res->timescale == "1ns/1ps");
    EXPECT_TRUE(res->top_modules.size() == 2u);
    EXPECT_TRUE(res->top_modules[0] == "top_mod" && res->top_modules[1] == "alt_top");
    EXPECT_TRUE(res->param_overrides.size() == 1u);
    EXPECT_TRUE(res->param_overrides[0].first == "WIDTH" && res->param_overrides[0].second == "16");
    EXPECT_TRUE(res->defines.contains("SIM") && res->defines.at("SIM").empty());
    EXPECT_TRUE(res->defines.contains("DEPTH") && res->defines.at("DEPTH") == "8");
    EXPECT_TRUE(res->defines.contains("FAST_MODE") && res->defines.at("FAST_MODE") == "1");
    EXPECT_TRUE(res->lib_files.size() == 1u && res->lib_files[0] == "proj/libs/cells.v");
    EXPECT_TRUE(res->lib_dirs.size() == 1u && res->lib_dirs[0] == "proj/libs/ip_dir");
    EXPECT_TRUE(res->lib_exts.size() == 2u && res->lib_exts[0] == ".sv" &&
                res->lib_exts[1] == ".v");

    // Check -C, -F, -f path resolution.
    EXPECT_TRUE(ContainsStr(res->include_dirs, "proj/inc_root"));
    EXPECT_TRUE(ContainsStr(res->include_dirs, "proj/inc_root/sub"));
    EXPECT_TRUE(ContainsStr(res->include_dirs, "proj/local_inc"));
    EXPECT_TRUE(ContainsStr(res->include_dirs, "proj/extra_inc"));
    EXPECT_TRUE(ContainsStr(res->include_dirs, "proj/sub/child_inc"));

    EXPECT_TRUE(res->files.size() == 3u);
    if (res->files.size() == 3u) {
      EXPECT_TRUE(res->files[0] == "proj/rtl/quoted file.sv");
      EXPECT_TRUE(res->files[1] == "proj/sub/pkg_b.sv");
      EXPECT_TRUE(res->files[2] == "proj/rtl/flat_unit.sv");
    }
    EXPECT_TRUE(res->visited_filelists.size() == 3u);
  }

  // ParseFilelistArgs
  const std::array<std::string_view, 4> cli_args = {"-f", "top.f", "+define+CLI_FLAG", "extra.sv"};
  auto cli_res = sv::query::ParseFilelistArgs(cli_args, opts);
  EXPECT_TRUE(cli_res.has_value());
  if (cli_res.has_value()) {
    EXPECT_TRUE(cli_res->defines.contains("CLI_FLAG"));
    EXPECT_TRUE(ContainsStr(cli_res->files, "proj/extra.sv"));
    EXPECT_TRUE(ContainsStr(cli_res->files, "proj/sub/pkg_b.sv"));
  }

  // Cycle guard
  sv::query::FilelistParseOptions cyc_opts;
  cyc_opts.vfs = snap.get();
  auto cyc_res = sv::query::ParseFilelistFile("cyc/a.f", false, cyc_opts);
  EXPECT_TRUE(cyc_res.has_value());
  if (cyc_res.has_value()) {
    EXPECT_TRUE(!cyc_res->diagnostics.empty());
    EXPECT_TRUE(ContainsStr(cyc_res->files, "a.sv"));
    EXPECT_TRUE(ContainsStr(cyc_res->files, "b.sv"));
  }

  // Depth guard
  sv::query::FilelistParseOptions dep_opts;
  dep_opts.vfs = snap.get();
  dep_opts.max_depth = 1;
  auto dep_res = sv::query::ParseFilelistFile("dep/l0.f", false, dep_opts);
  EXPECT_TRUE(dep_res.has_value());
  if (dep_res.has_value()) {
    EXPECT_TRUE(!dep_res->diagnostics.empty());
    EXPECT_TRUE(dep_res->files.empty());  // leaf.sv at depth 2 was blocked by max_depth=1
  }
}

// =============================================================================
// 3. A4 (Layer 0) — CompilationGraph
// =============================================================================

void TestCompilationGraph() {
  sv::query::CompilationGraph g;
  g.UpsertUnit(sv::query::UnitDepSummary{
      .path = "rtl/pkg_a.sv",
      .included_files = {"inc/defs.svh"},
      .defined_packages = {"pkg_a"},
      .imported_packages = {},
      .defined_units = {"pkg_a"},
      .interface_hash = 101,
  });
  g.UpsertUnit(sv::query::UnitDepSummary{
      .path = "rtl/pkg_b.sv",
      .included_files = {},
      .defined_packages = {"pkg_b"},
      .imported_packages = {"pkg_a"},
      .defined_units = {"pkg_b"},
      .interface_hash = 202,
  });
  g.UpsertUnit(sv::query::UnitDepSummary{
      .path = "rtl/top.sv",
      .included_files = {},
      .defined_packages = {},
      .imported_packages = {"pkg_b"},
      .defined_units = {"top"},
      .interface_hash = 303,
  });
  g.UpsertUnit(sv::query::UnitDepSummary{
      .path = "rtl/unrelated.sv",
      .included_files = {},
      .defined_packages = {},
      .imported_packages = {},
      .defined_units = {"unrelated"},
      .interface_hash = 404,
  });

  EXPECT_TRUE(g.UnitCount() == 4u);
  EXPECT_TRUE(g.GetUnit("./rtl/pkg_a.sv") != nullptr);
  EXPECT_TRUE(g.GetUnit("rtl/missing.sv") == nullptr);

  // Topological order: pkg_a.sv < pkg_b.sv < top.sv
  const auto topo = g.PackageTopologicalOrder();
  EXPECT_TRUE(topo.size() == 4u);
  auto index_of = [&](std::string_view p) -> size_t {
    for (size_t i = 0; i < topo.size(); ++i) {
      if (topo[i] == p) {
        return i;
      }
    }
    return topo.size();
  };
  EXPECT_TRUE(index_of("rtl/pkg_a.sv") < index_of("rtl/pkg_b.sv"));
  EXPECT_TRUE(index_of("rtl/pkg_b.sv") < index_of("rtl/top.sv"));

  // Transitive header -> pkg_a -> pkg_b -> top invalidation
  const std::array<std::string_view, 1> hdr_change = {"inc/defs.svh"};
  const auto affected = g.AffectedUnits(hdr_change);
  EXPECT_TRUE(affected.size() == 3u);
  EXPECT_TRUE(ContainsStr(affected, "rtl/pkg_a.sv"));
  EXPECT_TRUE(ContainsStr(affected, "rtl/pkg_b.sv"));
  EXPECT_TRUE(ContainsStr(affected, "rtl/top.sv"));
  EXPECT_TRUE(!ContainsStr(affected, "rtl/unrelated.sv"));

  EXPECT_TRUE(g.RemoveUnit("rtl/unrelated.sv"));
  EXPECT_TRUE(!g.RemoveUnit("rtl/unrelated.sv"));
  EXPECT_TRUE(g.UnitCount() == 3u);
}

// =============================================================================
// 4. A4 (Layer 1) — WorkspaceDriver (Memoization + Header & Package Invalidation)
// =============================================================================

void TestWorkspaceDriver() {
  sv::query::AnalysisHost host;
  host.SetFile("proj/inc/defs.svh", "`define WORD_W 8\n", sv::Durability::kMedium);
  host.SetFile("proj/rtl/pkg_a.sv",
               "`include \"defs.svh\"\n"
               "package pkg_a;\n"
               "  typedef logic [`WORD_W-1:0] word_t;\n"
               "  function automatic int add_one(int x);\n"
               "    return x + 1;\n"
               "  endfunction\n"
               "endpackage\n",
               sv::Durability::kMedium);
  host.SetFile("proj/rtl/top.sv",
               "package dummy; endpackage\n"
               "module top(input logic clk);\n"
               "  import pkg_a::*;\n"
               "  word_t data;\n"
               "endmodule\n",
               sv::Durability::kLow);
  host.SetFile("proj/rtl/unrelated.sv", "module unrelated(input logic x); endmodule\n",
               sv::Durability::kLow);

  const auto vfs_snap = host.Snapshot().VfsPtr();
  sv::query::FilelistResult fl;
  fl.include_dirs = {"proj/inc"};
  // Intentionally list top.sv before pkg_a.sv to verify fixed-point / topo handling.
  fl.files = {"proj/rtl/top.sv", "proj/rtl/pkg_a.sv", "proj/rtl/unrelated.sv"};

  sv::syntax::WorkspaceDriver driver(host);
  EXPECT_TRUE(driver.LoadFromFilelist(fl).has_value());

  auto all1 = driver.ParseAll();
  EXPECT_TRUE(all1.has_value());
  if (!all1.has_value()) {
    return;
  }
  EXPECT_TRUE(driver.Graph().UnitCount() == 3u);
  const auto* pkg_summary = driver.Graph().GetUnit("proj/rtl/pkg_a.sv");
  EXPECT_TRUE(pkg_summary != nullptr);
  if (pkg_summary != nullptr) {
    EXPECT_TRUE(ContainsStr(pkg_summary->included_files, "proj/inc/defs.svh"));
    EXPECT_TRUE(ContainsStr(pkg_summary->defined_packages, "pkg_a"));
  }

  // 1. Memoization cache hit without edits
  const uint64_t recomp_before_hit = host.Stats().recomputations;
  const uint64_t hits_before = host.Stats().cache_hits;
  auto top_cached = driver.ParseUnit("proj/rtl/top.sv");
  EXPECT_TRUE(top_cached.has_value());
  EXPECT_TRUE(host.Stats().recomputations == recomp_before_hit);
  EXPECT_TRUE(host.Stats().cache_hits > hits_before);

  // 2. Body-only edit to pkg_a.sv -> interface_hash unchanged -> top.sv stays cached!
  const uint64_t pkg_hash_before = driver.Graph().GetUnit("proj/rtl/pkg_a.sv")->interface_hash;
  (void)driver.ApplyFileEdit("proj/rtl/pkg_a.sv",
                             "`include \"defs.svh\"\n"
                             "package pkg_a;\n"
                             "  typedef logic [`WORD_W-1:0] word_t;\n"
                             "  function automatic int add_one(int x);\n"
                             "    return x + 2;\n"
                             "  endfunction\n"
                             "endpackage\n",
                             sv::Durability::kMedium);
  auto pkg_after_body = driver.ParseUnit("proj/rtl/pkg_a.sv");
  EXPECT_TRUE(pkg_after_body.has_value());
  EXPECT_TRUE((*pkg_after_body)->interface_hash == pkg_hash_before);

  const uint64_t recomp_before_top_cutoff = host.Stats().recomputations;
  const uint64_t cutoffs_before = host.Stats().early_cutoffs;
  auto top_after_body = driver.ParseUnit("proj/rtl/top.sv");
  EXPECT_TRUE(top_after_body.has_value());
  EXPECT_TRUE(host.Stats().recomputations == recomp_before_top_cutoff);
  EXPECT_TRUE(host.Stats().early_cutoffs > cutoffs_before);

  // 3. Header edit (defs.svh changes WORD_W from 8 -> 16):
  //    - unrelated.sv stays cached (early cutoff)
  //    - pkg_a.sv recomputes with a new interface_hash
  //    - top.sv sees pkg_a interface_hash change and recomputes!
  const auto affected_hdr =
      driver.ApplyFileEdit("proj/inc/defs.svh", "`define WORD_W 16\n", sv::Durability::kMedium);
  EXPECT_TRUE(ContainsStr(affected_hdr, "proj/rtl/pkg_a.sv"));
  EXPECT_TRUE(ContainsStr(affected_hdr, "proj/rtl/top.sv"));
  EXPECT_TRUE(!ContainsStr(affected_hdr, "proj/rtl/unrelated.sv"));

  const uint64_t recomp_before_unrel = host.Stats().recomputations;
  auto unrel_cached = driver.ParseUnit("proj/rtl/unrelated.sv");
  EXPECT_TRUE(unrel_cached.has_value());
  EXPECT_TRUE(host.Stats().recomputations == recomp_before_unrel);

  const uint64_t recomp_before_pkg_hdr = host.Stats().recomputations;
  auto pkg_after_hdr = driver.ParseUnit("proj/rtl/pkg_a.sv");
  EXPECT_TRUE(pkg_after_hdr.has_value());
  EXPECT_TRUE(host.Stats().recomputations == recomp_before_pkg_hdr + 1u);
  EXPECT_TRUE((*pkg_after_hdr)->interface_hash != pkg_hash_before);

  const uint64_t recomp_before_top_hdr = host.Stats().recomputations;
  auto top_after_hdr = driver.ParseUnit("proj/rtl/top.sv");
  EXPECT_TRUE(top_after_hdr.has_value());
  EXPECT_TRUE(host.Stats().recomputations == recomp_before_top_hdr + 1u);

  // 4. File removal via ApplyFileEdit(..., std::nullopt)
  (void)driver.ApplyFileEdit("proj/rtl/unrelated.sv", std::nullopt);
  EXPECT_TRUE(driver.Graph().GetUnit("proj/rtl/unrelated.sv") == nullptr);
  EXPECT_TRUE(driver.Graph().UnitCount() == 2u);
}

// =============================================================================
// 5. Phase 1D — Stratum-Parallel WorkspaceDriver Determinism
// =============================================================================

void PopulateParallelFixture(sv::query::AnalysisHost& host, sv::query::FilelistResult& fl) {
  host.SetFile("par/inc/common.svh",
               "`define DATA_W 16\n"
               "`define ADDR_W 8\n",
               sv::Durability::kMedium);
  host.SetFile("par/rtl/pkg_a.sv",
               "`include \"common.svh\"\n"
               "package pkg_a;\n"
               "  typedef logic [`DATA_W-1:0] data_t;\n"
               "  typedef logic [`ADDR_W-1:0] addr_t;\n"
               "  localparam int LANE_COUNT = 4;\n"
               "  function automatic data_t inc_data(input data_t v);\n"
               "    return v + 1;\n"
               "  endfunction\n"
               "endpackage\n",
               sv::Durability::kMedium);
  host.SetFile("par/rtl/pkg_b.sv",
               "package pkg_b;\n"
               "  import pkg_a::*;\n"
               "  typedef struct packed {\n"
               "    addr_t addr;\n"
               "    data_t data;\n"
               "  } req_t;\n"
               "  function automatic data_t mask_data(input req_t r);\n"
               "    return r.data;\n"
               "  endfunction\n"
               "endpackage\n",
               sv::Durability::kMedium);
  host.SetFile("par/rtl/pkg_c.sv",
               "package pkg_c;\n"
               "  typedef enum logic [1:0] {\n"
               "    ST_IDLE = 2'd0,\n"
               "    ST_RUN  = 2'd1,\n"
               "    ST_DONE = 2'd2\n"
               "  } state_e;\n"
               "endpackage\n",
               sv::Durability::kMedium);
  host.SetFile("par/rtl/mod_ok1.sv",
               "module mod_ok1(input logic clk, input logic rst_n, output logic [15:0] y);\n"
               "  import pkg_b::*;\n"
               "  req_t r;\n"
               "  always_ff @(posedge clk or negedge rst_n) begin\n"
               "    if (!rst_n) y <= '0;\n"
               "    else y <= r.data;\n"
               "  end\n"
               "endmodule\n",
               sv::Durability::kLow);
  host.SetFile("par/rtl/mod_ok2.sv",
               "module mod_ok2(input logic clk, output logic busy);\n"
               "  import pkg_c::*;\n"
               "  state_e st;\n"
               "  always_comb begin\n"
               "    busy = (st == ST_RUN);\n"
               "  end\n"
               "endmodule\n",
               sv::Durability::kLow);
  host.SetFile("par/rtl/mod_ok3.sv",
               "module mod_ok3(input logic [7:0] a, input logic [7:0] b, output logic [7:0] s);\n"
               "  assign s = a + b;\n"
               "endmodule\n",
               sv::Durability::kLow);
  host.SetFile("par/rtl/mod_err1.sv",
               "module mod_err1(input logic a, output logic b);\n"
               "  assign b = ;\n"
               "endmodule\n",
               sv::Durability::kLow);
  host.SetFile("par/rtl/mod_err2.sv",
               "module mod_err2(input logic x);\n"
               "  logic [3:0] bad = ;\n"
               "  assign x = ;\n"
               "endmodule\n",
               sv::Durability::kLow);

  fl.include_dirs = {"par/inc"};
  fl.files = {
      "par/rtl/mod_err2.sv", "par/rtl/mod_ok1.sv",  "par/rtl/pkg_b.sv", "par/rtl/mod_ok3.sv",
      "par/rtl/pkg_a.sv",    "par/rtl/mod_err1.sv", "par/rtl/pkg_c.sv", "par/rtl/mod_ok2.sv",
  };
}

void ExpectArtifactsIdentical(
    const std::vector<std::shared_ptr<const sv::syntax::ParsedUnitArtifact>>& lhs,
    const std::vector<std::shared_ptr<const sv::syntax::ParsedUnitArtifact>>& rhs) {
  EXPECT_TRUE(lhs.size() == rhs.size());
  if (lhs.size() != rhs.size()) {
    return;
  }
  for (size_t i = 0u; i < lhs.size(); ++i) {
    const auto& a = *lhs[i];
    const auto& b = *rhs[i];
    EXPECT_TRUE(a.path == b.path);
    EXPECT_TRUE(a.interface_hash == b.interface_hash);
    EXPECT_TRUE(a.had_errors == b.had_errors);
    EXPECT_TRUE(a.included_files == b.included_files);
    EXPECT_TRUE(a.unit.modules.size() == b.unit.modules.size());
    EXPECT_TRUE(a.unit.packages.size() == b.unit.packages.size());
    EXPECT_TRUE(a.unit.unit_items.size() == b.unit.unit_items.size());
    EXPECT_TRUE(a.macro_defs.size() == b.macro_defs.size());
    EXPECT_TRUE(a.macro_refs.size() == b.macro_refs.size());
    EXPECT_TRUE(a.inactive_ranges.size() == b.inactive_ranges.size());
    EXPECT_TRUE(a.diagnostics.size() == b.diagnostics.size());
    if (a.diagnostics.size() == b.diagnostics.size()) {
      for (size_t d = 0u; d < a.diagnostics.size(); ++d) {
        EXPECT_TRUE(a.diagnostics[d].severity == b.diagnostics[d].severity);
        EXPECT_TRUE(a.diagnostics[d].code == b.diagnostics[d].code);
        EXPECT_TRUE(a.diagnostics[d].message == b.diagnostics[d].message);
        EXPECT_TRUE(a.diagnostics[d].span.file_path == b.diagnostics[d].span.file_path);
        EXPECT_TRUE(a.diagnostics[d].span.line == b.diagnostics[d].span.line);
        EXPECT_TRUE(a.diagnostics[d].span.column == b.diagnostics[d].span.column);
        EXPECT_TRUE(a.diagnostics[d].span.length == b.diagnostics[d].span.length);
      }
    }
  }
}

void TestWorkspaceDriverParallelDeterminism() {
  sv::query::AnalysisHost serial_host;
  sv::query::FilelistResult serial_fl;
  PopulateParallelFixture(serial_host, serial_fl);

  sv::query::AnalysisHost parallel_host;
  sv::query::FilelistResult parallel_fl;
  PopulateParallelFixture(parallel_host, parallel_fl);

  sv::query::AnalysisHost default_host;
  sv::query::FilelistResult default_fl;
  PopulateParallelFixture(default_host, default_fl);

  sv::syntax::WorkspaceDriver serial_driver(serial_host);
  sv::syntax::WorkspaceDriver parallel_driver(parallel_host);
  sv::syntax::WorkspaceDriver default_driver(default_host);

  EXPECT_TRUE(serial_driver.LoadFromFilelist(serial_fl).has_value());
  EXPECT_TRUE(parallel_driver.LoadFromFilelist(parallel_fl).has_value());
  EXPECT_TRUE(default_driver.LoadFromFilelist(default_fl).has_value());

  auto serial_res = serial_driver.ParseAll(sv::syntax::WorkspaceParseOptions{.worker_count = 1u});
  auto parallel_res =
      parallel_driver.ParseAll(sv::syntax::WorkspaceParseOptions{.worker_count = 4u});
  auto default_res = default_driver.ParseAll();

  EXPECT_TRUE(serial_res.has_value());
  EXPECT_TRUE(parallel_res.has_value());
  EXPECT_TRUE(default_res.has_value());
  if (!serial_res.has_value() || !parallel_res.has_value() || !default_res.has_value()) {
    return;
  }

  EXPECT_TRUE(serial_res->size() == 8u);
  ExpectArtifactsIdentical(*serial_res, *parallel_res);
  ExpectArtifactsIdentical(*serial_res, *default_res);

  // Confirm error-bearing units actually produced deterministic diagnostics.
  bool saw_error_diags = false;
  for (const auto& art : *parallel_res) {
    if (art->path == "par/rtl/mod_err1.sv" || art->path == "par/rtl/mod_err2.sv") {
      EXPECT_TRUE(art->had_errors);
      EXPECT_TRUE(!art->diagnostics.empty());
      saw_error_diags = true;
    }
  }
  EXPECT_TRUE(saw_error_diags);

  // Warm second ParseAll must be 100% cache hits with zero recomputations.
  const uint64_t serial_recomp_before = serial_host.Stats().recomputations;
  const uint64_t parallel_recomp_before = parallel_host.Stats().recomputations;
  auto serial_warm = serial_driver.ParseAll(sv::syntax::WorkspaceParseOptions{.worker_count = 1u});
  auto parallel_warm =
      parallel_driver.ParseAll(sv::syntax::WorkspaceParseOptions{.worker_count = 4u});
  EXPECT_TRUE(serial_warm.has_value() && parallel_warm.has_value());
  EXPECT_TRUE(serial_host.Stats().recomputations == serial_recomp_before);
  EXPECT_TRUE(parallel_host.Stats().recomputations == parallel_recomp_before);
  if (serial_warm.has_value() && parallel_warm.has_value()) {
    ExpectArtifactsIdentical(*serial_warm, *parallel_warm);
  }

  // Incremental header edit produces bit-identical results across serial and parallel runs.
  const std::string updated_hdr =
      "`define DATA_W 32\n"
      "`define ADDR_W 12\n";
  (void)serial_driver.ApplyFileEdit("par/inc/common.svh", updated_hdr, sv::Durability::kMedium);
  (void)parallel_driver.ApplyFileEdit("par/inc/common.svh", updated_hdr, sv::Durability::kMedium);

  auto serial_edit = serial_driver.ParseAll(sv::syntax::WorkspaceParseOptions{.worker_count = 1u});
  auto parallel_edit =
      parallel_driver.ParseAll(sv::syntax::WorkspaceParseOptions{.worker_count = 4u});
  EXPECT_TRUE(serial_edit.has_value() && parallel_edit.has_value());
  if (serial_edit.has_value() && parallel_edit.has_value()) {
    ExpectArtifactsIdentical(*serial_edit, *parallel_edit);
  }
}

// =============================================================================
// 6. Phase 1D — Cooperative Cancellation
// =============================================================================

void TestWorkspaceDriverCancellation() {
  sv::query::AnalysisHost host;
  sv::query::FilelistResult fl;
  PopulateParallelFixture(host, fl);

  sv::syntax::WorkspaceDriver driver(host);
  EXPECT_TRUE(driver.LoadFromFilelist(fl).has_value());

  sv::CancellationSource cancel_src;
  const sv::CancellationToken tok = cancel_src.Token();
  cancel_src.Cancel(sv::CancelReason::kUserRequested);

  // Both parallel and single-threaded paths must cleanly unwind with kCancelled.
  auto par_cancelled =
      driver.ParseAll(sv::syntax::WorkspaceParseOptions{.worker_count = 4u, .cancel = &tok});
  EXPECT_TRUE(!par_cancelled.has_value());
  if (!par_cancelled.has_value()) {
    EXPECT_TRUE(par_cancelled.error().code == sv::ErrorCode::kCancelled);
  }

  auto ser_cancelled =
      driver.ParseAll(sv::syntax::WorkspaceParseOptions{.worker_count = 1u, .cancel = &tok});
  EXPECT_TRUE(!ser_cancelled.has_value());
  if (!ser_cancelled.has_value()) {
    EXPECT_TRUE(ser_cancelled.error().code == sv::ErrorCode::kCancelled);
  }

  // Driver remains clean and usable after cancellation.
  sv::CancellationSource active_src;
  const sv::CancellationToken active_tok = active_src.Token();
  auto ok_res =
      driver.ParseAll(sv::syntax::WorkspaceParseOptions{.worker_count = 4u, .cancel = &active_tok});
  EXPECT_TRUE(ok_res.has_value());
  if (ok_res.has_value()) {
    EXPECT_TRUE(ok_res->size() == 8u);
  }
}

// =============================================================================
// 7. Phase 1D — Multi-Stratum Package Dependency Ordering (pkg_a -> pkg_b -> top)
// =============================================================================

void TestWorkspaceDriverDependencyStrata() {
  sv::query::AnalysisHost host;
  // Deliberately name files in reverse lexicographical order relative to their
  // dependency chain (z_pkg_a -> m_pkg_b -> a_top) to verify true stratum &
  // topological resolution independent of filename or filelist ordering.
  host.SetFile("strata/rtl/z_pkg_a.sv",
               "package pkg_a;\n"
               "  typedef logic [7:0] a_word_t;\n"
               "endpackage\n",
               sv::Durability::kMedium);
  host.SetFile("strata/rtl/m_pkg_b.sv",
               "package pkg_b;\n"
               "  import pkg_a::*;\n"
               "  typedef struct packed {\n"
               "    a_word_t lo;\n"
               "    a_word_t hi;\n"
               "  } b_pair_t;\n"
               "endpackage\n",
               sv::Durability::kMedium);
  host.SetFile("strata/rtl/a_top.sv",
               "module top(input logic clk);\n"
               "  import pkg_b::*;\n"
               "  b_pair_t reg_val;\n"
               "endmodule\n",
               sv::Durability::kLow);
  host.SetFile("strata/rtl/b_leaf.sv",
               "module leaf(input logic x, output logic y);\n"
               "  assign y = x;\n"
               "endmodule\n",
               sv::Durability::kLow);

  sv::query::FilelistResult fl;
  fl.files = {
      "strata/rtl/a_top.sv",
      "strata/rtl/m_pkg_b.sv",
      "strata/rtl/z_pkg_a.sv",
      "strata/rtl/b_leaf.sv",
  };

  sv::syntax::WorkspaceDriver driver(host);
  EXPECT_TRUE(driver.LoadFromFilelist(fl).has_value());

  auto res = driver.ParseAll(sv::syntax::WorkspaceParseOptions{.worker_count = 4u});
  EXPECT_TRUE(res.has_value());
  if (!res.has_value()) {
    return;
  }
  EXPECT_TRUE(res->size() == 4u);

  auto index_in = [](const std::vector<std::shared_ptr<const sv::syntax::ParsedUnitArtifact>>& arts,
                     std::string_view path) -> size_t {
    for (size_t i = 0u; i < arts.size(); ++i) {
      if (arts[i]->path == path) {
        return i;
      }
    }
    return arts.size();
  };

  const size_t idx_a = index_in(*res, "strata/rtl/z_pkg_a.sv");
  const size_t idx_b = index_in(*res, "strata/rtl/m_pkg_b.sv");
  const size_t idx_top = index_in(*res, "strata/rtl/a_top.sv");
  EXPECT_TRUE(idx_a < idx_b);
  EXPECT_TRUE(idx_b < idx_top);

  // Settled memo check: immediate ParseUnit on a_top.sv must be a cache hit.
  const uint64_t recomp_before_hit = host.Stats().recomputations;
  const uint64_t hits_before = host.Stats().cache_hits;
  auto top_hit = driver.ParseUnit("strata/rtl/a_top.sv");
  EXPECT_TRUE(top_hit.has_value());
  EXPECT_TRUE(host.Stats().recomputations == recomp_before_hit);
  EXPECT_TRUE(host.Stats().cache_hits > hits_before);

  // Interface change in stratum 0 (z_pkg_a.sv) propagates through stratum 1
  // (m_pkg_b.sv) to stratum 2 (a_top.sv), while b_leaf.sv stays cached.
  const uint64_t pkg_a_hash_before = (*res)[idx_a]->interface_hash;
  (void)driver.ApplyFileEdit("strata/rtl/z_pkg_a.sv",
                             "package pkg_a;\n"
                             "  typedef logic [15:0] a_word_t;\n"
                             "endpackage\n",
                             sv::Durability::kMedium);

  const uint64_t recomp_before_edit = host.Stats().recomputations;
  auto res2 = driver.ParseAll(sv::syntax::WorkspaceParseOptions{.worker_count = 4u});
  EXPECT_TRUE(res2.has_value());
  if (!res2.has_value()) {
    return;
  }

  const size_t idx_a2 = index_in(*res2, "strata/rtl/z_pkg_a.sv");
  const size_t idx_b2 = index_in(*res2, "strata/rtl/m_pkg_b.sv");
  const size_t idx_top2 = index_in(*res2, "strata/rtl/a_top.sv");
  EXPECT_TRUE(idx_a2 < idx_b2);
  EXPECT_TRUE(idx_b2 < idx_top2);
  EXPECT_TRUE((*res2)[idx_a2]->interface_hash != pkg_a_hash_before);
  // Only z_pkg_a, m_pkg_b (pkg_a interface changed), and potentially a_top recompute;
  // b_leaf.sv must hit early cutoff so recomputations <= 3 (never all 4).
  EXPECT_TRUE(host.Stats().recomputations - recomp_before_edit <= 3u);
  EXPECT_TRUE(host.Stats().recomputations - recomp_before_edit >= 2u);
}

void TestWave3bLrmEditionCaseQualifierDefparamAndConfig() {
  using sv::DiagnosticBag;
  using sv::DiagnosticCode;
  using sv::syntax::CaseQualifier;
  using sv::syntax::CaseStmt;
  using sv::syntax::ConfigRuleDecl;
  using sv::syntax::DefparamDecl;
  using sv::syntax::FeatureFlags;
  using sv::syntax::IntLiteralExpr;
  using sv::syntax::LrmEdition;
  using sv::syntax::ProcessDecl;

  // 1. LrmEdition strategy gating.
  {
    sv::syntax::SourceManager sm;
    DiagnosticBag diags;
    auto res = sv::syntax::ParseSourceString(sm, "ed_nettype.sv",
                                             "module m; nettype real rnet; endmodule\n", {},
                                             FeatureFlags{.edition = LrmEdition::kSv2005}, &diags);
    EXPECT_TRUE(!res.has_value());
    EXPECT_TRUE(diags.HasErrors());
    if (!diags.Diagnostics().empty()) {
      EXPECT_TRUE(diags.Diagnostics()[0].code == DiagnosticCode::kParseUnsupportedConstruct);
      EXPECT_TRUE(diags.Diagnostics()[0].message.find("IEEE 1800-2012") != std::string::npos);
    }
  }
  {
    sv::syntax::SourceManager sm;
    DiagnosticBag diags;
    auto res = sv::syntax::ParseSourceString(sm, "ed_interconnect.sv",
                                             "module m; interconnect w; endmodule\n", {},
                                             FeatureFlags{.edition = LrmEdition::kSv2005}, &diags);
    EXPECT_TRUE(!res.has_value());
    EXPECT_TRUE(diags.HasErrors());
    if (!diags.Diagnostics().empty()) {
      EXPECT_TRUE(diags.Diagnostics()[0].code == DiagnosticCode::kParseUnsupportedConstruct);
      EXPECT_TRUE(diags.Diagnostics()[0].message.find("IEEE 1800-2012") != std::string::npos);
    }
  }
  {
    sv::syntax::SourceManager sm;
    DiagnosticBag diags;
    auto res = sv::syntax::ParseSourceString(sm, "ed_icls.sv", "interface class ic; endclass\n", {},
                                             FeatureFlags{.edition = LrmEdition::kSv2005}, &diags);
    EXPECT_TRUE(!res.has_value());
    EXPECT_TRUE(diags.HasErrors());
    if (!diags.Diagnostics().empty()) {
      EXPECT_TRUE(diags.Diagnostics()[0].code == DiagnosticCode::kParseUnsupportedConstruct);
      EXPECT_TRUE(diags.Diagnostics()[0].message.find("IEEE 1800-2012") != std::string::npos);
    }
  }
  {
    sv::syntax::SourceManager sm;
    DiagnosticBag diags;
    auto res =
        sv::syntax::ParseSourceString(sm, "ed_2012_ok.sv",
                                      "interface class ic; endclass\n"
                                      "module m; nettype real rnet; interconnect w; endmodule\n",
                                      {}, FeatureFlags{.edition = LrmEdition::kSv2012}, &diags);
    EXPECT_TRUE(res.has_value());
    EXPECT_TRUE(!diags.HasErrors());
  }
  {
    sv::syntax::SourceManager sm;
    DiagnosticBag diags17;
    constexpr std::string_view kTriple =
        "module m; initial begin string s = \"\"\"hello\nworld\"\"\"; end endmodule\n";
    auto res17 =
        sv::syntax::ParseSourceString(sm, "ed_triple17.sv", std::string(kTriple), {},
                                      FeatureFlags{.edition = LrmEdition::kSv2017}, &diags17);
    EXPECT_TRUE(!res17.has_value());
    EXPECT_TRUE(diags17.HasErrors());
    if (!diags17.Diagnostics().empty()) {
      EXPECT_TRUE(diags17.Diagnostics()[0].code == DiagnosticCode::kParseUnsupportedConstruct);
      EXPECT_TRUE(diags17.Diagnostics()[0].message.find("IEEE 1800-2023") != std::string::npos);
    }
    DiagnosticBag diags23;
    auto res23 =
        sv::syntax::ParseSourceString(sm, "ed_triple23.sv", std::string(kTriple), {},
                                      FeatureFlags{.edition = LrmEdition::kSv2023}, &diags23);
    EXPECT_TRUE(res23.has_value());
    EXPECT_TRUE(!diags23.HasErrors());
  }

  // 2. Structured CaseQualifier, DefparamDecl, and ConfigDecl AST verification.
  {
    constexpr std::string_view kSrc = R"sv(
module top(input logic [1:0] sel, output logic [3:0] y);
  defparam u_a.u_b.W = 16, u_c.D = 4;
  always_comb begin
    unique casez (sel)
      2'b1?: y[0] = 1'b1;
      default: y[0] = 1'b0;
    endcase
    unique0 case (sel)
      2'b00: y[1] = 1'b1;
    endcase
    priority casex (sel)
      2'b0?: y[2] = 1'b1;
      default: y[2] = 1'b0;
    endcase
    case (sel)
      2'b00: y[3] = 1'b1;
      default: y[3] = 1'b0;
    endcase
  end
endmodule

config cfg_top;
  design top;
  default liblist work;
  instance top.u0 use alt_lib.fast_alu;
  instance top.u1 liblist gate_lib std_lib;
  cell alu use fast_alu;
  cell rtl_lib.fifo liblist sram_lib;
endconfig
)sv";
    sv::syntax::SourceManager sm;
    DiagnosticBag diags;
    auto cu = sv::syntax::ParseSourceString(sm, "wave3b.sv", std::string(kSrc), {}, {}, &diags);
    EXPECT_TRUE(cu.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (!cu.has_value()) {
      return;
    }

    EXPECT_TRUE(cu->modules.size() == 1u);
    if (!cu->modules.empty()) {
      const DefparamDecl* dp = nullptr;
      std::vector<CaseQualifier> quals;
      for (const auto& item : cu->modules[0].items) {
        if (const auto* d = std::get_if<DefparamDecl>(&item.node); d != nullptr) {
          dp = d;
        } else if (const auto* proc = std::get_if<ProcessDecl>(&item.node);
                   proc != nullptr && proc->body != nullptr) {
          if (const auto* blk = std::get_if<sv::syntax::BlockStmt>(&proc->body->node);
              blk != nullptr) {
            for (const auto& st : blk->stmts) {
              if (const auto* cs = std::get_if<CaseStmt>(&st->node); cs != nullptr) {
                quals.push_back(cs->qualifier);
              }
            }
          }
        }
      }
      EXPECT_TRUE(quals.size() == 4u);
      if (quals.size() == 4u) {
        EXPECT_TRUE(quals[0] == CaseQualifier::kUnique);
        EXPECT_TRUE(quals[1] == CaseQualifier::kUnique0);
        EXPECT_TRUE(quals[2] == CaseQualifier::kPriority);
        EXPECT_TRUE(quals[3] == CaseQualifier::kNone);
      }
      EXPECT_TRUE(dp != nullptr);
      if (dp != nullptr && dp->overrides.size() == 2u) {
        EXPECT_TRUE(dp->overrides[0].target_path == "u_a.u_b.W");
        const auto* lit0 = std::get_if<IntLiteralExpr>(&dp->overrides[0].value->node);
        EXPECT_TRUE(lit0 != nullptr && lit0->raw == "16");
        EXPECT_TRUE(dp->overrides[1].target_path == "u_c.D");
        const auto* lit1 = std::get_if<IntLiteralExpr>(&dp->overrides[1].value->node);
        EXPECT_TRUE(lit1 != nullptr && lit1->raw == "4");
      } else {
        EXPECT_TRUE(false);
      }
    }

    EXPECT_TRUE(cu->configs.size() == 1u);
    if (cu->configs.size() == 1u) {
      const auto& cfg = cu->configs[0];
      EXPECT_TRUE(cfg.name == "cfg_top");
      EXPECT_TRUE(cfg.design_cells.size() == 1u && cfg.design_cells[0].first.empty() &&
                  cfg.design_cells[0].second == "top");
      EXPECT_TRUE(cfg.rules.size() == 5u);
      if (cfg.rules.size() == 5u) {
        EXPECT_TRUE(cfg.rules[0].kind == ConfigRuleDecl::Kind::kDefaultLiblist);
        EXPECT_TRUE(cfg.rules[0].liblist.size() == 1u && cfg.rules[0].liblist[0] == "work");
        EXPECT_TRUE(cfg.rules[1].kind == ConfigRuleDecl::Kind::kInstanceUse);
        EXPECT_TRUE(cfg.rules[1].target == "top.u0");
        EXPECT_TRUE(cfg.rules[1].use_lib == "alt_lib");
        EXPECT_TRUE(cfg.rules[1].use_cell == "fast_alu");
        EXPECT_TRUE(cfg.rules[2].kind == ConfigRuleDecl::Kind::kInstanceLiblist);
        EXPECT_TRUE(cfg.rules[2].target == "top.u1");
        EXPECT_TRUE(cfg.rules[2].liblist.size() == 2u);
        EXPECT_TRUE(cfg.rules[3].kind == ConfigRuleDecl::Kind::kCellUse);
        EXPECT_TRUE(cfg.rules[3].target == "alu");
        EXPECT_TRUE(cfg.rules[3].use_lib.empty() && cfg.rules[3].use_cell == "fast_alu");
        EXPECT_TRUE(cfg.rules[4].kind == ConfigRuleDecl::Kind::kCellLiblist);
        EXPECT_TRUE(cfg.rules[4].target == "rtl_lib.fifo");
        EXPECT_TRUE(cfg.rules[4].liblist.size() == 1u && cfg.rules[4].liblist[0] == "sram_lib");
      }
    }
  }
}

void TestWorkspaceScopeParamArgsHashAndPkgDeps() {
  sv::query::AnalysisHost host;
  host.SetFile("l3/rtl/other_pkg.sv",
               "package other_pkg;\n"
               "  typedef logic [7:0] t;\n"
               "endpackage\n",
               sv::Durability::kMedium);
  host.SetFile("l3/rtl/holder_pkg.sv",
               "package holder_pkg;\n"
               "  class C #(int W = 8);\n"
               "    typedef logic [W-1:0] t;\n"
               "  endclass\n"
               "  typedef C#(8)::t word_t;\n"
               "endpackage\n",
               sv::Durability::kMedium);
  host.SetFile("l3/rtl/user_mod.sv",
               "class Box #(type T = int);\n"
               "  typedef T elem_t;\n"
               "endclass\n"
               "module user_mod(input Box#(other_pkg::t)::elem_t din);\n"
               "endmodule\n",
               sv::Durability::kLow);

  sv::query::FilelistResult fl;
  fl.files = {
      "l3/rtl/user_mod.sv",
      "l3/rtl/holder_pkg.sv",
      "l3/rtl/other_pkg.sv",
  };

  sv::syntax::WorkspaceDriver driver(host);
  EXPECT_TRUE(driver.LoadFromFilelist(fl).has_value());

  auto all1 = driver.ParseAll();
  EXPECT_TRUE(all1.has_value());
  if (!all1.has_value()) {
    return;
  }

  // 1. Package dependency collection traverses `Box#(other_pkg::t)::elem_t`.
  const auto* user_dep = driver.Graph().GetUnit("l3/rtl/user_mod.sv");
  EXPECT_TRUE(user_dep != nullptr);
  if (user_dep != nullptr) {
    EXPECT_TRUE(ContainsStr(user_dep->imported_packages, "other_pkg"));
  }
  const auto affected_other = driver.ApplyFileEdit("l3/rtl/other_pkg.sv",
                                                   "package other_pkg;\n"
                                                   "  typedef logic [15:0] t;\n"
                                                   "endpackage\n",
                                                   sv::Durability::kMedium);
  EXPECT_TRUE(ContainsStr(affected_other, "l3/rtl/user_mod.sv"));

  // 2. Interface hash changes when `scope_param_args` changes (`C#(8)::t` vs `C#(16)::t`).
  const auto* holder_before = driver.Graph().GetUnit("l3/rtl/holder_pkg.sv");
  EXPECT_TRUE(holder_before != nullptr);
  const uint64_t hash_before = holder_before != nullptr ? holder_before->interface_hash : 0ULL;

  (void)driver.ApplyFileEdit("l3/rtl/holder_pkg.sv",
                             "package holder_pkg;\n"
                             "  class C #(int W = 8);\n"
                             "    typedef logic [W-1:0] t;\n"
                             "  endclass\n"
                             "  typedef C#(16)::t word_t;\n"
                             "endpackage\n",
                             sv::Durability::kMedium);
  auto holder_after = driver.ParseUnit("l3/rtl/holder_pkg.sv");
  EXPECT_TRUE(holder_after.has_value());
  if (holder_after.has_value()) {
    EXPECT_TRUE((*holder_after)->interface_hash != hash_before);
  }

  // 3. Multi-segment scope_segments interface hash distinguishes per-segment args:
  //    `Outer#(4)::Inner::t` vs `Outer#(4)::Inner#(8)::t` vs `Outer#(6)::Inner#(8)::t`.
  (void)driver.ApplyFileEdit("l3/rtl/holder_pkg.sv",
                             "package holder_pkg;\n"
                             "  class Outer #(int A = 1);\n"
                             "    class Inner #(int B = 2);\n"
                             "      typedef logic [A+B-1:0] t;\n"
                             "    endclass\n"
                             "  endclass\n"
                             "  typedef Outer#(4)::Inner::t word_t;\n"
                             "endpackage\n",
                             sv::Durability::kMedium);
  auto ms1 = driver.ParseUnit("l3/rtl/holder_pkg.sv");
  EXPECT_TRUE(ms1.has_value());
  const uint64_t ms_h1 = ms1.has_value() ? (*ms1)->interface_hash : 0ULL;

  (void)driver.ApplyFileEdit("l3/rtl/holder_pkg.sv",
                             "package holder_pkg;\n"
                             "  class Outer #(int A = 1);\n"
                             "    class Inner #(int B = 2);\n"
                             "      typedef logic [A+B-1:0] t;\n"
                             "    endclass\n"
                             "  endclass\n"
                             "  typedef Outer#(4)::Inner#(8)::t word_t;\n"
                             "endpackage\n",
                             sv::Durability::kMedium);
  auto ms2 = driver.ParseUnit("l3/rtl/holder_pkg.sv");
  EXPECT_TRUE(ms2.has_value());
  const uint64_t ms_h2 = ms2.has_value() ? (*ms2)->interface_hash : 0ULL;
  EXPECT_TRUE(ms_h2 != ms_h1);

  (void)driver.ApplyFileEdit("l3/rtl/holder_pkg.sv",
                             "package holder_pkg;\n"
                             "  class Outer #(int A = 1);\n"
                             "    class Inner #(int B = 2);\n"
                             "      typedef logic [A+B-1:0] t;\n"
                             "    endclass\n"
                             "  endclass\n"
                             "  typedef Outer#(6)::Inner#(8)::t word_t;\n"
                             "endpackage\n",
                             sv::Durability::kMedium);
  auto ms3 = driver.ParseUnit("l3/rtl/holder_pkg.sv");
  EXPECT_TRUE(ms3.has_value());
  const uint64_t ms_h3 = ms3.has_value() ? (*ms3)->interface_hash : 0ULL;
  EXPECT_TRUE(ms_h3 != ms_h2 && ms_h3 != ms_h1);
}

}  // namespace

int main() {
  TestAstSourceSpans();
  TestFilelistParser();
  TestCompilationGraph();
  TestWorkspaceDriver();
  TestWorkspaceDriverParallelDeterminism();
  TestWorkspaceDriverCancellation();
  TestWorkspaceDriverDependencyStrata();
  TestWave3bLrmEditionCaseQualifierDefparamAndConfig();
  TestWorkspaceScopeParamArgsHashAndPkgDeps();

  if (g_failures != 0) {
    std::fprintf(stderr, "FAILED: %d check(s)\n", g_failures);
    return 1;
  }
  std::printf("syntax_span_workspace_test: ALL PASSED\n");
  return 0;
}
