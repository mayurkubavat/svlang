#include <cstdio>
#include <memory>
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

void TestParameterizedClassScopedTypes() {
  constexpr const char* kSrc = R"sv(
package scope_pkg;
  class C #(int W = 4);
    typedef logic [W-1:0] vec_t;
  endclass

  class Box #(type T = int);
    typedef T elem_t;
  endclass

  class Plain;
    typedef logic [5:0] plain_t;
  endclass
endpackage

class LocalC #(int W = 4);
  typedef logic [W-1:0] vec_t;
endclass

class Inner #(int W = 8);
  typedef logic [W-1:0] elem_t;
endclass

class Outer #(type T = int);
  typedef T out_t;
  T payload;
endclass

class Holder;
  Outer#(Inner#(6)::elem_t) nested_in_class;
endclass

module top;
  // Multi-variable decl exercises Parser::CloneDataType on scope_class_name & scope_param_args.
  scope_pkg::C#(8)::vec_t a, b;
  LocalC#(8)::vec_t local_v;
  scope_pkg::Box#(logic [15:0])::elem_t pkg_elem;
  scope_pkg::Plain::plain_t plain_v;
  Outer#(Inner#(4)::elem_t) nested_o;
  Outer#(Inner#(4)::elem_t)::out_t nested_out;

  initial begin
    LocalC#(12)::vec_t blk_v;
    blk_v = '0;
  end
endmodule
)sv";

  sv::syntax::SourceManager sm;
  auto parsed = sv::syntax::ParseSourceString(sm, "param_class_scope.sv", kSrc);
  EXPECT_TRUE(parsed.has_value());
  if (!parsed.has_value()) {
    return;
  }

  // 1. AST & CloneDataType & FormatDataType verification on `module top` declarations.
  EXPECT_TRUE(parsed->modules.size() == 1u);
  if (parsed->modules.size() == 1u) {
    const sv::syntax::VarDecl* var_a = nullptr;
    const sv::syntax::VarDecl* var_b = nullptr;
    const sv::syntax::VarDecl* var_local = nullptr;
    const sv::syntax::VarDecl* var_pkg_elem = nullptr;
    const sv::syntax::VarDecl* var_plain = nullptr;
    const sv::syntax::VarDecl* var_nested_o = nullptr;
    const sv::syntax::VarDecl* var_nested_out = nullptr;
    for (const auto& item : parsed->modules[0].items) {
      if (const auto* vd = std::get_if<sv::syntax::VarDecl>(&item.node); vd != nullptr) {
        if (vd->name == "a")
          var_a = vd;
        else if (vd->name == "b")
          var_b = vd;
        else if (vd->name == "local_v")
          var_local = vd;
        else if (vd->name == "pkg_elem")
          var_pkg_elem = vd;
        else if (vd->name == "plain_v")
          var_plain = vd;
        else if (vd->name == "nested_o")
          var_nested_o = vd;
        else if (vd->name == "nested_out")
          var_nested_out = vd;
      }
    }
    EXPECT_TRUE(var_a != nullptr && var_b != nullptr && var_local != nullptr &&
                var_pkg_elem != nullptr && var_plain != nullptr && var_nested_o != nullptr &&
                var_nested_out != nullptr);
    if (var_a != nullptr && var_b != nullptr) {
      EXPECT_TRUE(var_a->type.package_name == "scope_pkg");
      EXPECT_TRUE(var_a->type.scope_segments.size() == 1u);
      EXPECT_TRUE(var_a->type.scope_segments[0].name == "C");
      EXPECT_TRUE(var_a->type.scope_segments[0].param_args.size() == 1u);
      EXPECT_TRUE(var_a->type.type_name == "vec_t");
      EXPECT_TRUE(var_a->type.class_param_args.empty());
      EXPECT_TRUE(sv::sema::FormatDataType(var_a->type) == "scope_pkg::C#(8)::vec_t");

      // Multi-var clone `b` must preserve `scope_segments` and deep-cloned `param_args`.
      EXPECT_TRUE(var_b->type.package_name == "scope_pkg");
      EXPECT_TRUE(var_b->type.scope_segments.size() == 1u);
      EXPECT_TRUE(var_b->type.scope_segments[0].name == "C");
      EXPECT_TRUE(var_b->type.scope_segments[0].param_args.size() == 1u);
      EXPECT_TRUE(var_b->type.type_name == "vec_t");
      EXPECT_TRUE(sv::sema::FormatDataType(var_b->type) == "scope_pkg::C#(8)::vec_t");
    }
    if (var_local != nullptr) {
      EXPECT_TRUE(var_local->type.package_name.empty());
      EXPECT_TRUE(var_local->type.scope_segments.size() == 1u);
      EXPECT_TRUE(var_local->type.scope_segments[0].name == "LocalC");
      EXPECT_TRUE(var_local->type.scope_segments[0].param_args.size() == 1u);
      EXPECT_TRUE(var_local->type.type_name == "vec_t");
      EXPECT_TRUE(sv::sema::FormatDataType(var_local->type) == "LocalC#(8)::vec_t");
    }
    if (var_pkg_elem != nullptr) {
      EXPECT_TRUE(var_pkg_elem->type.package_name == "scope_pkg");
      EXPECT_TRUE(var_pkg_elem->type.scope_segments.size() == 1u);
      EXPECT_TRUE(var_pkg_elem->type.scope_segments[0].name == "Box");
      EXPECT_TRUE(var_pkg_elem->type.scope_segments[0].param_args.size() == 1u);
      EXPECT_TRUE(var_pkg_elem->type.type_name == "elem_t");
      EXPECT_TRUE(sv::sema::FormatDataType(var_pkg_elem->type) ==
                  "scope_pkg::Box#(logic [15:0])::elem_t");
    }
    if (var_plain != nullptr) {
      EXPECT_TRUE(var_plain->type.package_name == "scope_pkg");
      EXPECT_TRUE(var_plain->type.scope_segments.size() == 1u);
      EXPECT_TRUE(var_plain->type.scope_segments[0].name == "Plain");
      EXPECT_TRUE(var_plain->type.scope_segments[0].param_args.empty());
      EXPECT_TRUE(var_plain->type.type_name == "plain_t");
      EXPECT_TRUE(sv::sema::FormatDataType(var_plain->type) == "scope_pkg::Plain::plain_t");
    }
    if (var_nested_o != nullptr) {
      EXPECT_TRUE(sv::sema::FormatDataType(var_nested_o->type) == "Outer#(Inner#(4)::elem_t)");
    }
    if (var_nested_out != nullptr) {
      EXPECT_TRUE(sv::sema::FormatDataType(var_nested_out->type) ==
                  "Outer#(Inner#(4)::elem_t)::out_t");
    }

    // 2. TypeResolver verification.
    const sv::sema::DesignIndex idx = sv::sema::DesignIndex::Build(*parsed);
    const sv::sema::TypeResolver tr(idx);
    const auto* top_mod = idx.FindModule("top");
    EXPECT_TRUE(top_mod != nullptr);
    const sv::sema::ScopeContext top_ctx =
        top_mod != nullptr ? tr.MakeModuleScope(top_mod->id) : sv::sema::ScopeContext{};
    if (var_a != nullptr) {
      const auto rt = tr.ResolveDataType(var_a->type, top_ctx);
      EXPECT_TRUE(rt.kind == sv::syntax::BaseTypeKind::kLogic && rt.width == 8u);
    }
    if (var_local != nullptr) {
      const auto rt = tr.ResolveDataType(var_local->type, top_ctx);
      EXPECT_TRUE(rt.kind == sv::syntax::BaseTypeKind::kLogic && rt.width == 8u);
    }
    if (var_pkg_elem != nullptr) {
      const auto rt = tr.ResolveDataType(var_pkg_elem->type, top_ctx);
      EXPECT_TRUE(rt.kind == sv::syntax::BaseTypeKind::kLogic && rt.width == 16u);
    }
    if (var_plain != nullptr) {
      const auto rt = tr.ResolveDataType(var_plain->type, top_ctx);
      EXPECT_TRUE(rt.kind == sv::syntax::BaseTypeKind::kLogic && rt.width == 6u);
    }
    if (var_nested_out != nullptr) {
      const auto rt = tr.ResolveDataType(var_nested_out->type, top_ctx);
      EXPECT_TRUE(rt.kind == sv::syntax::BaseTypeKind::kLogic && rt.width == 4u);
    }
  }

  // 3. Elaborate specialization discovery + resolved signal widths/types.
  auto elab = sv::sema::Elaborate(*parsed, {.top_module = "top", .sources = &sm});
  EXPECT_TRUE(elab.has_value());
  if (!elab.has_value()) {
    return;
  }
  EXPECT_TRUE(elab->roots.size() == 1u);
  if (!elab->roots.empty()) {
    auto find_sig = [&](std::string_view name) -> const sv::sema::ElaboratedSignal* {
      for (const auto& s : elab->roots[0].Signals()) {
        if (s.name == name) {
          return &s;
        }
      }
      return nullptr;
    };
    const auto* sa = find_sig("a");
    const auto* sb = find_sig("b");
    const auto* sl = find_sig("local_v");
    const auto* spe = find_sig("pkg_elem");
    const auto* sp = find_sig("plain_v");
    const auto* sno = find_sig("nested_out");
    EXPECT_TRUE(sa != nullptr && sb != nullptr && sl != nullptr && spe != nullptr &&
                sp != nullptr && sno != nullptr);
    if (sa != nullptr) {
      EXPECT_TRUE(sa->type.kind == sv::syntax::BaseTypeKind::kLogic && sa->type.width == 8u);
    }
    if (sb != nullptr) {
      EXPECT_TRUE(sb->type.kind == sv::syntax::BaseTypeKind::kLogic && sb->type.width == 8u);
    }
    if (sl != nullptr) {
      EXPECT_TRUE(sl->type.kind == sv::syntax::BaseTypeKind::kLogic && sl->type.width == 8u);
    }
    if (spe != nullptr) {
      EXPECT_TRUE(spe->type.kind == sv::syntax::BaseTypeKind::kLogic && spe->type.width == 16u);
    }
    if (sp != nullptr) {
      EXPECT_TRUE(sp->type.kind == sv::syntax::BaseTypeKind::kLogic && sp->type.width == 6u);
    }
    if (sno != nullptr) {
      EXPECT_TRUE(sno->type.kind == sv::syntax::BaseTypeKind::kLogic && sno->type.width == 4u);
    }
  }

  // Verify discovered class specializations include:
  //   C#(8), LocalC#(8), LocalC#(12) (from initial block), Box#(logic [15:0]),
  //   Inner#(4), Outer#(logic [3:0]), Inner#(6), Outer#(logic [5:0]) (from Holder class body).
  bool found_pkg_c8 = false;
  bool found_local_c8 = false;
  bool found_local_c12 = false;
  bool found_box_16 = false;
  bool found_inner_4 = false;
  bool found_outer_4 = false;
  bool found_inner_6 = false;
  bool found_outer_6 = false;
  for (const auto& [_, spec] : elab->class_specializations) {
    if (spec.base_class_name == "C" && spec.args.size() == 1u && !spec.args[0].is_type &&
        spec.args[0].value_val.ToU64().value_or(0) == 8u) {
      found_pkg_c8 = true;
    }
    if (spec.base_class_name == "LocalC" && spec.args.size() == 1u && !spec.args[0].is_type) {
      const uint64_t w = spec.args[0].value_val.ToU64().value_or(0);
      if (w == 8u)
        found_local_c8 = true;
      if (w == 12u)
        found_local_c12 = true;
    }
    if (spec.base_class_name == "Box" && spec.args.size() == 1u && spec.args[0].is_type &&
        spec.args[0].type_val.kind == sv::syntax::BaseTypeKind::kLogic &&
        spec.args[0].type_val.width == 16u) {
      found_box_16 = true;
    }
    if (spec.base_class_name == "Inner" && spec.args.size() == 1u && !spec.args[0].is_type) {
      const uint64_t w = spec.args[0].value_val.ToU64().value_or(0);
      if (w == 4u)
        found_inner_4 = true;
      if (w == 6u)
        found_inner_6 = true;
    }
    if (spec.base_class_name == "Outer" && spec.args.size() == 1u && spec.args[0].is_type &&
        spec.args[0].type_val.kind == sv::syntax::BaseTypeKind::kLogic) {
      if (spec.args[0].type_val.width == 4u)
        found_outer_4 = true;
      if (spec.args[0].type_val.width == 6u)
        found_outer_6 = true;
    }
  }
  EXPECT_TRUE(found_pkg_c8);
  EXPECT_TRUE(found_local_c8);
  EXPECT_TRUE(found_local_c12);
  EXPECT_TRUE(found_box_16);
  EXPECT_TRUE(found_inner_4);
  EXPECT_TRUE(found_outer_4);
  EXPECT_TRUE(found_inner_6);
  EXPECT_TRUE(found_outer_6);
}

