#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "sv/base/diagnostic.hpp"
#include "sv/sema/elab.hpp"
#include "sv/sema/elab_const_value.hpp"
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
        for (const auto& p : ch.Ports()) {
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
    automatic C c1 = D::new(7);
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

void TestStructDefaultInitializers() {
  // 1. Unpacked struct default member initializers & unpacked field dims (IEEE §7.2.2)
  {
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    auto unit = sv::syntax::ParseSourceString(sm, "struct_init.sv", R"sv(
typedef struct {
  int a = 1;
  logic [7:0] b = 8'hFF;
  int arr[4];
} s_t;

module top (input logic clk, output logic [7:0] y);
  s_t s;
  assign y = s.b;
endmodule
)sv",
                                              {}, {}, &diags);
    EXPECT_TRUE(unit.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (unit.has_value()) {
      const auto* td = std::get_if<sv::syntax::TypedefDecl>(&unit->unit_items[0].node);
      EXPECT_TRUE(td != nullptr);
      if (td != nullptr) {
        EXPECT_TRUE(!td->type.is_packed);
        EXPECT_TRUE(td->type.struct_fields.size() == 3);
        EXPECT_TRUE(td->type.struct_fields[0].default_init != nullptr);
        EXPECT_TRUE(td->type.struct_fields[1].default_init != nullptr);
        EXPECT_TRUE(td->type.struct_fields[2].unpacked_dims.size() == 1);
      }
      sv::sema::ElaborateOptions opts;
      opts.top_module = "top";
      opts.sources = &sm;
      opts.diagnostics = &diags;
      auto elab = sv::sema::Elaborate(*unit, opts);
      EXPECT_TRUE(elab.has_value());
    }
  }

  // 2. Packed struct MUST reject default member initializers (IEEE §7.2.2)
  {
    sv::syntax::SourceManager sm;
    auto unit = sv::syntax::ParseSourceString(sm, "bad_packed_struct.sv", R"sv(
typedef struct packed {
  logic [7:0] a = 8'hFF;
} bad_s_t;
module m; endmodule
)sv");
    EXPECT_TRUE(!unit.has_value());
  }

  // 3. Unions (packed or unpacked) MUST reject default member initializers (IEEE §7.2.2)
  {
    sv::syntax::SourceManager sm;
    auto u1 = sv::syntax::ParseSourceString(sm, "bad_union.sv", R"sv(
typedef union {
  int a = 1;
  logic [31:0] b;
} bad_u_t;
module m; endmodule
)sv");
    EXPECT_TRUE(!u1.has_value());

    auto u2 = sv::syntax::ParseSourceString(sm, "bad_punion.sv", R"sv(
typedef union packed {
  logic [7:0] a = 8'h1;
  logic [7:0] b;
} bad_pu_t;
module m; endmodule
)sv");
    EXPECT_TRUE(!u2.has_value());
  }
}

void TestMultidimForeachAndCrossFunctions() {
  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto unit = sv::syntax::ParseSourceString(
      sm, "foreach_cross.sv", R"sv(
class Tx;
  rand bit [7:0] arr[2][3][4];
  rand struct { bit [7:0] b[2][2]; } a;
  constraint c_md {
    foreach (arr[i, j]) arr[i][j][0] < 10;
    foreach (arr[, j]) arr[0][j][0] < 20;
    foreach (arr[i, , k]) arr[i][0][k] < 30;
    foreach (a.b[i, j]) a.b[i][j] < 40;
    foreach (this.arr[i, j, k]) this.arr[i][j][k] < 50;
  }
endclass

covergroup cg (input int lim);
  typedef int my_int_t;
  function int helper(int x);
    return x + 1;
  endfunction
  cp_a: coverpoint lim { bins low = {[0:3]}; }
  cp_b: coverpoint lim { bins high = {[4:7]}; }
  cx: cross cp_a, cp_b {
    function CrossQueueType my_func(int n);
      CrossQueueType q;
      CrossValType v;
      q.push_back(v);
      return q;
    endfunction
    bins b1 = my_func(1);
    bins b2 = (lim > 0) ? my_func(1) : my_func(2);
    bins b3 = binsof(cp_a) with (cp_a > 1) matches 1;
  }
endgroup

module top (output int res);
  localparam int ARR[3] = '{10, 20, 30};
  function automatic int sum_arr();
    int s = 0;
    foreach (ARR[i]) s += ARR[i];
    return s;
  endfunction
  localparam int S = sum_arr();

  typedef struct { int b[2]; } inner_t;
  inner_t mat[2][2];
  initial begin
    foreach (mat[0][1].b[k]) begin
      mat[0][1].b[k] = k;
    end
  end
  assign res = S;
endmodule
)sv",
      {}, sv::syntax::FeatureFlags{.enable_crv = true, .enable_coverage = true}, &diags);
  EXPECT_TRUE(unit.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!unit.has_value()) {
    return;
  }

  // Verify AstForeachConstraint multi-dim & sparse dims.
  bool checked_constraints = false;
  bool checked_cross_fn = false;
  for (const auto& item : unit->unit_items) {
    if (const auto* cls = std::get_if<sv::syntax::ClassDecl>(&item.node);
        cls != nullptr && cls->name == "Tx") {
      EXPECT_TRUE(cls->constraints.size() == 1 && cls->constraints[0].items.size() == 5);
      if (cls->constraints.size() == 1 && cls->constraints[0].items.size() == 5) {
        const auto* f0 =
            std::get_if<sv::syntax::AstForeachConstraint>(&cls->constraints[0].items[0].node);
        const auto* f1 =
            std::get_if<sv::syntax::AstForeachConstraint>(&cls->constraints[0].items[1].node);
        const auto* f2 =
            std::get_if<sv::syntax::AstForeachConstraint>(&cls->constraints[0].items[2].node);
        const auto* f3 =
            std::get_if<sv::syntax::AstForeachConstraint>(&cls->constraints[0].items[3].node);
        EXPECT_TRUE(f0 != nullptr && f0->iter_vars.size() == 2 && f0->iter_vars[0] == "i" &&
                    f0->iter_vars[1] == "j");
        EXPECT_TRUE(f1 != nullptr && f1->iter_vars.size() == 2 && f1->iter_vars[0].empty() &&
                    f1->iter_vars[1] == "j");
        EXPECT_TRUE(f2 != nullptr && f2->iter_vars.size() == 3 && f2->iter_vars[0] == "i" &&
                    f2->iter_vars[1].empty() && f2->iter_vars[2] == "k");
        EXPECT_TRUE(f3 != nullptr && f3->array_name == "a.b" && f3->iter_vars.size() == 2);
        checked_constraints = true;
      }
    }
    if (const auto* cg = std::get_if<sv::syntax::CovergroupDecl>(&item.node);
        cg != nullptr && cg->name == "cg") {
      EXPECT_TRUE(cg->typedefs.size() == 1 && cg->functions.size() == 1);
      EXPECT_TRUE(cg->crosses.size() == 1 && cg->crosses[0].functions.size() == 1 &&
                  cg->crosses[0].bins.size() == 3);
      if (cg->crosses.size() == 1 && cg->crosses[0].bins.size() == 3) {
        EXPECT_TRUE(cg->crosses[0].bins[0].select_expr != nullptr);
        EXPECT_TRUE(cg->crosses[0].bins[1].select_expr != nullptr);
        EXPECT_TRUE(cg->crosses[0].bins[2].select != nullptr);
        checked_cross_fn = true;
      }
    }
  }
  EXPECT_TRUE(checked_constraints);
  EXPECT_TRUE(checked_cross_fn);

  sv::sema::ElaborateOptions opts;
  opts.top_module = "top";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*unit, opts);
  EXPECT_TRUE(elab.has_value());
  if (elab.has_value()) {
    const auto* pv = elab->roots[0].FindParam("S");
    EXPECT_TRUE(pv != nullptr);
    if (pv != nullptr) {
      const auto* lv = std::get_if<sv::Logic4>(pv);
      EXPECT_TRUE(lv != nullptr && lv->ToU64() == 60u);
    }
  }
}

