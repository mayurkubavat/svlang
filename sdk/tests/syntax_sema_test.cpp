#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "sv/base/diagnostic.hpp"
#include "sv/sema/elab.hpp"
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

void TestLosslessTriviaRoundTrip() {
  const std::string src =
      "// Leading file comment\n"
      "/* Block comment\n"
      "   across lines */\n"
      "(* keep = \"true\" *) module top #(\n"
      "  parameter int W = 8'h a5 // spaced based literal\n"
      ") (\n"
      "  input  logic [W-1:0] \\bus.in[0] ,\n"
      "  output logic [W-1:0] out_o\n"
      ");\n"
      "  localparam string MSG = \"hello\\nworld\";\n"
      "  assign out_o = \\bus.in[0] ;\n"
      "endmodule // trailing comment without newline";

  sv::syntax::SourceManager sm;
  const uint32_t fid = sm.AddBuffer("lossless.sv", src);
  auto lexed = sv::syntax::LexBuffer(sm, fid, 0, 0, nullptr, {.capture_trivia = true});
  EXPECT_TRUE(lexed.has_value());
  if (!lexed.has_value()) {
    return;
  }

  const std::string reconstructed = sv::syntax::ReconstructSource(*lexed);
  EXPECT_TRUE(reconstructed == src);

  // Verify token byte spans and trivia kinds are populated.
  EXPECT_TRUE(!lexed->empty());
  EXPECT_TRUE(!(*lexed)[0].leading_trivia.empty());
  EXPECT_TRUE((*lexed)[0].leading_trivia[0].kind == sv::syntax::TriviaKind::kLineComment);
  EXPECT_TRUE(lexed->back().IsEof());
  EXPECT_TRUE(!lexed->back().leading_trivia.empty());
}

void TestPreprocessParseAndElaborate() {
  const std::string src = R"sv(
`define WIDTH 8
package my_pkg;
  typedef struct packed {
    logic [3:0] hi;
    logic [3:0] lo;
  } nibble_pair_t;
endpackage

module leaf #(parameter int N = `WIDTH) (
  input  logic [N-1:0] d_i,
  output logic [N-1:0] q_o
);
  assign q_o = d_i;
endmodule

