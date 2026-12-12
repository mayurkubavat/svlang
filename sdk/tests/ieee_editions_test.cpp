// =============================================================================
// tests/ieee_editions_test.cpp — IEEE 1800-2005 through IEEE 1800-2023
//                                Frontend, EditionPolicy & Sema Conformance
// =============================================================================

#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include "sv/base/diagnostic.hpp"
#include "sv/sema/design_index.hpp"
#include "sv/sema/elab.hpp"
#include "sv/sema/type_resolver.hpp"
#include "sv/syntax/edition.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/preprocessor.hpp"
#include "sv/syntax/source.hpp"

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
  if (!cond) {
    std::cerr << "FAIL [ieee_editions_test.cpp:" << line << "]: " << expr << '\n';
    ++g_failures;
  }
}

#define EXPECT_TRUE(x) Check(static_cast<bool>(x), #x, __LINE__)
#define EXPECT_FALSE(x) Check(!static_cast<bool>(x), "!" #x, __LINE__)
#define EXPECT_EQ(a, b) Check((a) == (b), #a " == " #b, __LINE__)

using sv::DiagnosticBag;
using sv::DiagnosticCode;
using sv::DiagnosticSeverity;
using sv::Logic4;
using sv::sema::CallBinding;
using sv::sema::DesignIndex;
using sv::sema::Elaborate;
using sv::sema::ElaboratedDesign;
using sv::sema::ElaborateOptions;
using sv::sema::ScopeContext;
using sv::sema::ScopedSymbolResult;
using sv::sema::TypeResolver;
using sv::syntax::CompilationUnit;
using sv::syntax::EditionPolicy;
using sv::syntax::FeatureFlags;
using sv::syntax::IsKeywordInEdition;
using sv::syntax::LrmEdition;
using sv::syntax::LrmFeature;
using sv::syntax::ParseSourceString;
using sv::syntax::PreprocessOptions;
using sv::syntax::SourceManager;

bool HasDiagCode(const DiagnosticBag& bag, DiagnosticCode code) {
  for (const sv::Diagnostic& d : bag.Diagnostics()) {
    if (d.code == code) {
      return true;
    }
  }
  return false;
}

bool HasDiagCodeWithSeverity(const DiagnosticBag& bag, DiagnosticCode code,
                             DiagnosticSeverity sev) {
  for (const sv::Diagnostic& d : bag.Diagnostics()) {
    if (d.code == code && d.severity == sev) {
      return true;
    }
  }
  return false;
}

std::optional<int64_t> GetParamI64(const sv::sema::ElaboratedInstance& inst,
                                   const std::string& name) {
  const auto it = inst.params.find(name);
  if (it == inst.params.end()) {
    return std::nullopt;
  }
  const auto* lv = std::get_if<Logic4>(&it->second);
  if (lv == nullptr) {
    return std::nullopt;
  }
  const auto u = lv->Resize(64, lv->IsSigned()).ToU64();
  if (!u.has_value()) {
    return std::nullopt;
  }
  return static_cast<int64_t>(*u);
}

std::optional<std::string> GetParamStr(const sv::sema::ElaboratedInstance& inst,
                                       const std::string& name) {
  const auto it = inst.params.find(name);
  if (it == inst.params.end()) {
    return std::nullopt;
  }
  const auto* s = std::get_if<std::string>(&it->second);
  if (s == nullptr) {
    return std::nullopt;
  }
  return *s;
}

sv::Result<CompilationUnit> ParseSv(SourceManager& sm, const std::string& src,
                                    LrmEdition ed = LrmEdition::kSv2023,
                                    EditionPolicy policy = EditionPolicy::All(),
                                    DiagnosticBag* diags = nullptr) {
  FeatureFlags flags;
  flags.enable_crv = true;
  flags.enable_coverage = true;
  flags.edition = ed;
  flags.edition_policy = policy;
  PreprocessOptions pp_opts;
  pp_opts.edition_policy = policy;
  pp_opts.edition_policy.default_edition = ed;
  return ParseSourceString(sm, "test.sv", src, pp_opts, flags, diags);
}

// =============================================================================
// 1. EditionPolicy: Disabling Older Standards, `begin_keywords` E3017, &
//    Per-Edition Keyword Demotion (1800-2005 / 2009 / 2012 / 2023)
// =============================================================================

