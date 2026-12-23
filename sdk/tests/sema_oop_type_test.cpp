#include <cstdio>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "sv/sema/design_index.hpp"
#include "sv/sema/elab.hpp"
#include "sv/sema/type_format.hpp"
#include "sv/sema/type_resolver.hpp"
#include "sv/syntax/ast.hpp"
#include "sv/syntax/parser.hpp"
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

const sv::syntax::Expr* FindExprInSubprogramStmt(const sv::syntax::SubprogramDecl& sub,
                                                 size_t stmt_idx) {
  if (stmt_idx >= sub.body.size() || sub.body[stmt_idx] == nullptr) {
    return nullptr;
  }
  const sv::syntax::Stmt& st = *sub.body[stmt_idx];
  if (const auto* es = std::get_if<sv::syntax::ExprStmt>(&st.node); es != nullptr) {
    return es->expr.get();
  }
  if (const auto* as = std::get_if<sv::syntax::AssignStmt>(&st.node); as != nullptr) {
    return as->rhs.get();
  }
  if (const auto* rs = std::get_if<sv::syntax::ReturnStmt>(&st.node); rs != nullptr) {
    return rs->value.get();
  }
  return nullptr;
}

void TestTypeAndCallFormatting() {
  sv::syntax::SourceManager sm;
  const std::string src = R"sv(
package fmt_pkg;
  typedef uvm_config_db#(int) cfg_db_t;
  typedef pkg::cfg_t#(8, logic) nested_cfg_t;
  typedef virtual my_if.mod vif_t;
  typedef logic signed [15:0] s16_t;
  typedef shortreal sr_t;
  typedef bit [3:0][7:0] bytes_t;
endpackage
)sv";
  auto cu = sv::syntax::ParseSourceString(sm, "fmt.sv", src);
  EXPECT_TRUE(cu.has_value());
  if (!cu.has_value()) {
    return;
  }

  const sv::sema::DesignIndex idx = sv::sema::DesignIndex::Build(*cu);
  const sv::sema::TypeResolver resolver(idx);
  const auto* pkg = idx.FindPackage("fmt_pkg");
  EXPECT_TRUE(pkg != nullptr);
  if (pkg == nullptr) {
    return;
  }

  const auto get_td = [&](std::string_view name) -> const sv::sema::TypedefSymbol* {
    const auto res = idx.LookupScopedSymbol("fmt_pkg", name);
    return res.typedef_sym;
  };

  const auto* cfg_db = get_td("cfg_db_t");
  const auto* nested_cfg = get_td("nested_cfg_t");
  const auto* vif = get_td("vif_t");
  const auto* s16 = get_td("s16_t");
  const auto* sr = get_td("sr_t");
  const auto* bytes = get_td("bytes_t");
  EXPECT_TRUE(cfg_db != nullptr && nested_cfg != nullptr && vif != nullptr);
  EXPECT_TRUE(s16 != nullptr && sr != nullptr && bytes != nullptr);

  if (cfg_db != nullptr) {
    EXPECT_TRUE(sv::sema::FormatDataType(cfg_db->decl->type) == "uvm_config_db#(int)");
  }
  if (nested_cfg != nullptr) {
    EXPECT_TRUE(sv::sema::FormatDataType(nested_cfg->decl->type) == "pkg::cfg_t#(8, logic)");
  }
  if (vif != nullptr) {
    EXPECT_TRUE(sv::sema::FormatDataType(vif->decl->type) == "virtual my_if.mod");
    const sv::sema::ResolvedType rt = resolver.ResolveDataType(vif->decl->type);
    EXPECT_TRUE(sv::sema::FormatResolvedType(rt) == "virtual my_if.mod");
  }
  if (s16 != nullptr) {
    EXPECT_TRUE(sv::sema::FormatDataType(s16->decl->type) == "logic signed [15:0]");
    const sv::sema::ResolvedType rt = resolver.ResolveDataType(s16->decl->type);
    EXPECT_TRUE(sv::sema::FormatResolvedType(rt) == "logic signed [15:0]");
  }
  if (sr != nullptr) {
    EXPECT_TRUE(sv::sema::FormatDataType(sr->decl->type) == "shortreal");
    const sv::sema::ResolvedType rt = resolver.ResolveDataType(sr->decl->type);
    EXPECT_TRUE(sv::sema::FormatResolvedType(rt) == "shortreal");
  }
  if (bytes != nullptr) {
    EXPECT_TRUE(sv::sema::FormatDataType(bytes->decl->type) == "bit [3:0][7:0]");
  }

  const std::vector<std::string> seq_chain = {"seq", "type_id"};
  EXPECT_TRUE(sv::sema::FormatScopedCall(seq_chain, "get()") == "seq::type_id::get()");
  const std::vector<std::string> db_chain = {"pkg", "my_cfg#(8)"};
  EXPECT_TRUE(sv::sema::FormatScopedCall(db_chain, "get") == "pkg::my_cfg#(8)::get");
}