module top;
  import my_pkg::*;
  nibble_pair_t pair_r;
  logic [`WIDTH-1:0] bus_a, bus_b;
  generate
    for (genvar i = 0; i < 2; i = i + 1) begin : g_lane
      leaf #(.N(8)) u_leaf (.d_i(bus_a), .q_o(bus_b));
    end
  endgenerate
endmodule
)sv";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  sv::syntax::FeatureFlags flags{.enable_crv = true, .enable_coverage = true};
  auto unit = sv::syntax::ParseSourceString(sm, "top.sv", src, {}, flags, &diags);
  EXPECT_TRUE(unit.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!unit.has_value()) {
    return;
  }

  sv::sema::ElaborateOptions opts;
  opts.top_module = "top";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*unit, opts);
  EXPECT_TRUE(elab.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!elab.has_value()) {
    return;
  }

  EXPECT_TRUE(elab->roots.size() == 1);
  EXPECT_TRUE(elab->TotalInstances() == 3);  // top + 2 generated u_leaf instances
  EXPECT_TRUE(elab->roots[0].children.size() == 2);

  // Concurrent read-only stress check on frozen ElaboratedDesign & SourceManager (TSan).
  std::vector<std::thread> readers;
  readers.reserve(4);
  for (int t = 0; t < 4; ++t) {
    readers.emplace_back([&]() {
      for (int iter = 0; iter < 50; ++iter) {
        EXPECT_TRUE(elab->TotalInstances() == 3);
        EXPECT_TRUE(elab->roots[0].full_path == "top");
        EXPECT_TRUE(!sm.LineText(1, 2).empty());
      }
    });
  }
  for (std::thread& th : readers) {
    th.join();
  }
}

void TestStrictElabPortAndParamDiagnostics() {
  const std::string src = R"sv(
module child #(parameter int WIDTH = 4) (
  input logic [WIDTH-1:0] data_i
);
endmodule

module top;
  logic [3:0] x;
  child #(.WIDHT(8)) u_bad (.dat_i(x));
endmodule
)sv";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto unit = sv::syntax::ParseSourceString(sm, "bad.sv", src, {}, {}, &diags);
  EXPECT_TRUE(unit.has_value());
  if (!unit.has_value()) {
    return;
  }
  sv::sema::ElaborateOptions opts;
  opts.top_module = "top";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*unit, opts);
  EXPECT_TRUE(!elab.has_value() || diags.HasErrors());
  EXPECT_TRUE(diags.ErrorCount() >= 2);
}

void TestClassMixinTypedefDiscovery() {
  const std::string src = R"sv(
package mixin_pkg;
  class base_pkg; endclass
  class base_mod; endclass
  class base_fn; endclass
  class base_blk; endclass

  class timestamp_mixin #(type BASE = base_pkg) extends BASE;
    int ts;
  endclass

  class tagged_mixin #(type BASE = base_pkg) extends BASE;
    int tag;
  endclass

  typedef timestamp_mixin#(base_pkg) pkg_ts_t;
  typedef tagged_mixin#(pkg_ts_t) pkg_full_t;
endpackage

module top;
  import mixin_pkg::*;

  typedef timestamp_mixin#(base_mod) mod_ts_t;
  typedef tagged_mixin#(mod_ts_t) mod_full_t;
  mod_full_t m_obj;

  function void make_local();
    typedef timestamp_mixin#(base_fn) fn_ts_t;
    typedef tagged_mixin#(fn_ts_t) fn_full_t;
    fn_full_t f_obj;
  endfunction

  initial begin
    typedef timestamp_mixin#(base_blk) blk_ts_t;
    typedef tagged_mixin#(blk_ts_t) blk_full_t;
    blk_full_t b_obj;
  end
endmodule
)sv";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto unit = sv::syntax::ParseSourceString(sm, "mixin.sv", src, {}, {}, &diags);
  EXPECT_TRUE(unit.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!unit.has_value()) {
    return;
  }

  sv::sema::ElaborateOptions opts;
  opts.top_module = "top";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*unit, opts);
  EXPECT_TRUE(elab.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!elab.has_value()) {
    return;
  }

  auto has_spec_with_base = [&](std::string_view cls_name, std::string_view expected_arg_substr) {
    for (const auto& [mangled, spec] : elab->class_specializations) {
      if (spec.base_class_name == cls_name && !spec.args.empty() && spec.args[0].is_type &&
          spec.args[0].type_val.type_name.find(expected_arg_substr) != std::string::npos) {
        return true;
      }
      (void)mangled;
    }
    return false;
  };

  // Every scope's chained mixin must resolve through to `timestamp_mixin#(...base_...)`.
  EXPECT_TRUE(has_spec_with_base("timestamp_mixin", "base_pkg"));
  EXPECT_TRUE(has_spec_with_base("tagged_mixin", "timestamp_mixin#(T"));
  EXPECT_TRUE(has_spec_with_base("tagged_mixin", "base_pkg"));
  EXPECT_TRUE(has_spec_with_base("timestamp_mixin", "base_mod"));
  EXPECT_TRUE(has_spec_with_base("tagged_mixin", "base_mod"));
  EXPECT_TRUE(has_spec_with_base("timestamp_mixin", "base_fn"));
  EXPECT_TRUE(has_spec_with_base("tagged_mixin", "base_fn"));
  EXPECT_TRUE(has_spec_with_base("timestamp_mixin", "base_blk"));
  EXPECT_TRUE(has_spec_with_base("tagged_mixin", "base_blk"));

  // No unexpanded alias name may leak into specialization arguments.
  EXPECT_TRUE(!has_spec_with_base("tagged_mixin", "pkg_ts_t"));
  EXPECT_TRUE(!has_spec_with_base("tagged_mixin", "mod_ts_t"));
  EXPECT_TRUE(!has_spec_with_base("tagged_mixin", "fn_ts_t"));
  EXPECT_TRUE(!has_spec_with_base("tagged_mixin", "blk_ts_t"));
}