void TestSelfNestedAndMultiSegmentClassScopes() {
  constexpr const char* kSrc = R"sv(
class Box #(type T = int);
  typedef T elem_t;
  T val;
endclass

class Wrap #(type T = logic [3:0]);
  typedef struct packed {
    T hi;
    T lo;
  } pair_t;
  T item;
endclass

class SelfHolder;
  Box#(Box#(logic [9:0])::elem_t) box_in_cls;
  Wrap#(Wrap#(logic [5:0])::pair_t) wrap_in_cls;
endclass

class Outer #(int A = 1);
  typedef logic [A-1:0] outer_t;
  class Inner #(int B = 2);
    typedef logic [A+B-1:0] sum_t;
    typedef logic [B-1:0] inner_t;
    typedef outer_t copy_outer_t;
  endclass
endclass

class MultiHolder;
  Outer#(3)::Inner#(5)::sum_t in_cls_sum;
endclass

module top;
  Box#(Box#(logic [7:0])::elem_t) self_box_handle;
  Box#(Box#(logic [7:0])::elem_t)::elem_t self_box_elem;
  Wrap#(Wrap#(logic [7:0])::pair_t)::pair_t double_wrap_pair;

  Outer#(4)::Inner::sum_t ms_def_sum;
  Outer#(4)::Inner::inner_t ms_def_inner;
  Outer#(4)::Inner#(8)::sum_t ms_both_sum, ms_both_sum_clone;
  Outer#(4)::Inner#(8)::inner_t ms_both_inner;
  Outer#(4)::Inner#(8)::copy_outer_t ms_copy_outer;
  Outer::Inner#(8)::sum_t ms_outer_def_sum;
endmodule
)sv";

  sv::syntax::SourceManager sm;
  auto parsed = sv::syntax::ParseSourceString(sm, "self_nested_multi_seg.sv", kSrc);
  EXPECT_TRUE(parsed.has_value());
  if (!parsed.has_value()) {
    return;
  }

  // 1. AST structure, CloneDataType, FormatDataType, and TypeResolver checks.
  EXPECT_TRUE(parsed->modules.size() == 1u);
  if (parsed->modules.size() == 1u) {
    auto find_var = [&](std::string_view name) -> const sv::syntax::VarDecl* {
      for (const auto& item : parsed->modules[0].items) {
        if (const auto* vd = std::get_if<sv::syntax::VarDecl>(&item.node);
            vd != nullptr && vd->name == name) {
          return vd;
        }
      }
      return nullptr;
    };
    const auto* v_self_elem = find_var("self_box_elem");
    const auto* v_double_wrap = find_var("double_wrap_pair");
    const auto* v_def_sum = find_var("ms_def_sum");
    const auto* v_def_inner = find_var("ms_def_inner");
    const auto* v_both_sum = find_var("ms_both_sum");
    const auto* v_both_sum_clone = find_var("ms_both_sum_clone");
    const auto* v_both_inner = find_var("ms_both_inner");
    const auto* v_copy_outer = find_var("ms_copy_outer");
    const auto* v_outer_def_sum = find_var("ms_outer_def_sum");
    EXPECT_TRUE(v_self_elem != nullptr && v_double_wrap != nullptr && v_def_sum != nullptr &&
                v_def_inner != nullptr && v_both_sum != nullptr && v_both_sum_clone != nullptr &&
                v_both_inner != nullptr && v_copy_outer != nullptr && v_outer_def_sum != nullptr);

    if (v_def_sum != nullptr) {
      EXPECT_TRUE(v_def_sum->type.scope_segments.size() == 2u);
      EXPECT_TRUE(v_def_sum->type.scope_segments[0].name == "Outer");
      EXPECT_TRUE(v_def_sum->type.scope_segments[0].param_args.size() == 1u);
      EXPECT_TRUE(v_def_sum->type.scope_segments[1].name == "Inner");
      EXPECT_TRUE(v_def_sum->type.scope_segments[1].param_args.empty());
      EXPECT_TRUE(sv::sema::FormatDataType(v_def_sum->type) == "Outer#(4)::Inner::sum_t");
    }
    if (v_both_sum != nullptr && v_both_sum_clone != nullptr) {
      EXPECT_TRUE(v_both_sum->type.scope_segments.size() == 2u);
      EXPECT_TRUE(v_both_sum->type.scope_segments[0].name == "Outer");
      EXPECT_TRUE(v_both_sum->type.scope_segments[0].param_args.size() == 1u);
      EXPECT_TRUE(v_both_sum->type.scope_segments[1].name == "Inner");
      EXPECT_TRUE(v_both_sum->type.scope_segments[1].param_args.size() == 1u);
      EXPECT_TRUE(sv::sema::FormatDataType(v_both_sum->type) == "Outer#(4)::Inner#(8)::sum_t");
      EXPECT_TRUE(sv::sema::FormatDataType(v_both_sum_clone->type) ==
                  "Outer#(4)::Inner#(8)::sum_t");
    }
    if (v_outer_def_sum != nullptr) {
      EXPECT_TRUE(sv::sema::FormatDataType(v_outer_def_sum->type) == "Outer::Inner#(8)::sum_t");
    }

    const sv::sema::DesignIndex idx = sv::sema::DesignIndex::Build(*parsed);
    const sv::sema::TypeResolver tr(idx);
    const auto* top_mod = idx.FindModule("top");
    const sv::sema::ScopeContext top_ctx =
        top_mod != nullptr ? tr.MakeModuleScope(top_mod->id) : sv::sema::ScopeContext{};

    if (v_self_elem != nullptr) {
      const auto rt = tr.ResolveDataType(v_self_elem->type, top_ctx);
      EXPECT_TRUE(rt.kind == sv::syntax::BaseTypeKind::kLogic && rt.width == 8u);
    }
    if (v_double_wrap != nullptr) {
      const auto rt = tr.ResolveDataType(v_double_wrap->type, top_ctx);
      EXPECT_TRUE(rt.kind == sv::syntax::BaseTypeKind::kStructPacked && rt.width == 32u);
    }
    if (v_def_sum != nullptr) {
      const auto rt = tr.ResolveDataType(v_def_sum->type, top_ctx);
      EXPECT_TRUE(rt.kind == sv::syntax::BaseTypeKind::kLogic && rt.width == 6u);
    }
    if (v_def_inner != nullptr) {
      const auto rt = tr.ResolveDataType(v_def_inner->type, top_ctx);
      EXPECT_TRUE(rt.kind == sv::syntax::BaseTypeKind::kLogic && rt.width == 2u);
    }
    if (v_both_sum != nullptr) {
      const auto rt = tr.ResolveDataType(v_both_sum->type, top_ctx);
      EXPECT_TRUE(rt.kind == sv::syntax::BaseTypeKind::kLogic && rt.width == 12u);
    }
    if (v_both_inner != nullptr) {
      const auto rt = tr.ResolveDataType(v_both_inner->type, top_ctx);
      EXPECT_TRUE(rt.kind == sv::syntax::BaseTypeKind::kLogic && rt.width == 8u);
    }
    if (v_copy_outer != nullptr) {
      const auto rt = tr.ResolveDataType(v_copy_outer->type, top_ctx);
      EXPECT_TRUE(rt.kind == sv::syntax::BaseTypeKind::kLogic && rt.width == 4u);
    }
    if (v_outer_def_sum != nullptr) {
      const auto rt = tr.ResolveDataType(v_outer_def_sum->type, top_ctx);
      EXPECT_TRUE(rt.kind == sv::syntax::BaseTypeKind::kLogic && rt.width == 9u);
    }
  }

  // 2. Elaborate resolved signal widths and specialization discovery.
  auto elab = sv::sema::Elaborate(*parsed, {.top_module = "top", .sources = &sm});
  EXPECT_TRUE(elab.has_value());
  if (!elab.has_value()) {
    return;
  }
  EXPECT_TRUE(elab->roots.size() == 1u);
  if (!elab->roots.empty()) {
    auto find_sig = [&](std::string_view name) -> const sv::sema::ElaboratedSignal* {
      for (const auto& s : elab->roots[0].Signals()) {
        if (s.name == name) {
          return &s;
        }
      }
      return nullptr;
    };
    const auto* s_box_h = find_sig("self_box_handle");
    const auto* s_box_e = find_sig("self_box_elem");
    const auto* s_wrap = find_sig("double_wrap_pair");
    const auto* s_def_sum = find_sig("ms_def_sum");
    const auto* s_def_inner = find_sig("ms_def_inner");
    const auto* s_both_sum = find_sig("ms_both_sum");
    const auto* s_both_sum_clone = find_sig("ms_both_sum_clone");
    const auto* s_both_inner = find_sig("ms_both_inner");
    const auto* s_copy_outer = find_sig("ms_copy_outer");
    const auto* s_outer_def_sum = find_sig("ms_outer_def_sum");

    EXPECT_TRUE(s_box_h != nullptr && s_box_h->type.type_name.find("#(") != std::string::npos);
    EXPECT_TRUE(s_box_e != nullptr && s_box_e->type.kind == sv::syntax::BaseTypeKind::kLogic &&
                s_box_e->type.width == 8u);
    EXPECT_TRUE(s_wrap != nullptr && s_wrap->type.kind == sv::syntax::BaseTypeKind::kStructPacked &&
                s_wrap->type.width == 32u);
    EXPECT_TRUE(s_def_sum != nullptr && s_def_sum->type.width == 6u);
    EXPECT_TRUE(s_def_inner != nullptr && s_def_inner->type.width == 2u);
    EXPECT_TRUE(s_both_sum != nullptr && s_both_sum->type.width == 12u);
    EXPECT_TRUE(s_both_sum_clone != nullptr && s_both_sum_clone->type.width == 12u);
    EXPECT_TRUE(s_both_inner != nullptr && s_both_inner->type.width == 8u);
    EXPECT_TRUE(s_copy_outer != nullptr && s_copy_outer->type.width == 4u);
    EXPECT_TRUE(s_outer_def_sum != nullptr && s_outer_def_sum->type.width == 9u);
  }

  // Verify discovered specializations from both Elaborator and SpecDiscoverer:
  //   Box#(logic [7:0]), Box#(logic [9:0]), Wrap#(logic [7:0]), Wrap#(struct 16b),
  //   Wrap#(logic [5:0]), Wrap#(struct 12b), Outer#(4), Outer#(3),
  //   Outer::Inner#(2), Outer::Inner#(8), Outer::Inner#(5).
  bool found_box_8 = false;
  bool found_box_10 = false;
  bool found_wrap_8 = false;
  bool found_wrap_16 = false;
  bool found_wrap_6 = false;
  bool found_wrap_12 = false;
  bool found_outer_4 = false;
  bool found_outer_3 = false;
  bool found_inner_2 = false;
  bool found_inner_8 = false;
  bool found_inner_5 = false;
  for (const auto& [_, spec] : elab->class_specializations) {
    if (spec.base_class_name == "Box" && spec.args.size() == 1u && spec.args[0].is_type) {
      if (spec.args[0].type_val.width == 8u)
        found_box_8 = true;
      if (spec.args[0].type_val.width == 10u)
        found_box_10 = true;
    }
    if (spec.base_class_name == "Wrap" && spec.args.size() == 1u && spec.args[0].is_type) {
      if (spec.args[0].type_val.width == 8u)
        found_wrap_8 = true;
      if (spec.args[0].type_val.width == 16u)
        found_wrap_16 = true;
      if (spec.args[0].type_val.width == 6u)
        found_wrap_6 = true;
      if (spec.args[0].type_val.width == 12u)
        found_wrap_12 = true;
    }
    if (spec.base_class_name == "Outer" && spec.args.size() == 1u && !spec.args[0].is_type) {
      const uint64_t v = spec.args[0].value_val.ToU64().value_or(0);
      if (v == 4u)
        found_outer_4 = true;
      if (v == 3u)
        found_outer_3 = true;
    }
    if (spec.base_class_name == "Outer::Inner" && spec.args.size() == 1u && !spec.args[0].is_type) {
      const uint64_t v = spec.args[0].value_val.ToU64().value_or(0);
      if (v == 2u)
        found_inner_2 = true;
      if (v == 8u)
        found_inner_8 = true;
      if (v == 5u)
        found_inner_5 = true;
    }
  }
  EXPECT_TRUE(found_box_8);
  EXPECT_TRUE(found_box_10);
  EXPECT_TRUE(found_wrap_8);
  EXPECT_TRUE(found_wrap_16);
  EXPECT_TRUE(found_wrap_6);
  EXPECT_TRUE(found_wrap_12);
  EXPECT_TRUE(found_outer_4);
  EXPECT_TRUE(found_outer_3);
  EXPECT_TRUE(found_inner_2);
  EXPECT_TRUE(found_inner_8);
  EXPECT_TRUE(found_inner_5);
}