void TestEditionPolicyDisableOlderStandards() {
  // Policy construction & retirement controls.
  const EditionPolicy min2012 = EditionPolicy::MinEdition(LrmEdition::kSv2012);
  EXPECT_FALSE(min2012.IsEditionEnabled(LrmEdition::kSv2005));
  EXPECT_FALSE(min2012.IsEditionEnabled(LrmEdition::kSv2009));
  EXPECT_TRUE(min2012.IsEditionEnabled(LrmEdition::kSv2012));
  EXPECT_TRUE(min2012.IsEditionEnabled(LrmEdition::kSv2017));
  EXPECT_TRUE(min2012.IsEditionEnabled(LrmEdition::kSv2023));

  const EditionPolicy only2023 = EditionPolicy::Sv2023Only();
  EXPECT_FALSE(only2023.IsEditionEnabled(LrmEdition::kSv2005));
  EXPECT_FALSE(only2023.IsEditionEnabled(LrmEdition::kSv2009));
  EXPECT_FALSE(only2023.IsEditionEnabled(LrmEdition::kSv2012));
  EXPECT_FALSE(only2023.IsEditionEnabled(LrmEdition::kSv2017));
  EXPECT_TRUE(only2023.IsEditionEnabled(LrmEdition::kSv2023));

  EditionPolicy no2005 = EditionPolicy::All();
  no2005.Disable(LrmEdition::kSv2005);
  EXPECT_FALSE(no2005.IsEditionEnabled(LrmEdition::kSv2005));
  EXPECT_EQ(no2005.IsEditionEnabled(LrmEdition::kSv2009),
            EditionPolicy::CompileTimeMinEdition() <= LrmEdition::kSv2009);

  // Direct parse under disabled edition must fail with E3017.
  {
    SourceManager sm;
    DiagnosticBag diags;
    const auto res = ParseSv(sm, "module m; endmodule\n", LrmEdition::kSv2005, min2012, &diags);
    EXPECT_FALSE(res.has_value());
    EXPECT_TRUE(HasDiagCode(diags, DiagnosticCode::kElabDisabledEdition));
  }

  // `begin_keywords "1800-2005"` rejected with E3017 under MinEdition(kSv2012) & Sv2023Only.
  {
    SourceManager sm;
    DiagnosticBag diags;
    const std::string src =
        "`begin_keywords \"1800-2005\"\n"
        "module legacy_m; wire logic a; endmodule\n"
        "`end_keywords\n";
    const auto res = ParseSv(sm, src, LrmEdition::kSv2023, min2012, &diags);
    EXPECT_FALSE(res.has_value());
    EXPECT_TRUE(HasDiagCode(diags, DiagnosticCode::kElabDisabledEdition));
  }
  {
    SourceManager sm;
    DiagnosticBag diags;
    const std::string src =
        "`begin_keywords \"1800-2012\"\n"
        "module m12; endmodule\n"
        "`end_keywords\n";
    const auto res = ParseSv(sm, src, LrmEdition::kSv2023, only2023, &diags);
    EXPECT_FALSE(res.has_value());
    EXPECT_TRUE(HasDiagCode(diags, DiagnosticCode::kElabDisabledEdition));
  }

  // DisableFeature(kSv2005Defparam) surgically rejects defparam even in SV 2023.
  {
    EditionPolicy no_defparam = EditionPolicy::All();
    no_defparam.DisableFeature(LrmFeature::kSv2005Defparam);
    const std::string defparam_src =
        "module sub #(parameter int W = 4) (); endmodule\n"
        "module top;\n"
        "  sub u0();\n"
        "  defparam u0.W = 8;\n"
        "endmodule\n";
    SourceManager sm_ok;
    EXPECT_TRUE(
        ParseSv(sm_ok, defparam_src, LrmEdition::kSv2023, EditionPolicy::All()).has_value());
    SourceManager sm_rej;
    EXPECT_FALSE(ParseSv(sm_rej, defparam_src, LrmEdition::kSv2023, no_defparam).has_value());
  }

  // Per-edition keyword table & lexer demotion: 1800-2005 vs 2009 vs 2012 vs 2023.
  EXPECT_FALSE(IsKeywordInEdition(LrmEdition::kSv2005, "unique0"));
  EXPECT_FALSE(IsKeywordInEdition(LrmEdition::kSv2005, "checker"));
  EXPECT_FALSE(IsKeywordInEdition(LrmEdition::kSv2005, "implements"));
  EXPECT_TRUE(IsKeywordInEdition(LrmEdition::kSv2009, "unique0"));
  EXPECT_TRUE(IsKeywordInEdition(LrmEdition::kSv2009, "checker"));
  EXPECT_FALSE(IsKeywordInEdition(LrmEdition::kSv2009, "implements"));
  EXPECT_FALSE(IsKeywordInEdition(LrmEdition::kSv2009, "nettype"));
  EXPECT_TRUE(IsKeywordInEdition(LrmEdition::kSv2012, "implements"));
  EXPECT_TRUE(IsKeywordInEdition(LrmEdition::kSv2012, "nettype"));
  EXPECT_TRUE(IsKeywordInEdition(LrmEdition::kSv2023, "soft"));

  // Under `begin_keywords "1800-2005"`, `unique0` is demoted to a regular identifier when 2005
  // is enabled at compile time, or rejected with E3017 when retired via SV_MIN_IEEE_EDITION.
  {
    SourceManager sm;
    DiagnosticBag diags;
    const std::string src =
        "`begin_keywords \"1800-2005\"\n"
        "module m2005(input logic unique0, output logic y);\n"
        "  assign y = unique0;\n"
        "endmodule\n"
        "`end_keywords\n";
    const auto cu = ParseSv(sm, src, LrmEdition::kSv2005, EditionPolicy::All(), &diags);
    if constexpr (EditionPolicy::CompileTimeMinEdition() <= LrmEdition::kSv2005) {
      EXPECT_TRUE(cu.has_value());
      if (cu.has_value()) {
        EXPECT_EQ(cu->modules.size(), 1u);
        EXPECT_EQ(cu->modules[0].ports[0].name, "unique0");
      }
    } else {
      EXPECT_FALSE(cu.has_value());
      EXPECT_TRUE(HasDiagCode(diags, DiagnosticCode::kElabDisabledEdition));
    }
  }
}

// =============================================================================
// 2. IEEE 1800-2005: Net `alias` (§10.11) & `extern module/interface/program`
// =============================================================================

void TestSv2005NetAliasAndExternDesignElem() {
  const std::string src = R"sv(
extern module sub_elem #(parameter int W = 8) (
  input  logic [W-1:0] a,
  output logic [W-1:0] y
);
extern interface bus_proto;
extern program tb_proto;

module sub_elem #(parameter int W = 8) (
  input  logic [W-1:0] a,
  output logic [W-1:0] y
);
  assign y = a;
endmodule

module top;
  wire [7:0] w0, w1, w2;
  wire [7:0] out_y;
  alias w0 = w1 = w2;
  generate
    if (1) begin : g_alias
      wire [7:0] ga, gb;
      alias ga = gb;
    end
  endgenerate
  sub_elem #(.W(8)) u_sub (.a(w0), .y(out_y));
endmodule
)sv";

  SourceManager sm;
  const LrmEdition target_ed = EditionPolicy::CompileTimeMinEdition() <= LrmEdition::kSv2005
                                   ? LrmEdition::kSv2005
                                   : LrmEdition::kSv2023;
  const auto cu = ParseSv(sm, src, target_ed);
  EXPECT_TRUE(cu.has_value());
  if (!cu.has_value()) {
    return;
  }
  size_t extern_count = 0;
  for (const auto& m : cu->modules) {
    if (m.is_extern) {
      ++extern_count;
    }
  }
  EXPECT_EQ(extern_count, 3u);

  const auto design = Elaborate(*cu);
  EXPECT_TRUE(design.has_value());
  if (design.has_value()) {
    EXPECT_EQ(design->roots.size(), 1u);
    EXPECT_EQ(design->roots[0].module_name, "top");
    EXPECT_EQ(design->roots[0].aliases.size(), 2u);
    EXPECT_EQ(design->roots[0].aliases[0]->nets.size(), 3u);
    EXPECT_EQ(design->roots[0].children.size(), 1u);
  }

  // Surgical feature disabling rejects net alias & extern design elements.
  {
    EditionPolicy no_alias = EditionPolicy::All();
    no_alias.DisableFeature(LrmFeature::kSv2005NetAlias);
    SourceManager sm2;
    EXPECT_FALSE(
        ParseSv(sm2, "module m; wire a, b; alias a = b; endmodule\n", LrmEdition::kSv2023, no_alias)
            .has_value());
  }
  {
    EditionPolicy no_ext = EditionPolicy::All();
    no_ext.DisableFeature(LrmFeature::kSv2005ExternDesignElem);
    SourceManager sm3;
    EXPECT_FALSE(ParseSv(sm3, "extern module m (input logic a);\n", LrmEdition::kSv2023, no_ext)
                     .has_value());
  }
}