void TestCastInPackedRangeAndWirePkgType() {
  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto unit = sv::syntax::ParseSourceString(sm, "cast_wire_pkg.sv", R"sv(
package my_pkg;
  typedef logic [7:0] byte_t;
  typedef struct packed {
    logic [7:0] hi;
    logic [7:0] lo;
  } pair_t;
  typedef logic [15:0] w_t;
endpackage

module top #(parameter int W = 8) (
  input  wire my_pkg::byte_t din,
  output wire my_pkg::pair_t dout
);
  logic [int'(W)-1:0]          s1;
  logic [unsigned'(W)-1:0]     s2;
  logic [signed'(W)-1:0]       s3;
  logic [8'(W)-1:0]            s4;
  logic [int unsigned'(W)-1:0] s5;
  logic [my_pkg::w_t'(W)-1:0]  s6;
  logic [logic [7:0]'(W)-1:0]  s7;

  wire my_pkg::byte_t w1;
  tri  my_pkg::pair_t w2;
  uwire my_pkg::byte_t w3;

  assign w1 = din;
  assign w3 = din;
  assign w2 = {w1, w3};
  assign dout = w2;
endmodule
)sv",
                                            {}, {}, &diags);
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
  if (!elab.has_value()) {
    return;
  }
  const auto& root = elab->roots[0];
  auto check_sig = [&](std::string_view name, uint32_t expected_w, bool expect_net) {
    for (const auto& p : root.Ports()) {
      if (p.name == name) {
        EXPECT_TRUE(p.type.width == expected_w);
        if (expect_net) {
          EXPECT_TRUE(p.type.net_kind != sv::syntax::NetKind::kNone);
        }
        return;
      }
    }
    for (const auto& s : root.Signals()) {
      if (s.name == name) {
        EXPECT_TRUE(s.type.width == expected_w);
        if (expect_net) {
          EXPECT_TRUE(s.type.net_kind != sv::syntax::NetKind::kNone);
        }
        return;
      }
    }
    EXPECT_TRUE(false);
  };
  check_sig("s1", 8u, false);
  check_sig("s2", 8u, false);
  check_sig("s3", 8u, false);
  check_sig("s4", 8u, false);
  check_sig("s5", 8u, false);
  check_sig("s6", 8u, false);
  check_sig("s7", 8u, false);
  check_sig("din", 8u, true);
  check_sig("dout", 16u, true);
  check_sig("w1", 8u, true);
  check_sig("w2", 16u, true);
  check_sig("w3", 8u, true);
}

void TestTypedAssignPatternAssignExprAndParamSva() {
  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto unit = sv::syntax::ParseSourceString(sm, "pat_assign_sva.sv", R"sv(
package p_pkg;
  typedef struct packed {
    logic [7:0] hi;
    logic [7:0] lo;
  } pair_t;
  localparam int D = 2;
endpackage

module top #(parameter int D = 3, parameter int MIN = 1, parameter int MAX = 4) (
  input logic clk,
  input logic req,
  input logic ack,
  output logic [15:0] out_pair
);
  typedef struct packed {
    logic [7:0] a;
    logic [7:0] b;
  } s_t;

  localparam s_t          P1 = s_t'{a: 8'hAA, b: 8'h55};
  localparam p_pkg::pair_t P2 = p_pkg::pair_t'{8'h12, 8'h34};
  localparam int          P3 = int'{0};
  localparam logic [7:0]  P4 = logic [7:0]'{default: 1'b1};
  localparam logic [3:0]  P5 = 4'{1'b1, 1'b0, 1'b1, 1'b0};

  assign out_pair = P1;

  int a, b, c;
  initial begin
    if ((a = 5) == 5) begin
      c = (a += 2) + (b = 3);
      if ((a -= 1) == 6) c = a;
    end
  end

  assert property (@(posedge clk) req |-> ##D ack);
  assert property (@(posedge clk) req |-> ##(D + 1) ack);
  assert property (@(posedge clk) req |-> ##p_pkg::D ack);
  assert property (@(posedge clk) req |-> ##[MIN:MAX] ack);
  assert property (@(posedge clk) req |-> ##[MIN:$] ack);
  assert property (@(posedge clk) req [*D] |-> ack);
  assert property (@(posedge clk) req [*MIN:MAX] |-> ack);
  assert property (@(posedge clk) req [->1:MAX] |-> ack);
  assert property (@(posedge clk) req [=D] |-> ack);
  assert property (@(posedge clk) always [MIN:MAX] (req -> ack));
  assert property (@(posedge clk) eventually [MIN:MAX] ack);
endmodule
)sv",
                                            {}, {}, &diags);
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
  if (!elab.has_value()) {
    return;
  }
  const auto& root = elab->roots[0];
  auto check_param = [&](std::string_view name, uint64_t expected) {
    const auto* pv = root.FindParam(std::string(name));
    EXPECT_TRUE(pv != nullptr);
    if (pv != nullptr) {
      const auto* lv = std::get_if<sv::Logic4>(pv);
      EXPECT_TRUE(lv != nullptr && lv->ToU64() == expected);
    }
  };
  check_param("P1", 0xAA55u);
  check_param("P2", 0x1234u);
  check_param("P3", 0u);
  check_param("P4", 0xFFu);
  check_param("P5", 0xAu);
  EXPECT_TRUE(root.ConcurrentAsserts().size() == 11u);
}

void TestFourStateEnumMemberValue() {
  const std::string src = R"sv(
module top;
  enum integer { a = 0, b = {32{1'bx}}, c = 1 } val;
endmodule
)sv";
  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto unit = sv::syntax::ParseSourceString(sm, "enum_xx.sv", src, {}, {}, &diags);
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
}

void TestTier1ConformanceConstructs() {
  const std::string src = R"sv(
`define FEAT_A 1
`ifdef (FEAT_A && !FEAT_MISSING)
package t1_pkg;
  typedef enum logic [1:0] { S0 = 2'd0, S1 = 2'd1 } state_e;
  class base;
    rand int x;
    rand int q[];
    constraint c_d { x dist { 0 := 1, [1:7] :/ 2, default :/ 1 }; }
    constraint c_s { q.size() < 4; solve q.size() before x; }
    covergroup cg;
      coverpoint x;
    endgroup
    virtual function :initial void step();
    endfunction
  endclass
  class :final derived extends base;
    constraint :extends c_d { x < 10; }
    covergroup extends cg;
      coverpoint x;
    endgroup
    virtual function :extends :final void step();
    endfunction
  endclass
endpackage
`endif

interface t1_if;
  logic [7:0] data;
  modport mon (input data, input .lsb(data[0]));
endinterface

module t1_sub #(
  parameter type T = logic [7:0],
  parameter type enum E_T = t1_pkg::state_e,
  parameter real SCALE = 1.5,
  parameter int UNB = $
) (
  input T a,
  output T b
);
  localparam int IS_U = $isunbounded(UNB);
  localparam int NOT_U = $isunbounded(1);
  assign b = a;
endmodule

module t1_top #(parameter int MODE = 0) (
  input logic clk,
  input logic rst,
  input logic req,
  input logic gnt,
  input logic [7:0] din,
  output logic [7:0] dout
);
  timeunit 1ns;
  timeprecision 1ps;
  default disable iff rst;

  wire (strong0, weak1) #2 w_str = 1'b1;
  wire n1, n2;
  and #(1, 2) g1 (n1, req, gnt);
  nor (strong0, weak1) g2 (n2, req, gnt);
  pullup (n2);

  type(din) same_w;
  logic [15:0] wide_in, wide_out;
  t1_sub #(logic [15:0]) u_sub (.a(wide_in), .b(wide_out));
  defparam u_sub.SCALE = 2.0;

  module nested_m;
    logic inner;
  endmodule
  nested_m u_nested();

  case (MODE)
    0: begin : g_m0
      localparam int K = 1;
      assign same_w = din ^ K[0];
    end
    default: assign same_w = din;
  endcase
  assign dout = same_w;

  specify
    specparam tRise = 1.0;
    (req => dout) = (tRise, tRise);
  endspecify

  property p_data;
    logic [7:0] v;
    (req, v = din, $display("%0d", v)) |=> (din == v);
  endproperty
  assert property (@(posedge clk) (req && !rst) -> gnt);
  assert property (@(posedge clk) req |=> @(negedge clk) gnt);
  assert property (@(posedge clk) req |-> ((req ##1 gnt) #-# gnt));
  assert property (@(posedge clk) req |-> (req #=# gnt));
  assert property (@(posedge clk) (req implies gnt) iff (gnt or !req));
  assert property (@(posedge clk) nexttime [1] req);
  assert property (@(posedge clk) s_always [0:2] req);
  assert property (@(posedge clk) p_data);
  cover sequence (@(posedge clk) req ##1 gnt);
  restrict property (@(posedge clk) !(req && rst));

  event e1, e2;
  initial begin
    localparam int LP = `SV_COV_TOGGLE;
    int c_val;
    automatic string multi = """line1
line2""";
    c_val = const'(din) + LP;
    wait_order (e1, e2) $display("%s %0d", multi, c_val); else $display("ooo");
    assert property (@(posedge clk) req |-> gnt);
  end
endmodule

config t1_cfg;
  design work.t1_top;
  default liblist work;
endconfig
)sv";

  // Verify lossless trivia round-trip including triple-quoted multiline string.
  {
    sv::syntax::SourceManager lex_sm;
    const uint32_t fid = lex_sm.AddBuffer("t1_trivia.sv", src);
    auto toks = sv::syntax::LexBuffer(lex_sm, fid, 0, 0, nullptr, {.capture_trivia = true});
    EXPECT_TRUE(toks.has_value());
    if (toks.has_value()) {
      EXPECT_TRUE(sv::syntax::ReconstructSource(*toks) == src);
    }
  }

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  const sv::syntax::FeatureFlags feats{.enable_crv = true, .enable_coverage = true};
  auto unit = sv::syntax::ParseSourceString(sm, "t1.sv", src, {}, feats, &diags);
  EXPECT_TRUE(unit.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!unit.has_value()) {
    return;
  }

  sv::sema::ElaborateOptions opts;
  opts.top_module = "t1_top";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*unit, opts);
  EXPECT_TRUE(elab.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!elab.has_value()) {
    return;
  }
  const auto& root = elab->roots[0];
  // Verify `type(din) same_w;` resolved to 8-bit width matching `din`.
  bool found_same_w = false;
  for (const auto& s : root.Signals()) {
    if (s.name == "same_w") {
      found_same_w = true;
      EXPECT_TRUE(s.type.width == 8u);
    }
  }
  EXPECT_TRUE(found_same_w);

  // Verify child `u_sub` received positional type override `logic [15:0]` and `$isunbounded`.
  bool found_sub = false;
  for (const auto& ch : root.children) {
    if (ch.inst_name == "u_sub") {
      found_sub = true;
      EXPECT_TRUE(!ch.Ports().empty() && ch.Ports()[0].type.width == 16u);
      const auto* iu = ch.FindParam("IS_U");
      const auto* nu = ch.FindParam("NOT_U");
      const auto* sc = ch.FindParam("SCALE");
      const auto* unb = ch.FindParam("UNB");
      EXPECT_TRUE(iu != nullptr && std::get_if<sv::Logic4>(iu) != nullptr &&
                  std::get<sv::Logic4>(*iu).ToU64() == 1u);
      EXPECT_TRUE(nu != nullptr && std::get_if<sv::Logic4>(nu) != nullptr &&
                  std::get<sv::Logic4>(*nu).ToU64() == 0u);
      // `defparam u_sub.SCALE = 2.0;` overrides default `1.5` per IEEE 1800-2023 §23.10.1.
      EXPECT_TRUE(sc != nullptr && std::get_if<double>(sc) != nullptr &&
                  std::get<double>(*sc) == 2.0);
      EXPECT_TRUE(unb != nullptr && std::holds_alternative<sv::sema::UnboundedConst>(*unb));
    }
  }
  EXPECT_TRUE(found_sub);
}

void TestNonAnsiBodyParamOverrides() {
  const std::string src = R"sv(
module leaf(a, y);
  parameter int W = 8;
  input  [W-1:0] a;
  output [W-1:0] y;
  assign y = a;
endmodule

module top;
  logic [15:0] a16, y16;
  logic [23:0] a24, y24;
  leaf #(.W(16)) u_named (.a(a16), .y(y16));
  leaf #(24)     u_pos   (.a(a24), .y(y24));
endmodule
)sv";
  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto unit = sv::syntax::ParseSourceString(sm, "non_ansi_param.sv", src, {}, {}, &diags);
  EXPECT_TRUE(unit.has_value());
  if (!unit.has_value()) {
    return;
  }

  // 1. Instance overrides (`#(.W(16))` and positional `#(24)`).
  {
    sv::sema::ElaborateOptions opts;
    opts.top_module = "top";
    opts.sources = &sm;
    opts.diagnostics = &diags;
    auto elab = sv::sema::Elaborate(*unit, opts);
    EXPECT_TRUE(elab.has_value());
    if (elab.has_value()) {
      for (const auto& ch : elab->roots[0].children) {
        const auto* wv = ch.FindParam("W");
        EXPECT_TRUE(wv != nullptr);
        if (wv != nullptr) {
          const auto* lv = std::get_if<sv::Logic4>(wv);
          if (ch.inst_name == "u_named") {
            EXPECT_TRUE(lv != nullptr && lv->ToU64() == 16u);
            EXPECT_TRUE(!ch.Ports().empty() && ch.Ports()[0].type.width == 16u);
          } else if (ch.inst_name == "u_pos") {
            EXPECT_TRUE(lv != nullptr && lv->ToU64() == 24u);
            EXPECT_TRUE(!ch.Ports().empty() && ch.Ports()[0].type.width == 24u);
          }
        }
      }
    }
  }

  // 2. CLI `-G W=32` override on top-level non-ANSI module.
  {
    sv::sema::ElaborateOptions opts;
    opts.top_module = "leaf";
    opts.param_overrides.emplace("W", "32");
    opts.sources = &sm;
    opts.diagnostics = &diags;
    auto elab = sv::sema::Elaborate(*unit, opts);
    EXPECT_TRUE(elab.has_value());
    if (elab.has_value()) {
      const auto* wv = elab->roots[0].FindParam("W");
      EXPECT_TRUE(wv != nullptr);
      if (wv != nullptr) {
        const auto* lv = std::get_if<sv::Logic4>(wv);
        EXPECT_TRUE(lv != nullptr && lv->ToU64() == 32u);
      }
      EXPECT_TRUE(!elab->roots[0].Ports().empty() && elab->roots[0].Ports()[0].type.width == 32u);
    }
  }
}

void TestTier2NegativeSemanticChecks() {
  const std::string bad_src = R"sv(
module bad_t2(input logic clk, input logic a);
  const int C = 5;
  wire int bad_wire_2state;
  int arr[2][2];
  default clocking nonexistent_cb;
  always_ff @(posedge clk) begin
    C <= 1;
  end
  initial begin
    foreach (arr[i, i]) arr[i][0] = 0;
    foreach (arr[i, j]) begin
      i = i + 1;
    end
  end
  assert property (@(posedge clk) s_always [0:$] a);
  assert property (@(posedge clk) eventually [0:$] a);
endmodule
)sv";
  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto unit = sv::syntax::ParseSourceString(sm, "bad_t2.sv", bad_src, {}, {}, &diags);
  EXPECT_TRUE(unit.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!unit.has_value()) {
    return;
  }

  sv::sema::ElaborateOptions opts;
  opts.top_module = "bad_t2";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*unit, opts);
  EXPECT_TRUE(!elab.has_value());
  EXPECT_TRUE(diags.ErrorCount() >= 7u);

  auto has_msg = [&](std::string_view needle) {
    for (const auto& d : diags.Diagnostics()) {
      if (d.message.find(needle) != std::string::npos) {
        return true;
      }
    }
    return false;
  };
  EXPECT_TRUE(has_msg("default clocking target 'nonexistent_cb' not found"));
  EXPECT_TRUE(has_msg("cannot have a 2-state data type"));
  EXPECT_TRUE(has_msg("cannot assign to const variable 'C'"));
  EXPECT_TRUE(has_msg("duplicate foreach loop variable 'i'"));
  EXPECT_TRUE(has_msg("cannot modify read-only foreach loop variable 'i'"));
  EXPECT_TRUE(has_msg("'s_always' requires a bounded range"));
  EXPECT_TRUE(has_msg("weak 'eventually' requires a bounded range"));

  // Legal counterparts must elaborate with zero errors.
  const std::string good_src = R"sv(
module good_t2(input logic clk, input logic a);
  const int C = 5;
  wire logic [3:0] ok_wire;
  int arr[2][2];
  clocking cb @(posedge clk); endclocking
  default clocking cb;
  initial begin
    foreach (arr[i, j]) arr[i][j] = C + i + j;
  end
  assert property (@(posedge clk) always [0:$] a);
  assert property (@(posedge clk) s_eventually [0:$] a);
  assert property (@(posedge clk) s_always [0:3] a);
  assert property (@(posedge clk) eventually [0:3] a);
endmodule
)sv";
  sv::syntax::SourceManager sm2;
  sv::DiagnosticBag diags2;
  auto unit2 = sv::syntax::ParseSourceString(sm2, "good_t2.sv", good_src, {}, {}, &diags2);
  EXPECT_TRUE(unit2.has_value());
  if (unit2.has_value()) {
    sv::sema::ElaborateOptions opts2;
    opts2.top_module = "good_t2";
    opts2.sources = &sm2;
    opts2.diagnostics = &diags2;
    auto elab2 = sv::sema::Elaborate(*unit2, opts2);
    EXPECT_TRUE(elab2.has_value());
    EXPECT_TRUE(!diags2.HasErrors());
  }
}

void TestProtectDirectivesInterfacesTemplatesAndParamEnums() {
  // 1. Protect envelopes (`pragma protect key_block/data_block, legacy `protect/`protected) +
  //    vendor EDA directives + byte-exact lossless trivia round-trip.
  const std::string protect_src = R"sv(
`celldefine
`suppress_faults
`delay_mode_path
`default_decay_time 10
`uselib dir=./cells libext=.v
module prot_m(input logic a, output logic y);
`pragma protect begin_protected
`pragma protect key_block
MIIBIjANBgkqhkiG9w0BAQEFAAOCAQ8A+/==
`pragma protect data_block
@@@not_valid_sv_syntax!!!$$$
`pragma protect end_protected
`protect
  %%%legacy_blob###
`endprotect
`protected
  ^^^legacy_blob2&&&
`endprotected
  assign y = a;
endmodule
`nosuppress_faults
`endcelldefine
)sv";
  {
    sv::syntax::SourceManager sm;
    const uint32_t fid = sm.AddBuffer("prot_m.sv", protect_src);
    auto lex_res = sv::syntax::LexBuffer(sm, fid, 0, 0, nullptr, {.capture_trivia = true});
    EXPECT_TRUE(lex_res.has_value());
    if (lex_res.has_value()) {
      EXPECT_TRUE(sv::syntax::ReconstructSource(*lex_res) == protect_src);
    }
    sv::DiagnosticBag diags;
    auto unit = sv::syntax::ParseSourceString(sm, "prot_m.sv", protect_src, {}, {}, &diags);
    EXPECT_TRUE(unit.has_value());
    EXPECT_TRUE(!diags.HasErrors());
  }

  // 2. Advanced interfaces: extern forkjoin task, modport import/export prototypes,
  //    hierarchical task bus.write_data, nested interface.
  const std::string if_src = R"sv(
interface bus_if #(parameter int W = 8) (input logic clk);
  typedef logic [W-1:0] word_t;
  word_t data;
  extern forkjoin task broadcast(input int id);
  function word_t read_data(input int idx);
    return data + idx[W-1:0];
  endfunction
  interface inner_if;
    logic ready;
  endinterface
  inner_if u_inner();
  modport master (
    output data,
    import function word_t read_data(input int idx),
    export task write_data(input int idx, input word_t val),
    import broadcast
  );
endinterface
module m_impl (bus_if.master bus);
  task bus.write_data(input int idx, input logic [7:0] val);
    $display("%0d %h", idx, val);
  endtask
endmodule
module top_if(input logic clk);
  bus_if #(8) b(.clk(clk));
  m_impl u(.bus(b.master));
endmodule
)sv";
  {
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    auto unit = sv::syntax::ParseSourceString(sm, "if_adv.sv", if_src, {}, {}, &diags);
    EXPECT_TRUE(unit.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (unit.has_value()) {
      sv::sema::ElaborateOptions opts;
      opts.top_module = "top_if";
      opts.sources = &sm;
      opts.diagnostics = &diags;
      auto elab = sv::sema::Elaborate(*unit, opts);
      EXPECT_TRUE(elab.has_value());
      EXPECT_TRUE(!diags.HasErrors());
    }
  }

  // 3. Parameterized class templates (nested parameterized class, out-of-body Box#(T,N)::at,
  //    chained scoped extends) + parameterized enum name ranges + member type(in_h.pay.bytes.hi).
  const std::string tpl_enum_src = R"sv(
package p_tpl;
  class Base #(type T = int);
    T v;
  endclass
  class Box #(type T = int, parameter int N = 4);
    typedef T elem_t;
    T items[N];
    extern function elem_t at(int idx);
    class Inner #(type U = logic [N-1:0]);
      U data;
    endclass
  endclass
  function Box::elem_t Box#(T, N)::at(int idx);
    return items[idx];
  endfunction
  class Sub #(type T = int) extends p_tpl::Base#(T);
  endclass
  typedef union packed {
    logic [15:0] raw;
    struct packed {
      logic [7:0] hi;
      logic [7:0] lo;
    } bytes;
  } pay_u;
  typedef struct packed {
    logic [2:0] st;
    pay_u       pay;
  } hdr_s;
endpackage

module top_tpl #(parameter int N = 3) (
  input  p_tpl::hdr_s in_h,
  output logic [7:0]  hi_o
);
  typedef enum logic [3:0] {
    E_BASE[N] = 4'd0,
    E_HI[1:N] = 4'd8
  } param_e;

  localparam int V_B0 = E_BASE0;
  localparam int V_B2 = E_BASE2;
  localparam int V_H1 = E_HI1;
  localparam int V_H3 = E_HI3;

  type(in_h.pay.bytes.hi) hi_pipe;
  assign hi_o = hi_pipe;
endmodule
)sv";
  {
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    auto unit = sv::syntax::ParseSourceString(sm, "tpl_enum.sv", tpl_enum_src, {}, {}, &diags);
    EXPECT_TRUE(unit.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (unit.has_value()) {
      sv::sema::ElaborateOptions opts;
      opts.top_module = "top_tpl";
      opts.sources = &sm;
      opts.diagnostics = &diags;
      auto elab = sv::sema::Elaborate(*unit, opts);
      EXPECT_TRUE(elab.has_value());
      EXPECT_TRUE(!diags.HasErrors());
      if (elab.has_value()) {
        const auto& root = elab->roots.at(0);
        auto param_i64 = [&](std::string_view pname) -> int64_t {
          const auto* pv = root.FindParam(std::string(pname));
          EXPECT_TRUE(pv != nullptr);
          if (pv == nullptr) {
            return -1;
          }
          const auto* lv = std::get_if<sv::Logic4>(pv);
          EXPECT_TRUE(lv != nullptr);
          return (lv != nullptr) ? static_cast<int64_t>(lv->ToU64().value_or(0)) : -1;
        };
        EXPECT_TRUE(param_i64("V_B0") == int64_t{0});
        EXPECT_TRUE(param_i64("V_B2") == int64_t{2});
        EXPECT_TRUE(param_i64("V_H1") == int64_t{8});
        EXPECT_TRUE(param_i64("V_H3") == int64_t{10});

        const sv::sema::ElaboratedSignal* hi_pipe = nullptr;
        for (const auto& s : root.Signals()) {
          if (s.name == "hi_pipe") {
            hi_pipe = &s;
            break;
          }
        }
        EXPECT_TRUE(hi_pipe != nullptr);
        if (hi_pipe != nullptr) {
          EXPECT_TRUE(hi_pipe->type.width == 8u);
        }
      }
    }
  }
}

void TestRnmNettypeInterconnectWrealAndRealMath() {
  const std::string src = R"sv(
package ee_pkg;
  typedef struct {
    real V;
    real I;
    real R;
  } EEstruct;

  function automatic EEstruct EEsum(input EEstruct drivers[]);
    EEstruct out;
    out.V = 0.0;
    out.I = 0.0;
    out.R = 0.0;
    return out;
  endfunction

  function automatic real RealSum(input real drivers[]);
    return 0.0;
  endfunction

  nettype EEstruct EEnet with EEsum;
  nettype real wreal_sum with ee_pkg::RealSum;
endpackage

module rnm_top (
  input wreal vin,
  output wreal vout,
  inout interconnect [3:0] bus
);
  import ee_pkg::*;
  EEnet vdd;
  shortreal sr;
  localparam real PI_HALF = $asin(1.0);
  localparam real SQ2 = $sqrt(2.0);
  localparam real POW_R = 2.0 ** 3.5;
  localparam bit [63:0] RBITS = $realtobits(1.5);
  localparam real RBACK = $bitstoreal(RBITS);
  localparam bit [31:0] SRBITS = $shortrealtobits(2.25);
  localparam real SRBACK = $bitstoshortreal(SRBITS);
  assign vout = vin;
endmodule
)sv";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto unit = sv::syntax::ParseSourceString(sm, "rnm_top.sv", src, {}, {}, &diags);
  EXPECT_TRUE(unit.has_value());
  if (!unit.has_value()) {
    return;
  }
  sv::sema::ElaborateOptions opts;
  opts.top_module = "rnm_top";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*unit, opts);
  EXPECT_TRUE(elab.has_value());
  if (!elab.has_value()) {
    return;
  }
  EXPECT_TRUE(!diags.HasErrors());
  EXPECT_TRUE(elab->roots.size() == 1u);
  const auto& top = elab->roots[0];

  // Verify wreal & interconnect ports.
  bool saw_vin = false;
  bool saw_bus = false;
  for (const auto& p : top.Ports()) {
    if (p.name == "vin") {
      saw_vin = true;
      EXPECT_TRUE(p.type.kind == sv::syntax::BaseTypeKind::kReal);
      EXPECT_TRUE(p.type.net_kind == sv::syntax::NetKind::kWire);
    } else if (p.name == "bus") {
      saw_bus = true;
      EXPECT_TRUE(p.type.net_kind == sv::syntax::NetKind::kInterconnect);
      EXPECT_TRUE(p.type.width == 4u);
    }
  }
  EXPECT_TRUE(saw_vin);
  EXPECT_TRUE(saw_bus);

  // Verify EEnet UDN metadata, struct real fields, and shortreal.
  bool saw_vdd = false;
  bool saw_sr = false;
  for (const auto& s : top.Signals()) {
    if (s.name == "vdd") {
      saw_vdd = true;
      EXPECT_TRUE(s.type.is_user_nettype);
      EXPECT_TRUE(s.type.net_kind == sv::syntax::NetKind::kUserDefined);
      EXPECT_TRUE(s.type.nettype_resolve_fn == "EEsum");
      EXPECT_TRUE(s.type.nettype_resolve_pkg == "ee_pkg");
      EXPECT_TRUE(s.type.struct_fields.size() == 3u);
      EXPECT_TRUE(s.type.struct_fields[0].is_real);
      EXPECT_TRUE(s.type.width == 192u);
    } else if (s.name == "sr") {
      saw_sr = true;
      EXPECT_TRUE(s.type.kind == sv::syntax::BaseTypeKind::kReal);
      EXPECT_TRUE(s.type.is_shortreal);
    }
  }
  EXPECT_TRUE(saw_vdd);
  EXPECT_TRUE(saw_sr);

  // Verify compile-time IEEE §20.5 / §20.8 math evaluation.
  const auto get_real = [&](const char* nm) -> double {
    const auto* pv = top.FindParam(nm);
    EXPECT_TRUE(pv != nullptr);
    if (pv == nullptr)
      return -999.0;
    const auto* dv = std::get_if<double>(pv);
    EXPECT_TRUE(dv != nullptr);
    return dv != nullptr ? *dv : -999.0;
  };
  EXPECT_TRUE(std::abs(get_real("PI_HALF") - 1.5707963267948966) < 1e-9);
  EXPECT_TRUE(std::abs(get_real("SQ2") - 1.4142135623730951) < 1e-9);
  EXPECT_TRUE(std::abs(get_real("POW_R") - 11.313708498984761) < 1e-9);
  EXPECT_TRUE(std::abs(get_real("RBACK") - 1.5) < 1e-12);
  EXPECT_TRUE(std::abs(get_real("SRBACK") - 2.25) < 1e-6);
}

void TestNegativeClassNewExprContext() {
  const std::string bad_src = R"sv(
class box_item;
  int v;
  function new(int x = 0);
    v = x;
  endfunction
  static function box_item make_illegal(int x);
    return new(x);
  endfunction
endclass

class box_log;
  function void append(box_item b);
  endfunction
endclass

module new_err_top;
  initial begin
    automatic box_log log = new();
    log.append(new(42));
  end
endmodule
)sv";
  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto unit = sv::syntax::ParseSourceString(sm, "neg_new.sv", bad_src, {}, {}, &diags);
  EXPECT_TRUE(unit.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!unit.has_value()) {
    return;
  }
  sv::sema::ElaborateOptions opts;
  opts.allow_no_modules = true;
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*unit, opts);
  EXPECT_TRUE(!elab.has_value());
  EXPECT_TRUE(diags.ErrorCount() == 2u);
  size_t matched = 0;
  for (const auto& d : diags.Diagnostics()) {
    if (d.message.find("IEEE 1800-2023 §8.7") != std::string::npos) {
      ++matched;
    }
  }
  EXPECT_TRUE(matched == 2u);

  const std::string good_src = R"sv(
class box_ok;
  int v;
  function new(int x = 0);
    v = x;
  endfunction
  static function box_ok make_legal(int x);
    box_ok b = new(x);
    return b;
  endfunction
endclass
module new_ok_top;
  initial begin
    automatic box_ok a = new(1);
    box_ok b;
    b = new(2);
  end
endmodule
)sv";
  sv::syntax::SourceManager gsm;
  sv::DiagnosticBag gdiags;
  auto gunit = sv::syntax::ParseSourceString(gsm, "ok_new.sv", good_src, {}, {}, &gdiags);
  EXPECT_TRUE(gunit.has_value());
  if (gunit.has_value()) {
    sv::sema::ElaborateOptions gopts;
    gopts.sources = &gsm;
    gopts.diagnostics = &gdiags;
    auto gelab = sv::sema::Elaborate(*gunit, gopts);
    EXPECT_TRUE(gelab.has_value());
    EXPECT_TRUE(!gdiags.HasErrors());
  }
}

void TestVectoredNetSelections() {
  auto check = [](const std::string& body, bool forbidden) {
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    const std::string src = "module top; " + body + " endmodule";
    auto unit = sv::syntax::ParseSourceString(sm, "nets.sv", src, {}, {}, &diags);
    EXPECT_TRUE(unit.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (!unit.has_value()) {
      return;
    }
    sv::sema::ElaborateOptions opts;
    opts.sources = &sm;
    opts.diagnostics = &diags;
    const auto elab = sv::sema::Elaborate(*unit, opts);
    EXPECT_TRUE(elab.has_value() == !forbidden);
    EXPECT_TRUE(diags.ErrorCount() == (forbidden ? 1u : 0u));
    if (forbidden && diags.HasErrors()) {
      EXPECT_TRUE(diags.Diagnostics().front().message.find("vectored nets") != std::string::npos);
    }
  };
  check("wire vectored [15:0] a; assign a[1] = 1;", true);
  check("wire vectored logic [7:0] a, b; wire [3:0] o; assign o = b[5:2];", true);
  check("wire vectored [7:0] v; wire [1:0] q; assign q = v[1+:2];", true);
  check("wire vectored [7:0] v; assign v = 8'h01;", false);
  check("wire scalared [7:0] v; assign v[1] = 1;", false);
  check("wire vectored [7:0] v; initial begin logic [3:0] v; v[1] = 1; end", false);
  check("wire vectored [7:0] v [0:1]; assign v[1] = 8'h01;", false);
  check("wire vectored [7:0] v [0:1]; assign v[0][1] = 1;", true);
}

void TestConstraintSemantics() {
  auto check = [](const std::string& src, std::string_view error = {}) {
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    const sv::syntax::FeatureFlags flags{.enable_crv = true};
    auto unit = sv::syntax::ParseSourceString(sm, "constraints.sv", src, {}, flags, &diags);
    EXPECT_TRUE(unit.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (!unit.has_value()) {
      return;
    }
    sv::sema::ElaborateOptions opts;
    opts.allow_no_modules = true;
    opts.sources = &sm;
    opts.diagnostics = &diags;
    const auto elab = sv::sema::Elaborate(*unit, opts);
    EXPECT_TRUE(elab.has_value() == error.empty());
    EXPECT_TRUE(diags.ErrorCount() == (error.empty() ? 0u : 1u));
    if (!error.empty() && diags.HasErrors()) {
      EXPECT_TRUE(diags.Diagnostics().front().message.find(error) != std::string::npos);
    }
  };

  check("class C; extern constraint c; endclass", "extern constraint");
  check("class C; constraint c; endclass");
  check("class C; extern constraint c; endclass constraint C::c {}");
  check("virtual class B; pure constraint c; endclass class C extends B; endclass",
        "pure constraint");
  check(
      "virtual class B; pure constraint c; endclass virtual class M extends B; endclass "
      "class C extends M; constraint c {} endclass");
  check(
      "virtual class B; pure constraint c; endclass virtual class M extends B; "
      "constraint c {} endclass class C extends M; endclass");
  check("class C; randc int x; rand int y; constraint c { solve x before y; } endclass", "solve");
  check("class C; randc int x; rand int y; constraint c { solve y before x; } endclass", "solve");
  check("class C; randc int x; constraint c { if (1) { soft x > 0; } } endclass",
        "soft constraint");
  check("class C; randc int x; constraint c { x dist {1 := 1}; } endclass", "distribution");
  check(
      "class B; randc bit x; endclass class C extends B; constraint c { soft this.x == 1; } "
      "endclass",
      "soft constraint");
  check(
      "class C; randc int x; rand int y; rand int z; constraint c { x > 0; soft y > 0; "
      "z dist {1 := 1}; solve y before z; } endclass");
  check(
      "class C; randc int i; rand int a[2]; constraint c { foreach(a[i]) soft a[i] > i; } "
      "endclass");
  check("class C; randc int x; extern constraint c; endclass constraint C::c { soft x != 2; }",
        "soft constraint");
}

void TestRandomizationBuiltinDeclarations() {
  for (const std::string_view name :
       {"randomize", "rand_mode", "constraint_mode", "valid_user_method"}) {
    const bool forbidden = name != "valid_user_method";
    const std::string src = "class probe;\n  rand int x;\n  function int " + std::string(name) +
                            "(); return 1; endfunction\n"
                            "  function void pre_randomize(); endfunction\n"
                            "  function void post_randomize(); endfunction\n"
                            "endclass\nmodule top; endmodule\n";
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    const sv::syntax::FeatureFlags flags{.enable_crv = true};
    auto unit = sv::syntax::ParseSourceString(sm, "builtin.sv", src, {}, flags, &diags);
    EXPECT_TRUE(unit.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (!unit.has_value()) {
      continue;
    }
    sv::sema::ElaborateOptions opts;
    opts.sources = &sm;
    opts.diagnostics = &diags;
    auto elab = sv::sema::Elaborate(*unit, opts);
    EXPECT_TRUE(elab.has_value() == !forbidden);
    EXPECT_TRUE(diags.ErrorCount() == (forbidden ? 1u : 0u));
    if (forbidden && diags.HasErrors()) {
      EXPECT_TRUE(diags.Diagnostics().front().message ==
                  "'" + std::string(name) + "' is a built-in method and cannot be overridden");
    }
  }
}

void TestNegativeOopOverrideAndCtorChecks() {
  const std::string bad_src = R"sv(
class :final SealedCls;
endclass
class BadExtendFinal extends SealedCls;
endclass
class CycA extends CycB;
endclass
class CycB extends CycA;
endclass
virtual class OvBase;
  function void non_virt(); endfunction
  virtual function void virt_m(); endfunction
  function :final void locked_m(); endfunction
  constraint :final c_locked {}
  constraint c_existing {}
endclass
class OvDerived extends OvBase;
  function :extends void non_virt(); endfunction
  function :initial void virt_m(); endfunction
  function void locked_m(); endfunction
  constraint :extends c_locked {}
  constraint :initial c_existing {}
  constraint :extends c_missing {}
  extern constraint :initial c_ext_mismatch;
  covergroup extends no_such_cg;
  endgroup
endclass
constraint OvDerived::c_ext_mismatch {}
class NoBaseDefaultCtor;
  function new(default);
  endfunction
endclass
)sv";
  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  const sv::syntax::FeatureFlags feats{.enable_crv = true, .enable_coverage = true};
  auto unit = sv::syntax::ParseSourceString(sm, "neg_oop.sv", bad_src, {}, feats, &diags);
  EXPECT_TRUE(unit.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!unit.has_value()) {
    return;
  }
  sv::sema::ElaborateOptions opts;
  opts.allow_no_modules = true;
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*unit, opts);
  EXPECT_TRUE(!elab.has_value());
  EXPECT_TRUE(diags.ErrorCount() == 11u);

  auto has_msg = [&](std::string_view needle) {
    for (const auto& d : diags.Diagnostics()) {
      if (d.message.find(needle) != std::string::npos) {
        return true;
      }
    }
    return false;
  };
  EXPECT_TRUE(has_msg("cannot extend ':final' class 'SealedCls'"));
  EXPECT_TRUE(has_msg("circular class inheritance involving 'CycA'"));
  EXPECT_TRUE(has_msg("':extends' method 'non_virt' does not override"));
  EXPECT_TRUE(has_msg("':initial' method 'virt_m' cannot override"));
  EXPECT_TRUE(has_msg("cannot override ':final' method 'locked_m'"));
  EXPECT_TRUE(has_msg("cannot override ':final' constraint 'c_locked'"));
  EXPECT_TRUE(has_msg("':initial' constraint 'c_existing' overrides"));
  EXPECT_TRUE(has_msg("':extends' constraint 'c_missing' does not override"));
  EXPECT_TRUE(has_msg("unknown base covergroup 'no_such_cg'"));
  EXPECT_TRUE(
      has_msg("override specifiers of out-of-block constraint 'OvDerived::c_ext_mismatch'"));
  EXPECT_TRUE(has_msg("class 'NoBaseDefaultCtor' does not have a super class for 'new(default)'"));

  const std::string good_src = R"sv(
virtual class GoodBase;
  function new(int x = 0); endfunction
  function void nv(); endfunction
  virtual function void vm(); endfunction
  constraint c_b {}
  covergroup cg_b; endgroup
endclass
class :final GoodDerived extends GoodBase;
  function new(default);
    super.new(default);
  endfunction
  function :initial void nv(); endfunction
  virtual function :extends :final void vm(); endfunction
  constraint :extends c_b {}
  extern constraint :initial c_fresh;
  covergroup extends cg_b; endgroup
endclass
constraint :initial GoodDerived::c_fresh {}
)sv";
  sv::syntax::SourceManager gsm;
  sv::DiagnosticBag gdiags;
  auto gunit = sv::syntax::ParseSourceString(gsm, "ok_oop.sv", good_src, {}, feats, &gdiags);
  EXPECT_TRUE(gunit.has_value());
  if (gunit.has_value()) {
    sv::sema::ElaborateOptions gopts;
    gopts.allow_no_modules = true;
    gopts.sources = &gsm;
    gopts.diagnostics = &gdiags;
    auto gelab = sv::sema::Elaborate(*gunit, gopts);
    EXPECT_TRUE(gelab.has_value());
    EXPECT_TRUE(!gdiags.HasErrors());
  }
}

void TestNegativeClauses14_17_24_28_35Checks() {
  const std::string bad_src = R"sv(
nettype real real_nt;
primitive my_buf(output o, input i);
  table
    0 : 0;
    1 : 1;
  endtable
endprimitive
checker chk_bad(input logic clk);
  real_nt illegal_udnt;
  int x;
endchecker
program prog_bad(input logic clk);
  logic q;
  always_comb q = clk;
endprogram
module clauses_neg_top(input logic clk);
  global clocking gcb1 @(posedge clk); input q_in; endclocking
  global clocking gcb2 @(posedge clk); endclocking
  logic q_in;
  initial gcb1.q_in <= 1'b1;
  chk_bad u_chk(clk);
  int leak1 = u_chk.x;
  logic leak2 = prog_bad.q;
  real_nt rn;
  wire wn;
  and g_bad(rn, wn);
  my_buf u_udp(rn, wn);
  tran sw_bad(rn, wn);
  import "DPI" function void bad_dpi_spec();
  import "DPI-C" pure function void bad_pure_void(output int o);
  import "DPI-C" function integer bad_ret_integer();
  int not_a_func;
  export "DPI-C" function not_a_func;
endmodule
)sv";
  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto unit = sv::syntax::ParseSourceString(sm, "neg_clauses.sv", bad_src, {}, {}, &diags);
  EXPECT_TRUE(unit.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!unit.has_value()) {
    return;
  }
  sv::sema::ElaborateOptions opts;
  opts.allow_no_modules = true;
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*unit, opts);
  EXPECT_TRUE(!elab.has_value());
  EXPECT_TRUE(diags.ErrorCount() == 14u);

  auto has_msg = [&](std::string_view needle) {
    for (const auto& d : diags.Diagnostics()) {
      if (d.message.find(needle) != std::string::npos) {
        return true;
      }
    }
    return false;
  };
  EXPECT_TRUE(has_msg("user-defined nettype 'real_nt' is not allowed in a checker"));
  EXPECT_TRUE(has_msg("'always_comb' procedure is not allowed inside a program"));
  EXPECT_TRUE(has_msg("duplicate 'global clocking' declaration in the same scope"));
  EXPECT_TRUE(has_msg("cannot drive clocking input signal 'gcb1.q_in'"));
  EXPECT_TRUE(has_msg("hierarchical lookup into checker 'u_chk' is not allowed"));
  EXPECT_TRUE(has_msg("design element cannot reference program 'prog_bad'"));
  EXPECT_TRUE(has_msg("gate 'and' terminal cannot connect to user-defined nettype 'real_nt'"));
  EXPECT_TRUE(has_msg("UDP 'my_buf' terminal cannot connect to user-defined nettype 'real_nt'"));
  EXPECT_TRUE(has_msg("bidirectional switch 'tran' terminals must have matching nettypes"));
  EXPECT_TRUE(has_msg("deprecated '\"DPI\"' spec string is not allowed"));
  EXPECT_TRUE(has_msg("'pure' DPI function cannot have 'void' return type"));
  EXPECT_TRUE(has_msg("'pure' DPI function cannot have 'output' argument"));
  EXPECT_TRUE(has_msg("invalid DPI function return type 'integer'"));
  EXPECT_TRUE(has_msg("'not_a_func' is not a subroutine"));

  const std::string good_src = R"sv(
nettype real real_nt;
module clauses_ok_top(input logic clk);
  default clocking cb @(posedge clk);
    input q_in;
    output q_out;
  endclocking
  global clocking gcb @(posedge clk); endclocking
  logic q_in, q_out;
  initial cb.q_out <= cb.q_in;
  real_nt rn1, rn2;
  tran sw_ok(rn1, rn2);
  import "DPI-C" pure function int c_add(input int a, input int b);
  export "DPI-C" function sv_ok;
  function void sv_ok(); endfunction
endmodule
)sv";
  sv::syntax::SourceManager gsm;
  sv::DiagnosticBag gdiags;
  auto gunit = sv::syntax::ParseSourceString(gsm, "ok_clauses.sv", good_src, {}, {}, &gdiags);
  EXPECT_TRUE(gunit.has_value());
  if (gunit.has_value()) {
    sv::sema::ElaborateOptions gopts;
    gopts.sources = &gsm;
    gopts.diagnostics = &gdiags;
    auto gelab = sv::sema::Elaborate(*gunit, gopts);
    EXPECT_TRUE(gelab.has_value());
    EXPECT_TRUE(!gdiags.HasErrors());
  }
}

void TestNegativeImplicitStaticInitChecks() {
  const std::string bad_src = R"sv(
class ok_cls_621;
  int ok_field = 1;
  function void ok_method();
    int ok_m = 2;
    void'(ok_m);
  endfunction
  static function void ok_static_method();
    int ok_sm = 3;
    void'(ok_sm);
  endfunction
  extern function void ok_oob_method();
endclass
function void ok_cls_621::ok_oob_method();
  int ok_oob = 4;
  void'(ok_oob);
endfunction
interface static_if_621;
  logic ok_if_var = 1'b0;
  initial begin
    int bad_if_init = 7;
    void'(bad_if_init);
  end
endinterface
module automatic auto_mod_621;
  initial begin
    int ok_auto_mod = 10;
    void'(ok_auto_mod);
  end
  function int ok_inherited_auto_fn();
    int ok_iaf = 11;
    return ok_iaf;
  endfunction
  function static int bad_explicit_static_fn();
    int bad_esf = 6;
    return bad_esf;
  endfunction
endmodule
module implicit_static_init_top(input logic a, output logic y);
  int ok_mod_var = 0;
  function automatic int ok_auto_fn();
    int ok_af = 1;
    return ok_af;
  endfunction
  task automatic ok_auto_tk();
    int ok_at = 2;
    void'(ok_at);
  endtask
  function int bad_static_fn();
    int bad_fn_var = 4;
    return bad_fn_var;
  endfunction
  task bad_static_tk();
    int bad_tk_var = 5;
    void'(bad_tk_var);
  endtask
  initial begin
    static int ok_s = 1;
    automatic int ok_a = 2;
    localparam int OK_LP = 3;
    const int ok_c = 4;
    int ok_uninit;
    int bad_init_var = 1;
    for (int i = 0; i < 4; i++) begin
      ok_uninit = i + ok_s + ok_a + OK_LP + ok_c + bad_init_var;
    end
  end
  always_comb begin
    int bad_comb_var = 2;
    y = a ^ bad_comb_var[0];
  end
  final begin
    int bad_final_var = 3;
    void'(bad_final_var);
  end
endmodule
)sv";
  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto unit = sv::syntax::ParseSourceString(sm, "neg_621.sv", bad_src, {}, {}, &diags);
  EXPECT_TRUE(unit.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!unit.has_value()) {
    return;
  }
  sv::sema::ElaborateOptions opts;
  opts.allow_no_modules = true;
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*unit, opts);
  EXPECT_TRUE(!elab.has_value());
  EXPECT_TRUE(diags.ErrorCount() == 7u);
  auto has_var = [&](std::string_view vname) -> bool {
    const std::string needle = "variable '" + std::string(vname) + "' with an initializer";
    for (const auto& d : diags.Diagnostics()) {
      if (d.message.find(needle) != std::string::npos &&
          d.message.find("IEEE 1800-2023 §6.21") != std::string::npos) {
        return true;
      }
    }
    return false;
  };
  EXPECT_TRUE(has_var("bad_if_init"));
  EXPECT_TRUE(has_var("bad_esf"));
  EXPECT_TRUE(has_var("bad_fn_var"));
  EXPECT_TRUE(has_var("bad_tk_var"));
  EXPECT_TRUE(has_var("bad_init_var"));
  EXPECT_TRUE(has_var("bad_comb_var"));
  EXPECT_TRUE(has_var("bad_final_var"));
}

void TestM1InterfaceNestedClassCrvCorners() {
  // 1. Positive M1 corners: nested class inside interface with (a) override_super +
  // crv_nested_rand,
  //    (b) override_super + crv_foreach_dist, (c) legal new factory arg/ret + crv_foreach_dist.
  const std::string pos_src = R"sv(
package m1_test_pkg;
  class sub_cfg;
    rand bit [7:0] base;
    constraint c_base { base[1:0] == 2'b00; }
  endclass
  virtual class base_drv;
    int id;
    function new(int i = 0); id = i; endfunction
    virtual function :initial int score(int s); return id + s; endfunction
  endclass
endpackage
interface m1_test_if(input logic clk);
  import m1_test_pkg::*;
  logic [7:0] bus_data;
  class c_nested_rand extends base_drv;
    rand sub_cfg cfg;
    rand bit [7:0] addr;
    constraint c_bind { addr == cfg.base + 8'd4; }
    function new(int i = 1); super.new(i); cfg = new(); endfunction
    virtual function :extends int score(int s); return super.score(s) + int'(addr); endfunction
  endclass
  class c_foreach_dist extends base_drv;
    rand bit [7:0] grid[2][2];
    constraint c_fd {
      foreach (grid[i, j]) { grid[i][j] dist { 8'h00 := 1, [8'h01:8'h7F] :/ 3, default :/ 1 }; }
    }
    function new(int i = 2); super.new(i); endfunction
    virtual function :extends int score(int s); return super.score(s) + int'(grid[0][0]); endfunction
  endclass
  class c_burst;
    rand bit [7:0] beats[4];
    constraint c_b { foreach (beats[k]) beats[k] dist { 8'h00 := 1, [8'h01:8'hFF] :/ 2 }; }
    function new(int t = 0); endfunction
    static function c_burst make_ok(int t); c_burst b = new(t); return b; endfunction
    function void take(c_burst o); endfunction
  endclass
  c_nested_rand d1 = new(1);
  c_foreach_dist d2 = new(2);
endinterface
module m1_pos_top;
  logic clk = 1'b0;
  m1_test_if u_if(clk);
  initial begin
    automatic m1_test_if::c_burst b = m1_test_if::c_burst::make_ok(3);
    b.take(b);
  end
endmodule
)sv";
  {
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    const sv::syntax::FeatureFlags feats{.enable_crv = true, .enable_coverage = true};
    auto unit = sv::syntax::ParseSourceString(sm, "m1_pos.sv", pos_src, {}, feats, &diags);
    EXPECT_TRUE(unit.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (unit.has_value()) {
      sv::sema::ElaborateOptions opts;
      opts.sources = &sm;
      opts.diagnostics = &diags;
      auto elab = sv::sema::Elaborate(*unit, opts);
      EXPECT_TRUE(elab.has_value());
      EXPECT_TRUE(!diags.HasErrors());
    }
  }

  // 2. Negative M1 corner: `new(...)` in return & call-arg expression context inside an
  //    interface-nested class combined with `crv_foreach_dist` must emit 2 IEEE §8.7 errors.
  const std::string neg_src = R"sv(
interface m1_neg_if;
  class bad_burst;
    rand bit [7:0] beats[4];
    constraint c_dist {
      foreach (beats[k]) { beats[k] dist { 8'h00 := 1, [8'h01:8'hFF] :/ 3 }; }
    }
    function new(int t = 0); endfunction
    static function bad_burst make_illegal(int t);
      return new(t);
    endfunction
    function void accept_other(bad_burst o); endfunction
  endclass
  initial begin
    automatic bad_burst b = new(1);
    b.accept_other(new(2));
  end
endinterface
module m1_neg_top;
  m1_neg_if u_if();
endmodule
)sv";
  {
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    const sv::syntax::FeatureFlags feats{.enable_crv = true, .enable_coverage = true};
    auto unit = sv::syntax::ParseSourceString(sm, "m1_neg.sv", neg_src, {}, feats, &diags);
    EXPECT_TRUE(unit.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (unit.has_value()) {
      sv::sema::ElaborateOptions opts;
      opts.sources = &sm;
      opts.diagnostics = &diags;
      auto elab = sv::sema::Elaborate(*unit, opts);
      EXPECT_TRUE(!elab.has_value());
      EXPECT_TRUE(diags.ErrorCount() == 2u);
      size_t matched = 0;
      for (const auto& d : diags.Diagnostics()) {
        if (d.message.find("IEEE 1800-2023 §8.7") != std::string::npos) {
          ++matched;
        }
      }
      EXPECT_TRUE(matched == 2u);
    }
  }
}

void TestCanonicalBodyCacheFlyweight() {
  // 1. Identical parameterized multi-level hierarchy hits cache, shares Flyweight body pointer,
  //    and preserves distinct hierarchical `full_path`s.
  {
    const std::string src = R"sv(
module sub #(
  parameter int W = 8,
  parameter type T = logic [7:0]
) (
  input  T d_i,
  output T q_o
);
  T stage_q;
  assign stage_q = d_i;
  assign q_o = stage_q;
endmodule

module tile #(
  parameter int W = 8,
  parameter type T = logic [7:0]
) (
  input  logic [W-1:0] in_i,
  output logic [W-1:0] out_o
);
  generate
    if (W > 4) begin : g_wide
      logic [W-1:0] wide_tap;
      assign wide_tap = in_i;
    end
  endgenerate
  sub #(.W(W), .T(T)) u_sub (.d_i(in_i), .q_o(out_o));
endmodule

module top;
  logic [11:0] a, b, c;
  tile #(.W(12), .T(logic [11:0])) u_0 (.in_i(a), .out_o(b));
  tile #(.W(12), .T(logic [11:0])) u_1 (.in_i(b), .out_o(c));
endmodule
)sv";
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    auto unit = sv::syntax::ParseSourceString(sm, "cache_hit.sv", src, {}, {}, &diags);
    EXPECT_TRUE(unit.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (unit.has_value()) {
      sv::sema::ElaborateOptions opts;
      opts.top_module = "top";
      opts.sources = &sm;
      opts.diagnostics = &diags;
      auto elab = sv::sema::Elaborate(*unit, opts);
      EXPECT_TRUE(elab.has_value());
      EXPECT_TRUE(!diags.HasErrors());
      if (elab.has_value()) {
        EXPECT_TRUE(elab->canonical_body_hits == 2u);
        EXPECT_TRUE(elab->canonical_body_misses == 3u);
        EXPECT_TRUE(elab->roots.size() == 1u);
        const auto& top_inst = elab->roots[0];
        EXPECT_TRUE(top_inst.children.size() == 2u);
        const auto& u0 = top_inst.children[0];
        const auto& u1 = top_inst.children[1];
        EXPECT_TRUE(u0.full_path == "top.u_0");
        EXPECT_TRUE(u1.full_path == "top.u_1");
        EXPECT_TRUE(u0.canonical_body != nullptr);
        EXPECT_TRUE(u0.canonical_body == u1.canonical_body);
        EXPECT_TRUE(u0.Ports().size() == 2u && u1.Ports().size() == 2u);
        EXPECT_TRUE(u0.Ports()[0].type.width == 12u && u1.Ports()[0].type.width == 12u);
        EXPECT_TRUE(u0.Signals().size() == 1u && u1.Signals().size() == 1u);
        EXPECT_TRUE(u0.Signals()[0].name == "g_wide.wide_tap");
        EXPECT_TRUE(u1.Signals()[0].name == "g_wide.wide_tap");
        EXPECT_TRUE(u0.Signals()[0].type.width == 12u && u1.Signals()[0].type.width == 12u);
        EXPECT_TRUE(u0.children.size() == 1u && u1.children.size() == 1u);
        EXPECT_TRUE(u0.children[0].full_path == "top.u_0.u_sub");
        EXPECT_TRUE(u1.children[0].full_path == "top.u_1.u_sub");
        EXPECT_TRUE(u0.children[0].canonical_body != nullptr);
        EXPECT_TRUE(u0.children[0].canonical_body == u1.children[0].canonical_body);
        EXPECT_TRUE(u0.children[0].Ports()[0].type.width == 12u);
        EXPECT_TRUE(u1.children[0].Ports()[0].type.width == 12u);
      }
    }
  }

  // 2. Distinct parameter overrides (`#(.W(8))` vs `#(.W(16))`, distinct type overrides,
  //    and signed vs unsigned untyped parameter values) miss cache and elaborate distinct bodies.
  {
    const std::string src = R"sv(
module leaf #(
  parameter int W = 8,
  parameter type T = logic [7:0]
) (
  input  logic [W-1:0] d_i,
  output T q_o
);
  assign q_o = d_i;
endmodule

module sign_leaf #(parameter P = 0) (
  output logic flag_o
);
  generate
    if (P < 0) begin : g_neg
      logic neg_sig;
      assign neg_sig = 1'b1;
      assign flag_o = neg_sig;
    end else begin : g_pos
      logic [1:0] pos_sig;
      assign pos_sig = 2'b00;
      assign flag_o = pos_sig[0];
    end
  endgenerate
endmodule

module top;
  logic [7:0] a8, b8;
  logic [15:0] a16, b16;
  logic f_neg, f_pos;
  leaf #(.W(8), .T(logic [7:0])) u_w8 (.d_i(a8), .q_o(b8));
  leaf #(.W(16), .T(logic [15:0])) u_w16 (.d_i(a16), .q_o(b16));
  leaf #(.W(16), .T(logic [7:0])) u_w16_t8 (.d_i(a16), .q_o(b8));
  sign_leaf #(.P(8'sd255)) u_signed (.flag_o(f_neg));
  sign_leaf #(.P(8'd255)) u_unsigned (.flag_o(f_pos));
endmodule
)sv";
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    auto unit = sv::syntax::ParseSourceString(sm, "cache_miss.sv", src, {}, {}, &diags);
    EXPECT_TRUE(unit.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (unit.has_value()) {
      sv::sema::ElaborateOptions opts;
      opts.top_module = "top";
      opts.sources = &sm;
      opts.diagnostics = &diags;
      auto elab = sv::sema::Elaborate(*unit, opts);
      EXPECT_TRUE(elab.has_value());
      EXPECT_TRUE(!diags.HasErrors());
      if (elab.has_value()) {
        EXPECT_TRUE(elab->canonical_body_hits == 0u);
        EXPECT_TRUE(elab->canonical_body_misses == 6u);
        const auto& kids = elab->roots[0].children;
        EXPECT_TRUE(kids.size() == 5u);
        EXPECT_TRUE(kids[0].canonical_body != kids[1].canonical_body);
        EXPECT_TRUE(kids[1].canonical_body != kids[2].canonical_body);
        EXPECT_TRUE(kids[0].Ports()[0].type.width == 8u && kids[0].Ports()[1].type.width == 8u);
        EXPECT_TRUE(kids[1].Ports()[0].type.width == 16u && kids[1].Ports()[1].type.width == 16u);
        EXPECT_TRUE(kids[2].Ports()[0].type.width == 16u && kids[2].Ports()[1].type.width == 8u);
        EXPECT_TRUE(kids[3].canonical_body != kids[4].canonical_body);
        EXPECT_TRUE(kids[3].Signals().size() == 1u && kids[3].Signals()[0].name == "g_neg.neg_sig");
        EXPECT_TRUE(kids[4].Signals().size() == 1u && kids[4].Signals()[0].name == "g_pos.pos_sig");
      }
    }
  }

  // 3. 500-instance tiled hierarchy elaborates accurately with >= 499 cache hits
  //    and unique hierarchical paths for every tile and sub-leaf.
  {
    const std::string src = R"sv(
module leaf #(parameter int W = 8) (
  input  logic [W-1:0] d_i,
  output logic [W-1:0] q_o
);
  localparam int HALF = W / 2;
  logic [HALF-1:0] mid;
  assign mid = d_i[HALF-1:0];
  assign q_o = d_i;
endmodule

module tile #(parameter int W = 8) (
  input  logic [W-1:0] d_i,
  output logic [W-1:0] q_o
);
  leaf #(.W(W)) u_leaf (.d_i(d_i), .q_o(q_o));
endmodule

module top;
  logic [7:0] bus_in, bus_out;
  generate
    for (genvar i = 0; i < 500; i = i + 1) begin : g_tile
      tile #(.W(8)) u_tile (.d_i(bus_in), .q_o(bus_out));
    end
  endgenerate
endmodule
)sv";
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    auto unit = sv::syntax::ParseSourceString(sm, "tiled_500.sv", src, {}, {}, &diags);
    EXPECT_TRUE(unit.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (unit.has_value()) {
      sv::sema::ElaborateOptions opts;
      opts.top_module = "top";
      opts.sources = &sm;
      opts.diagnostics = &diags;
      auto elab = sv::sema::Elaborate(*unit, opts);
      EXPECT_TRUE(elab.has_value());
      EXPECT_TRUE(!diags.HasErrors());
      if (elab.has_value()) {
        EXPECT_TRUE(elab->TotalInstances() == 1001u);  // top + 500 tiles + 500 leaves
        EXPECT_TRUE(elab->canonical_body_misses == 3u);
        EXPECT_TRUE(elab->canonical_body_hits == 998u);
        EXPECT_TRUE(elab->canonical_body_hits >= 499u);
        const auto& tiles = elab->roots[0].children;
        EXPECT_TRUE(tiles.size() == 500u);
        const auto tile_body = tiles[0].canonical_body;
        const auto leaf_body = tiles[0].children[0].canonical_body;
        EXPECT_TRUE(tile_body != nullptr && leaf_body != nullptr);
        EXPECT_TRUE(tiles[0].full_path == "top.g_tile[0].u_tile");
        EXPECT_TRUE(tiles[0].children[0].full_path == "top.g_tile[0].u_tile.u_leaf");
        EXPECT_TRUE(tiles[250].full_path == "top.g_tile[250].u_tile");
        EXPECT_TRUE(tiles[250].children[0].full_path == "top.g_tile[250].u_tile.u_leaf");
        EXPECT_TRUE(tiles[499].full_path == "top.g_tile[499].u_tile");
        EXPECT_TRUE(tiles[499].children[0].full_path == "top.g_tile[499].u_tile.u_leaf");
        for (size_t i = 0; i < 500u; ++i) {
          EXPECT_TRUE(tiles[i].canonical_body == tile_body);
          EXPECT_TRUE(tiles[i].children.size() == 1u);
          EXPECT_TRUE(tiles[i].children[0].canonical_body == leaf_body);
          EXPECT_TRUE(tiles[i].children[0].Ports()[0].type.width == 8u);
          EXPECT_TRUE(tiles[i].children[0].Signals()[0].type.width == 4u);
        }
      }
    }
  }

  // 4. Deterministic `BodyCacheKey` invariants (timescale & array-parameter sensitivity).
  {
    sv::syntax::ModuleDecl dummy_mod;
    dummy_mod.name = "dummy";
    std::unordered_map<std::string, sv::sema::ConstValue> p1;
    p1.emplace("B", sv::Logic4::FromI64(32, 2, true));
    p1.emplace("A", sv::Logic4::FromI64(32, 1, true));
    std::unordered_map<std::string, sv::sema::ConstValue> p2;
    p2.emplace("A", sv::Logic4::FromI64(32, 1, true));
    p2.emplace("B", sv::Logic4::FromI64(32, 2, true));

    const sv::syntax::Timescale ts_ns{.unit_exp = -9, .precision_exp = -12};
    const sv::syntax::Timescale ts_ps{.unit_exp = -12, .precision_exp = -12};

    const auto k1 = sv::sema::BodyCacheKey::Make(&dummy_mod, ts_ns, p1);
    const auto k2 = sv::sema::BodyCacheKey::Make(&dummy_mod, ts_ns, p2);
    const auto k_ts = sv::sema::BodyCacheKey::Make(&dummy_mod, ts_ps, p1);
    EXPECT_TRUE(k1 == k2);
    EXPECT_TRUE(k1.hash == k2.hash);
    EXPECT_TRUE(!(k1 == k_ts));

    std::unordered_map<std::string, std::vector<sv::sema::ConstValue>> arr1;
    arr1.emplace("LUT", std::vector<sv::sema::ConstValue>{sv::Logic4::FromI64(32, 1, true),
                                                          sv::Logic4::FromI64(32, 2, true)});
    std::unordered_map<std::string, std::vector<sv::sema::ConstValue>> arr2;
    arr2.emplace("LUT", std::vector<sv::sema::ConstValue>{sv::Logic4::FromI64(32, 1, true),
                                                          sv::Logic4::FromI64(32, 3, true)});
    const auto k_a1 = sv::sema::BodyCacheKey::Make(&dummy_mod, ts_ns, p1, nullptr, &arr1);
    const auto k_a2 = sv::sema::BodyCacheKey::Make(&dummy_mod, ts_ns, p1, nullptr, &arr2);
    EXPECT_TRUE(!(k_a1 == k_a2));
  }
}