void TestMultiUnitDesignIndexOopAndExtern() {
  sv::syntax::SourceManager sm;
  const sv::syntax::FeatureFlags flags{.enable_crv = true, .enable_coverage = true};

  const std::string src_a = R"sv(
package pkg_c;
  typedef int c_id_t;
  localparam int C_MAGIC = 77;
endpackage

package pkg_a;
  typedef enum logic [1:0] { IDLE = 0, RUN = 1, DONE = 2 } state_e;
  localparam real PI = 3.14;

  interface class i_root;
    pure virtual function void ping();
  endclass

  interface class i_ext extends i_root;
    pure virtual function int get_tag();
  endclass

  class base_item implements i_ext;
    int base_val;
    function new();
      base_val = 10;
    endfunction
    virtual function void ping();
    endfunction
    extern virtual function int get_tag();
    function int non_virt();
      return 1;
    endfunction
  endclass

  function int base_item::get_tag();
    return base_val;
  endfunction
endpackage
)sv";

  const std::string src_b = R"sv(
package pkg_b;
  import pkg_a::*;

  class derived_item extends base_item;
    import pkg_c::c_id_t;
    c_id_t cid;

    class inner_cfg;
      int depth;
    endclass

    function int get_tag();
      return super.get_tag() + cid;
    endfunction

    function int non_virt();
      return 2;
    endfunction
  endclass
