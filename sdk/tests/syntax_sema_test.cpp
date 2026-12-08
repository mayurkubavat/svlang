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
    const auto it = elab->roots[0].params.find("S");
    EXPECT_TRUE(it != elab->roots[0].params.end());
    if (it != elab->roots[0].params.end()) {
      const auto* lv = std::get_if<sv::Logic4>(&it->second);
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
    for (const auto& p : root.ports) {
      if (p.name == name) {
        EXPECT_TRUE(p.type.width == expected_w);
        if (expect_net) {
          EXPECT_TRUE(p.type.net_kind != sv::syntax::NetKind::kNone);
        }
        return;
      }
    }
    for (const auto& s : root.signals) {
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
    const auto it = root.params.find(std::string(name));
    EXPECT_TRUE(it != root.params.end());
    if (it != root.params.end()) {
      const auto* lv = std::get_if<sv::Logic4>(&it->second);
      EXPECT_TRUE(lv != nullptr && lv->ToU64() == expected);
    }
  };
  check_param("P1", 0xAA55u);
  check_param("P2", 0x1234u);
  check_param("P3", 0u);
  check_param("P4", 0xFFu);
  check_param("P5", 0xAu);
  EXPECT_TRUE(root.concurrent_asserts.size() == 11u);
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
    string multi = """line1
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
  for (const auto& s : root.signals) {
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
      EXPECT_TRUE(!ch.ports.empty() && ch.ports[0].type.width == 16u);
      const auto iu = ch.params.find("IS_U");
      const auto nu = ch.params.find("NOT_U");
      const auto sc = ch.params.find("SCALE");
      const auto unb = ch.params.find("UNB");
      EXPECT_TRUE(iu != ch.params.end() && std::get_if<sv::Logic4>(&iu->second) != nullptr &&
                  std::get<sv::Logic4>(iu->second).ToU64() == 1u);
      EXPECT_TRUE(nu != ch.params.end() && std::get_if<sv::Logic4>(&nu->second) != nullptr &&
                  std::get<sv::Logic4>(nu->second).ToU64() == 0u);
      EXPECT_TRUE(sc != ch.params.end() && std::get_if<double>(&sc->second) != nullptr &&
                  std::get<double>(sc->second) == 1.5);
      EXPECT_TRUE(unb != ch.params.end() &&
                  std::holds_alternative<sv::sema::UnboundedConst>(unb->second));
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
        const auto wit = ch.params.find("W");
        EXPECT_TRUE(wit != ch.params.end());
        if (wit != ch.params.end()) {
          const auto* lv = std::get_if<sv::Logic4>(&wit->second);
          if (ch.inst_name == "u_named") {
            EXPECT_TRUE(lv != nullptr && lv->ToU64() == 16u);
            EXPECT_TRUE(!ch.ports.empty() && ch.ports[0].type.width == 16u);
          } else if (ch.inst_name == "u_pos") {
            EXPECT_TRUE(lv != nullptr && lv->ToU64() == 24u);
            EXPECT_TRUE(!ch.ports.empty() && ch.ports[0].type.width == 24u);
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
      const auto wit = elab->roots[0].params.find("W");
      EXPECT_TRUE(wit != elab->roots[0].params.end());
      if (wit != elab->roots[0].params.end()) {
        const auto* lv = std::get_if<sv::Logic4>(&wit->second);
        EXPECT_TRUE(lv != nullptr && lv->ToU64() == 32u);
      }
      EXPECT_TRUE(!elab->roots[0].ports.empty() && elab->roots[0].ports[0].type.width == 32u);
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
          const auto it = root.params.find(std::string(pname));
          EXPECT_TRUE(it != root.params.end());
          if (it == root.params.end()) {
            return -1;
          }
          const auto* lv = std::get_if<sv::Logic4>(&it->second);
          EXPECT_TRUE(lv != nullptr);
          return (lv != nullptr) ? static_cast<int64_t>(lv->ToU64().value_or(0)) : -1;
        };
        EXPECT_TRUE(param_i64("V_B0") == int64_t{0});
        EXPECT_TRUE(param_i64("V_B2") == int64_t{2});
        EXPECT_TRUE(param_i64("V_H1") == int64_t{8});
        EXPECT_TRUE(param_i64("V_H3") == int64_t{10});

        const sv::sema::ElaboratedSignal* hi_pipe = nullptr;
        for (const auto& s : root.signals) {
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

  nettype EEstruct EEnet with EEsum;
  nettype real wreal_sum with ee_pkg::EEsum;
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
  for (const auto& p : top.ports) {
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
  for (const auto& s : top.signals) {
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
    const auto it = top.params.find(nm);
    EXPECT_TRUE(it != top.params.end());
    if (it == top.params.end())
      return -999.0;
    const auto* dv = std::get_if<double>(&it->second);
    EXPECT_TRUE(dv != nullptr);
    return dv != nullptr ? *dv : -999.0;
  };
  EXPECT_TRUE(std::abs(get_real("PI_HALF") - 1.5707963267948966) < 1e-9);
  EXPECT_TRUE(std::abs(get_real("SQ2") - 1.4142135623730951) < 1e-9);
  EXPECT_TRUE(std::abs(get_real("POW_R") - 11.313708498984761) < 1e-9);
  EXPECT_TRUE(std::abs(get_real("RBACK") - 1.5) < 1e-12);
  EXPECT_TRUE(std::abs(get_real("SRBACK") - 2.25) < 1e-6);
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
  if (g_failures != 0) {
    std::fprintf(stderr, "sv_syntax_sema_test: %d failure(s)\n", g_failures);
    return EXIT_FAILURE;
  }
  std::printf("sv_syntax_sema_test: ALL PASSED\n");
  return EXIT_SUCCESS;
}