void TestAggregateConstEval() {
  using sv::Logic4;
  using sv::sema::AggregateConstValue;
  using sv::sema::ArrayValue;
  using sv::sema::AssocValue;
  using sv::sema::ConstValue;
  using sv::sema::StructValue;
  using sv::sema::UnboundedConst;
  using sv::sema::UnionValue;

  // 1. Direct AggregateConstValue algebraic hierarchy & helper unit checks.
  {
    const ConstValue c_i = Logic4::FromI64(32, -42, true);
    const ConstValue c_s = std::string("hello");
    const ConstValue c_d = 3.5;
    const ConstValue c_u = UnboundedConst{};

    const AggregateConstValue a_i = sv::sema::FromConstValue(c_i);
    const AggregateConstValue a_s = sv::sema::FromConstValue(c_s);
    const AggregateConstValue a_d = sv::sema::FromConstValue(c_d);
    const AggregateConstValue a_u = sv::sema::FromConstValue(c_u);
    EXPECT_TRUE(a_i.IsScalar() && a_i.IsLogic());
    EXPECT_TRUE(a_s.IsScalar() && a_s.IsString());
    EXPECT_TRUE(a_d.IsScalar() && a_d.IsDouble());
    EXPECT_TRUE(a_u.IsScalar() && a_u.IsUnbounded());
    EXPECT_TRUE(sv::sema::ToConstValue(a_i).has_value());
    EXPECT_TRUE(sv::sema::ToConstValue(a_s) == c_s);
    EXPECT_TRUE(sv::sema::ToConstValue(a_d) == c_d);
    const auto u_back = sv::sema::ToConstValue(a_u);
    EXPECT_TRUE(u_back.has_value() && std::holds_alternative<UnboundedConst>(*u_back));

    // Deep-copy value semantics for StructValue.
    StructValue sv_obj;
    sv_obj.type_name = "cfg_t";
    sv_obj.fields.emplace_back("width",
                               AggregateConstValue::MakeLogic(Logic4::FromI64(32, 16, true)));
    sv_obj.fields.emplace_back("tag", AggregateConstValue::MakeString("rx"));
    AggregateConstValue s1 = AggregateConstValue::MakeStruct(std::move(sv_obj));
    AggregateConstValue s2 = s1;
    EXPECT_TRUE(s1 == s2);
    EXPECT_TRUE(s1.Hash() == s2.Hash());
    EXPECT_TRUE(!sv::sema::ToConstValue(s1).has_value());
    EXPECT_TRUE(sv::sema::SetAggregateField(
        s2, "width", AggregateConstValue::MakeLogic(Logic4::FromI64(32, 64, true))));
    EXPECT_TRUE(!(s1 == s2));
    const auto* w1 = sv::sema::LookupAggregateField(s1, "width");
    const auto* w2 = sv::sema::LookupAggregateField(s2, "width");
    EXPECT_TRUE(w1 != nullptr && w1->AsLogic() != nullptr && w1->AsLogic()->ToU64() == 16u);
    EXPECT_TRUE(w2 != nullptr && w2->AsLogic() != nullptr && w2->AsLogic()->ToU64() == 64u);

    // UnionValue active member tracking.
    UnionValue uv_obj;
    uv_obj.active_field = "iv";
    uv_obj.value = AggregateConstValue::MakeLogic(Logic4::FromI64(32, 7, true));
    AggregateConstValue u = AggregateConstValue::MakeUnion(std::move(uv_obj));
    EXPECT_TRUE(sv::sema::LookupAggregateField(u, "iv") != nullptr);
    EXPECT_TRUE(sv::sema::LookupAggregateField(u, "sv") == nullptr);
    EXPECT_TRUE(sv::sema::SetAggregateField(u, "sv", AggregateConstValue::MakeString("ok")));
    EXPECT_TRUE(sv::sema::LookupAggregateField(u, "iv") == nullptr);
    const auto* usv = sv::sema::LookupAggregateField(u, "sv");
    EXPECT_TRUE(usv != nullptr && usv->AsString() != nullptr && *usv->AsString() == "ok");

    // ArrayValue descending bounds & queue operations.
    ArrayValue desc;
    desc.left_bound = 3;
    desc.right_bound = 1;
    desc.elements.push_back(AggregateConstValue::MakeLogic(Logic4::FromI64(32, 10, true)));
    desc.elements.push_back(AggregateConstValue::MakeLogic(Logic4::FromI64(32, 20, true)));
    desc.elements.push_back(AggregateConstValue::MakeLogic(Logic4::FromI64(32, 30, true)));
    const AggregateConstValue a_desc = AggregateConstValue::MakeArray(std::move(desc));
    const auto* d3 = sv::sema::IndexAggregate(a_desc, 3);
    const auto* d1 = sv::sema::IndexAggregate(a_desc, 1);
    EXPECT_TRUE(d3 != nullptr && d3->AsLogic()->ToU64() == 10u);
    EXPECT_TRUE(d1 != nullptr && d1->AsLogic()->ToU64() == 30u);
    EXPECT_TRUE(sv::sema::IndexAggregate(a_desc, 0) == nullptr);

    AggregateConstValue q = AggregateConstValue::MakeArray(
        ArrayValue{.left_bound = 0, .right_bound = -1, .is_queue = true});
    EXPECT_TRUE(
        sv::sema::QueuePushBack(q, AggregateConstValue::MakeLogic(Logic4::FromI64(32, 2, true))));
    EXPECT_TRUE(
        sv::sema::QueuePushFront(q, AggregateConstValue::MakeLogic(Logic4::FromI64(32, 1, true))));
    EXPECT_TRUE(
        sv::sema::QueuePushBack(q, AggregateConstValue::MakeLogic(Logic4::FromI64(32, 3, true))));
    EXPECT_TRUE(sv::sema::AggregateSize(q) == 3u);
    const auto popped = sv::sema::QueuePopFront(q);
    EXPECT_TRUE(popped.has_value() && popped->AsLogic()->ToU64() == 1u);
    EXPECT_TRUE(sv::sema::AggregateSize(q) == 2u);

    // AssocValue canonical keys, lookup, exists, delete.
    AggregateConstValue assoc =
        AggregateConstValue::MakeAssoc(AssocValue{.key_type = "string", .entries = {}});
    auto* slot = sv::sema::IndexAggregateMut(assoc, "k1");
    EXPECT_TRUE(slot != nullptr);
    *slot = AggregateConstValue::MakeLogic(Logic4::FromI64(32, 55, true));
    EXPECT_TRUE(sv::sema::AssocExists(assoc, "k1"));
    EXPECT_TRUE(!sv::sema::AssocExists(assoc, "k2"));
    EXPECT_TRUE(sv::sema::AggregateSize(assoc) == 1u);
    EXPECT_TRUE(sv::sema::AssocDelete(assoc, "k1"));
    EXPECT_TRUE(sv::sema::AggregateSize(assoc) == 0u);

    // BodyCacheKey distinguishes differing aggregate_overrides.
    sv::syntax::ModuleDecl dummy_mod;
    dummy_mod.name = "dummy_agg";
    const sv::syntax::Timescale ts{};
    std::unordered_map<std::string, ConstValue> empty_p;
    std::unordered_map<std::string, std::shared_ptr<const AggregateConstValue>> ag1;
    std::unordered_map<std::string, std::shared_ptr<const AggregateConstValue>> ag2;
    ag1.emplace("CFG", std::make_shared<const AggregateConstValue>(s1));
    ag2.emplace("CFG", std::make_shared<const AggregateConstValue>(s2));
    const auto k1 = sv::sema::BodyCacheKey::Make(&dummy_mod, ts, empty_p, nullptr, nullptr, &ag1);
    const auto k2 = sv::sema::BodyCacheKey::Make(&dummy_mod, ts, empty_p, nullptr, nullptr, &ag2);
    const auto k1b = sv::sema::BodyCacheKey::Make(&dummy_mod, ts, empty_p, nullptr, nullptr, &ag1);
    EXPECT_TRUE(k1 == k1b);
    EXPECT_TRUE(!(k1 == k2));
  }

  // 2. End-to-end SystemVerilog aggregate compile-time constant evaluation.
  const std::string src = R"sv(
package agg_pkg;
  typedef struct {
    int width;
    int depth;
    string tag;
  } inner_cfg_t;

  typedef struct {
    inner_cfg_t inner;
    int lanes;
    bit enable;
  } outer_cfg_t;

  typedef struct {
    int coeffs[3];
    int bias;
  } filter_t;

  typedef struct {
    int a = 7;
    int b = 11;
  } def_init_s;

  typedef union {
    int iv;
    string sv;
  } val_u;

  typedef struct packed {
    logic [3:0] hi;
    logic [3:0] lo;
  } packed_pair_t;

  localparam outer_cfg_t PKG_CFG = '{
    inner: '{width: 32, depth: 16, tag: "fifo"},
    lanes: 4,
    enable: 1'b1
  };

  function automatic int calc_depth(input outer_cfg_t c);
    return c.inner.depth * c.lanes;
  endfunction

  function automatic outer_cfg_t make_cfg(input int w, input int d);
    outer_cfg_t tmp;
    tmp.inner.width = w;
    tmp.inner.depth = d;
    tmp.inner.tag = "gen";
    tmp.lanes = 2;
    tmp.enable = 1'b1;
    return tmp;
  endfunction