// =============================================================================
// 3. IEEE 1800-2005: `local` / `protected` Class Member Access (§8.18, E3020)
// =============================================================================

void TestSv2005AccessControlLocalProtected() {
  // Positive: self access to `local` (including out-of-body method) & subclass access to
  // `protected`.
  {
    const std::string ok_src = R"sv(
package acc_ok_pkg;
  class Base;
    local int priv_val;
    protected int prot_val;
    int pub_val;

    local function int priv_fn();
      return priv_val;
    endfunction

    protected function int prot_fn();
      return prot_val;
    endfunction

    extern function int read_priv();
  endclass

  function int Base::read_priv();
    return this.priv_val + priv_fn();
  endfunction

  class Derived extends Base;
    function int read_prot();
      return this.prot_val + this.prot_fn() + pub_val;
    endfunction
  endclass
endpackage

module top;
  import acc_ok_pkg::*;
  initial begin
    Derived d;
    int x;
    d = new();
    x = d.pub_val + d.read_priv() + d.read_prot();
  end
endmodule
)sv";
    SourceManager sm;
    const auto cu = ParseSv(sm, ok_src);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      DiagnosticBag diags;
      const auto design = Elaborate(*cu, ElaborateOptions{.diagnostics = &diags});
      EXPECT_TRUE(design.has_value());
      EXPECT_FALSE(HasDiagCode(diags, DiagnosticCode::kElabAccessViolation));
    }
  }

  // Negative 1: external access to `local` property emits E3020.
  {
    const std::string bad_local = R"sv(
package acc_bad1;
  class Vault;
    local int secret;
  endclass
endpackage
module top;
  import acc_bad1::*;
  initial begin
    Vault v;
    int leak;
    v = new();
    leak = v.secret;
  end
endmodule
)sv";
    SourceManager sm;
    const auto cu = ParseSv(sm, bad_local);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      DiagnosticBag diags;
      const auto design = Elaborate(*cu, ElaborateOptions{.diagnostics = &diags});
      EXPECT_FALSE(design.has_value());
      EXPECT_TRUE(HasDiagCode(diags, DiagnosticCode::kElabAccessViolation));
    }
  }

  // Negative 2: subclass access to base `local` method emits E3020.
  {
    const std::string bad_sub_local = R"sv(
package acc_bad2;
  class Base;
    local function int hidden();
      return 1;
    endfunction
  endclass
  class Sub extends Base;
    function int poke();
      return this.hidden();
    endfunction
  endclass
endpackage
module top; endmodule
)sv";
    SourceManager sm;
    const auto cu = ParseSv(sm, bad_sub_local);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      DiagnosticBag diags;
      const auto design = Elaborate(*cu, ElaborateOptions{.diagnostics = &diags});
      EXPECT_FALSE(design.has_value());
      EXPECT_TRUE(HasDiagCode(diags, DiagnosticCode::kElabAccessViolation));
    }
  }

  // Negative 3: unrelated class access to `protected` property emits E3020.
  {
    const std::string bad_prot = R"sv(
package acc_bad3;
  class Owner;
    protected int guard_val;
  endclass
  class Outsider;
    function int steal(Owner o);
      return o.guard_val;
    endfunction
  endclass
endpackage
module top; endmodule
)sv";
    SourceManager sm;
    const auto cu = ParseSv(sm, bad_prot);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      DiagnosticBag diags;
      const auto design = Elaborate(*cu, ElaborateOptions{.diagnostics = &diags});
      EXPECT_FALSE(design.has_value());
      EXPECT_TRUE(HasDiagCode(diags, DiagnosticCode::kElabAccessViolation));
    }
  }
}

// =============================================================================
// 4. IEEE 1800-2005: `` `default_nettype none `` (E3018) & Built-in `std` Package
// =============================================================================