void TestPartitionCacheInvalidationOnScopeParamArgs() {
  auto make_src = [](std::string_view scope_decl, std::string_view other_pkg_width,
                     std::string_view c_default_w = "4", std::string_view c_typedef_msb = "W-1",
                     std::string_view nested_typedef_msb = "A+B-1") {
    return "package other_pkg;\n"
           "  typedef logic [" +
           std::string(other_pkg_width) +
           ":0] t;\n"
           "endpackage\n"
           "package cls_pkg;\n"
           "  class C #(int W = " +
           std::string(c_default_w) +
           ");\n"
           "    typedef logic [" +
           std::string(c_typedef_msb) +
           ":0] vec_t;\n"
           "  endclass\n"
           "  class D #(int W = 4);\n"
           "    typedef logic [W*2-1:0] vec_t;\n"
           "  endclass\n"
           "  class Box #(type T = int);\n"
           "    typedef T elem_t;\n"
           "  endclass\n"
           "  class Outer #(int A = 1);\n"
           "    class Inner #(int B = 2);\n"
           "      typedef logic [" +
           std::string(nested_typedef_msb) +
           ":0] sum_t;\n"
           "    endclass\n"
           "  endclass\n"
           "endpackage\n"
           "module scope_child;\n"
           "  " +
           std::string(scope_decl) +
           " sig;\n"
           "  cls_pkg::C#()::vec_t def_sig;\n"
           "  cls_pkg::Outer#(4)::Inner#(2)::sum_t nested_sig;\n"
           "endmodule\n"
           "module pkg_child;\n"
           "  cls_pkg::Box#(other_pkg::t)::elem_t p_sig;\n"
           "endmodule\n"
           "module stable_child;\n"
           "  logic [3:0] keep;\n"
           "endmodule\n"
           "module tb_top;\n"
           "  scope_child u_scope();\n"
           "  pkg_child u_pkg();\n"
           "  stable_child u_stable();\n"
           "endmodule\n";
  };

  sv::sema::PartitionedElabCache cache;
  auto run = [&](const std::string& src) {
    sv::syntax::SourceManager sm;
    auto cu = sv::syntax::ParseSourceString(sm, "part_scope.sv", src);
    EXPECT_TRUE(cu.has_value());
    auto cu_ptr = std::make_shared<sv::syntax::CompilationUnit>(std::move(*cu));
    return sv::sema::Elaborate(cu_ptr, {.top_module = "tb_top", .partition_cache = &cache});
  };
  auto child_sig_width = [](const sv::sema::ElaboratedDesign& d, std::string_view inst,
                            std::string_view sig) -> uint32_t {
    if (d.roots.empty()) {
      return 0u;
    }
    for (const auto& ch : d.roots[0].children) {
      if (ch.inst_name == inst) {
        for (const auto& s : ch.Signals()) {
          if (s.name == sig) {
            return s.type.width;
          }
        }
      }
    }
    return 0u;
  };

  // 1. Cold run: C#(8)::vec_t (8b), C#()::vec_t (4b), Outer#(4)::Inner#(2)::sum_t (6b),
  //    and Box#(other_pkg::t)::elem_t (8b).
  auto e1 = run(make_src("cls_pkg::C#(8)::vec_t", "7"));
  EXPECT_TRUE(e1.has_value());
  if (!e1.has_value()) {
    return;
  }
  EXPECT_TRUE(e1->partition_cache_hits == 0u);
  EXPECT_TRUE(child_sig_width(*e1, "u_scope", "sig") == 8u);
  EXPECT_TRUE(child_sig_width(*e1, "u_scope", "def_sig") == 4u);
  EXPECT_TRUE(child_sig_width(*e1, "u_scope", "nested_sig") == 6u);
  EXPECT_TRUE(child_sig_width(*e1, "u_pkg", "p_sig") == 8u);

  // 2. Edit scope_param_args: C#(8)::vec_t -> C#(16)::vec_t. Must invalidate `u_scope` (and root)
  //    while hitting cache for `u_pkg` and `u_stable`.
  auto e2 = run(make_src("cls_pkg::C#(16)::vec_t", "7"));
  EXPECT_TRUE(e2.has_value());
  if (!e2.has_value()) {
    return;
  }
  EXPECT_TRUE(e2->partition_cache_invalidations >= 1u);
  EXPECT_TRUE(e2->partition_cache_hits >= 2u);
  EXPECT_TRUE(child_sig_width(*e2, "u_scope", "sig") == 16u);
  EXPECT_TRUE(child_sig_width(*e2, "u_pkg", "p_sig") == 8u);

  // 3. Edit scope class name with same arg: C#(16)::vec_t -> D#(16)::vec_t (32 bits).
  auto e3 = run(make_src("cls_pkg::D#(16)::vec_t", "7"));
  EXPECT_TRUE(e3.has_value());
  if (!e3.has_value()) {
    return;
  }
  EXPECT_TRUE(e3->partition_cache_invalidations >= 1u);
  EXPECT_TRUE(e3->partition_cache_hits >= 2u);
  EXPECT_TRUE(child_sig_width(*e3, "u_scope", "sig") == 32u);

  // 4. Edit referenced package inside scope_param_args (`other_pkg::t`: 8b -> 16b).
  //    Must invalidate `u_pkg` while hitting cache for `u_scope` and `u_stable`.
  auto e4 = run(make_src("cls_pkg::D#(16)::vec_t", "15"));
  EXPECT_TRUE(e4.has_value());
  if (!e4.has_value()) {
    return;
  }
  EXPECT_TRUE(e4->partition_cache_invalidations >= 1u);
  EXPECT_TRUE(e4->partition_cache_hits >= 2u);
  EXPECT_TRUE(child_sig_width(*e4, "u_scope", "sig") == 32u);
  EXPECT_TRUE(child_sig_width(*e4, "u_pkg", "p_sig") == 16u);

  // 5. Edit `cls_pkg::C`'s typedef body (`W-1` -> `W+1`) with instantiating module unchanged:
  //    must invalidate `u_scope` (`def_sig`: 4b -> 6b) while `u_stable` stays cached.
  auto e5 = run(make_src("cls_pkg::D#(16)::vec_t", "15", "4", "W+1", "A+B-1"));
  EXPECT_TRUE(e5.has_value());
  if (!e5.has_value()) {
    return;
  }
  EXPECT_TRUE(e5->partition_cache_invalidations >= 1u);
  EXPECT_TRUE(e5->partition_cache_hits >= 1u);
  EXPECT_TRUE(child_sig_width(*e5, "u_scope", "def_sig") == 6u);

  // 6. Edit `cls_pkg::C`'s default parameter (`W = 4` -> `W = 10`) with module unchanged:
  //    must invalidate `u_scope` (`def_sig`: 6b -> 12b) while `u_stable` stays cached.
  auto e6 = run(make_src("cls_pkg::D#(16)::vec_t", "15", "10", "W+1", "A+B-1"));
  EXPECT_TRUE(e6.has_value());
  if (!e6.has_value()) {
    return;
  }
  EXPECT_TRUE(e6->partition_cache_invalidations >= 1u);
  EXPECT_TRUE(e6->partition_cache_hits >= 1u);
  EXPECT_TRUE(child_sig_width(*e6, "u_scope", "def_sig") == 12u);

  // 7. Edit nested class typedef (`cls_pkg::Outer::Inner::sum_t`: `A+B-1` -> `A+B+1`) with
  //    module unchanged: must invalidate `u_scope` (`nested_sig`: 6b -> 8b) while `u_stable`
  //    stays cached.
  auto e7 = run(make_src("cls_pkg::D#(16)::vec_t", "15", "10", "W+1", "A+B+1"));
  EXPECT_TRUE(e7.has_value());
  if (!e7.has_value()) {
    return;
  }
  EXPECT_TRUE(e7->partition_cache_invalidations >= 1u);
  EXPECT_TRUE(e7->partition_cache_hits >= 1u);
  EXPECT_TRUE(child_sig_width(*e7, "u_scope", "nested_sig") == 8u);
}