endpackage

module child_cfg #(
  parameter agg_pkg::outer_cfg_t P_CFG = agg_pkg::PKG_CFG,
  parameter int P_MAT [0:1][0:1] = '{'{1, 2}, '{3, 4}}
) (
  input  logic [P_CFG.inner.width-1:0] din,
  output logic [P_CFG.inner.width-1:0] dout
);
  localparam int PORT_W = P_CFG.inner.width;
  localparam int CORNER = P_MAT[1][1];
  assign dout = din;
endmodule

module agg_top;
  import agg_pkg::*;

  // Nested unpacked structs, positional, default, default-init, packed struct member, union.
  localparam outer_cfg_t CFG = PKG_CFG;
  localparam int CFG_W = CFG.inner.width;
  localparam int CFG_D = CFG.inner.depth;
  localparam string CFG_TAG = CFG.inner.tag;
  localparam int CFG_LANES = CFG.lanes;

  localparam inner_cfg_t POS_IC = '{64, 8, "mem"};
  localparam int POS_W = POS_IC.width;
  localparam string POS_TAG = POS_IC.tag;

  localparam outer_cfg_t ZERO_CFG = '{default: 0};
  localparam int ZERO_D = ZERO_CFG.inner.depth;

  localparam def_init_s DEF_S = '{a: 99};
  localparam int DEF_A = DEF_S.a;
  localparam int DEF_B = DEF_S.b;

  localparam packed_pair_t PP = '{hi: 4'hA, lo: 4'h5};
  localparam int PP_HI = PP.hi;
  localparam int PP_LO = PP.lo;

  localparam val_u U0 = '{iv: 123};
  localparam int U0_V = U0.iv;

  // Multidimensional unpacked arrays, replication, default fill, keyed items, descending bounds, slicing.
  localparam int MAT [0:1][0:2] = '{'{1, 2, 3}, '{4, 5, 6}};
  localparam int M12 = MAT[1][2];
  localparam int M_DIM1 = $size(MAT, 1);
  localparam int M_DIM2 = $size(MAT, 2);
  localparam int M_DIMS = $dimensions(MAT);
  localparam int M_UDIMS = $unpacked_dimensions(MAT);

  localparam int CUBE [2][2][2] = '{
    '{'{1, 2}, '{3, 4}},
    '{'{5, 6}, '{7, 8}}
  };
  localparam int C101 = CUBE[1][0][1];

  localparam int REP [4] = '{4{42}};
  localparam int REP3 = REP[3];

  localparam int REP2 [2][3] = '{2{'{3{9}}}};
  localparam int REP2_12 = REP2[1][2];

  localparam int ZMAT [2][3] = '{default: 7};
  localparam int ZMAT_12 = ZMAT[1][2];

  localparam int KEYED [4] = '{1: 100, 3: 300, default: 5};
  localparam int K0 = KEYED[0];
  localparam int K1 = KEYED[1];
  localparam int K3 = KEYED[3];

  localparam int DESC [3:1] = '{10, 20, 30};
  localparam int DESC_3 = DESC[3];
  localparam int DESC_1 = DESC[1];
  localparam int DESC_LEFT = $left(DESC);
  localparam int DESC_RIGHT = $right(DESC);

  localparam int SLICED [2] = KEYED[1:2];
  localparam int SL0 = SLICED[0];
  localparam int SL1 = SLICED[1];

  // Array of unpacked structs & struct containing unpacked array.
  localparam outer_cfg_t CFGS [2] = '{
    '{inner: '{width: 16, depth: 8, tag: "a"}, lanes: 2, enable: 1'b1},
    '{inner: '{width: 64, depth: 32, tag: "b"}, lanes: 8, enable: 1'b0}
  };
  localparam int ARR_ST_D = CFGS[1].inner.depth;

  localparam filter_t FLT = '{coeffs: '{10, 20, 30}, bias: 5};
  localparam int FLT_SUM = FLT.coeffs[2] + FLT.bias;

  // Constant functions with aggregate args, returns, queues, associative arrays, unions, foreach.
  localparam int FN_DEPTH = calc_depth(CFG);
  localparam outer_cfg_t MADE = make_cfg(128, 64);
  localparam int MADE_W = MADE.inner.width;
  localparam int DIRECT_W = make_cfg(256, 32).inner.width;

  function automatic int test_queue_ops();
    int q[$];
    int first_v;
    int s[$];
    q.push_back(10);
    q.push_back(20);
    q.push_back(30);
    q.push_front(5);
    first_v = q.pop_front();
    s = q[1:$];
    return first_v * 100 + q.size() * 10 + s.size() + s[1];
  endfunction

  function automatic int test_assoc_ops();
    int lut[string];
    int total;
    int ex_a;
    int ex_z;
    int n_before;
    int n_after;
    lut["alpha"] = 10;
    lut["beta"] = 25;
    ex_a = lut.exists("alpha");
    ex_z = lut.exists("gamma");
    n_before = lut.num();
    total = 0;
    foreach (lut[k]) begin
      total += lut[k];
    end
    lut.delete("alpha");
    n_after = lut.size();
    return total * 100 + ex_a * 10 + ex_z + n_before * 2 + n_after;
  endfunction

  function automatic int test_mat_foreach(input int m[0:1][0:2]);
    int acc;
    acc = 0;
    foreach (m[r, c]) begin
      acc += m[r][c];
    end
    return acc;
  endfunction

  function automatic int test_union_ops();
    val_u u;
    u.iv = 77;
    return u.iv;
  endfunction

  localparam int Q_RES = test_queue_ops();
  localparam int A_RES = test_assoc_ops();
  localparam int MF_RES = test_mat_foreach(MAT);
  localparam int U_RES = test_union_ops();

  // Child instantiations with differing aggregate overrides.
  logic [15:0] d16, q16;
  logic [63:0] d64, q64;
  child_cfg #(.P_CFG(CFGS[0]), .P_MAT('{'{1, 2}, '{3, 9}})) u_c0 (.din(d16), .dout(q16));
  child_cfg #(.P_CFG(CFGS[1]), .P_MAT('{'{5, 6}, '{7, 8}})) u_c1 (.din(d64), .dout(q64));
endmodule
)sv";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto unit = sv::syntax::ParseSourceString(sm, "agg_const.sv", src, {}, {}, &diags);
  EXPECT_TRUE(unit.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!unit.has_value()) {
    return;
  }

  sv::sema::ElaborateOptions opts;
  opts.top_module = "agg_top";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*unit, opts);
  if (!elab.has_value()) {
    std::fprintf(stderr, "Elaborate failed: %s\n", elab.error().message.c_str());
    for (const auto& d : diags.Diagnostics()) {
      std::fprintf(stderr, "  diag: %s\n", d.message.c_str());
    }
  }
  EXPECT_TRUE(elab.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!elab.has_value()) {
    return;
  }

  const auto& top = elab->roots.at(0);
  auto get_i64 = [&](std::string_view pname) -> int64_t {
    const auto* pv = top.FindParam(std::string(pname));
    EXPECT_TRUE(pv != nullptr);
    if (pv == nullptr) {
      return -999999;
    }
    const auto* lv = std::get_if<Logic4>(pv);
    EXPECT_TRUE(lv != nullptr);
    if (lv == nullptr) {
      return -999999;
    }
    const auto wide = lv->Resize(64, lv->IsSigned()).ToU64();
    return wide.has_value() ? static_cast<int64_t>(*wide) : -999999;
  };
  auto get_str = [&](std::string_view pname) -> std::string {
    const auto* pv = top.FindParam(std::string(pname));
    EXPECT_TRUE(pv != nullptr);
    if (pv == nullptr) {
      return {};
    }
    const auto* sv_p = std::get_if<std::string>(pv);
    EXPECT_TRUE(sv_p != nullptr);
    return sv_p != nullptr ? *sv_p : std::string{};
  };

  // Verify nested structs, positional, default, default-init, packed struct member, union.
  EXPECT_TRUE(get_i64("CFG_W") == 32);
  EXPECT_TRUE(get_i64("CFG_D") == 16);
  EXPECT_TRUE(get_str("CFG_TAG") == "fifo");
  EXPECT_TRUE(get_i64("CFG_LANES") == 4);
  EXPECT_TRUE(get_i64("POS_W") == 64);
  EXPECT_TRUE(get_str("POS_TAG") == "mem");
  EXPECT_TRUE(get_i64("ZERO_D") == 0);
  EXPECT_TRUE(get_i64("DEF_A") == 99);
  EXPECT_TRUE(get_i64("DEF_B") == 11);
  EXPECT_TRUE(get_i64("PP_HI") == 10);
  EXPECT_TRUE(get_i64("PP_LO") == 5);
  EXPECT_TRUE(get_i64("U0_V") == 123);

  // Verify multidimensional arrays, replication, default fill, keyed items, descending bounds,
  // slicing.
  EXPECT_TRUE(get_i64("M12") == 6);
  EXPECT_TRUE(get_i64("M_DIM1") == 2);
  EXPECT_TRUE(get_i64("M_DIM2") == 3);
  // IEEE 1800-2023 §20.7: `int` has 1 packed dimension [31:0], so `int MAT [0:1][0:2]` has
  // 3 total dimensions and 2 unpacked dimensions.
  EXPECT_TRUE(get_i64("M_DIMS") == 3);
  EXPECT_TRUE(get_i64("M_UDIMS") == 2);
  EXPECT_TRUE(get_i64("C101") == 6);
  EXPECT_TRUE(get_i64("REP3") == 42);
  EXPECT_TRUE(get_i64("REP2_12") == 9);
  EXPECT_TRUE(get_i64("ZMAT_12") == 7);
  EXPECT_TRUE(get_i64("K0") == 5);
  EXPECT_TRUE(get_i64("K1") == 100);
  EXPECT_TRUE(get_i64("K3") == 300);
  EXPECT_TRUE(get_i64("DESC_3") == 10);
  EXPECT_TRUE(get_i64("DESC_1") == 30);
  EXPECT_TRUE(get_i64("DESC_LEFT") == 3);
  EXPECT_TRUE(get_i64("DESC_RIGHT") == 1);
  EXPECT_TRUE(get_i64("SL0") == 100);
  EXPECT_TRUE(get_i64("SL1") == 5);

  // Verify arrays of structs & structs with array fields.
  EXPECT_TRUE(get_i64("ARR_ST_D") == 32);
  EXPECT_TRUE(get_i64("FLT_SUM") == 35);

  // Verify constant functions with aggregate args, returns, queues, assoc arrays, foreach, unions.
  EXPECT_TRUE(get_i64("FN_DEPTH") == 64);
  EXPECT_TRUE(get_i64("MADE_W") == 128);
  EXPECT_TRUE(get_i64("DIRECT_W") == 256);
  // queue_ops: first_v=5, q={10,20,30} (size=3), s={20,30} (size=2, s[1]=30) => 500 + 30 + 2 + 30 =
  // 562
  EXPECT_TRUE(get_i64("Q_RES") == 562);
  // assoc_ops: total=35, ex_a=1, ex_z=0, n_before=2, n_after=1 => 3500 + 10 + 0 + 4 + 1 = 3515
  EXPECT_TRUE(get_i64("A_RES") == 3515);
  EXPECT_TRUE(get_i64("MF_RES") == 21);
  EXPECT_TRUE(get_i64("U_RES") == 77);

  // Verify aggregate_params stored on top instance & package_aggregate_params on design.
  EXPECT_TRUE(top.FindAggregateParam("CFG") != nullptr);
  EXPECT_TRUE(top.FindAggregateParam("MAT") != nullptr);
  EXPECT_TRUE(top.FindAggregateParam("MADE") != nullptr);
  EXPECT_TRUE(elab->package_aggregate_params.contains("agg_pkg"));
  EXPECT_TRUE(elab->package_aggregate_params.at("agg_pkg").contains("PKG_CFG"));

  // Verify child instances received distinct aggregate overrides & resolved port widths.
  bool saw_c0 = false;
  bool saw_c1 = false;
  for (const auto& ch : top.children) {
    if (ch.inst_name == "u_c0") {
      saw_c0 = true;
      EXPECT_TRUE(!ch.Ports().empty() && ch.Ports()[0].type.width == 16u);
      const auto* corner = ch.FindParam("CORNER");
      EXPECT_TRUE(corner != nullptr && std::get<Logic4>(*corner).ToU64() == 9u);
    } else if (ch.inst_name == "u_c1") {
      saw_c1 = true;
      EXPECT_TRUE(!ch.Ports().empty() && ch.Ports()[0].type.width == 64u);
      const auto* corner = ch.FindParam("CORNER");
      EXPECT_TRUE(corner != nullptr && std::get<Logic4>(*corner).ToU64() == 8u);
    }
  }
  EXPECT_TRUE(saw_c0 && saw_c1);

  // Verify EvalAggregateConstExpr facade against ElaboratedInstance.
  const sv::syntax::Expr* cfg_init = nullptr;
  for (const auto& item : top.decl->items) {
    if (const auto* p = std::get_if<sv::syntax::ParamDecl>(&item.node);
        p != nullptr && p->name == "MADE") {
      cfg_init = p->default_value.get();
      break;
    }
  }
  EXPECT_TRUE(cfg_init != nullptr);
  if (cfg_init != nullptr) {
    auto eval_res = sv::sema::EvalAggregateConstExpr(*cfg_init, top, &(*elab));
    EXPECT_TRUE(eval_res.has_value());
    if (eval_res.has_value()) {
      const auto* inner = sv::sema::LookupAggregateField(*eval_res, "inner");
      EXPECT_TRUE(inner != nullptr);
      if (inner != nullptr) {
        const auto* w = sv::sema::LookupAggregateField(*inner, "width");
        EXPECT_TRUE(w != nullptr && w->AsLogic() != nullptr && w->AsLogic()->ToU64() == 128u);
      }
    }
  }

  // Verify EvalAggregateConstExpr standalone bindings facade (`CFG.inner.width`).
  const sv::syntax::Expr* cfg_w_expr = nullptr;
  for (const auto& item : top.decl->items) {
    if (const auto* p = std::get_if<sv::syntax::ParamDecl>(&item.node);
        p != nullptr && p->name == "CFG_W") {
      cfg_w_expr = p->default_value.get();
      break;
    }
  }
  EXPECT_TRUE(cfg_w_expr != nullptr);
  if (cfg_w_expr != nullptr) {
    std::unordered_map<std::string, AggregateConstValue> bindings;
    const auto* cfg_agg = top.FindAggregateParam("CFG");
    EXPECT_TRUE(cfg_agg != nullptr && *cfg_agg != nullptr);
    if (cfg_agg != nullptr && *cfg_agg != nullptr) {
      bindings.emplace("CFG", **cfg_agg);
    }
    auto standalone_res = sv::sema::EvalAggregateConstExpr(*cfg_w_expr, bindings);
    EXPECT_TRUE(standalone_res.has_value() && standalone_res->AsLogic() != nullptr &&
                standalone_res->AsLogic()->ToU64() == 32u);
  }
}