endpackage
)sv";

  auto cu_a = sv::syntax::ParseSourceString(sm, "unit_a.sv", src_a, {}, flags);
  auto cu_b = sv::syntax::ParseSourceString(sm, "unit_b.sv", src_b, {}, flags);
  EXPECT_TRUE(cu_a.has_value());
  EXPECT_TRUE(cu_b.has_value());
  if (!cu_a.has_value() || !cu_b.has_value()) {
    return;
  }

  const std::array<const sv::syntax::CompilationUnit*, 2> units = {&*cu_a, &*cu_b};
  const sv::sema::DesignIndex idx = sv::sema::DesignIndex::Build(units);

  const auto* i_root = idx.FindClass("pkg_a::i_root");
  const auto* i_ext = idx.FindClass("pkg_a::i_ext");
  const auto* base_cls = idx.FindClass("pkg_a::base_item");
  const auto* derived_cls = idx.FindClass("pkg_b::derived_item");
  const auto* inner_cls = idx.FindClass("pkg_b::derived_item::inner_cfg");
  EXPECT_TRUE(i_root != nullptr && i_ext != nullptr && base_cls != nullptr);
  EXPECT_TRUE(derived_cls != nullptr && inner_cls != nullptr);
  if (i_root == nullptr || i_ext == nullptr || base_cls == nullptr || derived_cls == nullptr) {
    return;
  }

  EXPECT_TRUE(i_root->is_interface_class);
  EXPECT_TRUE(i_ext->is_interface_class);
  EXPECT_TRUE(!base_cls->is_interface_class);
  EXPECT_TRUE(idx.InheritsFrom(i_ext->id, i_root->id));
  EXPECT_TRUE(idx.InheritsFrom(base_cls->id, i_ext->id));
  EXPECT_TRUE(idx.InheritsFrom(base_cls->id, i_root->id));
  EXPECT_TRUE(idx.InheritsFrom(derived_cls->id, base_cls->id));
  EXPECT_TRUE(idx.InheritsFrom(derived_cls->id, i_ext->id));
  EXPECT_TRUE(idx.InheritsFrom(derived_cls->id, i_root->id));
  EXPECT_TRUE(!idx.InheritsFrom(base_cls->id, base_cls->id));

  const auto bases = idx.BaseClasses(derived_cls->id);
  EXPECT_TRUE(bases.size() == 1u && bases[0] == base_cls->id);
  const auto ifaces = idx.ImplementedInterfaces(derived_cls->id);
  EXPECT_TRUE(ifaces.size() == 2u);

  // Out-of-body extern method linked to base_item::get_tag
  const auto base_get_tag = idx.FindMember(base_cls->id, "get_tag");
  EXPECT_TRUE(base_get_tag.kind == sv::sema::ClassMemberResult::Kind::kMethod);
  EXPECT_TRUE(base_get_tag.method != nullptr);
  if (base_get_tag.method != nullptr) {
    EXPECT_TRUE(base_get_tag.method->has_out_of_body_impl);
    EXPECT_TRUE(base_get_tag.method->proto_decl != nullptr);
    EXPECT_TRUE(base_get_tag.method->impl_decl != nullptr);
    EXPECT_TRUE(base_get_tag.method->IsVirtual());
    const auto span = idx.FindDefinitionSpan("pkg_a::base_item::get_tag");
    EXPECT_TRUE(span.has_value());
    if (span.has_value()) {
      EXPECT_TRUE(span->start.line == base_get_tag.method->impl_decl->loc.line);
      EXPECT_TRUE(span->start.line > base_get_tag.method->proto_decl->loc.line);
    }
  }

  // Override chain: derived_item::get_tag overrides base_item::get_tag (virtual);
  // derived_item::non_virt does NOT override non-virtual base_item::non_virt.
  const auto* ov_tag = idx.FindMethodOverrideBase(derived_cls->id, "get_tag");
  EXPECT_TRUE(ov_tag != nullptr && ov_tag == base_get_tag.method);
  const auto* ov_nv = idx.FindMethodOverrideBase(derived_cls->id, "non_virt");
  EXPECT_TRUE(ov_nv == nullptr);

  // Derived method inherits effective virtual status without repeating `virtual`.
  const auto der_get_tag = idx.FindMember(derived_cls->id, "get_tag");
  EXPECT_TRUE(der_get_tag.method != nullptr && der_get_tag.method->IsVirtual());

  // Inherited field lookup on derived_item finds base_val on base_item.
  const auto inh_field = idx.FindMember(derived_cls->id, "base_val", /*include_inherited=*/true);
  EXPECT_TRUE(inh_field.kind == sv::sema::ClassMemberResult::Kind::kField);
  EXPECT_TRUE(inh_field.owner_class_id == base_cls->id);
  const auto no_inh_field =
      idx.FindMember(derived_cls->id, "base_val", /*include_inherited=*/false);
  EXPECT_TRUE(!no_inh_field);

  // Import visibility: class-body `import pkg_c::c_id_t` exposes `c_id_t`, NOT `C_MAGIC`.
  sv::sema::ScopeContext der_ctx;
  der_ctx.class_id = derived_cls->id;
  der_ctx.package_id = idx.FindPackage("pkg_b")->id;
  EXPECT_TRUE(idx.LookupVisibleSymbol("c_id_t", der_ctx).kind ==
              sv::sema::ScopedSymbolResult::Kind::kTypedef);
  EXPECT_TRUE(!idx.LookupVisibleSymbol("C_MAGIC", der_ctx));
  EXPECT_TRUE(idx.LookupVisibleSymbol("IDLE", der_ctx).kind ==
              sv::sema::ScopedSymbolResult::Kind::kEnumConst);
  EXPECT_TRUE(idx.LookupScopedSymbol("pkg_c", "C_MAGIC").kind ==
              sv::sema::ScopedSymbolResult::Kind::kParam);
}