void TestInterfacePortStickyDirection() {
  const std::string src = R"sv(
typedef logic [7:0] my_t;

interface my_if;
  logic sig;
  modport mp (input sig);
endinterface

module child_if(input logic clk, my_if bus);
endmodule

module child_mp(input logic clk, my_if.mp bus);
endmodule

module child_generic(input logic clk, interface bus);
endmodule

module child_typedef(input logic clk, my_t data);
endmodule

module top;
  logic clk;
  my_t data;
  my_if u_if();
  child_if u_c1(.clk(clk), .bus(u_if));
  child_mp u_c2(.clk(clk), .bus(u_if.mp));
  child_generic u_c3(.clk(clk), .bus(u_if));
  child_typedef u_c4(.clk(clk), .data(data));
endmodule
)sv";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto unit = sv::syntax::ParseSourceString(sm, "ifport.sv", src, {}, {}, &diags);
  EXPECT_TRUE(unit.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!unit.has_value()) {
    return;
  }

  sv::sema::ElaborateOptions opts;
  opts.top_module = "top";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*unit, opts);
  EXPECT_TRUE(elab.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!elab.has_value()) {
    return;
  }

  auto find_port_dir = [&](std::string_view child_name,
                           std::string_view port_name) -> std::optional<sv::syntax::PortDir> {
    for (const auto& ch : elab->roots[0].children) {
      if (ch.inst_name == child_name) {
        for (const auto& p : ch.ports) {
          if (p.name == port_name) {
            return p.port_dir;
          }
        }
      }
    }
    return std::nullopt;
  };

  EXPECT_TRUE(find_port_dir("u_c1", "clk") == sv::syntax::PortDir::kInput);
  EXPECT_TRUE(find_port_dir("u_c1", "bus") == sv::syntax::PortDir::kNone);
  EXPECT_TRUE(find_port_dir("u_c2", "clk") == sv::syntax::PortDir::kInput);
  EXPECT_TRUE(find_port_dir("u_c2", "bus") == sv::syntax::PortDir::kNone);
  EXPECT_TRUE(find_port_dir("u_c3", "clk") == sv::syntax::PortDir::kInput);
  EXPECT_TRUE(find_port_dir("u_c3", "bus") == sv::syntax::PortDir::kNone);
  EXPECT_TRUE(find_port_dir("u_c4", "clk") == sv::syntax::PortDir::kInput);
  EXPECT_TRUE(find_port_dir("u_c4", "data") == sv::syntax::PortDir::kInput);
}