void TestConfigDefparamAndSemanticWarnings() {
  // 1. Clause 33 `config` cell/instance binding + `design` top inference + invalid `use` (E3015).
  {
    const std::string src = R"sv(
module slow_alu (input logic [7:0] a, output logic [7:0] y);
  localparam int LATENCY = 4;
  assign y = a;
endmodule

module fast_alu (input logic [7:0] a, output logic [7:0] y);
  localparam int LATENCY = 1;
  assign y = a;
endmodule

module med_alu (input logic [7:0] a, output logic [7:0] y);
  localparam int LATENCY = 2;
  assign y = a;
endmodule

module top (input logic [7:0] x, output logic [7:0] y0, output logic [7:0] y1);
  slow_alu u0 (.a(x), .y(y0));
  slow_alu u1 (.a(x), .y(y1));
endmodule

config cfg_inst_only;
  design top;
  instance top.u0 use fast_alu;
endconfig

config cfg_cell_and_inst;
  design top;
  cell slow_alu use med_alu;
  instance top.u0 use fast_alu;
endconfig

config cfg_bad;
  design top;
  instance top.u0 use missing_cell;
endconfig
)sv";
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag parse_diags;
    auto unit = sv::syntax::ParseSourceString(sm, "cfg_test.sv", src, {}, {}, &parse_diags);
    EXPECT_TRUE(unit.has_value());
    EXPECT_TRUE(!parse_diags.HasErrors());
    if (unit.has_value()) {
      // 1a. `instance top.u0 use fast_alu;` redirects u0 while u1 keeps slow_alu; top inferred
      //     from `design top;` with `top_module` unset.
      sv::DiagnosticBag diags1;
      sv::sema::ElaborateOptions opts1;
      opts1.config_name = "cfg_inst_only";
      opts1.sources = &sm;
      opts1.diagnostics = &diags1;
      auto elab1 = sv::sema::Elaborate(*unit, opts1);
      EXPECT_TRUE(elab1.has_value());
      EXPECT_TRUE(!diags1.HasErrors());
      if (elab1.has_value()) {
        EXPECT_TRUE(elab1->roots.size() == 1u);
        const auto& root = elab1->roots[0];
        EXPECT_TRUE(root.module_name == "top");
        EXPECT_TRUE(root.children.size() == 2u);
        if (root.children.size() == 2u) {
          EXPECT_TRUE(root.children[0].inst_name == "u0");
          EXPECT_TRUE(root.children[0].module_name == "fast_alu");
          const auto* lat0 = root.children[0].FindParam("LATENCY");
          EXPECT_TRUE(lat0 != nullptr && std::get<sv::Logic4>(*lat0).ToU64() == 1u);
          EXPECT_TRUE(root.children[1].inst_name == "u1");
          EXPECT_TRUE(root.children[1].module_name == "slow_alu");
          const auto* lat1 = root.children[1].FindParam("LATENCY");
          EXPECT_TRUE(lat1 != nullptr && std::get<sv::Logic4>(*lat1).ToU64() == 4u);
        }
      }

      // 1b. `instance` rule takes precedence over `cell` rule.
      sv::DiagnosticBag diags2;
      sv::sema::ElaborateOptions opts2;
      opts2.config_name = "cfg_cell_and_inst";
      opts2.sources = &sm;
      opts2.diagnostics = &diags2;
      auto elab2 = sv::sema::Elaborate(*unit, opts2);
      EXPECT_TRUE(elab2.has_value());
      EXPECT_TRUE(!diags2.HasErrors());
      if (elab2.has_value() && !elab2->roots.empty() && elab2->roots[0].children.size() == 2u) {
        EXPECT_TRUE(elab2->roots[0].children[0].module_name == "fast_alu");
        EXPECT_TRUE(elab2->roots[0].children[1].module_name == "med_alu");
      }

      // 1c. Invalid `use missing_cell;` emits E3015 (`kElabConfigBinding`).
      sv::DiagnosticBag diags3;
      sv::sema::ElaborateOptions opts3;
      opts3.config_name = "cfg_bad";
      opts3.sources = &sm;
      opts3.diagnostics = &diags3;
      auto elab3 = sv::sema::Elaborate(*unit, opts3);
      EXPECT_TRUE(!elab3.has_value());
      bool saw_cfg_err = false;
      for (const auto& d : diags3.Diagnostics()) {
        if (d.code == sv::DiagnosticCode::kElabConfigBinding &&
            d.severity == sv::DiagnosticSeverity::kError) {
          saw_cfg_err = true;
        }
      }
      EXPECT_TRUE(saw_cfg_err);
    }
  }

  // 2. IEEE 1800-2023 §23.10.1 hierarchical `defparam` resolution + W3509 deprecation warning.
  {
    const std::string src = R"sv(
module leaf #(parameter int W = 8) (input logic [W-1:0] din, output logic [W-1:0] dout);
  assign dout = din;
endmodule

module mid (input logic [31:0] din, output logic [31:0] dout);
  leaf u_leaf (.din(din), .dout(dout));
endmodule

module dp_top (
  input logic [15:0] a16,
  output logic [15:0] y16,
  input logic [31:0] a32,
  output logic [31:0] y32,
  input logic [7:0] a8,
  output logic [7:0] y8
);
  leaf #(.W(8)) u_child (.din(a16), .dout(y16));
  leaf u_default (.din(a8), .dout(y8));
  mid u_mid (.din(a32), .dout(y32));
  defparam u_child.W = 16;
  defparam dp_top.u_mid.u_leaf.W = 32;
endmodule
)sv";
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    auto unit = sv::syntax::ParseSourceString(sm, "defparam_test.sv", src, {}, {}, &diags);
    EXPECT_TRUE(unit.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (unit.has_value()) {
      sv::sema::ElaborateOptions opts;
      opts.top_module = "dp_top";
      opts.sources = &sm;
      opts.diagnostics = &diags;
      auto elab = sv::sema::Elaborate(*unit, opts);
      EXPECT_TRUE(elab.has_value());
      EXPECT_TRUE(!diags.HasErrors());
      if (elab.has_value() && !elab->roots.empty()) {
        const auto& root = elab->roots[0];
        bool saw_child = false;
        bool saw_default = false;
        bool saw_deep_leaf = false;
        for (const auto& ch : root.children) {
          if (ch.inst_name == "u_child") {
            saw_child = true;
            const auto* wv = ch.FindParam("W");
            EXPECT_TRUE(wv != nullptr && std::get<sv::Logic4>(*wv).ToU64() == 16u);
            EXPECT_TRUE(!ch.Ports().empty() && ch.Ports()[0].type.width == 16u);
          } else if (ch.inst_name == "u_default") {
            saw_default = true;
            const auto* wv = ch.FindParam("W");
            EXPECT_TRUE(wv != nullptr && std::get<sv::Logic4>(*wv).ToU64() == 8u);
            EXPECT_TRUE(!ch.Ports().empty() && ch.Ports()[0].type.width == 8u);
          } else if (ch.inst_name == "u_mid" && !ch.children.empty()) {
            const auto& lf = ch.children[0];
            if (lf.inst_name == "u_leaf") {
              saw_deep_leaf = true;
              const auto* wv = lf.FindParam("W");
              EXPECT_TRUE(wv != nullptr && std::get<sv::Logic4>(*wv).ToU64() == 32u);
              EXPECT_TRUE(!lf.Ports().empty() && lf.Ports()[0].type.width == 32u);
            }
          }
        }
        EXPECT_TRUE(saw_child && saw_default && saw_deep_leaf);
      }

      size_t dep_warns = 0;
      size_t width_warns = 0;
      for (const auto& d : diags.Diagnostics()) {
        if (d.code == sv::DiagnosticCode::kWarnDefparamDeprecated &&
            d.severity == sv::DiagnosticSeverity::kWarning) {
          ++dep_warns;
        }
        if (d.code == sv::DiagnosticCode::kWarnPortWidthMismatch) {
          ++width_warns;
        }
      }
      EXPECT_TRUE(dep_warns == 2u);
      // All widths match after defparam resolution (16, 8, 32).
      EXPECT_TRUE(width_warns == 0u);
    }
  }

  // 3. Structured semantic warnings: W3507 (port width mismatch) & W3508 (shadowed local decl).
  {
    const std::string src = R"sv(
module sink (
  input logic [3:0] p,
  input logic [3:0] q,
  input logic [3:0] tie_ok,
  output logic [3:0] z
);
  assign z = p ^ q ^ tie_ok;
endmodule

module warn_top (
  input logic [7:0] a,
  input logic [3:0] b,
  output logic [3:0] out_y
);
  logic [3:0] acc;
  logic [3:0] z_wire;

  // Named port width mismatch (`a` is 8-bit, `p` is 4-bit); matching `b` and unsized `'0` are clean.
  sink u_s0 (.p(a), .q(b), .tie_ok('0), .z(z_wire));

  // Procedural local variable `acc` shadows module-level signal `acc` (W3508).
  always_comb begin
    logic [3:0] acc;
    acc = b ^ z_wire;
    out_y = acc;
  end
endmodule
)sv";
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    auto unit = sv::syntax::ParseSourceString(sm, "sem_warn_test.sv", src, {}, {}, &diags);
    EXPECT_TRUE(unit.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (unit.has_value()) {
      sv::sema::ElaborateOptions opts;
      opts.top_module = "warn_top";
      opts.sources = &sm;
      opts.diagnostics = &diags;
      auto elab = sv::sema::Elaborate(*unit, opts);
      EXPECT_TRUE(elab.has_value());
      EXPECT_TRUE(!diags.HasErrors());

      size_t port_mismatch_warns = 0;
      size_t shadow_warns = 0;
      for (const auto& d : diags.Diagnostics()) {
        if (d.code == sv::DiagnosticCode::kWarnPortWidthMismatch &&
            d.severity == sv::DiagnosticSeverity::kWarning) {
          ++port_mismatch_warns;
        }
        if (d.code == sv::DiagnosticCode::kWarnShadowedDecl &&
            d.severity == sv::DiagnosticSeverity::kWarning) {
          ++shadow_warns;
        }
      }
      EXPECT_TRUE(port_mismatch_warns == 1u);
      EXPECT_TRUE(shadow_warns == 1u);
    }
  }
}

void TestWaitOrderAndDelayedTriggerAst() {
  // 1. wait_order with pass & fail action statements, wait_order with null action,
  //    and non-blocking event triggers with and without #delay (IEEE 1800-2023 §15.5.1, §15.5.4).
  {
    const std::string src = R"sv(
module m;
  event a, b, c, ev;
  int ok, bad;
  initial begin
    wait_order(a, b, c) ok = 1; else bad = 1;
    wait_order(a, b);
    ->> #5 ev;
    ->> ev;
    -> ev;
  end
endmodule
)sv";
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    auto unit = sv::syntax::ParseSourceString(sm, "wait_order_trigger.sv", src, {}, {}, &diags);
    EXPECT_TRUE(unit.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (unit.has_value()) {
      const sv::syntax::BlockStmt* blk = nullptr;
      for (const sv::syntax::ModuleDecl& mod : unit->modules) {
        for (const sv::syntax::ModuleItem& item : mod.items) {
          if (const auto* proc = std::get_if<sv::syntax::ProcessDecl>(&item.node);
              proc != nullptr && proc->body != nullptr) {
            blk = std::get_if<sv::syntax::BlockStmt>(&proc->body->node);
          }
        }
      }
      EXPECT_TRUE(blk != nullptr);
      if (blk != nullptr) {
        EXPECT_TRUE(blk->stmts.size() == 5u);
        if (blk->stmts.size() == 5u) {
          // wait_order(a, b, c) ok = 1; else bad = 1;
          const auto* wo1 = std::get_if<sv::syntax::WaitOrderStmt>(&blk->stmts[0]->node);
          EXPECT_TRUE(wo1 != nullptr);
          if (wo1 != nullptr) {
            EXPECT_TRUE(wo1->events.size() == 3u);
            if (wo1->events.size() == 3u) {
              const auto* e0 = std::get_if<sv::syntax::IdentExpr>(&wo1->events[0]->node);
              const auto* e1 = std::get_if<sv::syntax::IdentExpr>(&wo1->events[1]->node);
              const auto* e2 = std::get_if<sv::syntax::IdentExpr>(&wo1->events[2]->node);
              EXPECT_TRUE(e0 != nullptr && e0->name == "a");
              EXPECT_TRUE(e1 != nullptr && e1->name == "b");
              EXPECT_TRUE(e2 != nullptr && e2->name == "c");
            }
            EXPECT_TRUE(wo1->pass_stmt != nullptr);
            EXPECT_TRUE(wo1->fail_stmt != nullptr);
            if (wo1->pass_stmt != nullptr) {
              EXPECT_TRUE(std::holds_alternative<sv::syntax::AssignStmt>(wo1->pass_stmt->node));
            }
            if (wo1->fail_stmt != nullptr) {
              EXPECT_TRUE(std::holds_alternative<sv::syntax::AssignStmt>(wo1->fail_stmt->node));
            }
          }

          // wait_order(a, b);
          const auto* wo2 = std::get_if<sv::syntax::WaitOrderStmt>(&blk->stmts[1]->node);
          EXPECT_TRUE(wo2 != nullptr);
          if (wo2 != nullptr) {
            EXPECT_TRUE(wo2->events.size() == 2u);
            EXPECT_TRUE(wo2->pass_stmt == nullptr);
            EXPECT_TRUE(wo2->fail_stmt == nullptr);
          }

          // ->> #5 ev;
          const auto* tr1 = std::get_if<sv::syntax::TriggerStmt>(&blk->stmts[2]->node);
          EXPECT_TRUE(tr1 != nullptr);
          if (tr1 != nullptr) {
            EXPECT_TRUE(tr1->non_blocking);
            EXPECT_TRUE(tr1->delay != nullptr);
            if (tr1->delay != nullptr) {
              const auto* dl = std::get_if<sv::syntax::IntLiteralExpr>(&tr1->delay->node);
              EXPECT_TRUE(dl != nullptr && dl->raw == "5");
            }
            EXPECT_TRUE(tr1->event_expr != nullptr);
            if (tr1->event_expr != nullptr) {
              const auto* ev = std::get_if<sv::syntax::IdentExpr>(&tr1->event_expr->node);
              EXPECT_TRUE(ev != nullptr && ev->name == "ev");
            }
          }

          // ->> ev;
          const auto* tr2 = std::get_if<sv::syntax::TriggerStmt>(&blk->stmts[3]->node);
          EXPECT_TRUE(tr2 != nullptr);
          if (tr2 != nullptr) {
            EXPECT_TRUE(tr2->non_blocking);
            EXPECT_TRUE(tr2->delay == nullptr);
            EXPECT_TRUE(tr2->event_expr != nullptr);
          }

          // -> ev;
          const auto* tr3 = std::get_if<sv::syntax::TriggerStmt>(&blk->stmts[4]->node);
          EXPECT_TRUE(tr3 != nullptr);
          if (tr3 != nullptr) {
            EXPECT_TRUE(!tr3->non_blocking);
            EXPECT_TRUE(tr3->delay == nullptr);
            EXPECT_TRUE(tr3->event_expr != nullptr);
          }
        }
      }
    }
  }

  // 2. Blocking trigger with delay (`-> #5 ev;`) is illegal per IEEE 1800-2023 §15.5.1.
  {
    const std::string bad_src = R"sv(
module m;
  event ev;
  initial -> #5 ev;
endmodule
)sv";
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    auto unit = sv::syntax::ParseSourceString(sm, "bad_trigger_delay.sv", bad_src, {}, {}, &diags);
    EXPECT_TRUE(!unit.has_value() || diags.HasErrors());
  }
}

void TestExplicitMultiTopElaboration() {
  const std::string src = R"sv(
module glbl;
  logic gsr = 1'b1;
endmodule

module top_a #(parameter int W = 4);
  logic [W-1:0] a;
endmodule

module top_b #(parameter int W = 8);
  logic [W-1:0] b;
endmodule

module unused_mod;
  logic x;
endmodule
)sv";
  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto unit = sv::syntax::ParseSourceString(sm, "multi_top.sv", src, {}, {}, &diags);
  EXPECT_TRUE(unit.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!unit.has_value()) {
    return;
  }
  sv::sema::ElaborateOptions opts;
  opts.top_modules = {"top_a", "top_b", "glbl"};
  opts.param_overrides["top_a.W"] = "12";
  opts.param_overrides["top_b.W"] = "20";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*unit, opts);
  EXPECT_TRUE(elab.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!elab.has_value()) {
    return;
  }
  EXPECT_TRUE(elab->roots.size() == 3u);
  if (elab->roots.size() == 3u) {
    EXPECT_TRUE(elab->roots[0].module_name == "top_a");
    EXPECT_TRUE(elab->roots[1].module_name == "top_b");
    EXPECT_TRUE(elab->roots[2].module_name == "glbl");
    EXPECT_TRUE(elab->roots[0].Signals().size() == 1u &&
                elab->roots[0].Signals()[0].type.width == 12u);
    EXPECT_TRUE(elab->roots[1].Signals().size() == 1u &&
                elab->roots[1].Signals()[0].type.width == 20u);
  }
}

void TestConstEvalAggregateAndPackedHardening() {
  const std::string src = R"sv(
package const_hardening_pkg;
  localparam int SZW = 9;
  // 1. Packed replication `{SZW{1'b1}}` inside an unpacked array assignment pattern
  //    must produce 10 elements of width SZW (not 90 flattened elements).
  localparam logic [SZW-1:0] PACKED_REP_ARR [0:9] = '{
    {SZW{1'b1}}, {SZW{1'b0}}, {SZW{1'b1}}, {SZW{1'b0}}, {SZW{1'b1}},
    {SZW{1'b0}}, {SZW{1'b1}}, {SZW{1'b0}}, {SZW{1'b1}}, {SZW{1'b0}}
  };
  // Pattern replication wrapping a packed replication must still expand outer count = 10.
  localparam logic [SZW-1:0] NESTED_REP_ARR [0:9] = '{10{{SZW{1'b1}}}};

  // 2. Indexing a packed array of structs (and unpacked array of packed structs) inside a
  //    constant function.
  typedef struct packed {
    logic       vld;
    logic [3:0] id;
  } entry_t;

  function automatic int select_first_valid(input entry_t [3:0] tbl);
    for (int i = 0; i < 4; i = i + 1) begin
      if (tbl[i].vld) begin
        return int'(tbl[i].id);
      end
    end
    return -1;
  endfunction

  localparam entry_t [3:0] PACKED_TBL = '{
    '{vld: 1'b1, id: 4'd13},
    '{vld: 1'b1, id: 4'd7},
    '{vld: 1'b0, id: 4'd5},
    '{vld: 1'b0, id: 4'd2}
  };
  localparam int FIRST_VLD_ID = select_first_valid(PACKED_TBL);

  localparam entry_t UNPACKED_TBL [0:1] = '{
    '{vld: 1'b0, id: 4'd1},
    '{vld: 1'b1, id: 4'd11}
  };
  localparam int UNPACKED_ELEM1_VLD = UNPACKED_TBL[1].vld;
  localparam int UNPACKED_ELEM1_ID  = UNPACKED_TBL[1].id;

  // 3. Indexed assignment to a multi-dim packed-array function return variable.
  function automatic logic [3:0][7:0] build_rep_mask(input int seed);
    for (int g = 0; g < 4; g = g + 1) begin
      build_rep_mask[g] = 8'(seed + g * 16);
    end
    build_rep_mask[2][3:0] = 4'hA;
  endfunction

  localparam logic [3:0][7:0] REP_MASK = build_rep_mask(1);
  localparam logic [7:0] REP_MASK_0 = REP_MASK[0];
  localparam logic [7:0] REP_MASK_2 = REP_MASK[2];
  localparam logic [7:0] REP_MASK_3 = REP_MASK[3];

  // 4. Enum constant keys (unqualified & package-qualified) in keyed unpacked array patterns.
  typedef enum int {
    MODE_A = 0,
    MODE_B = 1,
    MODE_C = 2,
    MODE_D = 3
  } mode_e;

  localparam int MODE_LUT [0:3] = '{
    MODE_A: 10,
    MODE_C: 30,
    default: 99
  };
  localparam int MODE_FULL [0:3] = '{
    MODE_D: 44,
    MODE_B: 22,
    MODE_A: 11,
    MODE_C: 33
  };

  // 5. Unpacked array concatenation `{T8, T4}` of localparam arrays (IEEE §10.10).
  localparam logic [7:0] T8 [0:7] = '{8'h01, 8'h02, 8'h03, 8'h04, 8'h05, 8'h06, 8'h07, 8'h08};
  localparam logic [7:0] T4 [0:3] = '{8'h11, 8'h12, 8'h13, 8'h14};
  localparam logic [7:0] T12 [0:11] = {T8, T4};
  localparam logic [7:0] T9 [0:8] = {T8, 8'hEE};
endpackage

module const_hardening_top;
  import const_hardening_pkg::*;

  localparam int PKG_KEY_LUT [0:3] = '{
    const_hardening_pkg::MODE_B: 55,
    const_hardening_pkg::MODE_D: 77,
    default: 5
  };

  localparam int CHECK_REP0      = PACKED_REP_ARR[0];
  localparam int CHECK_REP1      = PACKED_REP_ARR[1];
  localparam int CHECK_NESTED9   = NESTED_REP_ARR[9];
  localparam int CHECK_VLD_ID    = FIRST_VLD_ID;
  localparam int CHECK_UVLD      = UNPACKED_ELEM1_VLD;
  localparam int CHECK_UID       = UNPACKED_ELEM1_ID;
  localparam int CHECK_MASK0     = REP_MASK_0;
  localparam int CHECK_MASK2     = REP_MASK_2;
  localparam int CHECK_MASK3     = REP_MASK_3;
  localparam int CHECK_LUT0      = MODE_LUT[MODE_A];
  localparam int CHECK_LUT1      = MODE_LUT[MODE_B];
  localparam int CHECK_LUT2      = MODE_LUT[MODE_C];
  localparam int CHECK_FULL3     = MODE_FULL[MODE_D];
  localparam int CHECK_PKGLUT1   = PKG_KEY_LUT[1];
  localparam int CHECK_PKGLUT3   = PKG_KEY_LUT[3];
  localparam int CHECK_PKGLUT0   = PKG_KEY_LUT[0];
  localparam int CHECK_T12_0     = T12[0];
  localparam int CHECK_T12_8     = T12[8];
  localparam int CHECK_T12_11    = T12[11];
  localparam int CHECK_T9_8      = T9[8];