void TestTypeResolverStructsCastsAndCalls() {
  sv::syntax::SourceManager sm;
  const std::string src = R"sv(
package types_pkg;
  typedef shortreal v_t;
  typedef v_t v_alias_t;
  typedef struct {
    real R;
    v_alias_t S;
    logic [7:0] tag;
  } drv_t;
  typedef enum logic [2:0] { S0 = 0, S1 = 1 } fsm_e;
  localparam int K = 42;
endpackage

package uvm_like;
  class uvm_object_wrapper;
  endclass

  class uvm_object_registry #(type T = int, string Tname = "");
    static function uvm_object_wrapper get();
      uvm_object_wrapper w;
      return w;
    endfunction
  endclass

  class uvm_config_db #(type T = int);
    static function bit get(string scope, string inst, string field, ref T val);
      return 1'b1;
    endfunction
  endclass

  class box #(type T = int);
    function T get_val();
      T x;
      return x;
    endfunction
  endclass

  class my_seq;
    typedef uvm_object_registry#(my_seq, "my_seq") type_id;
  endclass
endpackage

class base_c;
  import types_pkg::*;
  real r_prop;
  virtual function shortreal measure(int n);
    return 1.0;
  endfunction
endclass

class sub_c extends base_c;
  import types_pkg::*;
  import uvm_like::*;
  drv_t drivers[4];
  int queue_q[$];
  string msg;
  fsm_e st;
  base_c peer;

  function shortreal measure(int n);
    return 2.0;
  endfunction

  function void probe(int i);
    real a;
    shortreal b;
    int sz;
    bit ok;
    real bx;
    uvm_object_wrapper wr;
    a = drivers[i].R;
    b = drivers[i].S;
    a = this.r_prop;
    b = super.measure(i);
    b = peer.measure(i);
    sz = queue_q.size();
    sz = msg.len();
    ok = uvm_config_db#(int)::get("", "u", "f", sz);
    wr = my_seq::type_id::get();
    bx = box#(real)::get_val();
    a = real'(i);
    sz = types_pkg::K;
    st = types_pkg::S1;
  endfunction
endclass
)sv";

  auto cu = sv::syntax::ParseSourceString(sm, "resolve.sv", src);
  EXPECT_TRUE(cu.has_value());
  if (!cu.has_value()) {
    return;
  }

  const sv::sema::DesignIndex idx = sv::sema::DesignIndex::Build(*cu);
  const sv::sema::TypeResolver tr(idx);

  // Transitive typedef resolution preserves shortreal & struct fields.
  const auto* types_pkg = idx.FindPackage("types_pkg");
  EXPECT_TRUE(types_pkg != nullptr);
  const sv::sema::ScopeContext types_ctx =
      types_pkg != nullptr ? tr.MakePackageScope(types_pkg->id) : sv::sema::ScopeContext{};

  const auto alias_sym = idx.LookupScopedSymbol("types_pkg", "v_alias_t");
  EXPECT_TRUE(alias_sym.typedef_sym != nullptr);
  if (alias_sym.typedef_sym != nullptr) {
    const sv::sema::ResolvedType rt =
        tr.ResolveDataType(alias_sym.typedef_sym->decl->type, types_ctx);
    EXPECT_TRUE(rt.kind == sv::syntax::BaseTypeKind::kReal);
    EXPECT_TRUE(rt.is_shortreal);
  }

  const auto drv_sym = idx.LookupScopedSymbol("types_pkg", "drv_t");
  EXPECT_TRUE(drv_sym.typedef_sym != nullptr);
  if (drv_sym.typedef_sym != nullptr) {
    const sv::sema::ResolvedType rt =
        tr.ResolveDataType(drv_sym.typedef_sym->decl->type, types_ctx);
    EXPECT_TRUE(rt.struct_fields.size() == 3u);
    if (rt.struct_fields.size() == 3u) {
      EXPECT_TRUE(rt.struct_fields[0].name == "R" && rt.struct_fields[0].is_real &&
                  !rt.struct_fields[0].is_shortreal);
      EXPECT_TRUE(rt.struct_fields[1].name == "S" && rt.struct_fields[1].is_real &&
                  rt.struct_fields[1].is_shortreal);
      EXPECT_TRUE(rt.struct_fields[2].name == "tag" && !rt.struct_fields[2].is_real &&
                  rt.struct_fields[2].width == 8u);
    }
  }

  const auto* base_cls = idx.FindClass("base_c");
  const auto* sub_cls = idx.FindClass("sub_c");
  EXPECT_TRUE(base_cls != nullptr && sub_cls != nullptr);
  if (base_cls == nullptr || sub_cls == nullptr) {
    return;
  }
  const auto probe_mem = idx.FindMember(sub_cls->id, "probe");
  EXPECT_TRUE(probe_mem.method != nullptr && probe_mem.method->decl != nullptr);
  if (probe_mem.method == nullptr || probe_mem.method->decl == nullptr) {
    return;
  }
  const sv::syntax::SubprogramDecl& probe = *probe_mem.method->decl;
  sv::sema::ScopeContext ctx = tr.MakeClassScope(sub_cls->id);
  ctx.subprogram_id = probe_mem.method->id;
  ctx.subprogram_decl = &probe;

  // 0: drivers[i].R -> real
  const auto* e0 = FindExprInSubprogramStmt(probe, 0);
  EXPECT_TRUE(e0 != nullptr);
  if (e0 != nullptr) {
    const auto r0 = tr.TypeOf(*e0, ctx);
    EXPECT_TRUE(r0.is_valid);
    EXPECT_TRUE(r0.type.kind == sv::syntax::BaseTypeKind::kReal);
    EXPECT_TRUE(!r0.type.is_shortreal);
    EXPECT_TRUE(r0.type_name == "real");
  }

  // 1: drivers[i].S -> shortreal (via transitive typedef v_alias_t -> v_t -> shortreal)
  const auto* e1 = FindExprInSubprogramStmt(probe, 1);
  EXPECT_TRUE(e1 != nullptr);
  if (e1 != nullptr) {
    const auto r1 = tr.TypeOf(*e1, ctx);
    EXPECT_TRUE(r1.is_valid);
    EXPECT_TRUE(r1.type.kind == sv::syntax::BaseTypeKind::kReal);
    EXPECT_TRUE(r1.type.is_shortreal);
    EXPECT_TRUE(r1.type_name == "shortreal");
  }

  // 2: this.r_prop -> inherited real property
  const auto* e2 = FindExprInSubprogramStmt(probe, 2);
  EXPECT_TRUE(e2 != nullptr);
  if (e2 != nullptr) {
    const auto r2 = tr.TypeOf(*e2, ctx);
    EXPECT_TRUE(r2.is_valid && r2.type.kind == sv::syntax::BaseTypeKind::kReal &&
                !r2.type.is_shortreal);
  }

  // 3: super.measure(i) -> BindCall to base_c::measure
  const auto* e3 = FindExprInSubprogramStmt(probe, 3);
  EXPECT_TRUE(e3 != nullptr && std::holds_alternative<sv::syntax::CallExpr>(e3->node));
  if (e3 != nullptr && std::holds_alternative<sv::syntax::CallExpr>(e3->node)) {
    const auto cb3 = tr.BindCall(std::get<sv::syntax::CallExpr>(e3->node), ctx);
    EXPECT_TRUE(cb3.is_bound && cb3.is_virtual);
    EXPECT_TRUE(cb3.receiver_class == base_cls);
    EXPECT_TRUE(cb3.return_type.kind == sv::syntax::BaseTypeKind::kReal &&
                cb3.return_type.is_shortreal);
  }

  // 4: peer.measure(i)
  const auto* e4 = FindExprInSubprogramStmt(probe, 4);
  EXPECT_TRUE(e4 != nullptr && std::holds_alternative<sv::syntax::CallExpr>(e4->node));
  if (e4 != nullptr && std::holds_alternative<sv::syntax::CallExpr>(e4->node)) {
    const auto cb4 = tr.BindCall(std::get<sv::syntax::CallExpr>(e4->node), ctx);
    EXPECT_TRUE(cb4.is_bound && cb4.is_virtual && cb4.receiver_class == base_cls);
  }

  // 5: queue_q.size() -> built-in method returning int
  const auto* e5 = FindExprInSubprogramStmt(probe, 5);
  EXPECT_TRUE(e5 != nullptr);
  if (e5 != nullptr) {
    const auto r5 = tr.TypeOf(*e5, ctx);
    EXPECT_TRUE(r5.is_valid && r5.type.kind == sv::syntax::BaseTypeKind::kInt);
  }

  // 6: msg.len() -> built-in string method returning int
  const auto* e6 = FindExprInSubprogramStmt(probe, 6);
  EXPECT_TRUE(e6 != nullptr);
  if (e6 != nullptr) {
    const auto r6 = tr.TypeOf(*e6, ctx);
    EXPECT_TRUE(r6.is_valid && r6.type.kind == sv::syntax::BaseTypeKind::kInt);
  }

  // 7: uvm_config_db#(int)::get(...)
  const auto* e7 = FindExprInSubprogramStmt(probe, 7);
  EXPECT_TRUE(e7 != nullptr && std::holds_alternative<sv::syntax::CallExpr>(e7->node));
  if (e7 != nullptr && std::holds_alternative<sv::syntax::CallExpr>(e7->node)) {
    const auto cb7 = tr.BindCall(std::get<sv::syntax::CallExpr>(e7->node), ctx);
    EXPECT_TRUE(cb7.is_bound && cb7.is_static);
    EXPECT_TRUE(cb7.formatted_callee == "uvm_config_db#(int)::get");
    EXPECT_TRUE(cb7.return_type.kind == sv::syntax::BaseTypeKind::kBit);
  }

  // 8: my_seq::type_id::get()
  const auto* e8 = FindExprInSubprogramStmt(probe, 8);
  EXPECT_TRUE(e8 != nullptr && std::holds_alternative<sv::syntax::CallExpr>(e8->node));
  if (e8 != nullptr && std::holds_alternative<sv::syntax::CallExpr>(e8->node)) {
    const auto cb8 = tr.BindCall(std::get<sv::syntax::CallExpr>(e8->node), ctx);
    EXPECT_TRUE(cb8.is_bound && cb8.is_static);
    EXPECT_TRUE(cb8.formatted_callee == "my_seq::type_id::get");
    EXPECT_TRUE(cb8.return_type.kind == sv::syntax::BaseTypeKind::kNamed);
    EXPECT_TRUE(cb8.return_type.type_name == "uvm_object_wrapper");
  }

  // 9: box#(real)::get_val() -> parameterized return type `real`
  const auto* e9 = FindExprInSubprogramStmt(probe, 9);
  EXPECT_TRUE(e9 != nullptr && std::holds_alternative<sv::syntax::CallExpr>(e9->node));
  if (e9 != nullptr && std::holds_alternative<sv::syntax::CallExpr>(e9->node)) {
    const auto cb9 = tr.BindCall(std::get<sv::syntax::CallExpr>(e9->node), ctx);
    EXPECT_TRUE(cb9.is_bound);
    EXPECT_TRUE(cb9.formatted_callee == "box#(real)::get_val");
    EXPECT_TRUE(cb9.return_type.kind == sv::syntax::BaseTypeKind::kReal &&
                !cb9.return_type.is_shortreal);
  }

  // 10: real'(i)
  const auto* e10 = FindExprInSubprogramStmt(probe, 10);
  EXPECT_TRUE(e10 != nullptr);
  if (e10 != nullptr) {
    const auto r10 = tr.TypeOf(*e10, ctx);
    EXPECT_TRUE(r10.is_valid && r10.type.kind == sv::syntax::BaseTypeKind::kReal);
  }

  // 11: types_pkg::K
  const auto* e11 = FindExprInSubprogramStmt(probe, 11);
  EXPECT_TRUE(e11 != nullptr);
  if (e11 != nullptr) {
    const auto r11 = tr.TypeOf(*e11, ctx);
    EXPECT_TRUE(r11.is_valid && r11.type.kind == sv::syntax::BaseTypeKind::kInt);
  }

  // 12: types_pkg::S1
  const auto* e12 = FindExprInSubprogramStmt(probe, 12);
  EXPECT_TRUE(e12 != nullptr);
  if (e12 != nullptr) {
    const auto r12 = tr.TypeOf(*e12, ctx);
    EXPECT_TRUE(r12.is_valid && r12.type.kind == sv::syntax::BaseTypeKind::kEnum);
  }
}