void TestSv2005DefaultNettypeNoneAndStdPackage() {
  // Positive: `default_nettype none` with explicit nets + built-in `std` package symbols.
  {
    const std::string ok_src = R"sv(
`default_nettype none
module leaf(input wire a, output wire y);
  assign y = a;
endmodule

module top(input wire in_a, output wire out_y);
  import std::*;
  wire mid;
  leaf u0(.a(in_a), .y(mid));
  assign out_y = mid;

  initial begin
    std::process p;
    std::semaphore sem;
    std::mailbox #(int) mb;
    int ok;
    int rval;
    p = std::process::self();
    sem = new(1);
    mb = new();
    ok = std::randomize(rval);
  end
endmodule
)sv";
    SourceManager sm;
    const auto cu = ParseSv(sm, ok_src);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      EXPECT_EQ(cu->default_nettype, "none");
      DiagnosticBag diags;
      const auto design = Elaborate(*cu, ElaborateOptions{.diagnostics = &diags});
      EXPECT_TRUE(design.has_value());
      EXPECT_FALSE(HasDiagCode(diags, DiagnosticCode::kElabDefaultNettypeNone));

      // Verify `std` package symbols in DesignIndex & CallResolver.
      const DesignIndex idx = DesignIndex::Build(*cu);
      const TypeResolver resolver(idx);
      EXPECT_TRUE(idx.FindPackage("std") != nullptr);
      EXPECT_TRUE(idx.LookupScopedSymbol("std", "process").kind ==
                  ScopedSymbolResult::Kind::kClass);
      EXPECT_TRUE(idx.LookupScopedSymbol("std", "semaphore").kind ==
                  ScopedSymbolResult::Kind::kClass);
      EXPECT_TRUE(idx.LookupScopedSymbol("std", "mailbox").kind ==
                  ScopedSymbolResult::Kind::kClass);
      EXPECT_TRUE(idx.LookupScopedSymbol("std", "randomize").kind ==
                  ScopedSymbolResult::Kind::kSubprogram);

      // Verify `std::randomize(rval)` and `std::process::self()` bind cleanly.
      const auto* top_mod = idx.FindModule("top");
      EXPECT_TRUE(top_mod != nullptr);
      const ScopeContext mctx = resolver.MakeModuleScope(top_mod->id);
      bool bound_std_rand = false;
      bool bound_proc_self = false;
      for (const auto& item : cu->modules[1].items) {
        if (const auto* proc = std::get_if<sv::syntax::ProcessDecl>(&item.node);
            proc != nullptr && proc->body != nullptr) {
          if (const auto* blk = std::get_if<sv::syntax::BlockStmt>(&proc->body->node);
              blk != nullptr) {
            for (const auto& st : blk->stmts) {
              if (const auto* as = std::get_if<sv::syntax::AssignStmt>(&st->node);
                  as != nullptr && as->rhs != nullptr) {
                if (const auto* call = std::get_if<sv::syntax::CallExpr>(&as->rhs->node);
                    call != nullptr) {
                  const CallBinding cb = resolver.BindCall(*call, mctx);
                  if (cb.formatted_callee == "std::randomize" && cb.is_bound) {
                    bound_std_rand = (cb.return_type_name == "int");
                  }
                  if (cb.formatted_callee == "std::process::self" && cb.is_bound) {
                    bound_proc_self = (cb.return_type_name == "process");
                  }
                }
              }
            }
          }
        }
      }
      EXPECT_TRUE(bound_std_rand);
      EXPECT_TRUE(bound_proc_self);
    }
  }

  // Negative 1: undeclared continuous assign LHS under `default_nettype none` -> E3018.
  {
    const std::string bad_assign = R"sv(
`default_nettype none
module top(input wire a);
  assign undeclared_net = a;
endmodule
)sv";
    SourceManager sm;
    const auto cu = ParseSv(sm, bad_assign);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      DiagnosticBag diags;
      const auto design = Elaborate(*cu, ElaborateOptions{.diagnostics = &diags});
      EXPECT_FALSE(design.has_value());
      EXPECT_TRUE(HasDiagCode(diags, DiagnosticCode::kElabDefaultNettypeNone));
    }
  }

  // Negative 2: undeclared wire in port connection under `default_nettype none` -> E3018.
  {
    const std::string bad_port = R"sv(
`default_nettype none
module leaf(input wire a, output wire y);
  assign y = a;
endmodule
module top(input wire in_a);
  leaf u0(.a(in_a), .y(implicit_wire_out));
endmodule
)sv";
    SourceManager sm;
    const auto cu = ParseSv(sm, bad_port);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      DiagnosticBag diags;
      const auto design = Elaborate(*cu, ElaborateOptions{.diagnostics = &diags});
      EXPECT_FALSE(design.has_value());
      EXPECT_TRUE(HasDiagCode(diags, DiagnosticCode::kElabDefaultNettypeNone));
    }
  }
}

// =============================================================================
// 5. IEEE 1800-2009: `package export`, `let`, `unique0`, `default disable iff`,
//    `$inferred_clock`/`$inferred_disable`, & SVA Formal Args
// =============================================================================

void TestSv2009PackageExportLetUnique0AndSvaFormals() {
  const std::string src = R"sv(
package p_base;
  localparam int BASE_W = 12;
  typedef logic [BASE_W-1:0] word_t;
  function automatic int twice(int v);
    return v * 2;
  endfunction
endpackage

package p_reexp;
  import p_base::*;
  export p_base::BASE_W;
  export p_base::word_t;
  export p_base::twice;
endpackage

package p_star;
  import p_base::*;
  export *::*;
endpackage

module top(input logic clk, input logic rst, input logic req, input logic ack, output logic y);
  import p_reexp::*;
  localparam int W_CHECK = BASE_W;
  localparam int TW_CHECK = twice(5);
  word_t bus_data;

  let add1(x) = x + 1;
  default disable iff (rst);

  sequence s_handshake(local input logic a, event ev = posedge clk, untyped b = ack);
    @(ev) a ##1 b;
  endsequence

  property p_check(sequence s_in, property p_in = req, logic clk_arg = $inferred_clock,
                   logic dis_arg = $inferred_disable);
    @(posedge clk_arg) disable iff (dis_arg) s_in |-> p_in;
  endproperty

  always_comb begin
    unique0 if (req) y = 1'b1;
    else if (ack) y = 1'b0;
    else y = 1'b0;
  end
endmodule
)sv";

  SourceManager sm;
  const LrmEdition target_ed = EditionPolicy::CompileTimeMinEdition() <= LrmEdition::kSv2009
                                   ? LrmEdition::kSv2009
                                   : LrmEdition::kSv2023;
  const auto cu = ParseSv(sm, src, target_ed);
  EXPECT_TRUE(cu.has_value());
  if (cu.has_value()) {
    const auto design = Elaborate(*cu);
    EXPECT_TRUE(design.has_value());
    if (design.has_value()) {
      EXPECT_EQ(GetParamI64(design->roots[0], "W_CHECK"), std::optional<int64_t>(12));
      EXPECT_EQ(GetParamI64(design->roots[0], "TW_CHECK"), std::optional<int64_t>(10));
      EXPECT_TRUE(design->roots[0].default_disable_iff != nullptr);
    }

    // Verify DesignIndex re-export resolution for both explicit and wildcard `export *::*;`.
    const DesignIndex idx = DesignIndex::Build(*cu);
    EXPECT_EQ(idx.LookupScopedSymbol("p_reexp", "word_t").kind, ScopedSymbolResult::Kind::kTypedef);
    EXPECT_EQ(idx.LookupScopedSymbol("p_reexp", "BASE_W").kind, ScopedSymbolResult::Kind::kParam);
    EXPECT_EQ(idx.LookupScopedSymbol("p_star", "word_t").kind, ScopedSymbolResult::Kind::kTypedef);
    EXPECT_EQ(idx.LookupScopedSymbol("p_star", "twice").kind,
              ScopedSymbolResult::Kind::kSubprogram);

    // Verify `$inferred_clock` / `$inferred_disable` in CallResolver return 1-bit `logic`.
    const TypeResolver resolver(idx);
    sv::syntax::CallExpr ic_call;
    ic_call.callee = std::make_unique<sv::syntax::Expr>(
        sv::syntax::Expr{.node = sv::syntax::IdentExpr{.name = "$inferred_clock"}});
    const CallBinding ic_cb = resolver.BindCall(ic_call, ScopeContext{});
    EXPECT_TRUE(ic_cb.is_bound);
    EXPECT_EQ(ic_cb.return_type_name, "logic");
    EXPECT_EQ(ic_cb.return_type.width, 1u);

    sv::syntax::CallExpr id_call;
    id_call.callee = std::make_unique<sv::syntax::Expr>(
        sv::syntax::Expr{.node = sv::syntax::IdentExpr{.name = "$inferred_disable"}});
    const CallBinding id_cb = resolver.BindCall(id_call, ScopeContext{});
    EXPECT_TRUE(id_cb.is_bound);
    EXPECT_EQ(id_cb.return_type_name, "logic");
    EXPECT_EQ(id_cb.return_type.width, 1u);
  }

  // Negative: 2009 features rejected under IEEE 1800-2005 edition.
  {
    SourceManager s1;
    EXPECT_FALSE(ParseSv(s1, "package p1; endpackage package p2; export p1::*; endpackage\n",
                         LrmEdition::kSv2005)
                     .has_value());
    SourceManager s2;
    EXPECT_FALSE(
        ParseSv(s2, "module m; let f(x) = x + 1; endmodule\n", LrmEdition::kSv2005).has_value());
    SourceManager s3;
    EXPECT_FALSE(ParseSv(s3, "module m(input logic rst); default disable iff (rst); endmodule\n",
                         LrmEdition::kSv2005)
                     .has_value());
    SourceManager s4;
    EXPECT_FALSE(ParseSv(s4, "module m; logic c; initial c = $inferred_clock; endmodule\n",
                         LrmEdition::kSv2005)
                     .has_value());
  }
}

// =============================================================================
// 6. IEEE 1800-2012: `interface class` Conformance (E3019) & `nettype`
// =============================================================================

void TestSv2012InterfaceClassConformanceAndNettype() {
  // Positive: valid interface class hierarchy + concrete implementation + `nettype`/`interconnect`.
  {
    const std::string ok_src = R"sv(
package ic_ok_pkg;
  interface class IRoot;
    typedef int tag_t;
    pure virtual function void reset_it();
  endclass

  interface class IExt extends IRoot;
    pure virtual function tag_t get_tag();
  endclass

  class Concrete implements IExt;
    virtual function void reset_it();
    endfunction
    virtual function int get_tag();
      return 7;
    endfunction
  endclass
endpackage

module top;
  nettype real real_nt;
  real_nt rnet;
  interconnect ic_wire;
endmodule
)sv";
    SourceManager sm;
    const auto cu = ParseSv(sm, ok_src, LrmEdition::kSv2012);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      DiagnosticBag diags;
      const auto design = Elaborate(*cu, ElaborateOptions{.diagnostics = &diags});
      EXPECT_TRUE(design.has_value());
      EXPECT_FALSE(HasDiagCode(diags, DiagnosticCode::kElabInterfaceClassConformance));
    }
  }

  // Negative (a1): `interface class` containing a data property -> E3019.
  {
    const std::string bad_prop = R"sv(
interface class IBadProp;
  int illegal_data;
  pure virtual function void f();
endclass
module top; endmodule
)sv";
    SourceManager sm;
    const auto cu = ParseSv(sm, bad_prop, LrmEdition::kSv2012);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      DiagnosticBag diags;
      const auto design = Elaborate(*cu, ElaborateOptions{.diagnostics = &diags});
      EXPECT_FALSE(design.has_value());
      EXPECT_TRUE(HasDiagCode(diags, DiagnosticCode::kElabInterfaceClassConformance));
    }
  }

  // Negative (a2): `interface class` containing non-pure method -> E3019.
  {
    const std::string bad_method = R"sv(
interface class IBadMethod;
  virtual function void not_pure();
  endfunction
endclass
module top; endmodule
)sv";
    SourceManager sm;
    const auto cu = ParseSv(sm, bad_method, LrmEdition::kSv2012);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      DiagnosticBag diags;
      const auto design = Elaborate(*cu, ElaborateOptions{.diagnostics = &diags});
      EXPECT_FALSE(design.has_value());
      EXPECT_TRUE(HasDiagCode(diags, DiagnosticCode::kElabInterfaceClassConformance));
    }
  }

  // Negative (b): non-abstract class missing transitive pure virtual method -> E3019.
  {
    const std::string missing_impl = R"sv(
interface class IA;
  pure virtual function void must_impl_a();
endclass
interface class IB extends IA;
  pure virtual function void must_impl_b();
endclass
class Incomplete implements IB;
  virtual function void must_impl_b();
  endfunction
endclass
module top; endmodule
)sv";
    SourceManager sm;
    const auto cu = ParseSv(sm, missing_impl, LrmEdition::kSv2012);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      DiagnosticBag diags;
      const auto design = Elaborate(*cu, ElaborateOptions{.diagnostics = &diags});
      EXPECT_FALSE(design.has_value());
      EXPECT_TRUE(HasDiagCode(diags, DiagnosticCode::kElabInterfaceClassConformance));
    }
  }

  // Negative (c1): concrete class cannot `extends` an `interface class` -> E3019.
  {
    const std::string bad_ext = R"sv(
interface class IIface;
  pure virtual function void f();
endclass
class BadExt extends IIface;
  virtual function void f();
  endfunction
endclass
module top; endmodule
)sv";
    SourceManager sm;
    const auto cu = ParseSv(sm, bad_ext, LrmEdition::kSv2012);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      DiagnosticBag diags;
      const auto design = Elaborate(*cu, ElaborateOptions{.diagnostics = &diags});
      EXPECT_FALSE(design.has_value());
      EXPECT_TRUE(HasDiagCode(diags, DiagnosticCode::kElabInterfaceClassConformance));
    }
  }

  // Negative (c2): `interface class` cannot `implements` -> E3019.
  {
    const std::string bad_ic_impl = R"sv(
interface class IBase;
  pure virtual function void f();
endclass
interface class IBad implements IBase;
  pure virtual function void g();
endclass
module top; endmodule
)sv";
    SourceManager sm;
    const auto cu = ParseSv(sm, bad_ic_impl, LrmEdition::kSv2012);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      DiagnosticBag diags;
      const auto design = Elaborate(*cu, ElaborateOptions{.diagnostics = &diags});
      EXPECT_FALSE(design.has_value());
      EXPECT_TRUE(HasDiagCode(diags, DiagnosticCode::kElabInterfaceClassConformance));
    }
  }

  // 2009-edition rejection for 2012 constructs (`interface class`, `nettype`, `interconnect`).
  {
    SourceManager s1;
    EXPECT_FALSE(ParseSv(s1, "interface class I; pure virtual function void f(); endclass\n",
                         LrmEdition::kSv2009)
                     .has_value());
    SourceManager s2;
    EXPECT_FALSE(
        ParseSv(s2, "module m; nettype real rn; endmodule\n", LrmEdition::kSv2009).has_value());
    SourceManager s3;
    EXPECT_FALSE(
        ParseSv(s3, "module m; interconnect w; endmodule\n", LrmEdition::kSv2009).has_value());
  }
}

// =============================================================================
// 7. IEEE 1800-2017: Deferred Assertions (`#0`, `final`) & Static Casts
// =============================================================================

void TestSv2017DeferredAssertionsAndCasts() {
  const std::string src = R"sv(
module top(input logic [7:0] a, output logic [7:0] y);
  localparam int C1 = int'(8'hFF);
  localparam logic [3:0] C2 = 4'(8'hAB);
  localparam int C3 = signed'(4'b1111);

  assert final (a == a);
  assume #0 (a == a);
  cover final (a != 8'h00);

  always_comb begin
    y = logic [7:0]'(a);
    assert #0 (y == a);
    assert final (y == a);
  end
endmodule
)sv";

  SourceManager sm;
  const auto cu = ParseSv(sm, src, LrmEdition::kSv2017);
  EXPECT_TRUE(cu.has_value());
  if (cu.has_value()) {
    const auto design = Elaborate(*cu);
    EXPECT_TRUE(design.has_value());
    if (design.has_value()) {
      EXPECT_EQ(GetParamI64(design->roots[0], "C1"), std::optional<int64_t>(255));
      EXPECT_EQ(GetParamI64(design->roots[0], "C2"), std::optional<int64_t>(0xB));
      EXPECT_EQ(GetParamI64(design->roots[0], "C3"), std::optional<int64_t>(-1));
    }
  }

  // `assert final` requires IEEE 1800-2012+ (rejected in 1800-2009).
  {
    SourceManager sm09;
    EXPECT_FALSE(
        ParseSv(sm09, "module m(input logic a); assert final (a); endmodule\n", LrmEdition::kSv2009)
            .has_value());
  }
}