void TestNestedParamClassHandleEnclosingEnvAndLosslessScopeChain() {
  const char* src = R"sv(
package l3_pkg;
  class Box #(type T = int);
    typedef T elem_t;
  endclass

  class Wrap #(type U = logic);
    typedef U out_t;
  endclass

  class Outer #(int A = 1);
    class Inner #(int B = A, int C = A + B);
      typedef logic [C-1:0] vec_t;
      vec_t data;
    endclass
  endclass

  class Holder #(type H = Outer#(6)::Inner);
    H handle_field;
  endclass
endpackage

module child_mod #(type P = logic);
  P sig;
endmodule

module tb_l3_nested;
  import l3_pkg::*;

  // Nested parameterized class handles preserving enclosing `Outer#(4)` env:
  // `B` defaults to `A = 4`, `C` defaults to `A + B = 8`.
  Outer#(4)::Inner h_def;
  // Overriding `B = 8` must still see enclosing `A = 4` -> `C = 12`.
  Outer#(4)::Inner#(8) h_ov;
  // Default `Holder#()` uses `Outer#(6)::Inner` -> `B = 6, C = 12` via SpecDiscoverer.
  Holder#() h_holder;

  // Parameterized class-scoped typedefs passed as type arguments (IdentExpr::scope_chain):
  Wrap#(Box#(logic [7:0])::elem_t)::out_t s_box8;
  Wrap#(Outer#(4)::Inner#(8)::vec_t)::out_t s_nested12;
  Wrap#(Outer#(4)::Inner)::out_t h_wrapped;

  // Module type parameter override using parameterized class-scoped typedef:
  child_mod #(.P(Box#(logic [11:0])::elem_t)) u_child();
endmodule
)sv";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto cu = sv::syntax::ParseSourceString(sm, "l3_nested_env.sv", src, {}, {}, &diags);
  EXPECT_TRUE(cu.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!cu.has_value()) {
    return;
  }

  sv::sema::ElaborateOptions opts;
  opts.top_module = "tb_l3_nested";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*cu, opts);
  EXPECT_TRUE(elab.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!elab.has_value() || elab->roots.empty()) {
    return;
  }

  auto find_sig = [&](const sv::sema::ElaboratedInstance& inst,
                      std::string_view name) -> const sv::sema::ElaboratedSignal* {
    for (const auto& s : inst.Signals()) {
      if (s.name == name) {
        return &s;
      }
    }
    return nullptr;
  };

  const sv::sema::ElaboratedInstance& top = elab->roots[0];
  const auto* h_def = find_sig(top, "h_def");
  const auto* h_ov = find_sig(top, "h_ov");
  const auto* h_wrapped = find_sig(top, "h_wrapped");
  const auto* s_box8 = find_sig(top, "s_box8");
  const auto* s_nested12 = find_sig(top, "s_nested12");
  EXPECT_TRUE(h_def != nullptr && h_ov != nullptr && h_wrapped != nullptr);
  EXPECT_TRUE(s_box8 != nullptr && s_nested12 != nullptr);
  if (h_def != nullptr) {
    const auto sit = elab->class_specializations.find(h_def->type.type_name);
    EXPECT_TRUE(sit != elab->class_specializations.end());
    if (sit != elab->class_specializations.end()) {
      EXPECT_TRUE(sit->second.args.size() == 2u);
      if (sit->second.args.size() == 2u) {
        EXPECT_TRUE(sit->second.args[0].value_val.ToU64() == std::optional<uint64_t>{4u});
        EXPECT_TRUE(sit->second.args[1].value_val.ToU64() == std::optional<uint64_t>{8u});
      }
    }
  }
  if (h_ov != nullptr) {
    const auto sit = elab->class_specializations.find(h_ov->type.type_name);
    EXPECT_TRUE(sit != elab->class_specializations.end());
    if (sit != elab->class_specializations.end()) {
      EXPECT_TRUE(sit->second.args.size() == 2u);
      if (sit->second.args.size() == 2u) {
        EXPECT_TRUE(sit->second.args[0].value_val.ToU64() == std::optional<uint64_t>{8u});
        EXPECT_TRUE(sit->second.args[1].value_val.ToU64() == std::optional<uint64_t>{12u});
      }
    }
  }
  if (h_wrapped != nullptr && h_def != nullptr) {
    EXPECT_TRUE(h_wrapped->type.type_name == h_def->type.type_name);
  }
  if (s_box8 != nullptr) {
    EXPECT_TRUE(s_box8->type.width == 8u);
  }
  if (s_nested12 != nullptr) {
    EXPECT_TRUE(s_nested12->type.width == 12u);
  }
  // Verify `Holder#()` discovered `Outer::Inner#(6, 12)` via `SpecDiscoverer::ResolveSimpleType`.
  bool found_inner_6_12 = false;
  for (const auto& [mangled, spec] : elab->class_specializations) {
    (void)mangled;
    if (spec.base_class_name.ends_with("Outer::Inner") && spec.args.size() == 2u &&
        spec.args[0].value_val.ToU64() == std::optional<uint64_t>{6u} &&
        spec.args[1].value_val.ToU64() == std::optional<uint64_t>{12u}) {
      found_inner_6_12 = true;
    }
  }
  EXPECT_TRUE(found_inner_6_12);

  // Verify `u_child.sig` resolved `Box#(logic [11:0])::elem_t` to 12 bits.
  bool checked_child = false;
  for (const auto& ch : top.children) {
    if (ch.inst_name == "u_child") {
      const auto* csig = find_sig(ch, "sig");
      EXPECT_TRUE(csig != nullptr && csig->type.width == 12u);
      checked_child = true;
    }
  }
  EXPECT_TRUE(checked_child);

  // Verify `TypeResolver` also resolves `Wrap#(Box#(logic [7:0])::elem_t)::out_t` and
  // `Wrap#(Outer#(4)::Inner#(8)::vec_t)::out_t` losslessly through `IdentExpr::scope_chain`.
  const sv::sema::DesignIndex idx = sv::sema::DesignIndex::Build(*cu);
  const sv::sema::TypeResolver tr(idx);
  const sv::sema::ModuleSymbol* top_mod = idx.FindModule("tb_l3_nested");
  EXPECT_TRUE(top_mod != nullptr);
  if (top_mod != nullptr) {
    const sv::sema::ScopeContext mctx = tr.MakeModuleScope(top_mod->id);
    for (const auto& item : top_mod->decl->items) {
      const auto* vd = std::get_if<sv::syntax::VarDecl>(&item.node);
      if (vd == nullptr) {
        continue;
      }
      if (vd->name == "s_box8") {
        const sv::sema::ResolvedType rt = tr.ResolveDataType(vd->type, mctx);
        EXPECT_TRUE(rt.width == 8u);
      } else if (vd->name == "s_nested12") {
        const sv::sema::ResolvedType rt = tr.ResolveDataType(vd->type, mctx);
        EXPECT_TRUE(rt.width == 12u);
      }
    }
  }
}