void TestScopedTypedConstructorNewExpr() {
  const std::string src = R"sv(
package ctor_pkg;
  class P;
    function new(int v);
    endfunction
  endclass
endpackage

class C;
endclass

class D extends C;
  function new(int v = 0);
  endfunction
endclass

class G #(int W = 4) extends C;
  function new(int v);
  endfunction
endclass

class Sub extends D;
  function new(int v);
    super.new(v);
  endfunction
endclass

module top;
  initial begin
    C c1 = D::new(7);
    C c2;
    int arr[];
    c2 = ctor_pkg::P::new(9);
    c2 = G#(8)::new(3);
    c2 = D::new;
    c2 = new(1);
    arr = new[4];
  end
endmodule
)sv";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto unit = sv::syntax::ParseSourceString(sm, "scoped_new.sv", src, {}, {}, &diags);
  EXPECT_TRUE(unit.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!unit.has_value()) {
    return;
  }

  // Verify `super.new(v)` remains a `CallExpr` on `MemberExpr(SuperExpr, "new")`.
  bool checked_super_new = false;
  for (const auto& item : unit->unit_items) {
    if (const auto* cls = std::get_if<sv::syntax::ClassDecl>(&item.node);
        cls != nullptr && cls->name == "Sub") {
      for (const auto& m : cls->methods) {
        if (m.name == "new" && !m.body.empty()) {
          if (const auto* es = std::get_if<sv::syntax::ExprStmt>(&m.body[0]->node);
              es != nullptr && es->expr != nullptr) {
            const auto* call = std::get_if<sv::syntax::CallExpr>(&es->expr->node);
            EXPECT_TRUE(call != nullptr && call->callee != nullptr);
            if (call != nullptr && call->callee != nullptr) {
              const auto* mem = std::get_if<sv::syntax::MemberExpr>(&call->callee->node);
              EXPECT_TRUE(mem != nullptr && mem->member == "new" && mem->base != nullptr &&
                          std::holds_alternative<sv::syntax::SuperExpr>(mem->base->node));
              checked_super_new = true;
            }
          }
        }
      }
    }
  }
  EXPECT_TRUE(checked_super_new);

  // Inspect `top`'s initial block AST for all `NewExpr` variants.
  const sv::syntax::BlockStmt* blk = nullptr;
  for (const auto& mod : unit->modules) {
    if (mod.name == "top") {
      for (const auto& item : mod.items) {
        if (const auto* proc = std::get_if<sv::syntax::ProcessDecl>(&item.node);
            proc != nullptr && proc->body != nullptr) {
          blk = std::get_if<sv::syntax::BlockStmt>(&proc->body->node);
        }
      }
    }
  }
  EXPECT_TRUE(blk != nullptr);
  if (blk == nullptr) {
    return;
  }

  // 1. `C c1 = D::new(7);`
  EXPECT_TRUE(!blk->local_vars.empty() && blk->local_vars[0].init != nullptr);
  if (!blk->local_vars.empty() && blk->local_vars[0].init != nullptr) {
    const auto* ne = std::get_if<sv::syntax::NewExpr>(&blk->local_vars[0].init->node);
    EXPECT_TRUE(ne != nullptr);
    if (ne != nullptr) {
      EXPECT_TRUE(ne->class_scope == "D");
      EXPECT_TRUE(ne->scope_chain.size() == 1 && ne->scope_chain[0].name == "D");
      EXPECT_TRUE(ne->args.size() == 1);
    }
  }

  // 2..6. Statements in `initial begin ... end`.
  EXPECT_TRUE(blk->stmts.size() == 5);
  if (blk->stmts.size() == 5) {
    auto get_rhs_new = [&](size_t idx) -> const sv::syntax::NewExpr* {
      const auto* as = std::get_if<sv::syntax::AssignStmt>(&blk->stmts[idx]->node);
      if (as == nullptr || as->rhs == nullptr) {
        return nullptr;
      }
      return std::get_if<sv::syntax::NewExpr>(&as->rhs->node);
    };

    const auto* pkg_new = get_rhs_new(0);
    EXPECT_TRUE(pkg_new != nullptr && pkg_new->class_scope == "P" &&
                pkg_new->scope_chain.size() == 2 && pkg_new->scope_chain[0].name == "ctor_pkg" &&
                pkg_new->scope_chain[1].name == "P" && pkg_new->args.size() == 1);

    const auto* param_new = get_rhs_new(1);
    EXPECT_TRUE(param_new != nullptr && param_new->class_scope == "G" &&
                param_new->scope_chain.size() == 1 && param_new->scope_chain[0].name == "G" &&
                param_new->scope_chain[0].param_args.size() == 1 && param_new->args.size() == 1);

    const auto* bare_scoped_new = get_rhs_new(2);
    EXPECT_TRUE(bare_scoped_new != nullptr && bare_scoped_new->class_scope == "D" &&
                bare_scoped_new->args.empty());

    const auto* plain_new = get_rhs_new(3);
    EXPECT_TRUE(plain_new != nullptr && plain_new->class_scope.empty() &&
                plain_new->scope_chain.empty() && plain_new->args.size() == 1);

    const auto* dyn_new = get_rhs_new(4);
    EXPECT_TRUE(dyn_new != nullptr && dyn_new->class_scope.empty() &&
                dyn_new->array_size != nullptr);
  }

  // Elaborating `top` also discovers `G#(8)` specialization from `G#(8)::new(3)`.
  sv::sema::ElaborateOptions opts;
  opts.top_module = "top";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*unit, opts);
  EXPECT_TRUE(elab.has_value());
  if (elab.has_value()) {
    bool found_g8 = false;
    for (const auto& [_, spec] : elab->class_specializations) {
      if (spec.base_class_name == "G") {
        found_g8 = true;
      }
    }
    EXPECT_TRUE(found_g8);
  }
}

}  // namespace

int main() {
  TestLosslessTriviaRoundTrip();
  TestPreprocessParseAndElaborate();
  TestStrictElabPortAndParamDiagnostics();
  TestClassMixinTypedefDiscovery();
  TestInterfacePortStickyDirection();
  TestScopedTypedConstructorNewExpr();
  if (g_failures != 0) {
    std::fprintf(stderr, "sv_syntax_sema_test: %d failure(s)\n", g_failures);
    return EXIT_FAILURE;
  }
  std::printf("sv_syntax_sema_test: ALL PASSED\n");
  return EXIT_SUCCESS;
}