// =============================================================================
// 8. IEEE 1800-2023: `weak_reference#(T)` (§8.31) & `array::map` / Locators
// =============================================================================

void TestSv2023WeakReferenceAndArrayMap() {
  const std::string src = R"sv(
package wr_pkg;
  class MyItem;
    int id;
  endclass
endpackage

module top;
  import wr_pkg::*;
  initial begin
    MyItem it;
    weak_reference #(MyItem) wr1;
    std::weak_reference #(MyItem) wr2;
    longint wid;
    int arr[4];
    int mapped[$];
    int idx_first[$];
    int idx_last[$];
    int idx_uniq[$];

    it = wr1.get();
    wr1.clear();
    wid = wr2.get_id();
    mapped = arr.map(x) with (x * 2);
    idx_first = arr.find_first_index(x) with (x > 0);
    idx_last = arr.find_last_index(x) with (x > 0);
    idx_uniq = arr.unique_index();
  end
endmodule
)sv";

  SourceManager sm;
  const auto cu = ParseSv(sm, src, LrmEdition::kSv2023);
  EXPECT_TRUE(cu.has_value());
  if (!cu.has_value()) {
    return;
  }
  const auto design = Elaborate(*cu);
  EXPECT_TRUE(design.has_value());

  const DesignIndex idx = DesignIndex::Build(*cu);
  const TypeResolver resolver(idx);
  const auto* top_mod = idx.FindModule("top");
  EXPECT_TRUE(top_mod != nullptr);
  ScopeContext ctx = resolver.MakeModuleScope(top_mod->id);

  bool checked_get = false;
  bool checked_clear = false;
  bool checked_get_id = false;
  bool checked_map = false;
  bool checked_first_idx = false;
  bool checked_last_idx = false;
  bool checked_uniq_idx = false;

  for (const auto& item : cu->modules[0].items) {
    if (const auto* proc = std::get_if<sv::syntax::ProcessDecl>(&item.node);
        proc != nullptr && proc->body != nullptr) {
      if (const auto* blk = std::get_if<sv::syntax::BlockStmt>(&proc->body->node); blk != nullptr) {
        for (const auto& lv : blk->local_vars) {
          ctx.local_vars.insert_or_assign(lv.name, &lv);
        }
        auto check_call = [&](const sv::syntax::CallExpr& call) {
          const CallBinding cb = resolver.BindCall(call, ctx);
          if (cb.formatted_callee == "weak_reference::get") {
            checked_get = cb.is_bound && (cb.return_type_name == "MyItem");
          } else if (cb.formatted_callee == "weak_reference::clear") {
            checked_clear = cb.is_bound && (cb.return_type_name == "void");
          } else if (cb.formatted_callee == "weak_reference::get_id") {
            checked_get_id = cb.is_bound && (cb.return_type_name == "longint");
          } else if (cb.formatted_callee.ends_with(".map")) {
            checked_map = cb.is_bound && (cb.return_type.width == 32u);
          } else if (cb.formatted_callee.ends_with(".find_first_index")) {
            checked_first_idx = cb.is_bound && (cb.return_type_name == "int");
          } else if (cb.formatted_callee.ends_with(".find_last_index")) {
            checked_last_idx = cb.is_bound && (cb.return_type_name == "int");
          } else if (cb.formatted_callee.ends_with(".unique_index")) {
            checked_uniq_idx = cb.is_bound && (cb.return_type_name == "int");
          }
        };
        for (const auto& st : blk->stmts) {
          if (const auto* as = std::get_if<sv::syntax::AssignStmt>(&st->node);
              as != nullptr && as->rhs != nullptr) {
            if (const auto* call = std::get_if<sv::syntax::CallExpr>(&as->rhs->node);
                call != nullptr) {
              check_call(*call);
            }
          } else if (const auto* es = std::get_if<sv::syntax::ExprStmt>(&st->node);
                     es != nullptr && es->expr != nullptr) {
            if (const auto* call = std::get_if<sv::syntax::CallExpr>(&es->expr->node);
                call != nullptr) {
              check_call(*call);
            }
          }
        }
      }
    }
  }
  EXPECT_TRUE(checked_get);
  EXPECT_TRUE(checked_clear);
  EXPECT_TRUE(checked_get_id);
  EXPECT_TRUE(checked_map);
  EXPECT_TRUE(checked_first_idx);
  EXPECT_TRUE(checked_last_idx);
  EXPECT_TRUE(checked_uniq_idx);

  // Edition gating: `weak_reference` and `array::map` rejected under IEEE 1800-2017.
  {
    SourceManager s1;
    EXPECT_FALSE(ParseSv(s1, "class C; endclass module m; std::weak_reference #(C) w; endmodule\n",
                         LrmEdition::kSv2017)
                     .has_value());
    SourceManager s2;
    EXPECT_FALSE(ParseSv(s2,
                         "module m; int a[2], b[$]; initial b = a.map(x) with (x + 1); endmodule\n",
                         LrmEdition::kSv2017)
                     .has_value());
  }
}