void TestEnclosingLocalparamsMidClassAndScanExprScopeChain() {
  const char* src = R"sv(
package l3_mid_pkg;
  class Box #(type T = int);
    typedef T elem_t;
  endclass

  class Outer #(int A = 1);
    localparam int LA = A * 2;
    typedef logic [LA-1:0] outer_t;

    class Inner #(int B = LA, type T = outer_t);
      static function int get_b();
        return B;
      endfunction
    endclass

    class Mid;
      localparam int LM = LA + 3;
      typedef logic [LM-1:0] mid_t;

      class Deep #(int K = LM, type MT = mid_t);
        static function int get_k();
          return K;
        endfunction
      endclass
    endclass
  endclass

  class Carrier #(type U = Outer#(4)::Inner, type V = Outer#(4)::Mid::Deep);
    U u_fld;
    V v_fld;
    function int run();
      int x;
      x = Outer#(5)::Mid::Deep#()::get_k();
      x = x + $bits(Box#(logic [9:0])::elem_t);
      return x;
    endfunction
  endclass

  class ExprCaller #(type T = logic);
    static function int probe();
      return $bits(T);
    endfunction
  endclass
endpackage

module tb_l3_mid;
  import l3_mid_pkg::*;
  Carrier#() c_inst;
  int r;
  initial begin
    r = Outer#(7)::Inner#()::get_b() + ExprCaller#(Box#(logic [13:0])::elem_t)::probe();
  end
endmodule
)sv";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto cu = sv::syntax::ParseSourceString(sm, "l3_mid_env.sv", src, {}, {}, &diags);
  EXPECT_TRUE(cu.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!cu.has_value()) {
    return;
  }

  sv::sema::ElaborateOptions opts;
  opts.top_module = "tb_l3_mid";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*cu, opts);
  EXPECT_TRUE(elab.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!elab.has_value()) {
    return;
  }

  // 1. `Outer#(4)::Inner` (from `Carrier#()` default `U`): LA=8, outer_t=logic[7:0].
  bool found_inner_8 = false;
  // 2. `Outer#(4)::Mid::Deep` (from `Carrier#()` default `V`): LA=8, LM=11, mid_t=logic[10:0].
  bool found_deep_11 = false;
  // 3. `Outer#(5)::Mid::Deep#()` (from `Carrier::run` `ScanExpr`): LA=10, LM=13, mid_t=logic[12:0].
  bool found_deep_13 = false;
  // 4. `Outer#(7)::Inner#()` (from `tb_l3_mid` initial `ScanExpr`): LA=14, outer_t=logic[13:0].
  bool found_inner_14 = false;
  // 5. `Box#(logic [13:0])` (from nested `ExprCaller#(Box#(logic [13:0])::elem_t)::probe()`).
  bool found_box_14 = false;

  for (const auto& [mangled, spec] : elab->class_specializations) {
    (void)mangled;
    if (spec.base_class_name.ends_with("Outer::Inner") && spec.args.size() == 2u &&
        !spec.args[0].is_type && spec.args[1].is_type) {
      const auto b_val = spec.args[0].value_val.ToU64();
      const uint32_t t_w = spec.args[1].type_val.width;
      if (b_val == std::optional<uint64_t>{8u} && t_w == 8u) {
        found_inner_8 = true;
      }
      if (b_val == std::optional<uint64_t>{14u} && t_w == 14u) {
        found_inner_14 = true;
      }
    }
    if (spec.base_class_name.ends_with("Outer::Mid::Deep") && spec.args.size() == 2u &&
        !spec.args[0].is_type && spec.args[1].is_type) {
      const auto k_val = spec.args[0].value_val.ToU64();
      const uint32_t mt_w = spec.args[1].type_val.width;
      if (k_val == std::optional<uint64_t>{11u} && mt_w == 11u) {
        found_deep_11 = true;
      }
      if (k_val == std::optional<uint64_t>{13u} && mt_w == 13u) {
        found_deep_13 = true;
      }
    }
    if (spec.base_class_name.ends_with("Box") && spec.args.size() == 1u && spec.args[0].is_type &&
        spec.args[0].type_val.width == 14u) {
      found_box_14 = true;
    }
  }
  EXPECT_TRUE(found_inner_8);
  EXPECT_TRUE(found_deep_11);
  EXPECT_TRUE(found_deep_13);
  EXPECT_TRUE(found_inner_14);
  EXPECT_TRUE(found_box_14);
}