void TestRealClassSpecBindTypeParamAndModuleLocalparam() {
  constexpr const char* kSrc = R"sv(
package spec_bind_pkg;
  typedef enum logic [1:0] {
    ST_IDLE = 2'd0,
    ST_RUN  = 2'd1
  } my_state_e;

  class fifo_ref #(type T = logic [31:0], int unsigned DEPTH = 32'd16);
    function int unsigned get_depth();
      return DEPTH;
    endfunction
  endclass
endpackage

interface probe_if #(type T = logic) (
  input logic clk,
  input T     sig
);
endinterface

module dut (
  input logic clk
);
  import spec_bind_pkg::*;
  my_state_e state;
endmodule

module top;
  import spec_bind_pkg::*;
  localparam int unsigned MY_DEPTH = 32'd8;

  class box #(type T = int);
    T val;
  endclass

  class holder;
    typedef fifo_ref #(logic [31:0], MY_DEPTH) ref_t;
    ref_t r;
  endclass

  function automatic void mk();
    box#(real) b = new();
    b.val = 3.14;
  endfunction

  logic clk = 1'b0;
  dut u_dut (.clk(clk));
  bind dut probe_if #(.T(my_state_e)) u_prb (.clk(clk), .sig(state));
endmodule
)sv";

  sv::syntax::SourceManager sm;
  auto parsed = sv::syntax::ParseSourceString(sm, "real_spec_bind.sv", kSrc);
  EXPECT_TRUE(parsed.has_value());
  if (!parsed.has_value()) {
    return;
  }
  auto elab = sv::sema::Elaborate(*parsed, {.top_module = "top", .sources = &sm});
  EXPECT_TRUE(elab.has_value());
  if (!elab.has_value()) {
    return;
  }
  // 1. `box#(real)` specialization resolves `real` with width=64, signed=true.
  bool found_real_box = false;
  bool found_depth8_fifo = false;
  for (const auto& [mangled, spec] : elab->class_specializations) {
    if (spec.base_class_name == "box" && spec.args.size() == 1u && spec.args[0].is_type &&
        spec.args[0].type_val.kind == sv::syntax::BaseTypeKind::kReal &&
        spec.args[0].type_val.width == 64u && spec.args[0].type_val.is_signed) {
      found_real_box = true;
    }
    if (spec.base_class_name == "fifo_ref" && spec.args.size() == 2u && !spec.args[1].is_type &&
        spec.args[1].value_val.ToU64().value_or(0) == 8u) {
      found_depth8_fifo = true;
    }
  }
  EXPECT_TRUE(found_real_box);
  EXPECT_TRUE(found_depth8_fifo);

  // 2. `bind dut probe_if #(.T(my_state_e)) u_prb` resolves `T` to 2-bit enum `my_state_e`.
  EXPECT_TRUE(elab->roots.size() == 1u);
  bool found_bound_probe = false;
  if (!elab->roots.empty()) {
    for (const auto& ch : elab->roots[0].children) {
      if (ch.inst_name == "u_dut") {
        for (const auto& bch : ch.children) {
          if (bch.inst_name == "u_prb") {
            for (const auto& p : bch.Ports()) {
              if (p.name == "sig" && p.type.kind == sv::syntax::BaseTypeKind::kEnum &&
                  p.type.width == 2u) {
                found_bound_probe = true;
              }
            }
          }
        }
      }
    }
  }
  EXPECT_TRUE(found_bound_probe);
}