// =============================================================================
// 9. IEEE 1800-2023: Semantic `type(x) == type(y)`, `type(a + b)`, &
//    Restricted Type Parameters (§6.20.3, E3021)
// =============================================================================

void TestSv2023TypeOperatorAndRestrictedTypeParams() {
  // Positive: semantic type equality across typedef aliases, type(a + b) inference, and matching
  // restricted type params.
  {
    const std::string ok_src = R"sv(
package rtp_pkg;
  typedef enum logic [1:0] { S_IDLE = 0, S_RUN = 1 } state_e;
  typedef struct packed { logic [7:0] a; logic [7:0] b; } pair_s;
  interface class IRunner;
    pure virtual function void run();
  endclass
  class MyRunner implements IRunner;
    virtual function void run();
    endfunction
  endclass
endpackage

module worker #(
  parameter type enum E_T = rtp_pkg::state_e,
  parameter type struct S_T = rtp_pkg::pair_s,
  parameter type class C_T = rtp_pkg::MyRunner,
  parameter type interface class IC_T = rtp_pkg::IRunner
) ();
  E_T st;
  S_T pr;
endmodule

module top;
  import rtp_pkg::*;
  typedef logic [7:0] byte_t;
  localparam bit SAME_ALIAS = (type(byte_t) == type(logic [7:0]));
  localparam bit DIFF_WIDTH = (type(byte_t) == type(logic [15:0]));
  localparam bit DIFF_STATE = (type(byte_t) != type(bit [7:0]));
  localparam bit SAME_INT   = (type(int) == type(bit signed [31:0]));

  logic [7:0] a;
  logic [15:0] b;
  type(a + b) sum_w;

  worker #(.E_T(state_e), .S_T(pair_s), .C_T(MyRunner), .IC_T(IRunner)) u_ok();
endmodule
)sv";
    SourceManager sm;
    const auto cu = ParseSv(sm, ok_src, LrmEdition::kSv2023);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      DiagnosticBag diags;
      const auto design = Elaborate(*cu, ElaborateOptions{.diagnostics = &diags});
      EXPECT_TRUE(design.has_value());
      if (design.has_value()) {
        const auto& top = design->roots[0];
        EXPECT_EQ(GetParamI64(top, "SAME_ALIAS"), std::optional<int64_t>(1));
        EXPECT_EQ(GetParamI64(top, "DIFF_WIDTH"), std::optional<int64_t>(0));
        EXPECT_EQ(GetParamI64(top, "DIFF_STATE"), std::optional<int64_t>(1));
        EXPECT_EQ(GetParamI64(top, "SAME_INT"), std::optional<int64_t>(1));

        bool found_sum = false;
        for (const auto& sig : top.signals) {
          if (sig.name == "sum_w") {
            found_sum = true;
            EXPECT_EQ(sig.type.width, 16u);
            EXPECT_TRUE(sig.type.four_state);
          }
        }
        EXPECT_TRUE(found_sum);
      }
    }
  }

  // Negative 1: `parameter type enum` overridden with `int` -> E3021.
  {
    const std::string bad_enum = R"sv(
module sub #(parameter type enum E_T = enum { A, B }) ();
endmodule
module top;
  sub #(.E_T(int)) u_bad();
endmodule
)sv";
    SourceManager sm;
    const auto cu = ParseSv(sm, bad_enum, LrmEdition::kSv2023);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      DiagnosticBag diags;
      const auto design = Elaborate(*cu, ElaborateOptions{.diagnostics = &diags});
      EXPECT_FALSE(design.has_value());
      EXPECT_TRUE(HasDiagCode(diags, DiagnosticCode::kElabRestrictedTypeParam));
    }
  }

  // Negative 2: `parameter type interface class` overridden with concrete class -> E3021.
  {
    const std::string bad_ic = R"sv(
interface class IFoo;
  pure virtual function void f();
endclass
class ConcreteFoo implements IFoo;
  virtual function void f();
  endfunction
endclass
module sub #(parameter type interface class IC_T = IFoo) ();
endmodule
module top;
  sub #(.IC_T(ConcreteFoo)) u_bad();
endmodule
)sv";
    SourceManager sm;
    const auto cu = ParseSv(sm, bad_ic, LrmEdition::kSv2023);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      DiagnosticBag diags;
      const auto design = Elaborate(*cu, ElaborateOptions{.diagnostics = &diags});
      EXPECT_FALSE(design.has_value());
      EXPECT_TRUE(HasDiagCode(diags, DiagnosticCode::kElabRestrictedTypeParam));
    }
  }

  // Edition gating: restricted type params rejected under IEEE 1800-2017.
  {
    SourceManager sm17;
    EXPECT_FALSE(ParseSv(sm17, "module m #(parameter type enum T = int) (); endmodule\n",
                         LrmEdition::kSv2017)
                     .has_value());
  }
}