void TestClassConstTableImportsTypedefsAndNamespaceIsolation() {
  const char* src = R"sv(
package dup;
  localparam int V = 100;
endpackage

package holder;
  class dup;
    localparam int V = 200;
  endclass
endpackage

package cls_const_pkg;
  class SimpleCfg;
    localparam int WIDTH = 24;
    typedef logic [WIDTH-1:0] word_t;
    typedef enum int { MODE_A = 11, MODE_B = 22 } mode_e;
  endclass

  class ParamCfg #(int N = 4);
    localparam int DOUBLED = N * 2;
    typedef logic [DOUBLED-1:0] data_t;

    class Inner #(int M = DOUBLED);
      localparam int SUM = DOUBLED + M;
      typedef logic [SUM-1:0] wide_t;
    endclass
  endclass

  typedef ParamCfg#(8) pcfg8_t;
endpackage

module mod_wild_import;
  import cls_const_pkg::*;
  import holder::*;

  localparam int FROM_WILD_CLS = SimpleCfg::WIDTH;
  localparam int FROM_WILD_ENUM = SimpleCfg::MODE_B;
  localparam int FROM_WILD_BITS = $bits(SimpleCfg::word_t);
  localparam int FROM_PARAM_CLS = ParamCfg#(8)::DOUBLED;
  localparam int FROM_PARAM_DEF = ParamCfg::DOUBLED;
  localparam int FROM_NESTED_EXPLICIT = cls_const_pkg::ParamCfg#(8)::Inner#(3)::SUM;
  localparam int FROM_NESTED_DEFAULT = ParamCfg#(6)::Inner#()::SUM;
  localparam int FROM_NESTED_BITS = $bits(cls_const_pkg::ParamCfg#(8)::Inner#(3)::wide_t);
  localparam int PKG_DUP_VAL = dup::V;
  localparam int CLS_DUP_VAL = holder::dup::V;
endmodule

module mod_explicit_and_typedef;
  import cls_const_pkg::SimpleCfg;
  import cls_const_pkg::pcfg8_t;
  import holder::dup;

  typedef cls_const_pkg::SimpleCfg scfg_alias1_t;
  typedef scfg_alias1_t scfg_alias2_t;
  typedef pcfg8_t p8_alias_t;
  typedef cls_const_pkg::ParamCfg#(10) p10_t;
  typedef p10_t p10_alias_t;

  localparam int FROM_EXP_IMPORT = SimpleCfg::WIDTH;
  localparam int FROM_CHAINED_ALIAS = scfg_alias2_t::WIDTH;
  localparam int FROM_P8_ALIAS = p8_alias_t::DOUBLED;
  localparam int FROM_P10_ALIAS = p10_alias_t::DOUBLED;
  localparam int FROM_P10_INNER = p10_alias_t::Inner#(5)::SUM;
  localparam int EXP_IMPORT_DUP = dup::V;
endmodule

module mod_local_shadow;
  class dup;
    localparam int V = 300;
  endclass

  localparam int LOCAL_DUP = dup::V;
  localparam int HOLDER_DUP = holder::dup::V;
endmodule

module top_cls_const_iso;
  mod_wild_import u_wild();
  mod_explicit_and_typedef u_exp();
  mod_local_shadow u_loc();
  localparam int RAW_PKG_DUP = dup::V;
  localparam int RAW_HOLDER_DUP = holder::dup::V;
endmodule
)sv";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto cu = sv::syntax::ParseSourceString(sm, "cls_const_table.sv", src, {}, {}, &diags);
  EXPECT_TRUE(cu.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!cu.has_value()) {
    return;
  }

  sv::sema::ElaborateOptions opts;
  opts.top_module = "top_cls_const_iso";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*cu, opts);
  EXPECT_TRUE(elab.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!elab.has_value()) {
    return;
  }

  auto find_inst = [&](std::string_view path) -> const sv::sema::ElaboratedInstance* {
    std::vector<const sv::sema::ElaboratedInstance*> stack;
    for (const auto& r : elab->roots) {
      stack.push_back(&r);
    }
    while (!stack.empty()) {
      const auto* cur = stack.back();
      stack.pop_back();
      if (cur->full_path == path) {
        return cur;
      }
      for (const auto& c : cur->children) {
        stack.push_back(&c);
      }
    }
    return nullptr;
  };

  auto expect_param = [&](const sv::sema::ElaboratedInstance* inst, std::string_view name,
                          uint64_t expected) {
    EXPECT_TRUE(inst != nullptr);
    if (inst == nullptr) {
      return;
    }
    const auto* pv = inst->FindParam(std::string(name));
    EXPECT_TRUE(pv != nullptr);
    if (pv == nullptr) {
      return;
    }
    const auto* lv = std::get_if<sv::Logic4>(pv);
    EXPECT_TRUE(lv != nullptr);
    if (lv != nullptr) {
      EXPECT_TRUE(lv->ToU64() == std::optional<uint64_t>{expected});
    }
  };

  // Package namespace must never be polluted with `"pkg::Cls"` keys.
  EXPECT_TRUE(elab->package_params.contains("dup"));
  EXPECT_TRUE(elab->package_params.contains("holder"));
  EXPECT_TRUE(elab->package_params.contains("cls_const_pkg"));
  EXPECT_TRUE(!elab->package_params.contains("holder::dup"));
  EXPECT_TRUE(!elab->package_params.contains("cls_const_pkg::SimpleCfg"));

  const auto* top = find_inst("top_cls_const_iso");
  expect_param(top, "RAW_PKG_DUP", 100u);
  expect_param(top, "RAW_HOLDER_DUP", 200u);

  const auto* u_wild = find_inst("top_cls_const_iso.u_wild");
  expect_param(u_wild, "FROM_WILD_CLS", 24u);
  expect_param(u_wild, "FROM_WILD_ENUM", 22u);
  expect_param(u_wild, "FROM_WILD_BITS", 24u);
  expect_param(u_wild, "FROM_PARAM_CLS", 16u);
  expect_param(u_wild, "FROM_PARAM_DEF", 8u);
  expect_param(u_wild, "FROM_NESTED_EXPLICIT", 19u);
  expect_param(u_wild, "FROM_NESTED_DEFAULT", 24u);
  expect_param(u_wild, "FROM_NESTED_BITS", 19u);
  expect_param(u_wild, "PKG_DUP_VAL", 100u);
  expect_param(u_wild, "CLS_DUP_VAL", 200u);

  const auto* u_exp = find_inst("top_cls_const_iso.u_exp");
  expect_param(u_exp, "FROM_EXP_IMPORT", 24u);
  expect_param(u_exp, "FROM_CHAINED_ALIAS", 24u);
  expect_param(u_exp, "FROM_P8_ALIAS", 16u);
  expect_param(u_exp, "FROM_P10_ALIAS", 20u);
  expect_param(u_exp, "FROM_P10_INNER", 25u);
  expect_param(u_exp, "EXP_IMPORT_DUP", 200u);

  const auto* u_loc = find_inst("top_cls_const_iso.u_loc");
  expect_param(u_loc, "LOCAL_DUP", 300u);
  expect_param(u_loc, "HOLDER_DUP", 200u);
}

void TestSelfReferentialRegistryClassSpecNoDefaultDecay() {
  const std::string src = R"sv(
virtual class Base;
endclass

class Common #(type R = int, type T = Base);
  localparam int TAG = 77;
endclass

class Reg #(type T = Base);
  typedef Reg#(T) this_type;
  typedef Common#(this_type, T) common_type;
  localparam int K = common_type::TAG;
endclass

class C extends Base;
  typedef Reg#(C) type_id;
endclass

module top_reg_spec;
  localparam int V = C::type_id::K;
endmodule
)sv";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto cu = sv::syntax::ParseSourceString(sm, "reg_self_typedef.sv", src, {}, {}, &diags);
  EXPECT_TRUE(cu.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!cu.has_value()) {
    return;
  }

  sv::sema::ElaborateOptions opts;
  opts.top_module = "top_reg_spec";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*cu, opts);
  EXPECT_TRUE(elab.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!elab.has_value()) {
    return;
  }

  EXPECT_TRUE(elab->roots.size() == 1u);
  if (!elab->roots.empty()) {
    const auto* pv = elab->roots[0].FindParam("V");
    EXPECT_TRUE(pv != nullptr);
    if (pv != nullptr) {
      const auto* lv = std::get_if<sv::Logic4>(pv);
      EXPECT_TRUE(lv != nullptr && lv->ToU64() == std::optional<uint64_t>{77u});
    }
  }

  std::string reg_c_mangled;
  bool found_common_reg_c = false;
  bool found_bad_spec = false;
  for (const auto& [mangled, spec] : elab->class_specializations) {
    for (const sv::sema::ClassSpecArg& a : spec.args) {
      if (a.is_type && (a.type_val.type_name == "Base" || a.type_val.type_name == "Reg")) {
        found_bad_spec = true;
      }
    }
    if (spec.base_class_name == "Reg" && spec.args.size() == 1u && spec.args[0].is_type &&
        spec.args[0].type_val.type_name == "C") {
      reg_c_mangled = mangled;
    }
  }
  for (const auto& [mangled, spec] : elab->class_specializations) {
    (void)mangled;
    if (spec.base_class_name == "Common" && spec.args.size() == 2u && spec.args[0].is_type &&
        spec.args[1].is_type && !reg_c_mangled.empty() &&
        spec.args[0].type_val.type_name == reg_c_mangled &&
        spec.args[1].type_val.type_name == "C") {
      found_common_reg_c = true;
    }
  }
  EXPECT_TRUE(!reg_c_mangled.empty());
  EXPECT_TRUE(found_common_reg_c);
  EXPECT_TRUE(!found_bad_spec);
}