endmodule
)sv";
  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto unit = sv::syntax::ParseSourceString(sm, "const_hardening.sv", src, {}, {}, &diags);
  EXPECT_TRUE(unit.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!unit.has_value()) {
    return;
  }
  sv::sema::ElaborateOptions opts;
  opts.top_module = "const_hardening_top";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*unit, opts);
  EXPECT_TRUE(elab.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!elab.has_value() || elab->roots.empty()) {
    for (const auto& d : diags.Diagnostics()) {
      std::fprintf(stderr, "const_hardening diag: %s\n", d.message.c_str());
    }
    return;
  }
  const auto& root = elab->roots[0];
  auto expect_param = [&](const char* name, uint64_t expected) {
    const auto* pv = root.FindParam(name);
    EXPECT_TRUE(pv != nullptr);
    if (pv == nullptr) {
      return;
    }
    const auto* lv = std::get_if<sv::Logic4>(pv);
    EXPECT_TRUE(lv != nullptr);
    if (lv == nullptr) {
      return;
    }
    const auto u = lv->ToU64();
    EXPECT_TRUE(u.has_value() && *u == expected);
  };

  expect_param("CHECK_REP0", 0x1FFu);
  expect_param("CHECK_REP1", 0u);
  expect_param("CHECK_NESTED9", 0x1FFu);
  expect_param("CHECK_VLD_ID", 7u);
  expect_param("CHECK_UVLD", 1u);
  expect_param("CHECK_UID", 11u);
  expect_param("CHECK_MASK0", 0x01u);
  expect_param("CHECK_MASK2", 0x2Au);
  expect_param("CHECK_MASK3", 0x31u);
  expect_param("CHECK_LUT0", 10u);
  expect_param("CHECK_LUT1", 99u);
  expect_param("CHECK_LUT2", 30u);
  expect_param("CHECK_FULL3", 44u);
  expect_param("CHECK_PKGLUT1", 55u);
  expect_param("CHECK_PKGLUT3", 77u);
  expect_param("CHECK_PKGLUT0", 5u);
  expect_param("CHECK_T12_0", 0x01u);
  expect_param("CHECK_T12_8", 0x11u);
  expect_param("CHECK_T12_11", 0x14u);
  expect_param("CHECK_T9_8", 0xEEu);
}

void TestMultilineDefineParamsCompatAndStrict() {
  const std::string multiline_src =
      "`define ADD_PAIR(\n"
      "  a = 1, // first formal default\r\n"
      "  b = (2 + // multiline default expression\n"
      "       3)\n"
      ") ((a) + (b))\n"
      "module m_define_compat;\n"
      "  localparam int X = `ADD_PAIR();\n"
      "  localparam int Y = `ADD_PAIR(10, 20);\n"
      "endmodule\n";

  // Legacy syntax compatibility mode accepts unescaped newlines and `//` comments in formal
  // parameter lists and default values.
  {
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    sv::syntax::PreprocessOptions pp_opts;
    pp_opts.vcs_compat_ops = true;
    auto unit = sv::syntax::ParseSourceString(sm, "multiline_def_compat.sv", multiline_src, pp_opts,
                                              {}, &diags);
    EXPECT_TRUE(unit.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (unit.has_value()) {
      EXPECT_TRUE(unit->modules.size() == 1u);
    }
  }

  // Default strict mode rejects unescaped newlines inside `` `define `` formal parameter lists
  // with `kPpDirectiveSyntax` (E1506).
  {
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    auto unit =
        sv::syntax::ParseSourceString(sm, "multiline_def_strict.sv", multiline_src, {}, {}, &diags);
    EXPECT_TRUE(!unit.has_value() || diags.HasErrors());
    bool saw_pp_syntax = false;
    for (const auto& d : diags.Diagnostics()) {
      if (d.code == sv::DiagnosticCode::kPpDirectiveSyntax) {
        saw_pp_syntax = true;
      }
    }
    EXPECT_TRUE(saw_pp_syntax);
  }

  // Unterminated multiline formal parameter list in legacy syntax compatibility mode must diagnose
  // `kPpDirectiveSyntax` cleanly without looping.
  {
    const std::string bad_unterm =
        "`define UNTERM_MACRO(\n"
        "  a = 1,\n"
        "  b = (2 + 3\n"
        "module m_never;\n"
        "endmodule\n";
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    sv::syntax::PreprocessOptions pp_opts;
    pp_opts.vcs_compat_ops = true;
    auto unit = sv::syntax::ParseSourceString(sm, "multiline_def_unterm.sv", bad_unterm, pp_opts,
                                              {}, &diags);
    EXPECT_TRUE(!unit.has_value() || diags.HasErrors());
    bool saw_pp_syntax = false;
    for (const auto& d : diags.Diagnostics()) {
      if (d.code == sv::DiagnosticCode::kPpDirectiveSyntax) {
        saw_pp_syntax = true;
      }
    }
    EXPECT_TRUE(saw_pp_syntax);
  }
}

void TestColonCommentVsColonSlashLexing() {
  // `default://comment` must lex as `default` + `:` + comment, never `:/`.
  {
    sv::syntax::SourceManager sm;
    const uint32_t fid = sm.AddBuffer("colon_line.sv", "default://comment\n");
    auto toks = sv::syntax::LexBuffer(sm, fid);
    EXPECT_TRUE(toks.has_value());
    if (toks.has_value()) {
      EXPECT_TRUE(toks->size() == 3u);
      EXPECT_TRUE((*toks)[0].kind == sv::syntax::TokenKind::kKwDefault);
      EXPECT_TRUE((*toks)[1].kind == sv::syntax::TokenKind::kColon);
      EXPECT_TRUE((*toks)[2].kind == sv::syntax::TokenKind::kEof);
    }
  }

  // `default:/*comment*/` must lex as `default` + `:` + block comment, never `:/`.
  {
    sv::syntax::SourceManager sm;
    const uint32_t fid = sm.AddBuffer("colon_block.sv", "default:/*comment*/");
    auto toks = sv::syntax::LexBuffer(sm, fid);
    EXPECT_TRUE(toks.has_value());
    if (toks.has_value()) {
      EXPECT_TRUE(toks->size() == 3u);
      EXPECT_TRUE((*toks)[0].kind == sv::syntax::TokenKind::kKwDefault);
      EXPECT_TRUE((*toks)[1].kind == sv::syntax::TokenKind::kColon);
      EXPECT_TRUE((*toks)[2].kind == sv::syntax::TokenKind::kEof);
    }
  }

  // `dist { 1 :/ 2 }` must still lex `:/` as `kColonSlash`.
  {
    sv::syntax::SourceManager sm;
    const uint32_t fid = sm.AddBuffer("colon_dist.sv", "dist { 1 :/ 2 }");
    auto toks = sv::syntax::LexBuffer(sm, fid);
    EXPECT_TRUE(toks.has_value());
    if (toks.has_value()) {
      bool saw_colon_slash = false;
      for (const auto& t : *toks) {
        if (t.kind == sv::syntax::TokenKind::kColonSlash) {
          saw_colon_slash = true;
        }
      }
      EXPECT_TRUE(saw_colon_slash);
    }
  }

  // End-to-end parse with both case-label comments and `dist` `:/` weights.
  {
    const std::string src = R"sv(
class c_dist_colon;
  rand int x;
  constraint c_w { x dist { 1 :/ 2, 3 :/ 4 }; }
endclass

module m_colon_comment (
  input  logic [1:0] sel,
  output logic       y
);
  always_comb begin
    case (sel)
      2'd0:/*block*/ y = 1'b1;
      default://line
        y = 1'b0;
    endcase
  end
endmodule
)sv";
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    sv::syntax::FeatureFlags flags{.enable_crv = true};
    auto unit = sv::syntax::ParseSourceString(sm, "colon_comment.sv", src, {}, flags, &diags);
    EXPECT_TRUE(unit.has_value());
    EXPECT_TRUE(!diags.HasErrors());
  }
}

void TestSvaNestedParenPropertyKeywords() {
  const std::string src = R"sv(
module m_sva_nested_paren (
  input logic clk,
  input logic a,
  input logic b
);
  p_or:   assert property (@(posedge clk) ((s_eventually a) or (always !b)));
  p_deep: assert property (@(posedge clk) (((always a))));
  p_bool: assert property (@(posedge clk) ((a) && b));
endmodule
)sv";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto unit = sv::syntax::ParseSourceString(sm, "sva_nested_paren.sv", src, {}, {}, &diags);
  EXPECT_TRUE(unit.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!unit.has_value() || unit->modules.empty()) {
    return;
  }

  std::vector<const sv::syntax::ConcurrentAssertDecl*> asserts;
  for (const auto& item : unit->modules[0].items) {
    if (const auto* ca = std::get_if<sv::syntax::ConcurrentAssertDecl>(&item.node); ca != nullptr) {
      asserts.push_back(ca);
    }
  }
  EXPECT_TRUE(asserts.size() == 3u);
  if (asserts.size() != 3u) {
    return;
  }

  EXPECT_TRUE(asserts[0]->prop.root_prop != nullptr);
  if (asserts[0]->prop.root_prop != nullptr) {
    EXPECT_TRUE(asserts[0]->prop.root_prop->kind == sv::syntax::SvaPropExpr::Kind::kOr);
    EXPECT_TRUE(asserts[0]->prop.root_prop->lhs != nullptr &&
                asserts[0]->prop.root_prop->lhs->kind ==
                    sv::syntax::SvaPropExpr::Kind::kSEventually);
    EXPECT_TRUE(asserts[0]->prop.root_prop->rhs != nullptr &&
                asserts[0]->prop.root_prop->rhs->kind == sv::syntax::SvaPropExpr::Kind::kAlways);
  }
  EXPECT_TRUE(asserts[1]->prop.root_prop != nullptr &&
              asserts[1]->prop.root_prop->kind == sv::syntax::SvaPropExpr::Kind::kAlways);
  EXPECT_TRUE(asserts[2]->prop.root_prop != nullptr &&
              asserts[2]->prop.root_prop->kind == sv::syntax::SvaPropExpr::Kind::kSequence);
}

void TestUnnamedUdpInstantiationAndProcCallGuard() {
  const std::string src = R"sv(
module m_unnamed_udp (
  input  logic a,
  input  logic b,
  output logic z0,
  output logic z1,
  output logic z2,
  output logic z3
);
  task automatic foo(input logic x, input logic y);
  endtask

  my_udp (z0, a, b);
  my_udp #(1) (z1, a, b);
  my_udp (z2, a, b), (z3, a, b);

  initial begin
    foo(a, b);
  end
endmodule
)sv";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto unit = sv::syntax::ParseSourceString(sm, "unnamed_udp.sv", src, {}, {}, &diags);
  EXPECT_TRUE(unit.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!unit.has_value() || unit->modules.empty()) {
    return;
  }

  std::vector<const sv::syntax::ModuleInstDecl*> insts;
  const sv::syntax::ProcessDecl* init_proc = nullptr;
  for (const auto& item : unit->modules[0].items) {
    if (const auto* mi = std::get_if<sv::syntax::ModuleInstDecl>(&item.node); mi != nullptr) {
      insts.push_back(mi);
    } else if (const auto* pd = std::get_if<sv::syntax::ProcessDecl>(&item.node); pd != nullptr) {
      init_proc = pd;
    }
  }
  EXPECT_TRUE(insts.size() == 4u);
  if (insts.size() == 4u) {
    for (size_t i = 0; i < insts.size(); ++i) {
      EXPECT_TRUE(insts[i]->module_type == "my_udp");
      EXPECT_TRUE(insts[i]->inst_name.starts_with("__udp_anon_"));
      EXPECT_TRUE(insts[i]->port_conns.size() == 3u);
    }
    EXPECT_TRUE(insts[1]->param_overrides.size() == 1u);
    EXPECT_TRUE(insts[2]->inst_name != insts[3]->inst_name);
  }

  // Negative guard: procedural `foo(a, b);` must parse as an `ExprStmt` containing `CallExpr`,
  // never as a `CheckerInstStmt`.
  EXPECT_TRUE(init_proc != nullptr && init_proc->body != nullptr);
  if (init_proc != nullptr && init_proc->body != nullptr) {
    const auto* blk = std::get_if<sv::syntax::BlockStmt>(&init_proc->body->node);
    EXPECT_TRUE(blk != nullptr && blk->stmts.size() == 1u);
    if (blk != nullptr && blk->stmts.size() == 1u) {
      EXPECT_TRUE(!std::holds_alternative<sv::syntax::CheckerInstStmt>(blk->stmts[0]->node));
      const auto* es = std::get_if<sv::syntax::ExprStmt>(&blk->stmts[0]->node);
      EXPECT_TRUE(es != nullptr && es->expr != nullptr &&
                  std::holds_alternative<sv::syntax::CallExpr>(es->expr->node));
    }
  }
}

void TestStickyTypeParamResetInParamPortLists() {
  const std::string src = R"sv(
package p_sticky_pkg;
  typedef logic [7:0] my_t;
endpackage

module m_sticky_mod #(
  type T = int,
  p_sticky_pkg::my_t [3:0] N = 0,
  type A = bit,
  U = logic
);
endmodule

interface if_sticky_if #(
  type T = int,
  my_t N = 0,
  type A = bit,
  U = logic
);
endinterface

class c_sticky_cls #(
  type T = int,
  my_t N = 0,
  type A = bit,
  U = logic
);
endclass
)sv";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto unit = sv::syntax::ParseSourceString(sm, "sticky_type_param.sv", src, {}, {}, &diags);
  EXPECT_TRUE(unit.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!unit.has_value()) {
    return;
  }

  EXPECT_TRUE(unit->modules.size() == 2u);
  if (unit->modules.size() == 2u) {
    const auto& mp = unit->modules[0].params;
    EXPECT_TRUE(mp.size() == 4u);
    if (mp.size() == 4u) {
      EXPECT_TRUE(mp[0].is_type_param && mp[0].name == "T");
      EXPECT_TRUE(!mp[1].is_type_param && mp[1].name == "N");
      EXPECT_TRUE(std::string_view(mp[1].type.package_name) == "p_sticky_pkg");
      EXPECT_TRUE(std::string_view(mp[1].type.type_name) == "my_t");
      EXPECT_TRUE(mp[1].type.packed_dims.size() == 1u);
      EXPECT_TRUE(mp[2].is_type_param && mp[2].name == "A");
      EXPECT_TRUE(mp[3].is_type_param && mp[3].name == "U");
    }

    const auto& ip = unit->modules[1].params;
    EXPECT_TRUE(ip.size() == 4u);
    if (ip.size() == 4u) {
      EXPECT_TRUE(ip[0].is_type_param && ip[0].name == "T");
      EXPECT_TRUE(!ip[1].is_type_param && ip[1].name == "N");
      EXPECT_TRUE(std::string_view(ip[1].type.type_name) == "my_t");
      EXPECT_TRUE(ip[2].is_type_param && ip[2].name == "A");
      EXPECT_TRUE(ip[3].is_type_param && ip[3].name == "U");
    }
  }

  const sv::syntax::ClassDecl* cls = nullptr;
  for (const auto& item : unit->unit_items) {
    if (const auto* cd = std::get_if<sv::syntax::ClassDecl>(&item.node); cd != nullptr) {
      cls = cd;
    }
  }
  EXPECT_TRUE(cls != nullptr && cls->params.size() == 4u);
  if (cls != nullptr && cls->params.size() == 4u) {
    EXPECT_TRUE(cls->params[0].is_type_param && cls->params[0].name == "T");
    EXPECT_TRUE(!cls->params[1].is_type_param && cls->params[1].name == "N");
    EXPECT_TRUE(std::string_view(cls->params[1].type.type_name) == "my_t");
    EXPECT_TRUE(cls->params[2].is_type_param && cls->params[2].name == "A");
    EXPECT_TRUE(cls->params[3].is_type_param && cls->params[3].name == "U");
  }
}

void TestUnqualifiedForwardTypedef() {
  const std::string src = R"sv(
typedef unit_fwd_t;
typedef logic [3:0] unit_fwd_t;

package p_fwd_pkg;
  typedef pkg_fwd_t;
  typedef struct packed { logic a; logic b; } pkg_fwd_t;
endpackage

class c_fwd_cls;
  typedef cls_fwd_t;
  typedef int cls_fwd_t;
endclass

module m_fwd_mod;
  typedef mod_fwd_t;
  typedef logic [7:0] mod_fwd_t;

  function automatic int f_local();
    typedef fn_fwd_t;
    typedef int fn_fwd_t;
    fn_fwd_t v = 1;
    return v;
  endfunction

  initial begin
    typedef blk_fwd_t;
    typedef int blk_fwd_t;
    blk_fwd_t x = f_local();
  end
endmodule
)sv";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto unit = sv::syntax::ParseSourceString(sm, "unqual_fwd_typedef.sv", src, {}, {}, &diags);
  EXPECT_TRUE(unit.has_value());
  EXPECT_TRUE(!diags.HasErrors());
}

void TestChainedScopeQualifiersInForeach() {
  const std::string src = R"sv(
package fe_pkg;
  class fe_cls #(int W = 4);
    static int arr [0:3];
  endclass
  int pkg_arr [0:3];
endpackage

class c_fe_constr;
  rand int dummy [0:3];
  constraint c_fe {
    foreach (fe_pkg::fe_cls#(8)::arr[i]) {
      dummy[i] == i;
    }
  }
endclass

module m_fe_chained;
  int sum;
  initial begin
    sum = 0;
    foreach (fe_pkg::fe_cls::arr[i]) begin
      sum = sum + i;
    end
    foreach (fe_pkg::fe_cls#(8)::arr[j]) begin
      sum = sum + j;
    end
    foreach (fe_pkg::pkg_arr[k]) begin
      sum = sum + k;
    end
  end
endmodule
)sv";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  sv::syntax::FeatureFlags flags{.enable_crv = true};
  auto unit = sv::syntax::ParseSourceString(sm, "foreach_chained_scope.sv", src, {}, flags, &diags);
  EXPECT_TRUE(unit.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!unit.has_value() || unit->modules.empty()) {
    return;
  }

  const sv::syntax::ProcessDecl* init_proc = nullptr;
  for (const auto& item : unit->modules[0].items) {
    if (const auto* pd = std::get_if<sv::syntax::ProcessDecl>(&item.node); pd != nullptr) {
      init_proc = pd;
    }
  }
  EXPECT_TRUE(init_proc != nullptr && init_proc->body != nullptr);
  if (init_proc == nullptr || init_proc->body == nullptr) {
    return;
  }
  const auto* blk = std::get_if<sv::syntax::BlockStmt>(&init_proc->body->node);
  EXPECT_TRUE(blk != nullptr && blk->stmts.size() == 4u);
  if (blk == nullptr || blk->stmts.size() != 4u) {
    return;
  }

  // 1. `fe_pkg::fe_cls::arr[i]`
  if (const auto* fe0 = std::get_if<sv::syntax::ForeachStmt>(&blk->stmts[1]->node);
      fe0 != nullptr && fe0->array_expr != nullptr) {
    const auto* id = std::get_if<sv::syntax::IdentExpr>(&fe0->array_expr->node);
    EXPECT_TRUE(id != nullptr);
    if (id != nullptr) {
      EXPECT_TRUE(id->name == "arr");
      EXPECT_TRUE(id->package_scope.empty());
      EXPECT_TRUE(id->scope_chain.size() == 2u);
      if (id->scope_chain.size() == 2u) {
        EXPECT_TRUE(id->scope_chain[0].name == "fe_pkg");
        EXPECT_TRUE(id->scope_chain[1].name == "fe_cls");
        EXPECT_TRUE(id->scope_chain[1].param_args.empty());
      }
    }
  } else {
    EXPECT_TRUE(false);
  }

  // 2. `fe_pkg::fe_cls#(8)::arr[j]`
  if (const auto* fe1 = std::get_if<sv::syntax::ForeachStmt>(&blk->stmts[2]->node);
      fe1 != nullptr && fe1->array_expr != nullptr) {
    const auto* id = std::get_if<sv::syntax::IdentExpr>(&fe1->array_expr->node);
    EXPECT_TRUE(id != nullptr);
    if (id != nullptr) {
      EXPECT_TRUE(id->name == "arr");
      EXPECT_TRUE(id->package_scope.empty());
      EXPECT_TRUE(id->scope_chain.size() == 2u);
      if (id->scope_chain.size() == 2u) {
        EXPECT_TRUE(id->scope_chain[0].name == "fe_pkg");
        EXPECT_TRUE(id->scope_chain[1].name == "fe_cls");
        EXPECT_TRUE(id->scope_chain[1].param_args.size() == 1u);
      }
    }
  } else {
    EXPECT_TRUE(false);
  }

  // 3. `fe_pkg::pkg_arr[k]`
  if (const auto* fe2 = std::get_if<sv::syntax::ForeachStmt>(&blk->stmts[3]->node);
      fe2 != nullptr && fe2->array_expr != nullptr) {
    const auto* id = std::get_if<sv::syntax::IdentExpr>(&fe2->array_expr->node);
    EXPECT_TRUE(id != nullptr);
    if (id != nullptr) {
      EXPECT_TRUE(id->name == "pkg_arr");
      EXPECT_TRUE(std::string_view(id->package_scope) == "fe_pkg");
      EXPECT_TRUE(id->scope_chain.size() == 1u);
    }
  } else {
    EXPECT_TRUE(false);
  }
}