void TestDeepSpecExpansionBudgetAndNestingGuard() {
  std::string src;
  src += "class leaf_c #(type T = int); T val; endclass\n";
  src += "class wrap_c #(type T = int); leaf_c#(T) inner; endclass\n";
  src += "class rec_c #(type T = int); rec_c#(rec_c#(T)) nxt; endclass\n";
  src += "class dummy_c #(int N = 0); logic [7:0] v; endclass\n";
  src += "class target_c; int x; endclass\n";
  src += "module top;\n";
  // Populate > 550 specializations before `wrap_c#(target_c)` to verify the old 512 cap is gone.
  for (int i = 0; i < 560; ++i) {
    src += "  dummy_c#(" + std::to_string(i) + ") d" + std::to_string(i) + ";\n";
  }
  src += "  rec_c#(int) r0;\n";
  src += "  wrap_c#(target_c) w0;\n";
  src += "endmodule\n";

  sv::syntax::SourceManager sm;
  auto parsed = sv::syntax::ParseSourceString(sm, "deep_spec_budget.sv", src);
  EXPECT_TRUE(parsed.has_value());
  if (!parsed.has_value()) {
    return;
  }
  auto elab = sv::sema::Elaborate(*parsed, {.top_module = "top", .sources = &sm});
  EXPECT_TRUE(elab.has_value());
  if (!elab.has_value()) {
    return;
  }
  bool found_leaf_target = false;
  for (const auto& [_, spec] : elab->class_specializations) {
    if (spec.base_class_name == "leaf_c" && spec.args.size() == 1u && spec.args[0].is_type &&
        spec.args[0].type_val.type_name == "target_c") {
      found_leaf_target = true;
    }
  }
  EXPECT_TRUE(found_leaf_target);
}

}  // namespace

int main() {
  TestTypeAndCallFormatting();
  TestMultiUnitDesignIndexOopAndExtern();
  TestTypeResolverStructsCastsAndCalls();
  TestRealClassSpecBindTypeParamAndModuleLocalparam();
  TestDeepSpecExpansionBudgetAndNestingGuard();
  if (g_failures > 0) {
    std::fprintf(stderr, "sema_oop_type_test: %d failure(s)\n", g_failures);
    return 1;
  }
  std::printf("sema_oop_type_test: ALL PASS\n");
  return 0;
}