void TestWildcardImportShadowsUnitClassConst() {
  const std::string src = R"sv(
class C;
  localparam int X = 1;
endclass

package p;
  class C;
    localparam int X = 2;
  endclass
endpackage

module top_wild_unit;
  import p::*;
  localparam int V = C::X;
endmodule

module top_unit_direct;
  localparam int UNIT_V = C::X;
endmodule
)sv";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto cu = sv::syntax::ParseSourceString(sm, "wild_unit_shadow.sv", src, {}, {}, &diags);
  EXPECT_TRUE(cu.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!cu.has_value()) {
    return;
  }

  sv::sema::ElaborateOptions opts;
  opts.top_module = "top_wild_unit";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*cu, opts);
  EXPECT_TRUE(elab.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (elab.has_value() && !elab->roots.empty()) {
    const auto* pv = elab->roots[0].FindParam("V");
    EXPECT_TRUE(pv != nullptr);
    if (pv != nullptr) {
      const auto* lv = std::get_if<sv::Logic4>(pv);
      EXPECT_TRUE(lv != nullptr && lv->ToU64() == std::optional<uint64_t>{2u});
    }
  }

  sv::sema::ElaborateOptions opts_unit;
  opts_unit.top_module = "top_unit_direct";
  opts_unit.sources = &sm;
  opts_unit.diagnostics = &diags;
  auto elab_unit = sv::sema::Elaborate(*cu, opts_unit);
  EXPECT_TRUE(elab_unit.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (elab_unit.has_value() && !elab_unit->roots.empty()) {
    const auto* uv = elab_unit->roots[0].FindParam("UNIT_V");
    EXPECT_TRUE(uv != nullptr);
    if (uv != nullptr) {
      const auto* lv = std::get_if<sv::Logic4>(uv);
      EXPECT_TRUE(lv != nullptr && lv->ToU64() == std::optional<uint64_t>{1u});
    }
  }
}

void TestTypeParamForwardingBodyLocalparamAndClassTypeParamConsts() {
  const std::string src = R"sv(
package fwd_cfg_pkg;
  class Cfg;
    localparam int W = 16;
  endclass
endpackage

class ParamCls #(int N = 4);
  localparam int PARAM = N * 3;
endclass

class SizedCfg #(int BITS = 8);
  localparam int BYTES = BITS / 8;
endclass

class Holder #(type T = SizedCfg#(8));
  localparam int N = T::BYTES;
endclass

module fwd_child #(parameter type T = int);
  localparam int X = T::W;
endmodule

module non_ansi_type_child(o);
  parameter type T = ParamCls#(5);
  localparam type LT = ParamCls#(6);
  output logic [T::PARAM-1:0] o;
  localparam int W_PARAM = T::PARAM;
  localparam int W_LOCAL = LT::PARAM;
endmodule

module top_type_const_aliases;
  class LocalCfg;
    localparam int W = 24;
  endclass

  fwd_child #(.T(fwd_cfg_pkg::Cfg)) u_pkg();
  fwd_child #(.T(LocalCfg)) u_loc();

  typedef ParamCls#(7) p7_t;
  logic [14:0] o_def;
  logic [20:0] o_ov;
  non_ansi_type_child u_na_def(o_def);
  non_ansi_type_child #(.T(p7_t)) u_na_ov(o_ov);

  localparam type BODY_T = ParamCls#(8);
  localparam int W_BODY = BODY_T::PARAM;

  if (1) begin : g_blk
    localparam type GEN_T = ParamCls#(10);
    logic [GEN_T::PARAM-1:0] gen_bus;
  end

  localparam int H32 = Holder#(SizedCfg#(32))::N;
  localparam int HDEF = Holder#()::N;
endmodule
)sv";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto cu = sv::syntax::ParseSourceString(sm, "type_const_aliases.sv", src, {}, {}, &diags);
  EXPECT_TRUE(cu.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!cu.has_value()) {
    return;
  }

  sv::sema::ElaborateOptions opts;
  opts.top_module = "top_type_const_aliases";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*cu, opts);
  EXPECT_TRUE(elab.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!elab.has_value()) {
    return;
  }

  auto find_inst = [&](std::string_view path) -> const sv::sema::ElaboratedInstance* {
    std::vector<const sv::sema::ElaboratedInstance*> stack;
    for (const auto& r : elab->roots) {
      stack.push_back(&r);
    }
    while (!stack.empty()) {
      const auto* cur = stack.back();
      stack.pop_back();
      if (cur->full_path == path) {
        return cur;
      }
      for (const auto& c : cur->children) {
        stack.push_back(&c);
      }
    }
    return nullptr;
  };

  auto expect_param = [&](const sv::sema::ElaboratedInstance* inst, std::string_view name,
                          uint64_t expected) {
    EXPECT_TRUE(inst != nullptr);
    if (inst == nullptr) {
      return;
    }
    const auto* pv = inst->FindParam(std::string(name));
    EXPECT_TRUE(pv != nullptr);
    if (pv == nullptr) {
      return;
    }
    const auto* lv = std::get_if<sv::Logic4>(pv);
    EXPECT_TRUE(lv != nullptr && lv->ToU64() == std::optional<uint64_t>{expected});
  };

  const auto* top = find_inst("top_type_const_aliases");
  expect_param(top, "W_BODY", 24u);
  expect_param(top, "H32", 4u);
  expect_param(top, "HDEF", 1u);

  bool found_gen_bus = false;
  if (top != nullptr) {
    for (const auto& sig : top->Signals()) {
      if (sig.name == "g_blk.gen_bus") {
        found_gen_bus = true;
        EXPECT_TRUE(sig.type.width == 30u);
      }
    }
  }
  EXPECT_TRUE(found_gen_bus);

  expect_param(find_inst("top_type_const_aliases.u_pkg"), "X", 16u);
  expect_param(find_inst("top_type_const_aliases.u_loc"), "X", 24u);

  const auto* u_na_def = find_inst("top_type_const_aliases.u_na_def");
  expect_param(u_na_def, "W_PARAM", 15u);
  expect_param(u_na_def, "W_LOCAL", 18u);
  EXPECT_TRUE(u_na_def != nullptr && u_na_def->Ports().size() == 1u &&
              u_na_def->Ports()[0].type.width == 15u);
  const auto* u_na_ov = find_inst("top_type_const_aliases.u_na_ov");
  expect_param(u_na_ov, "W_PARAM", 21u);
  expect_param(u_na_ov, "W_LOCAL", 18u);
  EXPECT_TRUE(u_na_ov != nullptr && u_na_ov->Ports().size() == 1u &&
              u_na_ov->Ports()[0].type.width == 21u);
}

void TestNestedClassShadowingAndLocalClassOverPackageScope() {
  const char* src = R"(
package p_nest_shadow;
  class Inner;
    typedef logic [31:0] t;
  endclass
  class Outer #(int W = 8);
    class Inner;
      typedef logic [W-1:0] t;
    endclass
  endclass
endpackage

package dup_scope_pkg;
  class Inner;
    localparam int VAL = 100;
  endclass
endpackage

module top_nest_shadow;
  p_nest_shadow::Outer#(8)::Inner::t sig;

  class dup_scope_pkg;
    class Inner;
      localparam int VAL = 42;
    endclass
  endclass

  localparam int P_LOCAL = dup_scope_pkg::Inner::VAL;
endmodule
)";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto cu = sv::syntax::ParseSourceString(sm, "nest_shadow.sv", src, {}, {}, &diags);
  EXPECT_TRUE(cu.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!cu.has_value()) {
    return;
  }
  sv::sema::ElaborateOptions eopts;
  eopts.top_module = "top_nest_shadow";
  eopts.sources = &sm;
  eopts.diagnostics = &diags;
  auto des = sv::sema::Elaborate(*cu, eopts);
  EXPECT_TRUE(des.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!des.has_value()) {
    return;
  }
  EXPECT_TRUE(des->roots.size() == 1u);
  if (des->roots.empty()) {
    return;
  }
  const auto& top = des->roots[0];
  bool found_sig = false;
  for (const auto& s : top.Signals()) {
    if (s.name == "sig") {
      found_sig = true;
      EXPECT_TRUE(s.type.width == 8u);
    }
  }
  EXPECT_TRUE(found_sig);
  const auto* pv = top.FindParam("P_LOCAL");
  EXPECT_TRUE(pv != nullptr);
  if (pv != nullptr) {
    const auto* lv = std::get_if<sv::Logic4>(pv);
    EXPECT_TRUE(lv != nullptr && lv->ToU64() == std::optional<uint64_t>{42u});
  }
}

void TestBindingLocalsCycleGuardSelfAndMutualTypedefs() {
  const std::string src = R"sv(
virtual class BaseObj;
endclass

class CommonReg #(type R = int, type T = BaseObj);
  localparam int TAG = 91;
endclass

class RegNode #(type T = BaseObj);
  typedef RegNode#(T) this_type;
  typedef CommonReg#(this_type, T) common_type;
  localparam int K = common_type::TAG;
endclass

class LeafItem extends BaseObj;
  typedef RegNode#(LeafItem) type_id;
endclass

class SelfNode #(type T = logic [7:0]);
  typedef SelfNode#(T) this_type;
  typedef SelfNode#(T)::self_t self_t;
  localparam int W = $bits(T);
endclass

class MutA #(type T = logic [7:0]);
  typedef MutB#(T)::a_t b_t;
  localparam int WA = $bits(T);
endclass

class MutB #(type T = logic [7:0]);
  typedef MutA#(T)::b_t a_t;
  localparam int WB = $bits(T) + 4;
endclass

class PlainA;
  typedef PlainB::t a_t;
  localparam int PA = 11;
endclass

class PlainB;
  typedef PlainA::a_t t;
  localparam int PB = 22;
endclass

class BoxRef #(type T = logic [15:0]);
  typedef T elem_t;
  typedef BoxRef#(logic [7:0])::elem_t fixed_t;
endclass

module top_binding_locals_guard;
  SelfNode#(logic [11:0]) u_self;
  MutA#(logic [9:0]) u_mut_a;
  PlainA u_plain_a;
  RegNode#(LeafItem)::common_type u_common;
  BoxRef#(logic [15:0])::fixed_t fixed_sig;

  localparam int W_SELF = SelfNode#(logic [11:0])::W;
  localparam int W_MUT_A = MutA#(logic [9:0])::WA;
  localparam int W_MUT_B = MutB#(logic [9:0])::WB;
  localparam int V_PA = PlainA::PA;
  localparam int V_PB = PlainB::PB;
  localparam int V_REG_K = LeafItem::type_id::K;
endmodule
)sv";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto cu = sv::syntax::ParseSourceString(sm, "binding_locals_guard.sv", src, {}, {}, &diags);
  EXPECT_TRUE(cu.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!cu.has_value()) {
    return;
  }

  sv::sema::ElaborateOptions opts;
  opts.top_module = "top_binding_locals_guard";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*cu, opts);
  EXPECT_TRUE(elab.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!elab.has_value() || elab->roots.empty()) {
    return;
  }

  const auto& top = elab->roots[0];
  auto expect_u64 = [&](const char* name, uint64_t expected) {
    const auto* pv = top.FindParam(name);
    EXPECT_TRUE(pv != nullptr);
    if (pv != nullptr) {
      const auto* lv = std::get_if<sv::Logic4>(pv);
      EXPECT_TRUE(lv != nullptr && lv->ToU64() == std::optional<uint64_t>{expected});
    }
  };
  expect_u64("W_SELF", 12u);
  expect_u64("W_MUT_A", 10u);
  expect_u64("W_MUT_B", 14u);
  expect_u64("V_PA", 11u);
  expect_u64("V_PB", 22u);
  expect_u64("V_REG_K", 91u);

  // Cross-specialization self-reference `BoxRef#(logic [15:0])::fixed_t` must resolve to 8 bits.
  bool found_fixed_sig = false;
  for (const auto& s : top.Signals()) {
    if (s.name == "fixed_sig") {
      found_fixed_sig = true;
      EXPECT_TRUE(s.type.width == 8u);
    }
  }
  EXPECT_TRUE(found_fixed_sig);

  // `RegNode#(LeafItem)::common_type` must preserve `this_type = RegNode#(LeafItem)` with zero
  // default/bare-class decay.
  std::string reg_leaf_mangled;
  bool found_common_reg_leaf = false;
  bool found_decayed_reg = false;
  for (const auto& [mangled, spec] : elab->class_specializations) {
    if (spec.base_class_name == "RegNode" && spec.args.size() == 1u && spec.args[0].is_type &&
        spec.args[0].type_val.type_name == "LeafItem") {
      reg_leaf_mangled = mangled;
    }
    if (spec.base_class_name == "CommonReg") {
      for (const auto& a : spec.args) {
        if (a.is_type && (a.type_val.type_name == "RegNode" || a.type_val.type_name == "BaseObj")) {
          found_decayed_reg = true;
        }
      }
    }
  }
  for (const auto& [mangled, spec] : elab->class_specializations) {
    (void)mangled;
    if (spec.base_class_name == "CommonReg" && spec.args.size() == 2u && spec.args[0].is_type &&
        spec.args[1].is_type && !reg_leaf_mangled.empty() &&
        spec.args[0].type_val.type_name == reg_leaf_mangled &&
        spec.args[1].type_val.type_name == "LeafItem") {
      found_common_reg_leaf = true;
    }
  }
  EXPECT_TRUE(!reg_leaf_mangled.empty());
  EXPECT_TRUE(found_common_reg_leaf);
  EXPECT_TRUE(!found_decayed_reg);
}