void TestMacroStringificationWithTokenPasting() {
  const std::string src = R"sv(
`define PFX_SFX(ARG) `"prefix_``ARG``_suffix`"
`define BARE_PASTE(ARG) `"``ARG```"
`define ESC_QUOTE_PASTE(ARG) `"msg `\`"``ARG```\`"`"
`define EMBED_QUOTE_PASTE(ARG) `"msg "``ARG``" end`"
`define PASTE(a, b) a``b
`define STR(x) `"x`"
`define PLAIN_NO_EXPAND(ARG) "``ARG``"

module m_stringify_paste;
  localparam string S0 = `PFX_SFX(my_sig);
  localparam string S1 = `BARE_PASTE(val_42);
  localparam string S2 = `ESC_QUOTE_PASTE(sig_a);
  localparam string S3 = `EMBED_QUOTE_PASTE(sig_b);
  localparam string S4 = `STR(`PASTE(foo, bar));
  localparam string S5 = `STR(left``right);
  localparam string S6 = `PLAIN_NO_EXPAND(hello);
endmodule
)sv";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  const uint32_t fid = sm.AddBuffer("macro_stringify_paste.sv", src);
  sv::syntax::PreprocessOptions pp_opts;
  pp_opts.diagnostics = &diags;
  sv::syntax::Preprocessor pp(sm, pp_opts);
  auto out = pp.PreprocessFiles({fid});
  EXPECT_TRUE(out.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!out.has_value()) {
    return;
  }

  std::vector<std::string> str_toks;
  for (const sv::syntax::Token& tok : out->tokens) {
    if (tok.Is(sv::syntax::TokenKind::kStringLiteral)) {
      str_toks.push_back(tok.text);
    }
  }
  EXPECT_TRUE(str_toks.size() == 7u);
  if (str_toks.size() == 7u) {
    EXPECT_TRUE(str_toks[0] == "prefix_my_sig_suffix");
    EXPECT_TRUE(str_toks[1] == "val_42");
    EXPECT_TRUE(str_toks[2] == "msg \"sig_a\"");
    EXPECT_TRUE(str_toks[3] == "msg \"sig_b\" end");
    EXPECT_TRUE(str_toks[4] == "foobar");
    EXPECT_TRUE(str_toks[5] == "leftright");
    // Negative guard (IEEE 1800-2023 §22.5.1): plain `"``ARG``"` outside `" ... `" must NOT expand.
    EXPECT_TRUE(str_toks[6] == "``ARG``");
  }

  auto cu = sv::syntax::ParseTokens(*out, {}, &sm, &diags);
  EXPECT_TRUE(cu.has_value());
  EXPECT_TRUE(!diags.HasErrors());

  // Parity for \n/\t escapes adjacent to formal parameters, triple-quoted strings with embedded
  // `"`, nested `"..."` macros/args, and `apply_bindings` substituting inside `"x`" args.
  {
    const std::string parity_src = R"sv(
`define FMT(n) `"line1\n n`"
`define FMT_T(t, ARG) `"col1\t ARG\t t`"
`define FMT_EMBED(n, t, ARG) `"hdr "a\nb\tARG\t" n t`"
`define TQ_OBJ """say "hi" ok"""
`define WRAP_TQ `"tq=`TQ_OBJ`"
`define INNER_Q `"hello`"
`define OUTER_Q `"wrapped `INNER_Q`"
`define STR(x) `"x`"
`define ID(y) y
`define OUTER_BIND(x) `"`ID(`"x`")`"
`define OUTER_PLAIN_Q(x) `"`ID("x")`"
`define OUTER_ESC(n) `"`ID(a\n n)`"
`define OUTER_PLAIN_ESC(n) `"`ID("a\n n")`"
`define OUTER_PASTE0 `"`ID(a``b)`"
`define TQ_MQ(x) `""""a `"x`" b"""`"
`define TQ_MQ_LIT `""""a `" b"""`"
`define FOO bar
`define TQ_NEST `""""a `FOO b"""`"

module m_stringify_parity;
  localparam string E0 = `FMT(42);
  localparam string E1 = `FMT_T(end, val);
  localparam string E2 = `FMT_EMBED(1, 2, ok);
  localparam string E3 = `WRAP_TQ;
  localparam string E4 = `STR("""say "hi" ok""");
  localparam string E5 = `OUTER_Q;
  localparam string E6 = `STR(`"hello`");
  localparam string E7 = `OUTER_BIND(val);
  localparam string E8 = `OUTER_PLAIN_Q(val);
  localparam string E9 = `OUTER_ESC(42);
  localparam string E10 = `OUTER_PLAIN_ESC(42);
  localparam string E11 = `STR(`"a, b`");
  localparam string E12 = `OUTER_PLAIN_Q("hi");
  localparam string E13 = `OUTER_PLAIN_Q(`"hi`");
  localparam string E14 = `OUTER_PASTE0;
  localparam string E15 = `TQ_MQ(hi);
  localparam string E16 = `TQ_MQ_LIT;
  localparam string E17 = `STR("a``b");
  localparam string E18 = `STR("""a `"hi`" b""");
  localparam string E19 = `TQ_NEST;
endmodule
)sv";
    sv::syntax::SourceManager psm;
    sv::DiagnosticBag pdiags;
    const uint32_t pfid = psm.AddBuffer("macro_stringify_parity.sv", parity_src);
    sv::syntax::PreprocessOptions popts;
    popts.diagnostics = &pdiags;
    sv::syntax::Preprocessor ppp(psm, popts);
    auto pout = ppp.PreprocessFiles({pfid});
    EXPECT_TRUE(pout.has_value());
    EXPECT_TRUE(!pdiags.HasErrors());
    if (pout.has_value()) {
      std::vector<std::string> pstrs;
      for (const sv::syntax::Token& tok : pout->tokens) {
        if (tok.Is(sv::syntax::TokenKind::kStringLiteral)) {
          pstrs.push_back(tok.text);
        }
      }
      EXPECT_TRUE(pstrs.size() == 20u);
      if (pstrs.size() == 20u) {
        EXPECT_TRUE(pstrs[0] == "line1\n 42");
        EXPECT_TRUE(pstrs[1] == "col1\t val\t end");
        EXPECT_TRUE(pstrs[2] == "hdr \"a\nb\tok\t\" 1 2");
        EXPECT_TRUE(pstrs[3] == "tq=\"\"\"say \"hi\" ok\"\"\"");
        EXPECT_TRUE(pstrs[4] == "\"\"\"say \"hi\" ok\"\"\"");
        EXPECT_TRUE(pstrs[5] == "wrapped \"hello\"");
        EXPECT_TRUE(pstrs[6] == "\"hello\"");
        EXPECT_TRUE(pstrs[7] == "\"val\"");
        EXPECT_TRUE(pstrs[8] == "\"val\"");
        EXPECT_TRUE(pstrs[9] == "a\n 42");
        EXPECT_TRUE(pstrs[10] == "\"a\n 42\"");
        EXPECT_TRUE(pstrs[11] == "\"a, b\"");
        EXPECT_TRUE(pstrs[12] == "\"\"hi\"\"");
        EXPECT_TRUE(pstrs[13] == "\"\"hi\"\"");
        EXPECT_TRUE(pstrs[14] == "ab");
        EXPECT_TRUE(pstrs[15] == "\"\"\"a \"hi\" b\"\"\"");
        EXPECT_TRUE(pstrs[16] == "\"\"\"a \" b\"\"\"");
        EXPECT_TRUE(pstrs[17] == "\"a``b\"");
        EXPECT_TRUE(pstrs[18] == "\"\"\"a \"hi\" b\"\"\"");
        EXPECT_TRUE(pstrs[19] == "\"\"\"a bar b\"\"\"");
      }
      auto pcu = sv::syntax::ParseTokens(*pout, {}, &psm, &pdiags);
      EXPECT_TRUE(pcu.has_value());
      EXPECT_TRUE(!pdiags.HasErrors());
    }
  }

  // Guard checks: direct recursion, mutual recursion, depth limit, and exponential apply_bindings
  // byte-limit inside `" ... `" must fail cleanly with diagnostics.
  auto expect_pp_error = [](std::string_view test_src, std::string_view expected_substr,
                            sv::syntax::PreprocessOptions opts = {}) {
    sv::syntax::SourceManager esm;
    const uint32_t efid = esm.AddBuffer("macro_err.sv", std::string(test_src));
    sv::syntax::Preprocessor epp(esm, std::move(opts));
    auto eout = epp.PreprocessFiles({efid});
    EXPECT_TRUE(!eout.has_value());
    if (!eout.has_value()) {
      EXPECT_TRUE(eout.error().message.find(expected_substr) != std::string::npos);
    }
  };

  expect_pp_error("`define REC `\"`REC`\"\nlocalparam string S = `REC;\n",
                  "recursive macro expansion");
  expect_pp_error("`define REC `REC\n`define STR(x) `\"x`\"\nlocalparam string S = `STR(`REC);\n",
                  "recursive macro expansion");
  expect_pp_error(
      "`define A `B\n`define B `A\n`define STR(x) `\"x`\"\nlocalparam string S = `STR(`A);\n",
      "recursive macro expansion");
  expect_pp_error(
      "`define A `B\n`define B `A\n`define WRAP `\"`A`\"\nlocalparam string S = `WRAP;\n",
      "recursive macro expansion");
  {
    sv::syntax::PreprocessOptions bopts;
    bopts.max_expanded_bytes = 6;
    expect_pp_error(
        "`define QBIG `\"`\\`\"`\\`\"`\\`\"`\\`\"`\"\n"
        "localparam string S = `QBIG;\n",
        "exceeds 6 bytes limit", bopts);
  }
  {
    sv::syntax::PreprocessOptions dopts;
    dopts.max_macro_depth = 3;
    expect_pp_error(
        "`define D0 x\n`define D1 `D0\n`define D2 `D1\n`define D3 `D2\n`define D4 `D3\n"
        "`define WRAP `\"`D4`\"\nlocalparam string S = `WRAP;\n",
        "macro expansion depth exceeded", dopts);
  }
  {
    std::string dag = "`define E0(x)\n";
    for (int k = 1; k <= 25; ++k) {
      dag += "`define E" + std::to_string(k) + "(x) `E" + std::to_string(k - 1) + "(x)`E" +
             std::to_string(k - 1) + "(x)\n";
    }
    sv::syntax::PreprocessOptions eopts;
    eopts.max_macro_expansions = 1024;
    expect_pp_error(dag + "`define TOP(x) `\"`E25(x)`\"\nlocalparam string S = `TOP(a);\n",
                    "macro expansion limit (1024) exceeded", eopts);
    sv::syntax::PreprocessOptions eopts2;
    eopts2.max_macro_expansions = 1024;
    expect_pp_error(
        dag + "`define TOP2(x) `\"\"\"\"`E25(x)\"\"\"`\"\nlocalparam string S = `TOP2(a);\n",
        "macro expansion limit (1024) exceeded", eopts2);
  }
  {
    sv::syntax::PreprocessOptions bopts;
    bopts.max_expanded_bytes = 256;
    expect_pp_error(
        "`define B0(x) `\"x x x x`\"\n"
        "`define B1(x) `\"`B0(x x x x)`\"\n"
        "`define B2(x) `\"`B1(x x x x)`\"\n"
        "`define B3(x) `\"`B2(x x x x)`\"\n"
        "localparam string S = `B3(abcdefghij);\n",
        "exceeds 256 bytes limit", bopts);
  }
}

void TestUnterminatedMacroStringDiagnostic() {
  // 1. Standalone/top-level unterminated `` `" `` reaching EOF.
  {
    const std::string src = "module m;\n  localparam string s = `\"unterminated\n";
    sv::syntax::SourceManager sm;
    const uint32_t fid = sm.AddBuffer("unterm_standalone.sv", src);
    sv::syntax::Preprocessor pp(sm);
    auto out = pp.PreprocessFiles({fid});
    EXPECT_TRUE(!out.has_value());
    if (!out.has_value()) {
      EXPECT_TRUE(out.error().code == sv::ErrorCode::kCompile);
      EXPECT_TRUE(out.error().message.find("unterminated macro string") != std::string::npos);
      EXPECT_TRUE(out.error().loc.line == 2u);
      EXPECT_TRUE(out.error().loc.column == 25u);
    }

    sv::syntax::SourceManager dsm;
    sv::DiagnosticBag diags;
    const uint32_t dfid = dsm.AddBuffer("unterm_standalone_diag.sv", src);
    sv::syntax::PreprocessOptions opts;
    opts.diagnostics = &diags;
    sv::syntax::Preprocessor dpp(dsm, opts);
    (void)dpp.PreprocessFiles({dfid});
    EXPECT_TRUE(diags.HasErrors());
    EXPECT_TRUE(diags.ErrorCount() == 1u);
    if (!diags.Diagnostics().empty()) {
      const auto& d = diags.Diagnostics().front();
      EXPECT_TRUE(d.code == sv::DiagnosticCode::kPpDirectiveSyntax);
      EXPECT_TRUE(d.message.find("unterminated macro string") != std::string::npos);
      EXPECT_TRUE(d.span.line == 2u);
      EXPECT_TRUE(d.span.column == 25u);
    }
  }

  // 2. Unterminated `` `" `` inside a macro call argument list reaching EOF.
  {
    const std::string src =
        "`define STR(x) `\"x`\"\n"
        "localparam string s = `STR(`\"unterminated);\n";
    sv::syntax::SourceManager sm;
    const uint32_t fid = sm.AddBuffer("unterm_arg.sv", src);
    sv::syntax::Preprocessor pp(sm);
    auto out = pp.PreprocessFiles({fid});
    EXPECT_TRUE(!out.has_value());
    if (!out.has_value()) {
      EXPECT_TRUE(out.error().code == sv::ErrorCode::kCompile);
      EXPECT_TRUE(out.error().message.find("unterminated macro string") != std::string::npos);
      EXPECT_TRUE(out.error().loc.line == 2u);
      EXPECT_TRUE(out.error().loc.column == 28u);
    }

    sv::syntax::SourceManager dsm;
    sv::DiagnosticBag diags;
    const uint32_t dfid = dsm.AddBuffer("unterm_arg_diag.sv", src);
    sv::syntax::PreprocessOptions opts;
    opts.diagnostics = &diags;
    sv::syntax::Preprocessor dpp(dsm, opts);
    (void)dpp.PreprocessFiles({dfid});
    EXPECT_TRUE(diags.HasErrors());
    EXPECT_TRUE(diags.ErrorCount() == 1u);
    if (!diags.Diagnostics().empty()) {
      const auto& d = diags.Diagnostics().front();
      EXPECT_TRUE(d.code == sv::DiagnosticCode::kPpDirectiveSyntax);
      EXPECT_TRUE(d.message.find("unterminated macro string") != std::string::npos);
      EXPECT_TRUE(d.span.line == 2u);
      EXPECT_TRUE(d.span.column == 28u);
    }
  }

  // 3. Unterminated `` `" `` ending with escaped `` `\`" `` at EOF.
  {
    const std::string src =
        "`define STR(x) `\"x`\"\n"
        "localparam string s = `STR(`\"still_open`\\`\"\n";
    sv::syntax::SourceManager sm;
    const uint32_t fid = sm.AddBuffer("unterm_esc.sv", src);
    sv::syntax::Preprocessor pp(sm);
    auto out = pp.PreprocessFiles({fid});
    EXPECT_TRUE(!out.has_value());
    if (!out.has_value()) {
      EXPECT_TRUE(out.error().code == sv::ErrorCode::kCompile);
      EXPECT_TRUE(out.error().message.find("unterminated macro string") != std::string::npos);
      EXPECT_TRUE(out.error().loc.line == 2u);
      EXPECT_TRUE(out.error().loc.column == 28u);
    }
  }

  // 4. Valid `` `" ... `" `` in macro call args with escapes and embedded `"""..."""`.
  {
    const std::string src = R"sv(
`define STR(x) `"x`"
module m_ok_mstr;
  localparam string S0 = `STR(`"a`\`"b`");
  localparam string S1 = `STR(`"a`\"b`");
  localparam string S2 = `STR(`"a``b`");
  localparam string S3 = `STR(`""""a `" b"""`");
endmodule
)sv";
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    const uint32_t fid = sm.AddBuffer("valid_mstr_args.sv", src);
    sv::syntax::PreprocessOptions opts;
    opts.diagnostics = &diags;
    sv::syntax::Preprocessor pp(sm, opts);
    auto out = pp.PreprocessFiles({fid});
    EXPECT_TRUE(out.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (out.has_value()) {
      std::vector<std::string> strs;
      for (const sv::syntax::Token& tok : out->tokens) {
        if (tok.Is(sv::syntax::TokenKind::kStringLiteral)) {
          strs.push_back(tok.text);
        }
      }
      EXPECT_TRUE(strs.size() == 4u);
      auto cu = sv::syntax::ParseTokens(*out, {}, &sm, &diags);
      EXPECT_TRUE(cu.has_value());
      EXPECT_TRUE(!diags.HasErrors());
    }
  }
}

void TestForeachParamClassCallsAndPostfixSlices() {
  const std::string src = R"sv(
package pkg;
  class Cls #(int N = 4);
    static int arr [0:3][0:3];
  endclass
endpackage

class Cls #(int W = 4);
  static function int get_arr();
    return 0;
  endfunction
endclass

module m_fe_calls_slices;
  initial begin
    foreach (Cls#(4)::get_arr()[i]) begin
    end
    foreach (pkg::Cls#(8)::arr[i, j]) begin
    end
    foreach (obj.get_2d(1)[0][j]) begin
    end
    foreach (a[i].b[j].c[k]) begin
    end
    foreach (get_mat()[row][col]) begin
    end
    foreach (obj.get_arr(x)[3:0][, j]) begin
    end
    foreach (obj.get_arr(x)[base +: 4][m]) begin
    end
  end
endmodule
)sv";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto unit = sv::syntax::ParseSourceString(sm, "foreach_calls_slices.sv", src, {}, {}, &diags);
  EXPECT_TRUE(unit.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!unit.has_value() || unit->modules.empty()) {
    return;
  }

  const sv::syntax::ProcessDecl* init_proc = nullptr;
  for (const auto& item : unit->modules[0].items) {
    if (const auto* pd = std::get_if<sv::syntax::ProcessDecl>(&item.node); pd != nullptr) {
      init_proc = pd;
    }
  }
  EXPECT_TRUE(init_proc != nullptr && init_proc->body != nullptr);
  if (init_proc == nullptr || init_proc->body == nullptr) {
    return;
  }
  const auto* blk = std::get_if<sv::syntax::BlockStmt>(&init_proc->body->node);
  EXPECT_TRUE(blk != nullptr && blk->stmts.size() == 7u);
  if (blk == nullptr || blk->stmts.size() != 7u) {
    return;
  }

  // 1. `foreach (Cls#(4)::get_arr()[i])`
  if (const auto* fe = std::get_if<sv::syntax::ForeachStmt>(&blk->stmts[0]->node);
      fe != nullptr && fe->array_expr != nullptr) {
    EXPECT_TRUE(fe->loop_vars == std::vector<std::string>{"i"});
    const auto* call = std::get_if<sv::syntax::CallExpr>(&fe->array_expr->node);
    EXPECT_TRUE(call != nullptr && call->args.empty() && call->callee != nullptr);
    if (call != nullptr && call->callee != nullptr) {
      const auto* id = std::get_if<sv::syntax::IdentExpr>(&call->callee->node);
      EXPECT_TRUE(id != nullptr);
      if (id != nullptr) {
        EXPECT_TRUE(id->name == "get_arr");
        EXPECT_TRUE(id->package_scope.empty());
        EXPECT_TRUE(id->scope_chain.size() == 1u);
        if (id->scope_chain.size() == 1u) {
          EXPECT_TRUE(id->scope_chain[0].name == "Cls");
          EXPECT_TRUE(id->scope_chain[0].param_args.size() == 1u);
        }
      }
    }
  } else {
    EXPECT_TRUE(false);
  }

  // 2. `foreach (pkg::Cls#(8)::arr[i, j])`
  if (const auto* fe = std::get_if<sv::syntax::ForeachStmt>(&blk->stmts[1]->node);
      fe != nullptr && fe->array_expr != nullptr) {
    EXPECT_TRUE((fe->loop_vars == std::vector<std::string>{"i", "j"}));
    const auto* id = std::get_if<sv::syntax::IdentExpr>(&fe->array_expr->node);
    EXPECT_TRUE(id != nullptr);
    if (id != nullptr) {
      EXPECT_TRUE(id->name == "arr");
      EXPECT_TRUE(id->package_scope.empty());
      EXPECT_TRUE(id->scope_chain.size() == 2u);
      if (id->scope_chain.size() == 2u) {
        EXPECT_TRUE(id->scope_chain[0].name == "pkg");
        EXPECT_TRUE(id->scope_chain[0].param_args.empty());
        EXPECT_TRUE(id->scope_chain[1].name == "Cls");
        EXPECT_TRUE(id->scope_chain[1].param_args.size() == 1u);
      }
    }
  } else {
    EXPECT_TRUE(false);
  }

  // 3. `foreach (obj.get_2d(1)[0][j])`
  if (const auto* fe = std::get_if<sv::syntax::ForeachStmt>(&blk->stmts[2]->node);
      fe != nullptr && fe->array_expr != nullptr) {
    EXPECT_TRUE(fe->loop_vars == std::vector<std::string>{"j"});
    const auto* idx = std::get_if<sv::syntax::IndexExpr>(&fe->array_expr->node);
    EXPECT_TRUE(idx != nullptr && idx->base != nullptr && idx->index != nullptr);
    if (idx != nullptr && idx->base != nullptr && idx->index != nullptr) {
      const auto* idx_lit = std::get_if<sv::syntax::IntLiteralExpr>(&idx->index->node);
      EXPECT_TRUE(idx_lit != nullptr && idx_lit->raw == "0");
      const auto* call = std::get_if<sv::syntax::CallExpr>(&idx->base->node);
      EXPECT_TRUE(call != nullptr && call->args.size() == 1u && call->callee != nullptr);
      if (call != nullptr && call->callee != nullptr && call->args.size() == 1u) {
        const auto* arg_lit = std::get_if<sv::syntax::IntLiteralExpr>(&call->args[0]->node);
        EXPECT_TRUE(arg_lit != nullptr && arg_lit->raw == "1");
        const auto* mem = std::get_if<sv::syntax::MemberExpr>(&call->callee->node);
        EXPECT_TRUE(mem != nullptr && mem->member == "get_2d" && mem->base != nullptr);
        if (mem != nullptr && mem->base != nullptr) {
          const auto* base_id = std::get_if<sv::syntax::IdentExpr>(&mem->base->node);
          EXPECT_TRUE(base_id != nullptr && base_id->name == "obj");
        }
      }
    }
  } else {
    EXPECT_TRUE(false);
  }

  // 4. `foreach (a[i].b[j].c[k])`
  if (const auto* fe = std::get_if<sv::syntax::ForeachStmt>(&blk->stmts[3]->node);
      fe != nullptr && fe->array_expr != nullptr) {
    EXPECT_TRUE(fe->loop_vars == std::vector<std::string>{"k"});
    const auto* mem_c = std::get_if<sv::syntax::MemberExpr>(&fe->array_expr->node);
    EXPECT_TRUE(mem_c != nullptr && mem_c->member == "c" && mem_c->base != nullptr);
    if (mem_c != nullptr && mem_c->base != nullptr) {
      const auto* idx_j = std::get_if<sv::syntax::IndexExpr>(&mem_c->base->node);
      EXPECT_TRUE(idx_j != nullptr && idx_j->base != nullptr && idx_j->index != nullptr);
      if (idx_j != nullptr && idx_j->base != nullptr && idx_j->index != nullptr) {
        const auto* id_j = std::get_if<sv::syntax::IdentExpr>(&idx_j->index->node);
        EXPECT_TRUE(id_j != nullptr && id_j->name == "j");
        const auto* mem_b = std::get_if<sv::syntax::MemberExpr>(&idx_j->base->node);
        EXPECT_TRUE(mem_b != nullptr && mem_b->member == "b" && mem_b->base != nullptr);
        if (mem_b != nullptr && mem_b->base != nullptr) {
          const auto* idx_i = std::get_if<sv::syntax::IndexExpr>(&mem_b->base->node);
          EXPECT_TRUE(idx_i != nullptr && idx_i->base != nullptr && idx_i->index != nullptr);
          if (idx_i != nullptr && idx_i->base != nullptr && idx_i->index != nullptr) {
            const auto* id_i = std::get_if<sv::syntax::IdentExpr>(&idx_i->index->node);
            const auto* id_a = std::get_if<sv::syntax::IdentExpr>(&idx_i->base->node);
            EXPECT_TRUE(id_i != nullptr && id_i->name == "i");
            EXPECT_TRUE(id_a != nullptr && id_a->name == "a");
          }
        }
      }
    }
  } else {
    EXPECT_TRUE(false);
  }

  // 5. `foreach (get_mat()[row][col])`
  if (const auto* fe = std::get_if<sv::syntax::ForeachStmt>(&blk->stmts[4]->node);
      fe != nullptr && fe->array_expr != nullptr) {
    EXPECT_TRUE(fe->loop_vars == std::vector<std::string>{"col"});
    const auto* idx = std::get_if<sv::syntax::IndexExpr>(&fe->array_expr->node);
    EXPECT_TRUE(idx != nullptr && idx->base != nullptr && idx->index != nullptr);
    if (idx != nullptr && idx->base != nullptr && idx->index != nullptr) {
      const auto* id_row = std::get_if<sv::syntax::IdentExpr>(&idx->index->node);
      EXPECT_TRUE(id_row != nullptr && id_row->name == "row");
      const auto* call = std::get_if<sv::syntax::CallExpr>(&idx->base->node);
      EXPECT_TRUE(call != nullptr && call->args.empty() && call->callee != nullptr);
      if (call != nullptr && call->callee != nullptr) {
        const auto* id_fn = std::get_if<sv::syntax::IdentExpr>(&call->callee->node);
        EXPECT_TRUE(id_fn != nullptr && id_fn->name == "get_mat");
      }
    }
  } else {
    EXPECT_TRUE(false);
  }

  // 6. `foreach (obj.get_arr(x)[3:0][, j])`
  if (const auto* fe = std::get_if<sv::syntax::ForeachStmt>(&blk->stmts[5]->node);
      fe != nullptr && fe->array_expr != nullptr) {
    EXPECT_TRUE((fe->loop_vars == std::vector<std::string>{"", "j"}));
    const auto* sl = std::get_if<sv::syntax::SliceExpr>(&fe->array_expr->node);
    EXPECT_TRUE(sl != nullptr && sl->kind == sv::syntax::SliceKind::kConstRange &&
                sl->base != nullptr && sl->lhs != nullptr && sl->rhs != nullptr);
    if (sl != nullptr && sl->base != nullptr && sl->lhs != nullptr && sl->rhs != nullptr) {
      const auto* lhs_lit = std::get_if<sv::syntax::IntLiteralExpr>(&sl->lhs->node);
      const auto* rhs_lit = std::get_if<sv::syntax::IntLiteralExpr>(&sl->rhs->node);
      EXPECT_TRUE(lhs_lit != nullptr && lhs_lit->raw == "3");
      EXPECT_TRUE(rhs_lit != nullptr && rhs_lit->raw == "0");
      EXPECT_TRUE(std::holds_alternative<sv::syntax::CallExpr>(sl->base->node));
    }
  } else {
    EXPECT_TRUE(false);
  }

  // 7. `foreach (obj.get_arr(x)[base +: 4][m])`
  if (const auto* fe = std::get_if<sv::syntax::ForeachStmt>(&blk->stmts[6]->node);
      fe != nullptr && fe->array_expr != nullptr) {
    EXPECT_TRUE(fe->loop_vars == std::vector<std::string>{"m"});
    const auto* sl = std::get_if<sv::syntax::SliceExpr>(&fe->array_expr->node);
    EXPECT_TRUE(sl != nullptr && sl->kind == sv::syntax::SliceKind::kIndexedPlus &&
                sl->base != nullptr && sl->lhs != nullptr && sl->rhs != nullptr);
    if (sl != nullptr && sl->base != nullptr && sl->lhs != nullptr && sl->rhs != nullptr) {
      const auto* lhs_id = std::get_if<sv::syntax::IdentExpr>(&sl->lhs->node);
      const auto* rhs_lit = std::get_if<sv::syntax::IntLiteralExpr>(&sl->rhs->node);
      EXPECT_TRUE(lhs_id != nullptr && lhs_id->name == "base");
      EXPECT_TRUE(rhs_lit != nullptr && rhs_lit->raw == "4");
      EXPECT_TRUE(std::holds_alternative<sv::syntax::CallExpr>(sl->base->node));
    }
  } else {
    EXPECT_TRUE(false);
  }
}

void TestStandaloneMacroStringificationOutsideMacro() {
  // 1. Valid standalone `` `" ... `" `` outside macro bodies: basic text, escaped `` `\`" `` and
  //    `` `\" `` quotes, `` `` `` token pasting, nested object/function macro expansion, embedded
  //    plain and triple quotes, empty literal, trailing/single literal backslash.
  {
    const std::string src = R"sv(
`define VAL 42
`define ADD(a, b) a+b
module m_standalone_mstr;
  localparam string S0 = `"hello`";
  localparam string S1 = `"a`\`"b`";
  localparam string S2 = `"a`\"b`";
  localparam string S3 = `"pre``post`";
  localparam string S4 = `"val=`VAL fn=`ADD(1, 2)`";
  localparam string S5 = `"say "hi"`";
  localparam string S6 = `"`";
  localparam string S7 = `"path\`";
  localparam string S8 = `"end`\`"`";
  localparam string S9 = `"\`";
  localparam string S10 = `""""a `" b"""`";
endmodule
)sv";

    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    const uint32_t fid = sm.AddBuffer("standalone_mstr_ok.sv", src);
    sv::syntax::PreprocessOptions pp_opts;
    pp_opts.diagnostics = &diags;
    sv::syntax::Preprocessor pp(sm, pp_opts);
    auto pp_out = pp.PreprocessFiles({fid});
    EXPECT_TRUE(pp_out.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (!pp_out.has_value()) {
      return;
    }

    auto cu = sv::syntax::ParseTokens(*pp_out, {}, &sm, &diags);
    EXPECT_TRUE(cu.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (!cu.has_value()) {
      return;
    }

    sv::sema::ElaborateOptions eopts;
    eopts.top_module = "m_standalone_mstr";
    eopts.sources = &sm;
    eopts.diagnostics = &diags;
    auto elab = sv::sema::Elaborate(*cu, eopts);
    EXPECT_TRUE(elab.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (!elab.has_value() || elab->roots.empty()) {
      return;
    }

    const auto& top = elab->roots[0];
    auto expect_str = [&](const char* name, std::string_view expected) {
      const auto* pv = top.FindParam(name);
      EXPECT_TRUE(pv != nullptr);
      if (pv != nullptr) {
        const auto* sv_str = std::get_if<std::string>(pv);
        EXPECT_TRUE(sv_str != nullptr && *sv_str == expected);
      }
    };
    expect_str("S0", "hello");
    expect_str("S1", "a\"b");
    expect_str("S2", "a\"b");
    expect_str("S3", "prepost");
    expect_str("S4", "val=42 fn=1+2");
    expect_str("S5", "say \"hi\"");
    expect_str("S6", "");
    expect_str("S7", "path\\");
    expect_str("S8", "end\"");
    expect_str("S9", "\\");
    expect_str("S10", "\"\"\"a \" b\"\"\"");
  }

  // 2. Unterminated standalone `` `" `` reaching EOF must still diagnose `kPpDirectiveSyntax`.
  {
    const std::string bad = "module m_bad_mstr;\n  localparam string S = `\"hello `\\`\"\n";
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    const uint32_t fid = sm.AddBuffer("standalone_mstr_eof.sv", bad);
    sv::syntax::PreprocessOptions pp_opts;
    pp_opts.diagnostics = &diags;
    sv::syntax::Preprocessor pp(sm, pp_opts);
    (void)pp.PreprocessFiles({fid});
    EXPECT_TRUE(diags.HasErrors());
    EXPECT_TRUE(diags.ErrorCount() == 1u);
    if (!diags.Diagnostics().empty()) {
      const auto& d = diags.Diagnostics().front();
      EXPECT_TRUE(d.code == sv::DiagnosticCode::kPpDirectiveSyntax);
      EXPECT_TRUE(d.message.find("unterminated macro string") != std::string::npos);
      EXPECT_TRUE(d.span.line == 2u);
      EXPECT_TRUE(d.span.column == 25u);
    }
  }

  // 3. Inactive `` `ifdef `` branches with standalone `` `" ... `" `` (including unpaired plain
  //    `"`, embedded `` `endif ``, escaped `` `\`" ``, and unclosed `` `" `` in dead code) must
  //    preserve `cond_stack_` cleanly.
  {
    const std::string inactive_src = R"sv(
module m_inactive_mstr;
`ifdef OFF
  localparam string S0 = `"10" wide`";
`endif
`ifdef OFF
  localparam string S1 = `"see `endif below`";
`endif
`ifdef OFF
  localparam string S2 = `"a`\`"b`";
`endif
`ifdef OFF
  localparam string S3 = `"unclosed_in_dead_code
`endif
  localparam int ALIVE = 7;
endmodule
)sv";
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    const uint32_t fid = sm.AddBuffer("standalone_mstr_inactive.sv", inactive_src);
    sv::syntax::PreprocessOptions pp_opts;
    pp_opts.diagnostics = &diags;
    sv::syntax::Preprocessor pp(sm, pp_opts);
    auto pp_out = pp.PreprocessFiles({fid});
    EXPECT_TRUE(pp_out.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (pp_out.has_value()) {
      auto cu = sv::syntax::ParseTokens(*pp_out, {}, &sm, &diags);
      EXPECT_TRUE(cu.has_value());
      EXPECT_TRUE(!diags.HasErrors());
      if (cu.has_value()) {
        sv::sema::ElaborateOptions eopts;
        eopts.top_module = "m_inactive_mstr";
        eopts.sources = &sm;
        eopts.diagnostics = &diags;
        auto elab = sv::sema::Elaborate(*cu, eopts);
        EXPECT_TRUE(elab.has_value());
        EXPECT_TRUE(!diags.HasErrors());
        if (elab.has_value() && !elab->roots.empty()) {
          const auto* pv = elab->roots[0].FindParam("ALIVE");
          EXPECT_TRUE(pv != nullptr);
          if (pv != nullptr) {
            const auto* lv = std::get_if<sv::Logic4>(pv);
            EXPECT_TRUE(lv != nullptr && lv->ToU64() == std::optional<uint64_t>{7u});
          }
        }
      }
    }
  }

  // 4. Diagnostic classification & budget enforcement inside standalone `` `" ... `" ``:
  //    recursion, depth limit, expansion/byte limits -> `kPpMacroDepth`;
  //    wrong macro argument count -> `kPpMacroArgs`.
  auto expect_standalone_diag = [](std::string_view test_src, sv::DiagnosticCode expected_code,
                                   std::string_view expected_substr,
                                   sv::syntax::PreprocessOptions pp_opts = {}) {
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    const uint32_t fid = sm.AddBuffer("standalone_mstr_diag.sv", std::string(test_src));
    pp_opts.diagnostics = &diags;
    sv::syntax::Preprocessor pp(sm, std::move(pp_opts));
    (void)pp.PreprocessFiles({fid});
    EXPECT_TRUE(diags.HasErrors());
    bool matched = false;
    for (const auto& d : diags.Diagnostics()) {
      if (d.code == expected_code && d.message.find(expected_substr) != std::string::npos) {
        matched = true;
      }
    }
    EXPECT_TRUE(matched);
  };

  expect_standalone_diag("`define REC `REC\nlocalparam string S = `\"`REC`\";\n",
                         sv::DiagnosticCode::kPpMacroDepth, "recursive macro expansion");
  expect_standalone_diag("`define ADD(a, b) a+b\nlocalparam string S = `\"`ADD(1)`\";\n",
                         sv::DiagnosticCode::kPpMacroArgs, "expects 2 arguments, got 1");
  expect_standalone_diag("`define ADD(a, b) a+b\nlocalparam string S = `\"`ADD(1, 2, 3)`\";\n",
                         sv::DiagnosticCode::kPpMacroArgs, "expects at most 2 arguments, got 3");
  {
    sv::syntax::PreprocessOptions dopts;
    dopts.max_macro_depth = 2;
    expect_standalone_diag(
        "`define D0 ok\n`define D1 `D0\n`define D2 `D1\n`define D3 `D2\n"
        "localparam string S = `\"`D3`\";\n",
        sv::DiagnosticCode::kPpMacroDepth, "macro expansion depth exceeded", dopts);
  }
  {
    sv::syntax::PreprocessOptions bopts;
    bopts.max_expanded_bytes = 8;
    expect_standalone_diag("localparam string S = `\"0123456789abcdef`\";\n",
                           sv::DiagnosticCode::kPpMacroDepth, "exceeds 8 bytes limit", bopts);
  }
  {
    sv::syntax::PreprocessOptions eopts;
    eopts.max_macro_expansions = 4;
    expect_standalone_diag(
        "`define E0 x\n`define E1 `E0`E0\n`define E2 `E1`E1\n`define E3 `E2`E2\n"
        "localparam string S = `\"`E3`\";\n",
        sv::DiagnosticCode::kPpMacroDepth, "macro expansion limit (4) exceeded", eopts);
  }
}

void TestDelayLiteralPostfixGuard() {
  // 1. Numeric/time delay literals must NOT consume following `[`, `.`, `(`, or `'` as postfix
  //    operators (IEEE 1800-2023 §9.4.1), while identifier/scoped/member/parenthesized/`1step`
  //    delays continue to parse identically.
  {
    const std::string src = R"sv(
package pkg_dly;
  localparam int DELAY = 4;
endpackage

module m_delay_guard;
  wire #5 [7:0] w_int;
  wire #1.5 [3:0] w_real;
  wire #10ns [1:0] w_time;
  wire y0, y1, a_in, b_in;
  and #5 (y0, a_in, b_in);
  and #10ns (y1, a_in, b_in);

  typedef struct packed { int dly; } cfg_t;
  cfg_t cfg;
  localparam int DELAY = 3;
  int a[2];
  int dst, b, step;

  initial begin
    #5;
    #1.5;
    #10ns;
    #1step;
    #1 step = 1;
    dst = #5 (b + 1);
    dst = #1.5 (b + 2);
    dst = #10ns (b + 3);
    dst = #5 '0;
    #DELAY;
    #pkg_dly::DELAY;
    #cfg.dly;
    #(a[0]);
    #(1:2:3);
  end
endmodule
)sv";
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    auto unit = sv::syntax::ParseSourceString(sm, "delay_literal_guard.sv", src, {}, {}, &diags);
    EXPECT_TRUE(unit.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (unit.has_value()) {
      const sv::syntax::BlockStmt* blk = nullptr;
      for (const sv::syntax::ModuleDecl& mod : unit->modules) {
        for (const sv::syntax::ModuleItem& item : mod.items) {
          if (const auto* proc = std::get_if<sv::syntax::ProcessDecl>(&item.node);
              proc != nullptr && proc->body != nullptr) {
            blk = std::get_if<sv::syntax::BlockStmt>(&proc->body->node);
          }
        }
      }
      EXPECT_TRUE(blk != nullptr);
      if (blk != nullptr) {
        EXPECT_TRUE(blk->stmts.size() == 14u);
        if (blk->stmts.size() == 14u) {
          // [0] #5;
          const auto* d0 = std::get_if<sv::syntax::DelayStmt>(&blk->stmts[0]->node);
          EXPECT_TRUE(d0 != nullptr && d0->delay != nullptr);
          if (d0 != nullptr && d0->delay != nullptr) {
            const auto* lit = std::get_if<sv::syntax::IntLiteralExpr>(&d0->delay->node);
            EXPECT_TRUE(lit != nullptr && lit->raw == "5");
          }
          // [1] #1.5;
          const auto* d1 = std::get_if<sv::syntax::DelayStmt>(&blk->stmts[1]->node);
          EXPECT_TRUE(d1 != nullptr && d1->delay != nullptr);
          if (d1 != nullptr && d1->delay != nullptr) {
            const auto* lit = std::get_if<sv::syntax::RealLiteralExpr>(&d1->delay->node);
            EXPECT_TRUE(lit != nullptr && lit->value == 1.5);
          }
          // [2] #10ns;
          const auto* d2 = std::get_if<sv::syntax::DelayStmt>(&blk->stmts[2]->node);
          EXPECT_TRUE(d2 != nullptr && d2->delay != nullptr);
          if (d2 != nullptr && d2->delay != nullptr) {
            const auto* lit = std::get_if<sv::syntax::TimeLiteralExpr>(&d2->delay->node);
            EXPECT_TRUE(lit != nullptr && lit->raw == "10ns");
          }
          // [3] #1step;
          const auto* d3 = std::get_if<sv::syntax::DelayStmt>(&blk->stmts[3]->node);
          EXPECT_TRUE(d3 != nullptr && d3->delay != nullptr);
          if (d3 != nullptr && d3->delay != nullptr) {
            const auto* lit = std::get_if<sv::syntax::TimeLiteralExpr>(&d3->delay->node);
            EXPECT_TRUE(lit != nullptr && lit->raw == "1step");
          }
          // [4] #1 step = 1; (space before `step` must NOT merge into `1step`)
          const auto* d4 = std::get_if<sv::syntax::DelayStmt>(&blk->stmts[4]->node);
          EXPECT_TRUE(d4 != nullptr && d4->delay != nullptr && d4->body != nullptr);
          if (d4 != nullptr && d4->delay != nullptr && d4->body != nullptr) {
            const auto* lit = std::get_if<sv::syntax::IntLiteralExpr>(&d4->delay->node);
            EXPECT_TRUE(lit != nullptr && lit->raw == "1");
            EXPECT_TRUE(std::holds_alternative<sv::syntax::AssignStmt>(d4->body->node));
          }
          // [5] dst = #5 (b + 1);
          const auto* a5 = std::get_if<sv::syntax::AssignStmt>(&blk->stmts[5]->node);
          EXPECT_TRUE(a5 != nullptr && a5->intra_delay != nullptr && a5->rhs != nullptr);
          if (a5 != nullptr && a5->intra_delay != nullptr && a5->rhs != nullptr) {
            const auto* lit = std::get_if<sv::syntax::IntLiteralExpr>(&a5->intra_delay->node);
            EXPECT_TRUE(lit != nullptr && lit->raw == "5");
            EXPECT_TRUE(std::holds_alternative<sv::syntax::BinaryExpr>(a5->rhs->node));
          }
          // [6] dst = #1.5 (b + 2);
          const auto* a6 = std::get_if<sv::syntax::AssignStmt>(&blk->stmts[6]->node);
          EXPECT_TRUE(a6 != nullptr && a6->intra_delay != nullptr && a6->rhs != nullptr);
          if (a6 != nullptr && a6->intra_delay != nullptr && a6->rhs != nullptr) {
            const auto* lit = std::get_if<sv::syntax::RealLiteralExpr>(&a6->intra_delay->node);
            EXPECT_TRUE(lit != nullptr && lit->value == 1.5);
            EXPECT_TRUE(std::holds_alternative<sv::syntax::BinaryExpr>(a6->rhs->node));
          }
          // [7] dst = #10ns (b + 3);
          const auto* a7 = std::get_if<sv::syntax::AssignStmt>(&blk->stmts[7]->node);
          EXPECT_TRUE(a7 != nullptr && a7->intra_delay != nullptr && a7->rhs != nullptr);
          if (a7 != nullptr && a7->intra_delay != nullptr && a7->rhs != nullptr) {
            const auto* lit = std::get_if<sv::syntax::TimeLiteralExpr>(&a7->intra_delay->node);
            EXPECT_TRUE(lit != nullptr && lit->raw == "10ns");
            EXPECT_TRUE(std::holds_alternative<sv::syntax::BinaryExpr>(a7->rhs->node));
          }
          // [8] dst = #5 '0;
          const auto* a8 = std::get_if<sv::syntax::AssignStmt>(&blk->stmts[8]->node);
          EXPECT_TRUE(a8 != nullptr && a8->intra_delay != nullptr && a8->rhs != nullptr);
          if (a8 != nullptr && a8->intra_delay != nullptr && a8->rhs != nullptr) {
            const auto* dlit = std::get_if<sv::syntax::IntLiteralExpr>(&a8->intra_delay->node);
            const auto* rlit = std::get_if<sv::syntax::IntLiteralExpr>(&a8->rhs->node);
            EXPECT_TRUE(dlit != nullptr && dlit->raw == "5");
            EXPECT_TRUE(rlit != nullptr && rlit->raw == "'0");
          }
          // [9] #DELAY;
          const auto* d9 = std::get_if<sv::syntax::DelayStmt>(&blk->stmts[9]->node);
          EXPECT_TRUE(d9 != nullptr && d9->delay != nullptr);
          if (d9 != nullptr && d9->delay != nullptr) {
            const auto* id = std::get_if<sv::syntax::IdentExpr>(&d9->delay->node);
            EXPECT_TRUE(id != nullptr && id->name == "DELAY");
          }
          // [10] #pkg_dly::DELAY;
          const auto* d10 = std::get_if<sv::syntax::DelayStmt>(&blk->stmts[10]->node);
          EXPECT_TRUE(d10 != nullptr && d10->delay != nullptr);
          if (d10 != nullptr && d10->delay != nullptr) {
            const auto* id = std::get_if<sv::syntax::IdentExpr>(&d10->delay->node);
            EXPECT_TRUE(id != nullptr && id->package_scope == "pkg_dly" && id->name == "DELAY");
          }
          // [11] #cfg.dly;
          const auto* d11 = std::get_if<sv::syntax::DelayStmt>(&blk->stmts[11]->node);
          EXPECT_TRUE(d11 != nullptr && d11->delay != nullptr);
          if (d11 != nullptr && d11->delay != nullptr) {
            const auto* mem = std::get_if<sv::syntax::MemberExpr>(&d11->delay->node);
            EXPECT_TRUE(mem != nullptr && mem->member == "dly");
          }
          // [12] #(a[0]);
          const auto* d12 = std::get_if<sv::syntax::DelayStmt>(&blk->stmts[12]->node);
          EXPECT_TRUE(d12 != nullptr && d12->delay != nullptr);
          if (d12 != nullptr && d12->delay != nullptr) {
            EXPECT_TRUE(std::holds_alternative<sv::syntax::IndexExpr>(d12->delay->node));
          }
          // [13] #(1:2:3);
          const auto* d13 = std::get_if<sv::syntax::DelayStmt>(&blk->stmts[13]->node);
          EXPECT_TRUE(d13 != nullptr && d13->delay != nullptr);
          if (d13 != nullptr && d13->delay != nullptr) {
            const auto* lit = std::get_if<sv::syntax::IntLiteralExpr>(&d13->delay->node);
            EXPECT_TRUE(lit != nullptr && lit->raw == "2");
          }
        }
      }
    }
  }

  // 2. Malformed postfix `[` / `.` after numeric or time delay literals must NOT be silently
  //    consumed as index/member selects on the delay literal.
  auto expect_parse_error = [](std::string_view src) {
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    auto unit =
        sv::syntax::ParseSourceString(sm, "delay_postfix_err.sv", std::string(src), {}, {}, &diags);
    EXPECT_TRUE(!unit.has_value() || diags.HasErrors());
  };

  expect_parse_error("module m; initial begin #1.5 [0]; end endmodule\n");
  expect_parse_error("module m; initial begin #10ns .field; end endmodule\n");
  expect_parse_error("module m; initial begin #5 [0]; end endmodule\n");
  expect_parse_error("module m; int a; initial begin a = #1.5 [0]; end endmodule\n");
  expect_parse_error("module m; int a; initial begin a = #10ns .field; end endmodule\n");
  expect_parse_error("module m; event ev; initial begin ->> #5 [0] ev; end endmodule\n");
}

}  // namespace

int main() {
  TestLosslessTriviaRoundTrip();
  TestPreprocessParseAndElaborate();
  TestStrictElabPortAndParamDiagnostics();
  TestClassMixinTypedefDiscovery();
  TestInterfacePortStickyDirection();
  TestScopedTypedConstructorNewExpr();
  TestStructDefaultInitializers();
  TestMultidimForeachAndCrossFunctions();
  TestCastInPackedRangeAndWirePkgType();
  TestTypedAssignPatternAssignExprAndParamSva();
  TestFourStateEnumMemberValue();
  TestTier1ConformanceConstructs();
  TestNonAnsiBodyParamOverrides();
  TestTier2NegativeSemanticChecks();
  TestProtectDirectivesInterfacesTemplatesAndParamEnums();
  TestRnmNettypeInterconnectWrealAndRealMath();
  TestNegativeClassNewExprContext();
  TestRandomizationBuiltinDeclarations();
  TestConstraintSemantics();
  TestVectoredNetSelections();
  TestNegativeOopOverrideAndCtorChecks();
  TestNegativeClauses14_17_24_28_35Checks();
  TestNegativeImplicitStaticInitChecks();
  TestM1InterfaceNestedClassCrvCorners();
  TestCanonicalBodyCacheFlyweight();
  TestAggregateConstEval();
  TestConfigDefparamAndSemanticWarnings();
  TestWaitOrderAndDelayedTriggerAst();
  TestExplicitMultiTopElaboration();
  TestConstEvalAggregateAndPackedHardening();
  TestMultilineDefineParamsCompatAndStrict();
  TestColonCommentVsColonSlashLexing();
  TestSvaNestedParenPropertyKeywords();
  TestUnnamedUdpInstantiationAndProcCallGuard();
  TestStickyTypeParamResetInParamPortLists();
  TestUnqualifiedForwardTypedef();
  TestChainedScopeQualifiersInForeach();
  TestMacroStringificationWithTokenPasting();
  TestUnterminatedMacroStringDiagnostic();
  TestStandaloneMacroStringificationOutsideMacro();
  TestForeachParamClassCallsAndPostfixSlices();
  TestDelayLiteralPostfixGuard();
  if (g_failures != 0) {
    std::fprintf(stderr, "sv_syntax_sema_test: %d failure(s)\n", g_failures);
    return EXIT_FAILURE;
  }
  std::printf("sv_syntax_sema_test: ALL PASSED\n");
  return EXIT_SUCCESS;
}
