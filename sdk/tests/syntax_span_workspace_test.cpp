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

#include "sv/base/diagnostic.hpp"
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

}  // namespace

int main() {
  TestAstSourceSpans();
  TestFilelistParser();
  TestCompilationGraph();
  TestWorkspaceDriver();

  if (g_failures != 0) {
    std::fprintf(stderr, "FAILED: %d check(s)\n", g_failures);
    return 1;
  }
  std::printf("syntax_span_workspace_test: ALL PASSED\n");
  return 0;
}