// =============================================================================
// 10. IEEE 1800-2023: Elaboration Severity Tasks (§20.11, E3022) &
//     Bit-Query Constant Evaluation (`$countones`/`$onehot`/`$typename`)
// =============================================================================

void TestSv2023ElabSeverityTasksAndBitQueryConstEval() {
  // Inactive generate branch `$error` must NOT fire; `$warning`/`$info` emit non-fatal diags;
  // bit-query system functions & `$typename` constant-evaluate cleanly.
  {
    const std::string ok_src = R"sv(
module top #(parameter int W = 8) ();
  localparam int P_ONES    = $countones(8'b1011_0100);
  localparam int P_BITS    = $countbits(8'b10xz_1010, 1'b1, 1'bx);
  localparam bit P_OH_T    = $onehot(4'b0100);
  localparam bit P_OH_F    = $onehot(4'b0110);
  localparam bit P_OH0_Z   = $onehot0(4'b0000);
  localparam bit P_OH0_F   = $onehot0(4'b0110);
  localparam bit P_UNK_T   = $isunknown(4'b10x0);
  localparam bit P_UNK_F   = $isunknown(4'b1010);
  localparam string P_TN   = $typename(logic [7:0]);

  generate
    if (W == 0) begin : g_dead
      $error("dead branch must not execute");
      $fatal(1, "dead fatal");
    end else begin : g_live
      $warning("width is %0d", W);
      $info("elaborating width %0d", W);
    end
  endgenerate
endmodule
)sv";
    SourceManager sm;
    const auto cu = ParseSv(sm, ok_src, LrmEdition::kSv2023);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      DiagnosticBag diags;
      const auto design = Elaborate(*cu, ElaborateOptions{.diagnostics = &diags});
      EXPECT_TRUE(design.has_value());
      EXPECT_TRUE(HasDiagCodeWithSeverity(diags, DiagnosticCode::kElabSeverityTask,
                                          DiagnosticSeverity::kWarning));
      EXPECT_TRUE(HasDiagCodeWithSeverity(diags, DiagnosticCode::kElabSeverityTask,
                                          DiagnosticSeverity::kNote));
      if (design.has_value()) {
        const auto& top = design->roots[0];
        EXPECT_EQ(GetParamI64(top, "P_ONES"), std::optional<int64_t>(4));
        EXPECT_EQ(GetParamI64(top, "P_BITS"), std::optional<int64_t>(4));
        EXPECT_EQ(GetParamI64(top, "P_OH_T"), std::optional<int64_t>(1));
        EXPECT_EQ(GetParamI64(top, "P_OH_F"), std::optional<int64_t>(0));
        EXPECT_EQ(GetParamI64(top, "P_OH0_Z"), std::optional<int64_t>(1));
        EXPECT_EQ(GetParamI64(top, "P_OH0_F"), std::optional<int64_t>(0));
        EXPECT_EQ(GetParamI64(top, "P_UNK_T"), std::optional<int64_t>(1));
        EXPECT_EQ(GetParamI64(top, "P_UNK_F"), std::optional<int64_t>(0));
        EXPECT_EQ(GetParamStr(top, "P_TN"), std::optional<std::string>("logic [7:0]"));
      }

      // Verify `$typename` binds as `string` in CallResolver.
      const DesignIndex idx = DesignIndex::Build(*cu);
      const TypeResolver resolver(idx);
      sv::syntax::CallExpr tn_call;
      tn_call.callee = std::make_unique<sv::syntax::Expr>(
          sv::syntax::Expr{.node = sv::syntax::IdentExpr{.name = "$typename"}});
      const CallBinding tn_cb = resolver.BindCall(tn_call, ScopeContext{});
      EXPECT_TRUE(tn_cb.is_bound);
      EXPECT_EQ(tn_cb.return_type_name, "string");
    }
  }

  // Active generate branch `$error` MUST fire E3022 and fail elaboration.
  {
    const std::string active_err = R"sv(
module top #(parameter int W = 16) ();
  generate
    if (W > 8) begin : g_bad
      $error("unsupported width %0d", W);
    end
  endgenerate
endmodule
)sv";
    SourceManager sm;
    const auto cu = ParseSv(sm, active_err, LrmEdition::kSv2023);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      DiagnosticBag diags;
      const auto design = Elaborate(*cu, ElaborateOptions{.diagnostics = &diags});
      EXPECT_FALSE(design.has_value());
      EXPECT_TRUE(HasDiagCodeWithSeverity(diags, DiagnosticCode::kElabSeverityTask,
                                          DiagnosticSeverity::kError));
      bool saw_formatted = false;
      for (const sv::Diagnostic& d : diags.Diagnostics()) {
        if (d.code == DiagnosticCode::kElabSeverityTask &&
            d.message.find("unsupported width 16") != std::string::npos) {
          saw_formatted = true;
        }
      }
      EXPECT_TRUE(saw_formatted);
    }
  }
}

// =============================================================================
// 11. IEEE 1800-2023: Override Specifiers, `union soft packed`, `dist default`,
//     & `covergroup extends` (2017 vs 2023 Gating)
// =============================================================================

void TestSv2023OverrideSpecifiersSoftUnionAndDistDefault() {
  const std::string src_override = R"sv(
class Base;
  virtual function :initial void step();
  endfunction
endclass
class Mid extends Base;
  virtual function :extends :final void step();
  endfunction
endclass
module top; endmodule
)sv";

  const std::string src_soft_union = R"sv(
module top;
  typedef union soft packed {
    logic [7:0] a;
    logic [3:0] b;
  } u_soft_t;
  u_soft_t u;
endmodule
)sv";

  const std::string src_dist_default = R"sv(
class Tx;
  rand bit [3:0] kind;
  constraint c_dist {
    kind dist { 0 := 4, 1 := 2, default :/ 1 };
  }
endclass
module top; endmodule
)sv";

  const std::string src_cg_ext = R"sv(
class BaseCov;
  int x;
  covergroup cg;
    cp_x: coverpoint x;
  endgroup
endclass
class SubCov extends BaseCov;
  int y;
  covergroup extends cg;
    cp_y: coverpoint y;
  endgroup
endclass
module top; endmodule
)sv";

  // All 4 must succeed under IEEE 1800-2023.
  {
    SourceManager sm1;
    const auto cu1 = ParseSv(sm1, src_override, LrmEdition::kSv2023);
    EXPECT_TRUE(cu1.has_value());
    if (cu1.has_value()) {
      EXPECT_TRUE(Elaborate(*cu1).has_value());
    }
    SourceManager sm2;
    const auto cu2 = ParseSv(sm2, src_soft_union, LrmEdition::kSv2023);
    EXPECT_TRUE(cu2.has_value());
    if (cu2.has_value()) {
      EXPECT_TRUE(Elaborate(*cu2).has_value());
    }
    SourceManager sm3;
    const auto cu3 = ParseSv(sm3, src_dist_default, LrmEdition::kSv2023);
    EXPECT_TRUE(cu3.has_value());
    if (cu3.has_value()) {
      EXPECT_TRUE(Elaborate(*cu3).has_value());
    }
    SourceManager sm4;
    const auto cu4 = ParseSv(sm4, src_cg_ext, LrmEdition::kSv2023);
    EXPECT_TRUE(cu4.has_value());
    if (cu4.has_value()) {
      EXPECT_TRUE(Elaborate(*cu4).has_value());
    }
  }

  // All 4 must be rejected under IEEE 1800-2017.
  {
    SourceManager sm1;
    EXPECT_FALSE(ParseSv(sm1, src_override, LrmEdition::kSv2017).has_value());
    SourceManager sm2;
    EXPECT_FALSE(ParseSv(sm2, src_soft_union, LrmEdition::kSv2017).has_value());
    SourceManager sm3;
    EXPECT_FALSE(ParseSv(sm3, src_dist_default, LrmEdition::kSv2017).has_value());
    SourceManager sm4;
    EXPECT_FALSE(ParseSv(sm4, src_cg_ext, LrmEdition::kSv2017).has_value());
  }
}

}  // namespace

int main() {
  TestEditionPolicyDisableOlderStandards();
  TestSv2005NetAliasAndExternDesignElem();
  TestSv2005AccessControlLocalProtected();
  TestSv2005DefaultNettypeNoneAndStdPackage();
  TestSv2009PackageExportLetUnique0AndSvaFormals();
  TestSv2012InterfaceClassConformanceAndNettype();
  TestSv2017DeferredAssertionsAndCasts();
  TestSv2023WeakReferenceAndArrayMap();
  TestSv2023TypeOperatorAndRestrictedTypeParams();
  TestSv2023ElabSeverityTasksAndBitQueryConstEval();
  TestSv2023OverrideSpecifiersSoftUnionAndDistDefault();

  if (g_failures > 0) {
    std::cerr << "sv_ieee_editions_test: " << g_failures << " FAILURE(S)\n";
    return EXIT_FAILURE;
  }
  std::cout << "sv_ieee_editions_test: ALL 11 EDITION CONFORMANCE SUITES PASSED\n";
  return EXIT_SUCCESS;
}