void TestSpecDiscovererEvalEnvCacheAndOverlayCorrectnessAndScale() {
  // Part 1: Shadowing, package imports, explicit vs wildcard `scoped_const_aliases`, `$unit`,
  // and nested parameterized class specializations.
  {
    const std::string src = R"sv(
localparam int UNIT_BASE = 3;
localparam int SHADOW_W = 5;

class Cfg;
  localparam int N = 10;
endclass

package pkg_a;
  localparam int BASE_A = 12;
  localparam int SHADOW_W = 16;
  class Cfg;
    localparam int N = 20;
  endclass
endpackage

package pkg_b;
  localparam int BASE_B = 4;
  localparam int SHADOW_W = 24;
  class Cfg;
    localparam int N = 30;
  endclass
endpackage

package user_pkg;
  import pkg_a::*;
  import pkg_b::BASE_B;
  import pkg_b::Cfg;

  localparam int SHADOW_W = 32;

  class Outer #(int W = SHADOW_W);
    localparam int OW = W + BASE_A + BASE_B;
    class Inner #(int M = OW + Cfg::N);
      typedef logic [M-1:0] data_t;
    endclass
  endclass
endpackage

class UnitHolder #(int K = UNIT_BASE + SHADOW_W);
  localparam int TOTAL = K + Cfg::N;
  typedef logic [TOTAL-1:0] udata_t;
endclass

module top_eval_env_cache;
  import pkg_a::*;
  import user_pkg::Outer;

  Outer#()::Inner#()::data_t d_default;
  Outer#(8)::Inner#()::data_t d_override;
  Outer#(8)::Inner#(64)::data_t d_inner_ov;
  UnitHolder#()::udata_t d_unit_def;
  UnitHolder#(4)::udata_t d_unit_ov;
endmodule
)sv";

    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    auto cu = sv::syntax::ParseSourceString(sm, "eval_env_cache_correct.sv", src, {}, {}, &diags);
    EXPECT_TRUE(cu.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (!cu.has_value()) {
      return;
    }

    sv::sema::ElaborateOptions opts;
    opts.top_module = "top_eval_env_cache";
    opts.sources = &sm;
    opts.diagnostics = &diags;
    auto elab = sv::sema::Elaborate(*cu, opts);
    EXPECT_TRUE(elab.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (!elab.has_value() || elab->roots.empty()) {
      return;
    }

    // Check expected bit widths:
    //   d_default:  W=32 (user_pkg::SHADOW_W), OW=32+12+4=48, M=48+30 (pkg_b::Cfg::N)=78
    //   d_override: W=8 (overridden param shadows SHADOW_W), OW=8+12+4=24, M=24+30=54
    //   d_inner_ov: M=64
    //   d_unit_def: K=3+5=8 ($unit::UNIT_BASE + $unit::SHADOW_W), TOTAL=8+10 ($unit::Cfg::N)=18
    //   d_unit_ov:  K=4, TOTAL=4+10=14
    const auto& top = elab->roots[0];
    uint32_t w_def = 0u;
    uint32_t w_ov = 0u;
    uint32_t w_iov = 0u;
    uint32_t w_udef = 0u;
    uint32_t w_uov = 0u;
    for (const auto& s : top.Signals()) {
      if (s.name == "d_default") {
        w_def = s.type.width;
      } else if (s.name == "d_override") {
        w_ov = s.type.width;
      } else if (s.name == "d_inner_ov") {
        w_iov = s.type.width;
      } else if (s.name == "d_unit_def") {
        w_udef = s.type.width;
      } else if (s.name == "d_unit_ov") {
        w_uov = s.type.width;
      }
    }
    EXPECT_TRUE(w_def == 78u);
    EXPECT_TRUE(w_ov == 54u);
    EXPECT_TRUE(w_iov == 64u);
    EXPECT_TRUE(w_udef == 18u);
    EXPECT_TRUE(w_uov == 14u);

    // Also verify `SpecDiscoverer` discovered all expected nested & `$unit` specializations
    // with exact resolved arguments.
    auto has_spec_int_arg = [&](std::string_view base_suffix, int64_t expected_val) {
      for (const auto& [mangled, spec] : elab->class_specializations) {
        (void)mangled;
        if (spec.base_class_name.ends_with(base_suffix) && spec.args.size() == 1u &&
            !spec.args[0].is_type && !spec.args[0].is_string && !spec.args[0].is_aggregate &&
            spec.args[0].value_val.Resize(64, true).ToU64() ==
                std::optional<uint64_t>{static_cast<uint64_t>(expected_val)}) {
          return true;
        }
      }
      return false;
    };
    EXPECT_TRUE(has_spec_int_arg("Outer", 32));
    EXPECT_TRUE(has_spec_int_arg("Outer", 8));
    EXPECT_TRUE(has_spec_int_arg("Inner", 78));
    EXPECT_TRUE(has_spec_int_arg("Inner", 54));
    EXPECT_TRUE(has_spec_int_arg("Inner", 64));
    EXPECT_TRUE(has_spec_int_arg("UnitHolder", 8));
    EXPECT_TRUE(has_spec_int_arg("UnitHolder", 4));
  }

  // Part 2: Scale test — large library package (400 symbols) + 200 parameterized class
  // specializations with dependent parameters and wrapper specializations.
  {
    std::string src;
    src.reserve(32768);
    src += "package big_lib_pkg;\n";
    for (int i = 0; i < 400; ++i) {
      src += "  localparam int LIB_P" + std::to_string(i) + " = " + std::to_string(i + 1) + ";\n";
    }
    src += R"sv(
  class Wrap #(type T = int);
    typedef T item_t;
  endclass

  class Entry #(int ID = 0, int W = LIB_P0 + ID);
    localparam int WIDTH = W + LIB_P1;
    typedef logic [WIDTH-1:0] vec_t;
    typedef Wrap#(Entry#(ID, W)) wrap_t;
  endclass
endpackage

module top_scale_spec_cache;
  import big_lib_pkg::*;
)sv";
    constexpr int kSpecCount = 200;
    for (int i = 0; i < kSpecCount; ++i) {
      src += "  Entry#(" + std::to_string(i) + ")::wrap_t w_" + std::to_string(i) + ";\n";
    }
    src += "endmodule\n";

    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    auto cu = sv::syntax::ParseSourceString(sm, "eval_env_cache_scale.sv", src, {}, {}, &diags);
    EXPECT_TRUE(cu.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (!cu.has_value()) {
      return;
    }

    sv::sema::ElaborateOptions opts;
    opts.top_module = "top_scale_spec_cache";
    opts.sources = &sm;
    opts.diagnostics = &diags;
    auto elab = sv::sema::Elaborate(*cu, opts);
    EXPECT_TRUE(elab.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (!elab.has_value()) {
      return;
    }

    size_t entry_specs = 0u;
    size_t wrap_specs = 0u;
    for (const auto& [mangled, spec] : elab->class_specializations) {
      (void)mangled;
      if (spec.base_class_name == "Entry" || spec.base_class_name == "big_lib_pkg::Entry") {
        ++entry_specs;
      } else if (spec.base_class_name == "Wrap" || spec.base_class_name == "big_lib_pkg::Wrap") {
        ++wrap_specs;
      }
    }
    EXPECT_TRUE(entry_specs == static_cast<size_t>(kSpecCount));
    EXPECT_TRUE(wrap_specs == static_cast<size_t>(kSpecCount));
  }
}

}  // namespace

int main() {
  TestTypeAndCallFormatting();
  TestMultiUnitDesignIndexOopAndExtern();
  TestTypeResolverStructsCastsAndCalls();
  TestRealClassSpecBindTypeParamAndModuleLocalparam();
  TestDeepSpecExpansionBudgetAndNestingGuard();
  TestParameterizedClassScopedTypes();
  TestSelfNestedAndMultiSegmentClassScopes();
  TestPartitionCacheInvalidationOnScopeParamArgs();
  TestNestedParamClassHandleEnclosingEnvAndLosslessScopeChain();
  TestEnclosingLocalparamsMidClassAndScanExprScopeChain();
  TestClassConstTableImportsTypedefsAndNamespaceIsolation();
  TestSelfReferentialRegistryClassSpecNoDefaultDecay();
  TestWildcardImportShadowsUnitClassConst();
  TestTypeParamForwardingBodyLocalparamAndClassTypeParamConsts();
  TestNestedClassShadowingAndLocalClassOverPackageScope();
  TestBindingLocalsCycleGuardSelfAndMutualTypedefs();
  TestSpecDiscovererEvalEnvCacheAndOverlayCorrectnessAndScale();
  if (g_failures > 0) {
    std::fprintf(stderr, "sema_oop_type_test: %d failure(s)\n", g_failures);
    return 1;
  }
  std::printf("sema_oop_type_test: ALL PASS\n");
  return 0;
}
