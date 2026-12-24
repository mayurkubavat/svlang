/**
 * @file elab_nonansi_query_inside_test.cpp
 * @brief Regression tests for:
 *        1. Non-ANSI ports referencing body `localparam` / `typedef` with `#(parameter ...)`
 *           headers, ANSI port header non-shadowing, and body `parameter` treated as `localparam`.
 *        2. IEEE 1800-2023 §20.7 array query system functions (`$low`, `$high`, `$left`, `$right`,
 *           `$size`, `$dimensions`, `$unpacked_dimensions`, `$increment`) on packed vectors,
 *           unpacked+packed arrays, typedefs, type arguments, structs/fields, ports/vars, and OOB.
 *        3. IEEE 1800-2023 §11.4.13 `inside` operator (discrete lists, ranges, empty/signed/
 *           unbounded/tolerance ranges, wildcard `==?`, `1'b1` vs `1'bx` dominance, unpacked array
 *           membership) in `localparam`, `generate if`, and constant functions, plus `case inside`,
 *           `casez`, and `casex` in constant functions.
 */
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "sv/sema/elab.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/source.hpp"

namespace {

int g_failures = 0;

#define EXPECT_TRUE(cond)                                                  \
  do {                                                                     \
    if (!(cond)) {                                                         \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      ++g_failures;                                                        \
    }                                                                      \
  } while (false)

const sv::sema::ElaboratedInstance* FindInst(const sv::sema::ElaboratedDesign& elab,
                                             std::string_view path) {
  std::vector<const sv::sema::ElaboratedInstance*> stack;
  for (const auto& r : elab.roots) {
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
}

void ExpectParamI64(const sv::sema::ElaboratedInstance* inst, std::string_view name,
                    int64_t expected) {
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
  if (lv == nullptr) {
    return;
  }
  const auto wide = lv->Resize(64, lv->IsSigned()).ToU64();
  if (!wide.has_value() || static_cast<int64_t>(*wide) != expected) {
    std::fprintf(
        stderr, "FAIL param '%.*s' in '%s': expected %lld, got %s\n", static_cast<int>(name.size()),
        name.data(), inst->full_path.c_str(), static_cast<long long>(expected),
        wide.has_value() ? std::to_string(static_cast<int64_t>(*wide)).c_str() : "unknown");
    ++g_failures;
  }
}

void ExpectParamUnknown(const sv::sema::ElaboratedInstance* inst, std::string_view name) {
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
  if (lv == nullptr) {
    return;
  }
  if (lv->IsKnown()) {
    const auto wide = lv->Resize(64, lv->IsSigned()).ToU64();
    std::fprintf(stderr, "FAIL param '%.*s' in '%s': expected unknown (X), got %lld\n",
                 static_cast<int>(name.size()), name.data(), inst->full_path.c_str(),
                 wide.has_value() ? static_cast<long long>(static_cast<int64_t>(*wide)) : 0LL);
    ++g_failures;
  }
}

void ExpectParamU64(const sv::sema::ElaboratedInstance* inst, std::string_view name,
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
  if (lv == nullptr) {
    return;
  }
  const auto wide = lv->Resize(64, false).ToU64();
  if (!wide.has_value() || *wide != expected) {
    std::fprintf(stderr, "FAIL param '%.*s' in '%s': expected 0x%llx, got %s\n",
                 static_cast<int>(name.size()), name.data(), inst->full_path.c_str(),
                 static_cast<unsigned long long>(expected),
                 wide.has_value() ? std::to_string(*wide).c_str() : "unknown");
    ++g_failures;
  }
}

void ExpectParamAllBit4(const sv::sema::ElaboratedInstance* inst, std::string_view name,
                        uint32_t expected_width, sv::Bit4 expected_bit) {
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
  if (lv == nullptr) {
    return;
  }
  if (lv->Width() != expected_width) {
    std::fprintf(stderr, "FAIL param '%.*s' width in '%s': expected %u, got %u\n",
                 static_cast<int>(name.size()), name.data(), inst->full_path.c_str(),
                 expected_width, lv->Width());
    ++g_failures;
    return;
  }
  for (uint32_t b = 0; b < lv->Width(); ++b) {
    if (lv->Bit(b) != expected_bit) {
      std::fprintf(stderr, "FAIL param '%.*s' bit %u in '%s': unexpected bit value\n",
                   static_cast<int>(name.size()), name.data(), b, inst->full_path.c_str());
      ++g_failures;
      return;
    }
  }
}

void ExpectParamDouble(const sv::sema::ElaboratedInstance* inst, std::string_view name,
                       double expected, double tol = 1e-12) {
  EXPECT_TRUE(inst != nullptr);
  if (inst == nullptr) {
    return;
  }
  const auto* pv = inst->FindParam(std::string(name));
  EXPECT_TRUE(pv != nullptr);
  if (pv == nullptr) {
    return;
  }
  const auto* dv = std::get_if<double>(pv);
  EXPECT_TRUE(dv != nullptr);
  if (dv == nullptr) {
    return;
  }
  if (std::fabs(*dv - expected) > tol) {
    std::fprintf(stderr, "FAIL param '%.*s' in '%s': expected %.12g, got %.12g\n",
                 static_cast<int>(name.size()), name.data(), inst->full_path.c_str(), expected,
                 *dv);
    ++g_failures;
  }
}

void ExpectPortWidth(const sv::sema::ElaboratedInstance* inst, std::string_view port_name,
                     uint32_t expected_width) {
  EXPECT_TRUE(inst != nullptr);
  if (inst == nullptr) {
    return;
  }
  for (const auto& p : inst->Ports()) {
    if (p.name == port_name) {
      if (p.type.width != expected_width) {
        std::fprintf(stderr, "FAIL port '%.*s' in '%s': expected width %u, got %u\n",
                     static_cast<int>(port_name.size()), port_name.data(), inst->full_path.c_str(),
                     expected_width, p.type.width);
        ++g_failures;
      }
      return;
    }
  }
  std::fprintf(stderr, "FAIL port '%.*s' not found in '%s'\n", static_cast<int>(port_name.size()),
               port_name.data(), inst->full_path.c_str());
  ++g_failures;
}

void TestNonAnsiBodyDeclsAndAnsiNonShadowing() {
  const char* src = R"sv(
package header_pkg;
  localparam int HDR_W = 12;
endpackage

localparam int UNIT_W = 10;

// 1. Non-ANSI port declarations referencing body localparam and body typedef
//    when `#(parameter ...)` is present (including parameter overrides).
module nonansi_leaf #(
  parameter int BASE_W = 4,
  parameter int SCALE  = 2
) (
  din,
  dout,
  pkt_out
);
  localparam int DERIVED_W = BASE_W * SCALE;
  typedef logic [DERIVED_W-1:0] word_t;

  // IEEE 1800-2023 §6.20.1: body `parameter` inside a module with `#(...)` header
  // behaves as `localparam` (must not be overridden by `#(...)`).
  parameter int BODY_FIXED = DERIVED_W + 1;

  input  logic [DERIVED_W-1:0] din;
  output word_t                dout;
  output logic [BODY_FIXED-1:0] pkt_out;

  assign dout    = din;
  assign pkt_out = {1'b0, din};
endmodule

// 2. ANSI port header must resolve `HDR_W` / `UNIT_W` from header/package/`$unit` scope
//    and MUST NOT be shadowed by a body `localparam` of the same name.
module ansi_header_scope
  import header_pkg::*;
#(
  parameter int EXTRA = 1
) (
  input  logic [HDR_W-1:0]  p_pkg,
  output logic [UNIT_W-1:0] p_unit
);
  localparam int HDR_W  = 3;
  localparam int UNIT_W = 5;
  localparam int BODY_SUM = HDR_W + UNIT_W + EXTRA;

  assign p_unit = p_pkg[UNIT_W-1:0];
endmodule

module top_ports;
  logic [15:0] d16, q16;
  logic [16:0] pkt17;
  logic [11:0] pkg_in;
  logic [9:0]  unit_out;

  // Override BASE_W=8, SCALE=2 -> DERIVED_W=16, BODY_FIXED=17.
  // Passing `.BODY_FIXED(99)` is ignored or body parameter remains localparam = 17.
  nonansi_leaf #(.BASE_W(8), .SCALE(2)) u_na (
    .din(d16),
    .dout(q16),
    .pkt_out(pkt17)
  );

  ansi_header_scope #(.EXTRA(4)) u_ansi (
    .p_pkg(pkg_in),
    .p_unit(unit_out)
  );
endmodule
)sv";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto cu = sv::syntax::ParseSourceString(sm, "nonansi_ports.sv", src, {}, {}, &diags);
  EXPECT_TRUE(cu.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!cu.has_value()) {
    return;
  }

  sv::sema::ElaborateOptions opts;
  opts.top_module = "top_ports";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*cu, opts);
  if (!elab.has_value()) {
    std::fprintf(stderr, "TestNonAnsiBodyDeclsAndAnsiNonShadowing failed: %s\n",
                 elab.error().message.c_str());
  }
  EXPECT_TRUE(elab.has_value());
  if (!elab.has_value()) {
    return;
  }

  const auto* u_na = FindInst(*elab, "top_ports.u_na");
  ExpectParamI64(u_na, "BASE_W", 8);
  ExpectParamI64(u_na, "SCALE", 2);
  ExpectParamI64(u_na, "DERIVED_W", 16);
  ExpectParamI64(u_na, "BODY_FIXED", 17);
  ExpectPortWidth(u_na, "din", 16u);
  ExpectPortWidth(u_na, "dout", 16u);
  ExpectPortWidth(u_na, "pkt_out", 17u);

  const auto* u_ansi = FindInst(*elab, "top_ports.u_ansi");
  ExpectPortWidth(u_ansi, "p_pkg", 12u);
  ExpectPortWidth(u_ansi, "p_unit", 10u);
  ExpectParamI64(u_ansi, "BODY_SUM", 12);

  // Body `parameter` inside a module with `#(...)` is a `localparam` (IEEE 1800-2023 §6.20.1)
  // and must reject `#(.BODY_FIXED(...))` overrides.
  {
    const char* bad_ov_src = R"sv(
module leaf_hdr #(parameter int W = 4) (din);
  parameter int BODY_FIXED = W + 1;
  input logic [BODY_FIXED-1:0] din;
endmodule

module top_bad_ov;
  logic [4:0] d;
  leaf_hdr #(.W(4), .BODY_FIXED(99)) u_bad (.din(d));
endmodule
)sv";
    sv::syntax::SourceManager bsm;
    auto bcu = sv::syntax::ParseSourceString(bsm, "bad_body_param_ov.sv", bad_ov_src);
    EXPECT_TRUE(bcu.has_value());
    if (bcu.has_value()) {
      sv::sema::ElaborateOptions bopts;
      bopts.top_module = "top_bad_ov";
      auto belab = sv::sema::Elaborate(*bcu, bopts);
      EXPECT_TRUE(!belab.has_value());
    }
  }

  // Finding #1 & #2: ANSI module WITHOUT `#(...)` must not let body `localparam`/`typedef`
  // shadow package/`$unit` in its port header; non-ANSI ports must elaborate in declaration order
  // so `input [W-1:0] a; localparam AW=$bits(a), AS=$size(a); output [AW-1:0] b, [AS-1:0] c;`
  // works and earlier ports are not shadowed by later body `localparam`s.
  {
    const char* order_src = R"sv(
package no_hdr_pkg;
  localparam int PW = 12;
  typedef logic [11:0] pword_t;
endpackage

localparam int UW = 10;

module ansi_no_param_hdr
  import no_hdr_pkg::*;
(
  input  logic [PW-1:0] p_in,
  input  pword_t        tw_in,
  output logic [UW-1:0] u_out
);
  localparam int PW = 3;
  localparam int UW = 5;
  typedef logic [2:0] pword_t;
  localparam int BODY_PW = PW;
  localparam int BODY_UW = UW;
  assign u_out = p_in[UW-1:0];
endmodule

module nonansi_decl_order #(
  parameter int W = 8
) (
  a,
  b,
  c,
  d
);
  input  logic [W-1:0] a;
  localparam int AW = $bits(a);
  localparam int AS = $size(a);
  output logic [AW-1:0] b;
  output logic [AS-1:0] c;
  input  logic [UW-1:0] d;
  localparam int UW = 3;
  localparam int LATE_UW = UW;

  assign b = a;
  assign c = a;
endmodule

module top_order;
  logic [11:0] pi, tw;
  logic [9:0]  uo, d10;
  logic [7:0]  a8, b8, c8;

  ansi_no_param_hdr u_no_hdr (.p_in(pi), .tw_in(tw), .u_out(uo));
  nonansi_decl_order #(.W(8)) u_ord (.a(a8), .b(b8), .c(c8), .d(d10));
endmodule
)sv";
    sv::syntax::SourceManager osm;
    sv::DiagnosticBag odiags;
    auto ocu = sv::syntax::ParseSourceString(osm, "order_scope.sv", order_src, {}, {}, &odiags);
    EXPECT_TRUE(ocu.has_value());
    EXPECT_TRUE(!odiags.HasErrors());
    if (ocu.has_value()) {
      sv::sema::ElaborateOptions oopts;
      oopts.top_module = "top_order";
      oopts.sources = &osm;
      oopts.diagnostics = &odiags;
      auto oelab = sv::sema::Elaborate(*ocu, oopts);
      if (!oelab.has_value()) {
        std::fprintf(stderr, "order_scope failed: %s\n", oelab.error().message.c_str());
      }
      EXPECT_TRUE(oelab.has_value());
      if (oelab.has_value()) {
        const auto* u_no_hdr = FindInst(*oelab, "top_order.u_no_hdr");
        ExpectPortWidth(u_no_hdr, "p_in", 12u);
        ExpectPortWidth(u_no_hdr, "tw_in", 12u);
        ExpectPortWidth(u_no_hdr, "u_out", 10u);
        ExpectParamI64(u_no_hdr, "BODY_PW", 3);
        ExpectParamI64(u_no_hdr, "BODY_UW", 5);

        const auto* u_ord = FindInst(*oelab, "top_order.u_ord");
        ExpectParamI64(u_ord, "AW", 8);
        ExpectParamI64(u_ord, "AS", 8);
        ExpectParamI64(u_ord, "LATE_UW", 3);
        ExpectPortWidth(u_ord, "a", 8u);
        ExpectPortWidth(u_ord, "b", 8u);
        ExpectPortWidth(u_ord, "c", 8u);
        ExpectPortWidth(u_ord, "d", 10u);
      }
    }
  }

  // Finding #7: Empty `#()` header must reject `#(.FIXED(99))`, and excess positional override
  // `one_hdr #(4, 99)` must be rejected.
  {
    const char* empty_hdr_bad = R"sv(
module empty_hdr #() (input logic a);
  parameter int FIXED = 5;
endmodule

module top_empty_hdr_bad;
  logic a;
  empty_hdr #(.FIXED(99)) u_bad (.a(a));
endmodule
)sv";
    sv::syntax::SourceManager sm2;
    auto cu2 = sv::syntax::ParseSourceString(sm2, "empty_hdr_bad.sv", empty_hdr_bad);
    EXPECT_TRUE(cu2.has_value());
    if (cu2.has_value()) {
      sv::sema::ElaborateOptions opts2;
      opts2.top_module = "top_empty_hdr_bad";
      auto elab2 = sv::sema::Elaborate(*cu2, opts2);
      EXPECT_TRUE(!elab2.has_value());
    }
  }
  {
    const char* excess_pos_bad = R"sv(
module one_hdr #(parameter int W = 4) (input logic [W-1:0] a);
  parameter int FIXED = 7;
endmodule

module top_excess_pos_bad;
  logic [3:0] a;
  one_hdr #(4, 99) u_bad (.a(a));
endmodule
)sv";
    sv::syntax::SourceManager sm3;
    auto cu3 = sv::syntax::ParseSourceString(sm3, "excess_pos_bad.sv", excess_pos_bad);
    EXPECT_TRUE(cu3.has_value());
    if (cu3.has_value()) {
      sv::sema::ElaborateOptions opts3;
      opts3.top_module = "top_excess_pos_bad";
      auto elab3 = sv::sema::Elaborate(*cu3, opts3);
      EXPECT_TRUE(!elab3.has_value());
    }
  }

  // Finding #14 & H3: `bind #(.L($left(VEC)))` and generate-scoped `localparam` vector bounds
  // must preserve `[15:8]` bounds through `param_types` (including `bind` inside `generate`).
  {
    const char* bind_src = R"sv(
module bind_chk #(parameter int L = 0, parameter int R = 0);
  localparam int GOT_L = L;
  localparam int GOT_R = R;
endmodule

module bind_tgt;
  localparam logic [15:8] VEC = '0;
  generate
    if (1) begin : g_vec
      localparam logic [15:8] GVEC = '0;
      bind_chk #(.L($left(GVEC)), .R($right(GVEC))) u_gchk();
    end
  endgenerate
endmodule

module bind_tgt_plain;
endmodule

module top_bind_bounds;
  bind_tgt u_t();
  bind_tgt_plain u_tp();
  bind bind_tgt bind_chk #(.L($left(VEC)), .R($right(VEC))) u_chk();
  generate
    if (1) begin : g_bind_if
      localparam logic [15:8] GVEC = '0;
      bind bind_tgt_plain bind_chk #(.L($left(GVEC)), .R($right(GVEC))) u_gbchk();
    end
    for (genvar gi = 0; gi < 1; gi = gi + 1) begin : g_bind_for
      localparam logic [23:16] FGVEC = '0;
      bind bind_tgt_plain bind_chk #(.L($left(FGVEC)), .R($right(FGVEC))) u_fgbchk();
    end
  endgenerate
endmodule
)sv";
    sv::syntax::SourceManager bsm;
    sv::DiagnosticBag bdiags;
    auto bcu = sv::syntax::ParseSourceString(bsm, "bind_bounds.sv", bind_src, {}, {}, &bdiags);
    EXPECT_TRUE(bcu.has_value());
    EXPECT_TRUE(!bdiags.HasErrors());
    if (bcu.has_value()) {
      sv::sema::ElaborateOptions bopts;
      bopts.top_module = "top_bind_bounds";
      bopts.sources = &bsm;
      bopts.diagnostics = &bdiags;
      auto belab = sv::sema::Elaborate(*bcu, bopts);
      if (!belab.has_value()) {
        std::fprintf(stderr, "bind_bounds failed: %s\n", belab.error().message.c_str());
      }
      EXPECT_TRUE(belab.has_value());
      if (belab.has_value()) {
        const auto* u_chk = FindInst(*belab, "top_bind_bounds.u_t.u_chk");
        ExpectParamI64(u_chk, "GOT_L", 15);
        ExpectParamI64(u_chk, "GOT_R", 8);
        const auto* u_gchk = FindInst(*belab, "top_bind_bounds.u_t.g_vec.u_gchk");
        ExpectParamI64(u_gchk, "GOT_L", 15);
        ExpectParamI64(u_gchk, "GOT_R", 8);
        const auto* u_gbchk = FindInst(*belab, "top_bind_bounds.u_tp.u_gbchk");
        ExpectParamI64(u_gbchk, "GOT_L", 15);
        ExpectParamI64(u_gbchk, "GOT_R", 8);
        const auto* u_fgbchk = FindInst(*belab, "top_bind_bounds.u_tp.u_fgbchk");
        ExpectParamI64(u_fgbchk, "GOT_L", 23);
        ExpectParamI64(u_fgbchk, "GOT_R", 16);
      }
    }
  }

  // IEEE 1800-2023 §29.3.6: UDP instantiation with `#(delay)` / `#(rise, fall)` must not trigger
  // the excess positional parameter override diagnostic.
  {
    const char* udp_src = R"sv(
primitive udp_d(output y, input a);
  table
    0 : 0;
    1 : 1;
  endtable
endprimitive

module top_udp_delay;
  wire y, y2, a;
  udp_d #(3) u(y, a);
  udp_d #(2, 3) u2(y2, a);
endmodule
)sv";
    sv::syntax::SourceManager usm;
    sv::DiagnosticBag udiags;
    auto ucu = sv::syntax::ParseSourceString(usm, "udp_delay.sv", udp_src, {}, {}, &udiags);
    EXPECT_TRUE(ucu.has_value());
    EXPECT_TRUE(!udiags.HasErrors());
    if (ucu.has_value()) {
      sv::sema::ElaborateOptions uopts;
      uopts.top_module = "top_udp_delay";
      uopts.sources = &usm;
      uopts.diagnostics = &udiags;
      auto uelab = sv::sema::Elaborate(*ucu, uopts);
      if (!uelab.has_value()) {
        std::fprintf(stderr, "udp_delay failed: %s\n", uelab.error().message.c_str());
      }
      EXPECT_TRUE(uelab.has_value());
      EXPECT_TRUE(!udiags.HasErrors());
      if (uelab.has_value()) {
        EXPECT_TRUE(FindInst(*uelab, "top_udp_delay.u") != nullptr);
        EXPECT_TRUE(FindInst(*uelab, "top_udp_delay.u2") != nullptr);
      }
    }
  }
}

void TestArrayQueryFunctionsIeee20_7() {
  const char* src = R"sv(
typedef logic [11:4] tag_t;
typedef logic [23:16] shadowed_t;

typedef struct packed {
  logic [11:4] addr;
  logic [0:3]  ctrl;
} pkt_s;

module param_vec_child #(
  parameter int HI = 7,
  parameter int LO = 0,
  parameter logic [HI:LO] P = '0
) (
  input logic [HI:LO] bus_in
);
  localparam int P_LEFT  = $left(P);
  localparam int P_RIGHT = $right(P);
  localparam int P_LOW   = $low(P);
  localparam int P_HIGH  = $high(P);
  localparam int P_SIZE  = $size(P);
  localparam int P_INC   = $increment(P);
  localparam int P_DIMS  = $dimensions(P);
  localparam int P_UDIMS = $unpacked_dimensions(P);

  localparam int PORT_LEFT  = $left(bus_in);
  localparam int PORT_RIGHT = $right(bus_in);
  localparam int PORT_SIZE  = $size(bus_in);
endmodule

module top_queries;
  // Overridden parameter vector bounds [15:8].
  logic [15:8] ext_bus;
  param_vec_child #(.HI(15), .LO(8)) u_pv (.bus_in(ext_bus));

  // Descending non-zero LSB packed vector param.
  localparam logic [15:8] P = '0;
  localparam int P_LEFT  = $left(P);
  localparam int P_RIGHT = $right(P);
  localparam int P_LOW   = $low(P);
  localparam int P_HIGH  = $high(P);
  localparam int P_SIZE  = $size(P);
  localparam int P_INC   = $increment(P);
  localparam int P_DIMS  = $dimensions(P);
  localparam int P_UDIMS = $unpacked_dimensions(P);

  // Ascending packed vector param (`$increment == -1`).
  localparam logic [0:7] Q = '0;
  localparam int Q_LEFT  = $left(Q);
  localparam int Q_RIGHT = $right(Q);
  localparam int Q_LOW   = $low(Q);
  localparam int Q_HIGH  = $high(Q);
  localparam int Q_SIZE  = $size(Q);
  localparam int Q_INC   = $increment(Q);

  // Negative LSB packed vector param.
  localparam logic [3:-4] NEG = '0;
  localparam int NEG_LEFT  = $left(NEG);
  localparam int NEG_RIGHT = $right(NEG);
  localparam int NEG_LOW   = $low(NEG);
  localparam int NEG_HIGH  = $high(NEG);
  localparam int NEG_SIZE  = $size(NEG);
  localparam int NEG_INC   = $increment(NEG);

  // 2D packed vector (`logic [3:0][7:4] M`).
  logic [3:0][7:4] M;
  localparam int M_DIMS   = $dimensions(M);
  localparam int M_UDIMS  = $unpacked_dimensions(M);
  localparam int M_LEFT1  = $left(M, 1);
  localparam int M_RIGHT1 = $right(M, 1);
  localparam int M_SIZE1  = $size(M, 1);
  localparam int M_LEFT2  = $left(M, 2);
  localparam int M_RIGHT2 = $right(M, 2);
  localparam int M_LOW2   = $low(M, 2);
  localparam int M_HIGH2  = $high(M, 2);
  localparam int M_SIZE2  = $size(M, 2);
  localparam int M_M0_L   = $left(M[0]);
  localparam int M_M0_R   = $right(M[0]);

  // Mixed unpacked + packed localparam (`dim 1` = `[0:3]`, `dim 2` = `[15:8]`).
  localparam logic [15:8] A [0:3] = '{8'h11, 8'h22, 8'h33, 8'h44};
  localparam int A_DIMS   = $dimensions(A);
  localparam int A_UDIMS  = $unpacked_dimensions(A);
  localparam int A_LEFT1  = $left(A, 1);
  localparam int A_RIGHT1 = $right(A, 1);
  localparam int A_SIZE1  = $size(A, 1);
  localparam int A_INC1   = $increment(A, 1);
  localparam int A_LEFT2  = $left(A, 2);
  localparam int A_RIGHT2 = $right(A, 2);
  localparam int A_LOW2   = $low(A, 2);
  localparam int A_HIGH2  = $high(A, 2);
  localparam int A_SIZE2  = $size(A, 2);
  localparam int A_INC2   = $increment(A, 2);
  localparam int A0_LEFT  = $left(A[0]);
  localparam int A0_RIGHT = $right(A[0]);

  // Typedef & TypeArgExpr queries.
  localparam int TD_LEFT  = $left(tag_t);
  localparam int TD_RIGHT = $right(tag_t);
  localparam int TD_LOW   = $low(tag_t);
  localparam int TD_HIGH  = $high(tag_t);
  localparam int TD_SIZE  = $size(tag_t);
  localparam int TA_LOW   = $low(logic [9:2]);
  localparam int TA_HIGH  = $high(logic [9:2]);
  localparam int TA_LEFT  = $left(logic [9:2]);
  localparam int TA_RIGHT = $right(logic [9:2]);
  localparam int TA_SIZE  = $size(logic [9:2]);
  localparam int TA_INC   = $increment(logic [2:9]);

  // Inner variable shadows outer typedef `shadowed_t`.
  logic [5:2] shadowed_t;
  localparam int SH_LEFT  = $left(shadowed_t);
  localparam int SH_RIGHT = $right(shadowed_t);
  localparam int SH_SIZE  = $size(shadowed_t);

  // Packed struct & struct field queries.
  pkt_s s;
  localparam int S_DIMS      = $dimensions(s);
  localparam int S_SIZE      = $size(s);
  localparam int S_LEFT      = $left(s);
  localparam int S_RIGHT     = $right(s);
  localparam int SF_ADDR_L   = $left(s.addr);
  localparam int SF_ADDR_R   = $right(s.addr);
  localparam int SF_ADDR_SZ  = $size(s.addr);
  localparam int SF_CTRL_L   = $left(s.ctrl);
  localparam int SF_CTRL_R   = $right(s.ctrl);
  localparam int SF_CTRL_INC = $increment(s.ctrl);

  // Scalar 1-bit `logic`, `real`, and `int` edge cases.
  logic scalar_bit;
  real  scalar_real;
  localparam int N_INT = 5;
  localparam int SCALAR_DIMS = $dimensions(scalar_bit);
  localparam int REAL_DIMS   = $dimensions(scalar_real);
  localparam int INT_DIMS    = $dimensions(N_INT);
  localparam int INT_SIZE    = $size(N_INT);
  localparam int INT_LEFT    = $left(N_INT);

  // Out-of-range `dim` must evaluate to 32-bit signed `'x`.
  localparam integer OOB_HI_VAL = $size(P, 2);
  localparam integer OOB_LO_VAL = $left(P, 0);
  localparam logic   OOB_HI_UNK = $isunknown($size(P, 2));
  localparam logic   OOB_LO_UNK = $isunknown($left(P, 0));
  localparam logic   SCALAR_UNK = $isunknown($size(scalar_bit));
endmodule
)sv";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto cu = sv::syntax::ParseSourceString(sm, "array_queries.sv", src, {}, {}, &diags);
  EXPECT_TRUE(cu.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!cu.has_value()) {
    return;
  }

  sv::sema::ElaborateOptions opts;
  opts.top_module = "top_queries";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*cu, opts);
  if (!elab.has_value()) {
    std::fprintf(stderr, "TestArrayQueryFunctionsIeee20_7 failed: %s\n",
                 elab.error().message.c_str());
  }
  EXPECT_TRUE(elab.has_value());
  if (!elab.has_value()) {
    return;
  }

  const auto* pv = FindInst(*elab, "top_queries.u_pv");
  ExpectParamI64(pv, "P_LEFT", 15);
  ExpectParamI64(pv, "P_RIGHT", 8);
  ExpectParamI64(pv, "P_LOW", 8);
  ExpectParamI64(pv, "P_HIGH", 15);
  ExpectParamI64(pv, "P_SIZE", 8);
  ExpectParamI64(pv, "P_INC", 1);
  ExpectParamI64(pv, "P_DIMS", 1);
  ExpectParamI64(pv, "P_UDIMS", 0);
  ExpectParamI64(pv, "PORT_LEFT", 15);
  ExpectParamI64(pv, "PORT_RIGHT", 8);
  ExpectParamI64(pv, "PORT_SIZE", 8);

  const auto* top = FindInst(*elab, "top_queries");
  ExpectParamI64(top, "P_LEFT", 15);
  ExpectParamI64(top, "P_RIGHT", 8);
  ExpectParamI64(top, "P_LOW", 8);
  ExpectParamI64(top, "P_HIGH", 15);
  ExpectParamI64(top, "P_SIZE", 8);
  ExpectParamI64(top, "P_INC", 1);
  ExpectParamI64(top, "P_DIMS", 1);
  ExpectParamI64(top, "P_UDIMS", 0);

  ExpectParamI64(top, "Q_LEFT", 0);
  ExpectParamI64(top, "Q_RIGHT", 7);
  ExpectParamI64(top, "Q_LOW", 0);
  ExpectParamI64(top, "Q_HIGH", 7);
  ExpectParamI64(top, "Q_SIZE", 8);
  ExpectParamI64(top, "Q_INC", -1);

  ExpectParamI64(top, "NEG_LEFT", 3);
  ExpectParamI64(top, "NEG_RIGHT", -4);
  ExpectParamI64(top, "NEG_LOW", -4);
  ExpectParamI64(top, "NEG_HIGH", 3);
  ExpectParamI64(top, "NEG_SIZE", 8);
  ExpectParamI64(top, "NEG_INC", 1);

  ExpectParamI64(top, "M_DIMS", 2);
  ExpectParamI64(top, "M_UDIMS", 0);
  ExpectParamI64(top, "M_LEFT1", 3);
  ExpectParamI64(top, "M_RIGHT1", 0);
  ExpectParamI64(top, "M_SIZE1", 4);
  ExpectParamI64(top, "M_LEFT2", 7);
  ExpectParamI64(top, "M_RIGHT2", 4);
  ExpectParamI64(top, "M_LOW2", 4);
  ExpectParamI64(top, "M_HIGH2", 7);
  ExpectParamI64(top, "M_SIZE2", 4);
  ExpectParamI64(top, "M_M0_L", 7);
  ExpectParamI64(top, "M_M0_R", 4);

  ExpectParamI64(top, "A_DIMS", 2);
  ExpectParamI64(top, "A_UDIMS", 1);
  ExpectParamI64(top, "A_LEFT1", 0);
  ExpectParamI64(top, "A_RIGHT1", 3);
  ExpectParamI64(top, "A_SIZE1", 4);
  ExpectParamI64(top, "A_INC1", -1);
  ExpectParamI64(top, "A_LEFT2", 15);
  ExpectParamI64(top, "A_RIGHT2", 8);
  ExpectParamI64(top, "A_LOW2", 8);
  ExpectParamI64(top, "A_HIGH2", 15);
  ExpectParamI64(top, "A_SIZE2", 8);
  ExpectParamI64(top, "A_INC2", 1);
  ExpectParamI64(top, "A0_LEFT", 15);
  ExpectParamI64(top, "A0_RIGHT", 8);

  ExpectParamI64(top, "TD_LEFT", 11);
  ExpectParamI64(top, "TD_RIGHT", 4);
  ExpectParamI64(top, "TD_LOW", 4);
  ExpectParamI64(top, "TD_HIGH", 11);
  ExpectParamI64(top, "TD_SIZE", 8);
  ExpectParamI64(top, "TA_LOW", 2);
  ExpectParamI64(top, "TA_HIGH", 9);
  ExpectParamI64(top, "TA_LEFT", 9);
  ExpectParamI64(top, "TA_RIGHT", 2);
  ExpectParamI64(top, "TA_SIZE", 8);
  ExpectParamI64(top, "TA_INC", -1);

  ExpectParamI64(top, "SH_LEFT", 5);
  ExpectParamI64(top, "SH_RIGHT", 2);
  ExpectParamI64(top, "SH_SIZE", 4);

  ExpectParamI64(top, "S_DIMS", 1);
  ExpectParamI64(top, "S_SIZE", 12);
  ExpectParamI64(top, "S_LEFT", 11);
  ExpectParamI64(top, "S_RIGHT", 0);
  ExpectParamI64(top, "SF_ADDR_L", 11);
  ExpectParamI64(top, "SF_ADDR_R", 4);
  ExpectParamI64(top, "SF_ADDR_SZ", 8);
  ExpectParamI64(top, "SF_CTRL_L", 0);
  ExpectParamI64(top, "SF_CTRL_R", 3);
  ExpectParamI64(top, "SF_CTRL_INC", -1);

  ExpectParamI64(top, "SCALAR_DIMS", 0);
  ExpectParamI64(top, "REAL_DIMS", 0);
  ExpectParamI64(top, "INT_DIMS", 1);
  ExpectParamI64(top, "INT_SIZE", 32);
  ExpectParamI64(top, "INT_LEFT", 31);

  ExpectParamUnknown(top, "OOB_HI_VAL");
  ExpectParamUnknown(top, "OOB_LO_VAL");
  ExpectParamI64(top, "OOB_HI_UNK", 1);
  ExpectParamI64(top, "OOB_LO_UNK", 1);
  ExpectParamI64(top, "SCALAR_UNK", 1);

  // Adversarial negative test: unknown identifier in `$size(...)` must produce an elaboration
  // error instead of silently evaluating as 1-bit `logic`.
  {
    const char* bad_src = R"sv(
module bad_query;
  localparam int BAD = $size(nonexistent_signal_xyz);
endmodule
)sv";
    sv::syntax::SourceManager bsm;
    auto bcu = sv::syntax::ParseSourceString(bsm, "bad_query.sv", bad_src);
    EXPECT_TRUE(bcu.has_value());
    if (bcu.has_value()) {
      sv::sema::ElaborateOptions bopts;
      bopts.top_module = "bad_query";
      auto belab = sv::sema::Elaborate(*bcu, bopts);
      EXPECT_TRUE(!belab.has_value());
    }
  }

  // Findings #5, #6, #11, #12: typedef unpacked arrays (`mem_t`), associative array bounds (`'x`),
  // unknown `dim` (`'x`), `string` (`$dimensions==1`), class handle (`$dimensions==0`), struct
  // array field `S.arr[0]` `[15:8]` bounds, cast arg `$size(logic [7:0]'(4'h5))`, and negative
  // tests for unknown compound roots & invalid arity.
  {
    const char* ext_src = R"sv(
typedef logic [7:0] mem_t [0:3];

typedef struct {
  logic [15:8] arr [0:3];
  logic [15:8] mat [0:1][0:3];
} arr_wrap_s;

class dummy_handle_c;
endclass

module top_queries_ext;
  // Finding #5: typedef with unpacked dims (`mem_t`), variable `mem_t arr`, param `mem_t MP`.
  localparam int MT_DIMS  = $dimensions(mem_t);
  localparam int MT_UDIMS = $unpacked_dimensions(mem_t);
  localparam int MT_SIZE1 = $size(mem_t, 1);
  localparam int MT_SIZE2 = $size(mem_t, 2);
  localparam int MT_LEFT1 = $left(mem_t, 1);
  localparam int MT_RGT1  = $right(mem_t, 1);
  localparam int MT_BITS  = $bits(mem_t);

  mem_t arr;
  localparam int ARR_DIMS  = $dimensions(arr);
  localparam int ARR_UDIMS = $unpacked_dimensions(arr);
  localparam int ARR_SIZE1 = $size(arr, 1);
  localparam int ARR_SIZE2 = $size(arr, 2);
  localparam int ARR_BITS  = $bits(arr);
  localparam int ARR0_L    = $left(arr[0]);
  localparam int ARR0_R    = $right(arr[0]);
  localparam bit TYPE_ARR_EQ_MEM  = (type(arr) == type(mem_t));
  localparam bit TYPE_ARR_EQ_ELEM = (type(arr) == type(logic [7:0]));
  type(arr) arr_copy;
  localparam int ARRCOPY_UDIMS = $unpacked_dimensions(arr_copy);
  localparam int ARRCOPY_SIZE1 = $size(arr_copy, 1);

  localparam mem_t MP = '{8'h11, 8'h22, 8'h33, 8'h44};
  localparam int MP_DIMS  = $dimensions(MP);
  localparam int MP_UDIMS = $unpacked_dimensions(MP);
  localparam int MP_SIZE1 = $size(MP, 1);
  localparam int MP_SIZE2 = $size(MP, 2);
  localparam int MP_BITS  = $bits(MP);

  // Finding #6.1: Associative array bounds return `'x` while `$size` returns count.
  int aa [string];
  localparam int   AA_DIMS    = $dimensions(aa);
  localparam int   AA_UDIMS   = $unpacked_dimensions(aa);
  localparam int   AA_SIZE    = $size(aa);
  localparam logic AA_L_UNK   = $isunknown($left(aa));
  localparam logic AA_R_UNK   = $isunknown($right(aa));
  localparam logic AA_LO_UNK  = $isunknown($low(aa));
  localparam logic AA_HI_UNK  = $isunknown($high(aa));
  localparam logic AA_INC_UNK = $isunknown($increment(aa));

  localparam int aa_c [string] = '{"a": 10, "b": 20};
  localparam int   AAC_SIZE  = $size(aa_c);
  localparam logic AAC_L_UNK = $isunknown($left(aa_c));

  // Finding #6.2: Unknown `dim` expression returns `'x`.
  localparam logic [15:8] P = '0;
  localparam logic UNK_DIM_SZ = $isunknown($size(P, 32'bx));
  localparam logic UNK_DIM_L  = $isunknown($left(P, 4'b1x00));

  // Finding #6.3: `string` contributes 1 non-unpacked dimension.
  string s_var;
  localparam int SVAR_DIMS  = $dimensions(s_var);
  localparam int SVAR_UDIMS = $unpacked_dimensions(s_var);
  localparam string S_PAR = "hello";
  localparam int SPAR_DIMS  = $dimensions(S_PAR);
  localparam int SPAR_UDIMS = $unpacked_dimensions(S_PAR);
  localparam int SPAR_SIZE  = $size(S_PAR);

  // Finding #6.4: Class handle has 0 dimensions and `$size(c) == 'x`.
  dummy_handle_c c_hdl;
  localparam int   CLS_DIMS   = $dimensions(c_hdl);
  localparam int   CLS_UDIMS  = $unpacked_dimensions(c_hdl);
  localparam logic CLS_SZ_UNK = $isunknown($size(c_hdl));

  // Finding #12.2: Struct array field `SW.arr[0]` and `SW.mat[0]` preserve `[15:8]` bounds.
  localparam arr_wrap_s SW = '{
    arr: '{8'h1, 8'h2, 8'h3, 8'h4},
    mat: '{'{8'h1, 8'h2, 8'h3, 8'h4}, '{8'h5, 8'h6, 8'h7, 8'h8}}
  };
  localparam int SW_A0_L  = $left(SW.arr[0]);
  localparam int SW_A0_R  = $right(SW.arr[0]);
  localparam int SW_A0_SZ = $size(SW.arr[0]);
  localparam int SW_M0_L2 = $left(SW.mat[0], 2);
  localparam int SW_M0_R2 = $right(SW.mat[0], 2);

  // Finding #11: Type-cast expression argument to `$size` / `$left` / `$right`.
  localparam int CAST_SZ = $size(logic [7:0]'(4'h5));
  localparam int CAST_L  = $left(logic [15:8]'(4'h5));
  localparam int CAST_R  = $right(logic [15:8]'(4'h5));
endmodule
)sv";
    sv::syntax::SourceManager esm;
    sv::DiagnosticBag ediags;
    auto ecu = sv::syntax::ParseSourceString(esm, "array_queries_ext.sv", ext_src, {}, {}, &ediags);
    EXPECT_TRUE(ecu.has_value());
    EXPECT_TRUE(!ediags.HasErrors());
    if (ecu.has_value()) {
      sv::sema::ElaborateOptions eopts;
      eopts.top_module = "top_queries_ext";
      eopts.sources = &esm;
      eopts.diagnostics = &ediags;
      auto eelab = sv::sema::Elaborate(*ecu, eopts);
      if (!eelab.has_value()) {
        std::fprintf(stderr, "array_queries_ext failed: %s\n", eelab.error().message.c_str());
      }
      EXPECT_TRUE(eelab.has_value());
      if (eelab.has_value()) {
        const auto* top_ext = FindInst(*eelab, "top_queries_ext");
        ExpectParamI64(top_ext, "MT_DIMS", 2);
        ExpectParamI64(top_ext, "MT_UDIMS", 1);
        ExpectParamI64(top_ext, "MT_SIZE1", 4);
        ExpectParamI64(top_ext, "MT_SIZE2", 8);
        ExpectParamI64(top_ext, "MT_LEFT1", 0);
        ExpectParamI64(top_ext, "MT_RGT1", 3);
        ExpectParamI64(top_ext, "MT_BITS", 32);

        ExpectParamI64(top_ext, "ARR_DIMS", 2);
        ExpectParamI64(top_ext, "ARR_UDIMS", 1);
        ExpectParamI64(top_ext, "ARR_SIZE1", 4);
        ExpectParamI64(top_ext, "ARR_SIZE2", 8);
        ExpectParamI64(top_ext, "ARR_BITS", 32);
        ExpectParamI64(top_ext, "ARR0_L", 7);
        ExpectParamI64(top_ext, "ARR0_R", 0);
        ExpectParamI64(top_ext, "TYPE_ARR_EQ_MEM", 1);
        ExpectParamI64(top_ext, "TYPE_ARR_EQ_ELEM", 0);
        ExpectParamI64(top_ext, "ARRCOPY_UDIMS", 1);
        ExpectParamI64(top_ext, "ARRCOPY_SIZE1", 4);

        ExpectParamI64(top_ext, "MP_DIMS", 2);
        ExpectParamI64(top_ext, "MP_UDIMS", 1);
        ExpectParamI64(top_ext, "MP_SIZE1", 4);
        ExpectParamI64(top_ext, "MP_SIZE2", 8);
        ExpectParamI64(top_ext, "MP_BITS", 32);

        ExpectParamI64(top_ext, "AA_DIMS", 2);
        ExpectParamI64(top_ext, "AA_UDIMS", 1);
        ExpectParamI64(top_ext, "AA_SIZE", 0);
        ExpectParamI64(top_ext, "AA_L_UNK", 1);
        ExpectParamI64(top_ext, "AA_R_UNK", 1);
        ExpectParamI64(top_ext, "AA_LO_UNK", 1);
        ExpectParamI64(top_ext, "AA_HI_UNK", 1);
        ExpectParamI64(top_ext, "AA_INC_UNK", 1);
        ExpectParamI64(top_ext, "AAC_SIZE", 2);
        ExpectParamI64(top_ext, "AAC_L_UNK", 1);

        ExpectParamI64(top_ext, "UNK_DIM_SZ", 1);
        ExpectParamI64(top_ext, "UNK_DIM_L", 1);

        ExpectParamI64(top_ext, "SVAR_DIMS", 1);
        ExpectParamI64(top_ext, "SVAR_UDIMS", 0);
        ExpectParamI64(top_ext, "SPAR_DIMS", 1);
        ExpectParamI64(top_ext, "SPAR_UDIMS", 0);
        ExpectParamI64(top_ext, "SPAR_SIZE", 5);

        ExpectParamI64(top_ext, "CLS_DIMS", 0);
        ExpectParamI64(top_ext, "CLS_UDIMS", 0);
        ExpectParamI64(top_ext, "CLS_SZ_UNK", 1);

        ExpectParamI64(top_ext, "SW_A0_L", 15);
        ExpectParamI64(top_ext, "SW_A0_R", 8);
        ExpectParamI64(top_ext, "SW_A0_SZ", 8);
        ExpectParamI64(top_ext, "SW_M0_L2", 15);
        ExpectParamI64(top_ext, "SW_M0_R2", 8);

        ExpectParamI64(top_ext, "CAST_SZ", 8);
        ExpectParamI64(top_ext, "CAST_L", 15);
        ExpectParamI64(top_ext, "CAST_R", 8);
      }
    }
  }

  // Finding #12.1 & #12.3 negative tests: unknown root identifiers in compound expressions
  // (`no_such[0]`, `no_such.f`) and invalid array-query arity must produce elaboration errors.
  const char* neg_queries[] = {
      "module bad_q; localparam int X = $dimensions(no_such[0]); endmodule",
      "module bad_q; localparam int X = $size(no_such.f); endmodule",
      "module bad_q; logic [7:0] v; localparam int X = $dimensions(v, 1); endmodule",
      "module bad_q; logic [7:0] v; localparam int X = $size(v, 1, 2); endmodule",
  };
  for (const char* nq : neg_queries) {
    sv::syntax::SourceManager nsm;
    auto ncu = sv::syntax::ParseSourceString(nsm, "bad_q.sv", nq);
    EXPECT_TRUE(ncu.has_value());
    if (ncu.has_value()) {
      sv::sema::ElaborateOptions nopts;
      nopts.top_module = "bad_q";
      auto nelab = sv::sema::Elaborate(*ncu, nopts);
      EXPECT_TRUE(!nelab.has_value());
    }
  }
}

void TestInsideExprAndCaseInsideConstFunc() {
  const char* src = R"sv(
module gen_worker #(parameter int TAG = 0);
  localparam int OUT_TAG = TAG;
endmodule

module top_inside #(parameter int G_PORT = 3);
  // Discrete lists.
  localparam bit DISC_HIT  = (G_PORT inside {2, 3, 8});
  localparam bit DISC_MISS = (G_PORT inside {2, 5, 8});

  // Inclusive, empty, and negative/signed ranges.
  localparam bit RNG_HIT   = (5 inside {[4:7]});
  localparam bit RNG_EDGE  = (4 inside {[4:7]});
  localparam bit RNG_MISS  = (8 inside {[4:7]});
  localparam bit RNG_EMPTY = (5 inside {[7:4]});
  localparam bit NEG_HIT   = (-2 inside {[-4:2]});
  localparam bit NEG_MISS  = (-5 inside {[-4:2]});

  // Unbounded `$` ranges.
  localparam bit UNB_LO_HIT  = (-100 inside {[$:3]});
  localparam bit UNB_LO_MISS = (4 inside {[$:3]});
  localparam bit UNB_HI_HIT  = (500 inside {[10:$]});
  localparam bit UNB_HI_MISS = (9 inside {[10:$]});

  // Tolerance ranges (`+:-` and `+:%`).
  localparam bit TOL_PM_LO   = (8 inside {[10 +:- 2]});
  localparam bit TOL_PM_HI   = (12 inside {[10 +:- 2]});
  localparam bit TOL_PM_OUT  = (13 inside {[10 +:- 2]});
  localparam bit TOL_PCT_LO  = (90 inside {[100 +:% 10]});
  localparam bit TOL_PCT_HI  = (110 inside {[100 +:% 10]});
  localparam bit TOL_PCT_OUT = (111 inside {[100 +:% 10]});

  // Wildcard matching (`==?`) and `1'b1` dominating `1'bx` vs `1'bx` on no definite match.
  localparam logic WILD_HIT      = (4'b1010 inside {4'b10??});
  localparam logic WILD_MISS     = (4'b1110 inside {4'b10??});
  localparam logic DOM_ONE_OVER_X = (4'b10x0 inside {4'b1010, 4'b10??});
  localparam logic UNK_NO_MATCH   = (4'b10x0 inside {4'b1010, 4'b0000});
  localparam logic UNK_IS_X       = $isunknown(UNK_NO_MATCH);

  // Unpacked array membership in `inside { ... }`.
  localparam int VALID_SET [0:3] = '{2, 5, 9, 14};
  localparam bit ARR_HIT  = (9 inside {VALID_SET});
  localparam bit ARR_MISS = (7 inside {VALID_SET});

  // `generate if` driven by `inside`.
  generate
    if (G_PORT inside {2, 3, 8}) begin : g_hit
      gen_worker #(.TAG(101)) u_w();
    end else begin : g_miss
      gen_worker #(.TAG(202)) u_w();
    end
  endgenerate

  // Constant functions exercising `inside`, `case ... inside`, `casez`, and `casex`.
  function automatic int classify_inside(input logic [3:0] x);
    int res;
    case (x) inside
      [4'd0:4'd3]:  res = 10;
      4'b10??:      res = 20;
      4'd5, 4'd6:   res = 30;
      default:      res = 99;
    endcase
    return res;
  endfunction

  function automatic int classify_casez_casex(input logic [3:0] x, input bit use_casex);
    if (use_casex) begin
      casex (x)
        4'b1010: return 1;
        4'b0???: return 2;
        default: return 3;
      endcase
    end else begin
      casez (x)
        4'b10??: return 11;
        4'b0110: return 22;
        default: return 33;
      endcase
    end
  endfunction

  function automatic int fn_inside_expr(input int v);
    if (v inside {[10:20], VALID_SET}) begin
      return 1;
    end
    return 0;
  endfunction

  localparam int CI_RNG   = classify_inside(4'd2);
  localparam int CI_WILD  = classify_inside(4'b1011);
  localparam int CI_DISC  = classify_inside(4'd6);
  localparam int CI_DEF   = classify_inside(4'd15);

  localparam int CZ_HIT   = classify_casez_casex(4'b1001, 1'b0);
  localparam int CZ_ZHIT  = classify_casez_casex(4'b01z0, 1'b0);
  localparam int CZ_XNO   = classify_casez_casex(4'b01x0, 1'b0);
  localparam int CX_XHIT  = classify_casez_casex(4'b10x0, 1'b1);

  localparam int FN_IN_1  = fn_inside_expr(14);
  localparam int FN_IN_2  = fn_inside_expr(15);
  localparam int FN_IN_0  = fn_inside_expr(99);
endmodule
)sv";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto cu = sv::syntax::ParseSourceString(sm, "inside_eval.sv", src, {}, {}, &diags);
  EXPECT_TRUE(cu.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!cu.has_value()) {
    return;
  }

  sv::sema::ElaborateOptions opts;
  opts.top_module = "top_inside";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*cu, opts);
  if (!elab.has_value()) {
    std::fprintf(stderr, "TestInsideExprAndCaseInsideConstFunc failed: %s\n",
                 elab.error().message.c_str());
  }
  EXPECT_TRUE(elab.has_value());
  if (!elab.has_value()) {
    return;
  }

  const auto* top = FindInst(*elab, "top_inside");
  ExpectParamI64(top, "DISC_HIT", 1);
  ExpectParamI64(top, "DISC_MISS", 0);

  ExpectParamI64(top, "RNG_HIT", 1);
  ExpectParamI64(top, "RNG_EDGE", 1);
  ExpectParamI64(top, "RNG_MISS", 0);
  ExpectParamI64(top, "RNG_EMPTY", 0);
  ExpectParamI64(top, "NEG_HIT", 1);
  ExpectParamI64(top, "NEG_MISS", 0);

  ExpectParamI64(top, "UNB_LO_HIT", 1);
  ExpectParamI64(top, "UNB_LO_MISS", 0);
  ExpectParamI64(top, "UNB_HI_HIT", 1);
  ExpectParamI64(top, "UNB_HI_MISS", 0);

  ExpectParamI64(top, "TOL_PM_LO", 1);
  ExpectParamI64(top, "TOL_PM_HI", 1);
  ExpectParamI64(top, "TOL_PM_OUT", 0);
  ExpectParamI64(top, "TOL_PCT_LO", 1);
  ExpectParamI64(top, "TOL_PCT_HI", 1);
  ExpectParamI64(top, "TOL_PCT_OUT", 0);

  ExpectParamI64(top, "WILD_HIT", 1);
  ExpectParamI64(top, "WILD_MISS", 0);
  ExpectParamI64(top, "DOM_ONE_OVER_X", 1);
  ExpectParamUnknown(top, "UNK_NO_MATCH");
  ExpectParamI64(top, "UNK_IS_X", 1);

  ExpectParamI64(top, "ARR_HIT", 1);
  ExpectParamI64(top, "ARR_MISS", 0);

  const auto* g_hit = FindInst(*elab, "top_inside.g_hit.u_w");
  const auto* g_miss = FindInst(*elab, "top_inside.g_miss.u_w");
  EXPECT_TRUE(g_hit != nullptr);
  EXPECT_TRUE(g_miss == nullptr);
  ExpectParamI64(g_hit, "OUT_TAG", 101);

  ExpectParamI64(top, "CI_RNG", 10);
  ExpectParamI64(top, "CI_WILD", 20);
  ExpectParamI64(top, "CI_DISC", 30);
  ExpectParamI64(top, "CI_DEF", 99);

  ExpectParamI64(top, "CZ_HIT", 11);
  ExpectParamI64(top, "CZ_ZHIT", 22);
  ExpectParamI64(top, "CZ_XNO", 33);
  ExpectParamI64(top, "CX_XHIT", 1);

  ExpectParamI64(top, "FN_IN_1", 1);
  ExpectParamI64(top, "FN_IN_2", 1);
  ExpectParamI64(top, "FN_IN_0", 0);

  // Findings #3, #4, #8, #9, #13: context-determined unsized fills & arithmetic LHS in `inside`,
  // `[$:$]` with X/Z LHS, negative nominal & wide-integer `+:%`, full-width `Logic4` vs `double`,
  // 3-valued double range with unknown bound, IEEE §12.5 common-width/unsigned `case`, string
  // literal matching in `case`, and tolerance / fill matching in `case ... inside`.
  {
    const char* adv_src = R"sv(
module top_inside_adv;
  // Finding #3: unsized fills `'1`/`'x`/`'0` & context-sized arithmetic LHS in `inside`.
  localparam logic FILL_ONE  = (8'hFF inside {'1});
  localparam logic FILL_RNG  = (8'hFF inside {[8'hFE : '1]});
  localparam logic FILL_WILD = (8'hFF inside {'x});
  localparam logic FILL_ZERO = (8'hFF inside {'0});
  localparam logic CTX_ADD   = ((4'd10 + 4'd10) inside {8'd20});
  localparam logic CTX_RNG   = ((4'd10 + 4'd10) inside {[8'd18 : 8'd22]});

  // Mixed-signedness `[lo:hi]` and tolerance ranges (`X = -4'sd1`).
  localparam logic signed [3:0] NEG_X = -4'sd1;
  localparam logic MIX_SG_R1 = (NEG_X inside {[8'd0 : 8'sd5]});
  localparam logic MIX_SG_R2 = ((NEG_X + 4'sd0) inside {[8'd0 : 8'sd5]});
  localparam logic MIX_SG_R3 = (NEG_X inside {[8'sd0 : 8'd5]});
  localparam logic MIX_SG_T1 = (NEG_X inside {[8'd16 +:- 8'd2]});
  localparam logic MIX_SG_T2 = ((NEG_X + 4'sd0) inside {[8'd16 +:- 8'd2]});

  // Finding #4: unbounded `[$:$]`, `[$:10]`, `[10:$]` with unknown LHS -> `1'bx`.
  localparam logic UNB_BOTH_X = (4'bxxxx inside {[$:$]});
  localparam logic UNB_LO_X   = (4'bxxxx inside {[$:10]});
  localparam logic UNB_HI_X   = (4'bxxxx inside {[10:$]});
  localparam logic UNB_BOTH_IS_X = $isunknown(UNB_BOTH_X);
  localparam logic UNB_LO_IS_X   = $isunknown(UNB_LO_X);
  localparam logic UNB_HI_IS_X   = $isunknown(UNB_HI_X);

  // Finding #8 & #9: negative nominal `[val +:% pct]`, negative pct/tol empty range, wide `+:%`,
  // and full-width 128-bit `Logic4` vs `double`.
  localparam logic NEG_PCT_HIT   = (-95 inside {[-100 +:% 10]});
  localparam logic NEG_PCT_MISS  = (-111 inside {[-100 +:% 10]});
  localparam logic NEG_PCT_REAL  = (-95.0 inside {[-100.0 +:% 10.0]});
  localparam logic NEG_PCT_EMPTY = (10 inside {[10 +:% -5]});
  localparam logic NEG_TOL_EMPTY = (10 inside {[10 +:- -2]});

  localparam logic [127:0] BIG1 = 128'h1_0000_0000_0000_0000;
  localparam logic [127:0] BIG2 = 128'h1_0000_0000_0000_0000 + 128'd1;
  localparam logic WIDE_VS_ZERO = (BIG1 inside {0.0});
  localparam logic WIDE_PCT_HIT = (BIG1 inside {[BIG1 +:% 1]});
  localparam logic WIDE_PCT_EX  = (BIG2 inside {[BIG1 +:% 0]});

  // Finding #13b: `double` range with unknown `Logic4` bound (`0 && X == 0`).
  localparam logic DBL_UNK_FALSE     = (5.0 inside {[4'bx : 3.0]});
  localparam logic DBL_UNK_FALSE_UNK = $isunknown(DBL_UNK_FALSE);
  localparam logic DBL_UNK_MAYBE     = (2.0 inside {[4'bx : 3.0]});
  localparam logic DBL_UNK_MAYBE_UNK = $isunknown(DBL_UNK_MAYBE);

  // Finding #3: IEEE §12.5 common width/unsignedness across all `case` items.
  function automatic int f_case(input logic signed [3:0] x);
    case (x)
      8'sb1111_1111: return 1;
      8'd0:          return 2;
      8'd15:         return 3;
      default:       return 0;
    endcase
  endfunction

  // Finding #13a: string literal vs integral vector in `case`.
  function automatic int f_case_str(input logic [7:0] c);
    case (c)
      "A":     return 10;
      "B":     return 20;
      default: return 0;
    endcase
  endfunction

  // Finding #9: full-width `Logic4` vs `double` in `case`.
  function automatic int f_case_wide_real(input real r);
    case (r)
      128'h1_0000_0000_0000_0000: return 1;
      default:                    return 2;
    endcase
  endfunction

  // Finding #3 & #8: `case (x) inside` with tolerance ranges and unsized fill `'1`.
  function automatic int f_case_inside_tol(input int v);
    case (v) inside
      [10 +:- 2]:    return 1;
      [-100 +:% 10]: return 2;
      default:       return 0;
    endcase
  endfunction

  function automatic int f_case_inside_fill(input logic [7:0] v);
    case (v) inside
      '1:      return 11;
      default: return 22;
    endcase
  endfunction

  localparam int FC_RES      = f_case(4'sb1111);
  localparam int FC_STR_A    = f_case_str(8'h41);
  localparam int FC_STR_B    = f_case_str(8'h42);
  localparam int FC_STR_C    = f_case_str(8'h43);
  localparam int FC_WIDE_R   = f_case_wide_real(0.0);
  localparam int FCI_TOL_PM  = f_case_inside_tol(11);
  localparam int FCI_TOL_PCT = f_case_inside_tol(-95);
  localparam int FCI_TOL_DEF = f_case_inside_tol(50);
  localparam int FCI_FILL_Y  = f_case_inside_fill(8'hFF);
  localparam int FCI_FILL_N  = f_case_inside_fill(8'h01);
endmodule
)sv";
    sv::syntax::SourceManager asm_;
    sv::DiagnosticBag adiags;
    auto acu = sv::syntax::ParseSourceString(asm_, "inside_adv.sv", adv_src, {}, {}, &adiags);
    EXPECT_TRUE(acu.has_value());
    EXPECT_TRUE(!adiags.HasErrors());
    if (acu.has_value()) {
      sv::sema::ElaborateOptions aopts;
      aopts.top_module = "top_inside_adv";
      aopts.sources = &asm_;
      aopts.diagnostics = &adiags;
      auto aelab = sv::sema::Elaborate(*acu, aopts);
      if (!aelab.has_value()) {
        std::fprintf(stderr, "inside_adv failed: %s\n", aelab.error().message.c_str());
      }
      EXPECT_TRUE(aelab.has_value());
      if (aelab.has_value()) {
        const auto* adv = FindInst(*aelab, "top_inside_adv");
        ExpectParamI64(adv, "FILL_ONE", 1);
        ExpectParamI64(adv, "FILL_RNG", 1);
        ExpectParamI64(adv, "FILL_WILD", 1);
        ExpectParamI64(adv, "FILL_ZERO", 0);
        ExpectParamI64(adv, "CTX_ADD", 1);
        ExpectParamI64(adv, "CTX_RNG", 1);
        ExpectParamI64(adv, "MIX_SG_R1", 0);
        ExpectParamI64(adv, "MIX_SG_R2", 0);
        ExpectParamI64(adv, "MIX_SG_R3", 0);
        ExpectParamI64(adv, "MIX_SG_T1", 0);
        ExpectParamI64(adv, "MIX_SG_T2", 0);

        ExpectParamUnknown(adv, "UNB_BOTH_X");
        ExpectParamUnknown(adv, "UNB_LO_X");
        ExpectParamUnknown(adv, "UNB_HI_X");
        ExpectParamI64(adv, "UNB_BOTH_IS_X", 1);
        ExpectParamI64(adv, "UNB_LO_IS_X", 1);
        ExpectParamI64(adv, "UNB_HI_IS_X", 1);

        ExpectParamI64(adv, "NEG_PCT_HIT", 1);
        ExpectParamI64(adv, "NEG_PCT_MISS", 0);
        ExpectParamI64(adv, "NEG_PCT_REAL", 1);
        ExpectParamI64(adv, "NEG_PCT_EMPTY", 0);
        ExpectParamI64(adv, "NEG_TOL_EMPTY", 0);

        ExpectParamI64(adv, "WIDE_VS_ZERO", 0);
        ExpectParamI64(adv, "WIDE_PCT_HIT", 1);
        ExpectParamI64(adv, "WIDE_PCT_EX", 0);

        ExpectParamI64(adv, "DBL_UNK_FALSE", 0);
        ExpectParamI64(adv, "DBL_UNK_FALSE_UNK", 0);
        ExpectParamUnknown(adv, "DBL_UNK_MAYBE");
        ExpectParamI64(adv, "DBL_UNK_MAYBE_UNK", 1);

        ExpectParamI64(adv, "FC_RES", 3);
        ExpectParamI64(adv, "FC_STR_A", 10);
        ExpectParamI64(adv, "FC_STR_B", 20);
        ExpectParamI64(adv, "FC_STR_C", 0);
        ExpectParamI64(adv, "FC_WIDE_R", 2);
        ExpectParamI64(adv, "FCI_TOL_PM", 1);
        ExpectParamI64(adv, "FCI_TOL_PCT", 2);
        ExpectParamI64(adv, "FCI_TOL_DEF", 0);
        ExpectParamI64(adv, "FCI_FILL_Y", 11);
        ExpectParamI64(adv, "FCI_FILL_N", 22);
      }
    }
  }
}

void TestTimeLiteralElabConst() {
  const char* src = R"sv(
`timescale 1ns/1ps

package time_pkg;
  localparam realtime PKG_T = 2ps;
endpackage

module mod_ps_ps;
  timeunit 1ps;
  timeprecision 1ps;
  localparam realtime X          = 2ps;
  localparam time     T          = 2ns;
  localparam realtime STEP       = 1step;
  localparam realtime ROUND_HALF = 500fs;
  localparam realtime SUM_PS     = 2ps + 500fs;
endmodule

module mod_ns_ps;
  timeunit 1ns;
  timeprecision 1ps;
  typedef realtime my_rt_t;
  localparam realtime X    = 2ps;
  localparam real     R    = 2.5ns;
  localparam realtime STEP = 1step;
  localparam time     T    = 2us;
  localparam realtime SCI  = 1e2ps;
  localparam my_rt_t  TD_X = 2ps;
  localparam bit      TIME_GT_NEG     = (2ns > -1);
  localparam bit      TIME_LT_NEG     = (2ns < -1);
  localparam realtime TIME_ADD_NEG    = 2ns + (-1);
  localparam bit      TIME_IN_NEG     = (2ns inside {[-1 : 5ns]});
  localparam bit      TIME_IN_NEG_OUT = (2ns inside {[-5 : -1]});
endmodule

module mod_ns_ns;
  timeunit 1ns;
  timeprecision 1ns;
  localparam realtime X       = 2ps;
  localparam realtime HALF_NS = 500ps;
  localparam realtime STEP    = 1step;
endmodule

module mod_ps_fs;
  timeunit 1ps;
  timeprecision 1fs;
  localparam realtime SUM      = 2ps + 500fs;
  localparam real     SUM_REAL = 2ps + 500fs;
  localparam realtime STEP     = 1step;
  localparam time     T_ROUND  = 2ps + 500fs;
endmodule

module top_time_lit;
  import time_pkg::*;
  localparam realtime FROM_PKG = PKG_T;
  mod_ps_ps u_ps_ps();
  mod_ns_ps u_ns_ps();
  mod_ns_ns u_ns_ns();
  mod_ps_fs u_ps_fs();
endmodule
)sv";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto cu = sv::syntax::ParseSourceString(sm, "time_lit_elab.sv", src, {}, {}, &diags);
  EXPECT_TRUE(cu.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!cu.has_value()) {
    return;
  }

  sv::sema::ElaborateOptions opts;
  opts.top_module = "top_time_lit";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*cu, opts);
  if (!elab.has_value()) {
    std::fprintf(stderr, "TestTimeLiteralElabConst failed: %s\n", elab.error().message.c_str());
  }
  EXPECT_TRUE(elab.has_value());
  if (!elab.has_value()) {
    return;
  }

  const auto* top = FindInst(*elab, "top_time_lit");
  ExpectParamDouble(top, "FROM_PKG", 0.002);

  const auto* u_ps_ps = FindInst(*elab, "top_time_lit.u_ps_ps");
  ExpectParamDouble(u_ps_ps, "X", 2.0);
  ExpectParamI64(u_ps_ps, "T", 2000);
  ExpectParamDouble(u_ps_ps, "STEP", 1.0);
  ExpectParamDouble(u_ps_ps, "ROUND_HALF", 1.0);
  ExpectParamDouble(u_ps_ps, "SUM_PS", 3.0);

  const auto* u_ns_ps = FindInst(*elab, "top_time_lit.u_ns_ps");
  ExpectParamDouble(u_ns_ps, "X", 0.002);
  ExpectParamDouble(u_ns_ps, "R", 2.5);
  ExpectParamDouble(u_ns_ps, "STEP", 0.001);
  ExpectParamI64(u_ns_ps, "T", 2000);
  ExpectParamDouble(u_ns_ps, "SCI", 0.1);
  ExpectParamDouble(u_ns_ps, "TD_X", 0.002);
  ExpectParamI64(u_ns_ps, "TIME_GT_NEG", 1);
  ExpectParamI64(u_ns_ps, "TIME_LT_NEG", 0);
  ExpectParamDouble(u_ns_ps, "TIME_ADD_NEG", 1.0);
  ExpectParamI64(u_ns_ps, "TIME_IN_NEG", 1);
  ExpectParamI64(u_ns_ps, "TIME_IN_NEG_OUT", 0);

  const auto* u_ns_ns = FindInst(*elab, "top_time_lit.u_ns_ns");
  ExpectParamDouble(u_ns_ns, "X", 0.0);
  ExpectParamDouble(u_ns_ns, "HALF_NS", 1.0);
  ExpectParamDouble(u_ns_ns, "STEP", 1.0);

  const auto* u_ps_fs = FindInst(*elab, "top_time_lit.u_ps_fs");
  ExpectParamDouble(u_ps_fs, "SUM", 2.5);
  ExpectParamDouble(u_ps_fs, "SUM_REAL", 2.5);
  ExpectParamDouble(u_ps_fs, "STEP", 0.001);
  ExpectParamI64(u_ps_fs, "T_ROUND", 3);

  // Compilation-unit `timeunit 1ps;` without `timeprecision` must clamp precision to <= 1ps.
  {
    const char* unit_tu_src = R"sv(
timeunit 1ps;
localparam realtime U_T    = 2ps;
localparam realtime U_STEP = 1step;

module top_unit_tu;
  localparam realtime GOT_T    = U_T;
  localparam realtime GOT_STEP = U_STEP;
endmodule
)sv";
    sv::syntax::SourceManager usm;
    sv::DiagnosticBag udiags;
    auto ucu = sv::syntax::ParseSourceString(usm, "unit_timeunit.sv", unit_tu_src, {}, {}, &udiags);
    EXPECT_TRUE(ucu.has_value());
    EXPECT_TRUE(!udiags.HasErrors());
    if (ucu.has_value()) {
      sv::sema::ElaborateOptions uopts;
      uopts.top_module = "top_unit_tu";
      uopts.sources = &usm;
      uopts.diagnostics = &udiags;
      auto uelab = sv::sema::Elaborate(*ucu, uopts);
      if (!uelab.has_value()) {
        std::fprintf(stderr, "TestTimeLiteralElabConst (unit_tu) failed: %s\n",
                     uelab.error().message.c_str());
      }
      EXPECT_TRUE(uelab.has_value());
      if (uelab.has_value()) {
        const auto* utop = FindInst(*uelab, "top_unit_tu");
        ExpectParamDouble(utop, "GOT_T", 2.0);
        ExpectParamDouble(utop, "GOT_STEP", 1.0);
      }
    }
  }
}

void TestPackedStructAndArrayAssignPatternFills() {
  const char* src = R"sv(
module top_pat_fill;
  typedef struct packed {
    logic [15:0] field_a;
    logic [7:0]  field_b;
    logic [3:0]  field_c;
  } s_t;

  localparam s_t P_NAMED_DEF = '{field_a: '1, default: '0};
  localparam s_t P_DEF_ONE   = '{default: '1};
  localparam s_t P_POS_FILL  = '{'1, '0, '1};
  localparam s_t P_REP_FILL  = '{2{'1}, '0};
  localparam s_t P_DEF_X     = '{default: 'x};
  localparam s_t P_DEF_Z     = '{default: 'z};

  typedef logic [7:0] u8_t;
  typedef struct packed {
    u8_t        hi;
    logic [3:0] mid;
    u8_t        lo;
  } tk_t;
  localparam tk_t P_TYPE_KEY = '{u8_t: '1, default: '0};
  localparam tk_t P_TYPE_OVR = '{u8_t: '1, lo: 8'h5A, default: '0};

  typedef struct packed {
    logic [7:0] a;
    logic [7:0] b;
  } inner_t;
  typedef struct packed {
    inner_t          sub;
    logic [1:0][7:0] arr;
  } outer_t;

  localparam outer_t O_NEST_NAMED = '{sub: '{a: '1, default: '0}, arr: '{'1, 8'h5A}};
  localparam outer_t O_NEST_DEF1  = '{default: '1};
  localparam outer_t O_NEST_SUBD1 = '{sub: '{default: '1}, arr: '{default: '1}};

  localparam logic [3:0][7:0]      PA_DEF1       = '{default: '1};
  localparam logic [3:0][7:0]      PA_POS        = '{'1, '0, '1, 8'hA5};
  localparam logic [3:0][7:0]      PA_REP        = '{2{'1}, 2{'0}};
  localparam logic [1:0][1:0][7:0] PA_3D_DEF     = '{default: '{'1, 8'h3C}};
  localparam inner_t [1:0]         PA_STRUCT_DEF = '{default: '{a: '1, default: '0}};

  // IEEE 1800-2023 §11.8.2: LHS target supplies width only, never RHS signedness.
  typedef struct packed {
    shortint s;
  } st_s_t;
  typedef struct packed {
    logic [15:0] u;
  } st_u_t;
  localparam st_s_t P_S_NOT  = '{s: ~8'h80};
  localparam st_s_t P_S_ADD  = '{s: 8'h80 + 8'h00};
  localparam st_u_t P_U_ADD  = '{u: 8'sh80 + 8'sd0};
  localparam st_u_t P_U_ASHR = '{u: 8'sh80 >>> 1};

  localparam shortint [1:0]    PA_S_MIX = '{~8'h80, 8'h80 + 8'h00};
  localparam shortint [1:0]    PA_S_DEF = '{default: ~8'h80};
  localparam logic [1:0][15:0] PA_U_MIX = '{8'sh80 + 8'sd0, 8'sh80 >>> 1};
  localparam logic [1:0][15:0] PA_U_DEF = '{default: 8'sh80 >>> 1};

  // 2D packed array of integer atom type (`byte`).
  localparam byte [1:0][3:0] PA_BYTE_2D = '{default: '{default: 8'hAA}};
endmodule
)sv";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto cu = sv::syntax::ParseSourceString(sm, "pat_fill.sv", src, {}, {}, &diags);
  EXPECT_TRUE(cu.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!cu.has_value()) {
    return;
  }

  sv::sema::ElaborateOptions opts;
  opts.top_module = "top_pat_fill";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*cu, opts);
  if (!elab.has_value()) {
    std::fprintf(stderr, "TestPackedStructAndArrayAssignPatternFills failed: %s\n",
                 elab.error().message.c_str());
  }
  EXPECT_TRUE(elab.has_value());
  if (!elab.has_value()) {
    return;
  }

  const auto* top = FindInst(*elab, "top_pat_fill");
  ExpectParamU64(top, "P_NAMED_DEF", 0xFFFF000ULL);
  ExpectParamU64(top, "P_DEF_ONE", 0xFFFFFFFULL);
  ExpectParamU64(top, "P_POS_FILL", 0xFFFF00FULL);
  ExpectParamU64(top, "P_REP_FILL", 0xFFFFFF0ULL);
  ExpectParamAllBit4(top, "P_DEF_X", 28u, sv::Bit4::kX);
  ExpectParamAllBit4(top, "P_DEF_Z", 28u, sv::Bit4::kZ);

  ExpectParamU64(top, "P_TYPE_KEY", 0xFF0FFULL);
  ExpectParamU64(top, "P_TYPE_OVR", 0xFF05AULL);

  ExpectParamU64(top, "O_NEST_NAMED", 0xFF00FF5AULL);
  ExpectParamU64(top, "O_NEST_DEF1", 0xFFFFFFFFULL);
  ExpectParamU64(top, "O_NEST_SUBD1", 0xFFFFFFFFULL);

  ExpectParamU64(top, "PA_DEF1", 0xFFFFFFFFULL);
  ExpectParamU64(top, "PA_POS", 0xFF00FFA5ULL);
  ExpectParamU64(top, "PA_REP", 0xFFFF0000ULL);
  ExpectParamU64(top, "PA_3D_DEF", 0xFF3CFF3CULL);
  ExpectParamU64(top, "PA_STRUCT_DEF", 0xFF00FF00ULL);

  ExpectParamU64(top, "P_S_NOT", 0xFF7FULL);
  ExpectParamU64(top, "P_S_ADD", 0x0080ULL);
  ExpectParamU64(top, "P_U_ADD", 0xFF80ULL);
  ExpectParamU64(top, "P_U_ASHR", 0xFFC0ULL);

  ExpectParamU64(top, "PA_S_MIX", 0xFF7F0080ULL);
  ExpectParamU64(top, "PA_S_DEF", 0xFF7FFF7FULL);
  ExpectParamU64(top, "PA_U_MIX", 0xFF80FFC0ULL);
  ExpectParamU64(top, "PA_U_DEF", 0xFFC0FFC0ULL);

  ExpectParamU64(top, "PA_BYTE_2D", 0xAAAAAAAAAAAAAAAAULL);
}

void TestMultiDimPackedSliceWidth() {
  // 1. Clean multi-dim packed slices & constant-expr slice width inference (ZERO [W3507]).
  {
    const char* clean_src = R"sv(
module sink_512 (input logic [511:0] d);
endmodule

module sink_256 (input logic [255:0] d);
endmodule

module sink_128 (input logic [127:0] d);
endmodule

module top_md_clean (
  input logic [3:0][255:0]     bus,
  input logic [1:0][3:0][63:0] cube,
  input logic                  half
);
  sink_512 u_plus  (.d(bus[half*2 +: 2]));
  sink_512 u_minus (.d(bus[3 -: 2]));
  sink_512 u_range (.d(bus[3:2]));
  sink_256 u_idx   (.d(bus[1]));
  sink_128 u_cube  (.d(cube[0][1 +: 2]));

  // Constant expression multi-dim packed slice width inference (`InferConstType`).
  localparam logic [3:0][7:0] C_BUS       = 32'hFFFF_1234;
  localparam bit              C_EQ_PLUS   = (C_BUS[2 +: 2] == '1);
  localparam bit              C_EQ_RANGE  = (C_BUS[3:2] == '1);
  localparam int              C_CAT_BITS  = $bits({C_BUS[3:2], 16'hABCD});
  localparam logic [15:0]     C_SLICE_VAL = C_BUS[1 +: 2];
endmodule
)sv";

    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    auto cu = sv::syntax::ParseSourceString(sm, "md_clean.sv", clean_src, {}, {}, &diags);
    EXPECT_TRUE(cu.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (cu.has_value()) {
      sv::sema::ElaborateOptions opts;
      opts.top_module = "top_md_clean";
      opts.sources = &sm;
      opts.diagnostics = &diags;
      auto elab = sv::sema::Elaborate(*cu, opts);
      if (!elab.has_value()) {
        std::fprintf(stderr, "TestMultiDimPackedSliceWidth (clean) failed: %s\n",
                     elab.error().message.c_str());
      }
      EXPECT_TRUE(elab.has_value());
      EXPECT_TRUE(!diags.HasErrors());

      size_t width_warns = 0;
      for (const auto& d : diags.Diagnostics()) {
        if (d.code == sv::DiagnosticCode::kWarnPortWidthMismatch) {
          ++width_warns;
          std::fprintf(stderr, "Unexpected W3507: %s\n", d.message.c_str());
        }
      }
      EXPECT_TRUE(width_warns == 0u);

      if (elab.has_value()) {
        const auto* top = FindInst(*elab, "top_md_clean");
        ExpectParamI64(top, "C_EQ_PLUS", 1);
        ExpectParamI64(top, "C_EQ_RANGE", 1);
        ExpectParamI64(top, "C_CAT_BITS", 32);
        ExpectParamU64(top, "C_SLICE_VAL", 0xFF12ULL);
      }
    }
  }

  // 2. Real mismatch: connecting 512-bit slices to 256-bit ports MUST emit [W3507] (256 vs 512).
  {
    const char* bad_src = R"sv(
module sink_256 (input logic [255:0] d);
endmodule

module top_md_mismatch (
  input logic [3:0][255:0] bus,
  input logic              half
);
  sink_256 u_bad_plus  (.d(bus[half*2 +: 2]));
  sink_256 u_bad_range (.d(bus[3:2]));
endmodule
)sv";

    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    auto cu = sv::syntax::ParseSourceString(sm, "md_mismatch.sv", bad_src, {}, {}, &diags);
    EXPECT_TRUE(cu.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (cu.has_value()) {
      sv::sema::ElaborateOptions opts;
      opts.top_module = "top_md_mismatch";
      opts.sources = &sm;
      opts.diagnostics = &diags;
      auto elab = sv::sema::Elaborate(*cu, opts);
      EXPECT_TRUE(elab.has_value());

      size_t width_warns = 0;
      for (const auto& d : diags.Diagnostics()) {
        if (d.code == sv::DiagnosticCode::kWarnPortWidthMismatch &&
            d.severity == sv::DiagnosticSeverity::kWarning) {
          ++width_warns;
          EXPECT_TRUE(d.message.find("has width 256, but connected expression has width 512") !=
                      std::string::npos);
        }
      }
      EXPECT_TRUE(width_warns == 2u);
    }
  }
}

void TestWireEnumAndPackedStructNetKind() {
  const char* src = R"sv(
module top_wire_net_inits;
  wire enum logic [1:0] { A = 2'd0, B = 2'd1 } we = B;
  wire (strong1, pull0) struct packed {
    logic [3:0] hi;
    logic [3:0] lo;
  } ws = '{4'hA, 4'h5};
endmodule
)sv";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto cu = sv::syntax::ParseSourceString(sm, "wire_net_inits.sv", src, {}, {}, &diags);
  EXPECT_TRUE(cu.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!cu.has_value()) {
    return;
  }

  sv::sema::ElaborateOptions opts;
  opts.top_module = "top_wire_net_inits";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*cu, opts);
  EXPECT_TRUE(elab.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!elab.has_value()) {
    return;
  }

  const auto* top = FindInst(*elab, "top_wire_net_inits");
  EXPECT_TRUE(top != nullptr);
  if (top == nullptr) {
    return;
  }

  const sv::sema::ElaboratedSignal* we = nullptr;
  const sv::sema::ElaboratedSignal* ws = nullptr;
  for (const auto& esig : top->Signals()) {
    if (esig.name == "we") {
      we = &esig;
    } else if (esig.name == "ws") {
      ws = &esig;
    }
  }
  EXPECT_TRUE(we != nullptr);
  EXPECT_TRUE(ws != nullptr);
  if (we != nullptr) {
    EXPECT_TRUE(we->type.kind == sv::syntax::BaseTypeKind::kEnum);
    EXPECT_TRUE(we->type.net_kind == sv::syntax::NetKind::kWire);
    EXPECT_TRUE(we->type.width == 2u);
    EXPECT_TRUE(we->init_expr != nullptr);
  }
  if (ws != nullptr) {
    EXPECT_TRUE(ws->type.kind == sv::syntax::BaseTypeKind::kStructPacked);
    EXPECT_TRUE(ws->type.net_kind == sv::syntax::NetKind::kWire);
    EXPECT_TRUE(ws->type.width == 8u);
    EXPECT_TRUE(!ws->type.drive_strength.Empty());
    EXPECT_TRUE(ws->type.drive_strength.strength1 == sv::syntax::DriveStrength::kStrong1);
    EXPECT_TRUE(ws->type.drive_strength.strength0 == sv::syntax::DriveStrength::kPull0);
    EXPECT_TRUE(ws->init_expr != nullptr);
  }
}

void TestLocalparamStringConcatFormatAndMethods() {
  const char* src = R"sv(
package str_elab_pkg;
  typedef string str_t;
  localparam string BASE = "alpha";
  localparam string EMPTY = "";
  localparam string JOINED = {BASE, "_", "beta"};
  localparam string LIT_CAT = {"foo", "_", "bar"};
  localparam string REP_LIT = {2{"ab"}};
  localparam string REP_STR = {2{BASE}};
  localparam string REP_EMPTY = {32'h7fffffff{EMPTY}};
  localparam str_t TD_STR = {BASE, "!"};
  localparam str_t TD_NEG = -1;
  localparam string DIRECT_NEG = -1;
  localparam string UNPACK_NON8 = 7'h41;
  localparam string UNPACK_ZERO = 24'h410042;
  localparam string UNPACK_XZ = 16'b0100_0001_xxxx_zzzz;
  localparam string FMT = $sformatf("%s_%0d_%4x_%0b_%c", BASE, 7, 8'h0a, 5, 128'h1_0000_0000_0000_0041);
  localparam string FMT_WIDE = $sformatf("%0x_%0d", 128'h1_0000_0000_0000_0041, 72'h1_0000_0000_0000_0000);
  localparam string UP = BASE.toupper();
  localparam string LO = UP.tolower();
  localparam string SUB = JOINED.substr(0, 4);
  localparam string SUB_OOB = JOINED.substr(4, 2);
  localparam int J_LEN = JOINED.len();
  localparam int S_LEN = SUB.len();
  localparam int TD_NEG_LEN = TD_NEG.len();
  localparam int DIRECT_NEG_LEN = DIRECT_NEG.len();
endpackage

module str_child #(parameter string P = "def") ();
  localparam string CHILD_P = P;
endmodule

module top_str_elab #(parameter string TAG = {"A", "B"}) ();
  import str_elab_pkg::*;
  str_child #(.P({"X", "Y"})) u_child ();
  localparam string M_JOIN = JOINED;
  localparam string M_LIT_CAT = LIT_CAT;
  localparam string M_REP_LIT = REP_LIT;
  localparam string M_REP_STR = REP_STR;
  localparam string M_REP_EMPTY = REP_EMPTY;
  localparam string M_TD = TD_STR;
  localparam string M_UNPACK_NON8 = UNPACK_NON8;
  localparam string M_UNPACK_ZERO = UNPACK_ZERO;
  localparam string M_UNPACK_XZ = UNPACK_XZ;
  localparam string M_FMT = FMT;
  localparam string M_FMT_WIDE = FMT_WIDE;
  localparam string M_UP = UP;
  localparam string M_LO = LO;
  localparam string M_SUB = SUB;
  localparam string M_SUB_OOB = SUB_OOB;
  localparam int M_JLEN = J_LEN;
  localparam int M_SLEN = S_LEN;
  localparam int M_TD_NEG_LEN = TD_NEG_LEN;
  localparam int M_DIRECT_NEG_LEN = DIRECT_NEG_LEN;
  localparam string M_TAG = TAG;
  localparam logic [15:0] PACKED_LIT = {"A", "B"};
endmodule
)sv";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto cu = sv::syntax::ParseSourceString(sm, "localparam_str.sv", src, {}, {}, &diags);
  EXPECT_TRUE(cu.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!cu.has_value()) {
    return;
  }

  sv::sema::ElaborateOptions opts;
  opts.top_module = "top_str_elab";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*cu, opts);
  EXPECT_TRUE(elab.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!elab.has_value()) {
    return;
  }

  const auto* top = FindInst(*elab, "top_str_elab");
  EXPECT_TRUE(top != nullptr);
  if (top == nullptr) {
    return;
  }
  auto check_str_on = [&](const sv::sema::ElaboratedInstance* inst, std::string_view name,
                          std::string_view expected) {
    EXPECT_TRUE(inst != nullptr);
    if (inst == nullptr) {
      return;
    }
    const auto it = inst->Params().find(std::string(name));
    EXPECT_TRUE(it != inst->Params().end());
    if (it != inst->Params().end()) {
      const auto* sv = std::get_if<std::string>(&it->second);
      EXPECT_TRUE(sv != nullptr);
      if (sv != nullptr && *sv != expected) {
        std::fprintf(stderr, "FAIL str param '%.*s': expected '%.*s', got '%s'\n",
                     static_cast<int>(name.size()), name.data(), static_cast<int>(expected.size()),
                     expected.data(), sv->c_str());
        ++g_failures;
      }
    }
  };
  check_str_on(top, "M_JOIN", "alpha_beta");
  check_str_on(top, "M_LIT_CAT", "foo_bar");
  check_str_on(top, "M_REP_LIT", "abab");
  check_str_on(top, "M_REP_STR", "alphaalpha");
  check_str_on(top, "M_REP_EMPTY", "");
  check_str_on(top, "M_TD", "alpha!");
  check_str_on(top, "M_UNPACK_NON8", "A");
  check_str_on(top, "M_UNPACK_ZERO", "AB");
  check_str_on(top, "M_UNPACK_XZ", "A");
  check_str_on(top, "M_FMT", "alpha_7_000a_101_A");
  check_str_on(top, "M_FMT_WIDE", "10000000000000041_18446744073709551616");
  check_str_on(top, "M_UP", "ALPHA");
  check_str_on(top, "M_LO", "alpha");
  check_str_on(top, "M_SUB", "alpha");
  check_str_on(top, "M_SUB_OOB", "");
  check_str_on(top, "M_TAG", "AB");
  check_str_on(FindInst(*elab, "top_str_elab.u_child"), "CHILD_P", "XY");
  ExpectParamI64(top, "M_JLEN", 10);
  ExpectParamI64(top, "M_SLEN", 5);
  ExpectParamI64(top, "M_TD_NEG_LEN", 4);
  ExpectParamI64(top, "M_DIRECT_NEG_LEN", 4);
  ExpectParamI64(top, "PACKED_LIT", 0x4142);
}

void TestClassSpecManglingAndDiscovery() {
  const char* src = R"sv(
interface bus_if #(parameter int DATA_W = 8) ();
  logic [DATA_W-1:0] data;
endinterface

package uvm_style_pkg;
  class rsrc_box #(type T = int);
    T val;
  endclass

  class cfg_db #(type T = int);
    extern static function void set(T v);
  endclass

  function void cfg_db::set(T v);
    rsrc_box #(T) box;
    box = new();
    box.val = v;
  endfunction

  class param_owner #(int W = 12);
    cfg_db #(logic [W-1:0]) db_w;
  endclass
endpackage

module top_class_specs #(parameter int MOD_W = 24) ();
  import uvm_style_pkg::*;

  bus_if #(32) u_if32 ();
  bus_if #(MOD_W) u_ifw ();
  param_owner #(12) u_owner;

  initial begin
    cfg_db #(struct packed { logic [7:0] a; logic [3:0] b; })::set('0);
    cfg_db #(union soft packed { logic [15:0] hi; logic [7:0] lo; })::set('0);
    cfg_db #(union tagged { void Invalid; logic [7:0] Valid; })::set('0);
    cfg_db #(logic [3:0][7:0])::set('0);
    cfg_db #(logic [MOD_W-1:0])::set('0);
    cfg_db #(virtual bus_if #(32))::set(null);
  end

  generate
    if (1) begin : g_if
      initial cfg_db #(logic [19:0])::set('0);
    end else begin : g_else
      initial cfg_db #(logic [27:0])::set('0);
    end
    for (genvar gi = 0; gi < 2; gi = gi + 1) begin : g_for
      initial cfg_db #(virtual bus_if #(MOD_W))::set(null);
    end
  endgenerate
endmodule
)sv";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto cu = sv::syntax::ParseSourceString(sm, "class_spec_mangling.sv", src, {}, {}, &diags);
  EXPECT_TRUE(cu.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!cu.has_value()) {
    return;
  }

  sv::sema::ElaborateOptions opts;
  opts.top_module = "top_class_specs";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*cu, opts);
  if (!elab.has_value()) {
    std::fprintf(stderr, "TestClassSpecManglingAndDiscovery failed: %s\n",
                 elab.error().message.c_str());
  }
  EXPECT_TRUE(elab.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!elab.has_value()) {
    return;
  }

  auto has_type_spec = [&](std::string_view base, sv::syntax::BaseTypeKind kind, uint32_t width,
                           std::string_view type_name = {}) -> bool {
    for (const auto& [mangled, spec] : elab->class_specializations) {
      (void)mangled;
      if (spec.base_class_name != base || spec.args.size() != 1u || !spec.args[0].is_type) {
        continue;
      }
      const auto& tv = spec.args[0].type_val;
      if (tv.kind == kind && tv.width == width &&
          (type_name.empty() || tv.type_name == type_name)) {
        return true;
      }
    }
    return false;
  };

  // Inline struct packed (12 bits, NOT 1), union packed (16 bits), union tagged (1+8=9 bits).
  EXPECT_TRUE(has_type_spec("cfg_db", sv::syntax::BaseTypeKind::kStructPacked, 12u));
  EXPECT_TRUE(has_type_spec("rsrc_box", sv::syntax::BaseTypeKind::kStructPacked, 12u));
  EXPECT_TRUE(!has_type_spec("cfg_db", sv::syntax::BaseTypeKind::kStructPacked, 1u));
  EXPECT_TRUE(has_type_spec("cfg_db", sv::syntax::BaseTypeKind::kUnionPacked, 16u));
  EXPECT_TRUE(has_type_spec("rsrc_box", sv::syntax::BaseTypeKind::kUnionPacked, 16u));
  EXPECT_TRUE(has_type_spec("cfg_db", sv::syntax::BaseTypeKind::kUnionTagged, 9u));
  EXPECT_TRUE(has_type_spec("rsrc_box", sv::syntax::BaseTypeKind::kUnionTagged, 9u));

  // Multi-dim packed vector `logic [3:0][7:0]` -> 32 bits (NOT 4).
  EXPECT_TRUE(has_type_spec("cfg_db", sv::syntax::BaseTypeKind::kLogic, 32u));
  EXPECT_TRUE(has_type_spec("rsrc_box", sv::syntax::BaseTypeKind::kLogic, 32u));
  EXPECT_TRUE(!has_type_spec("cfg_db", sv::syntax::BaseTypeKind::kLogic, 4u));

  // Parameterized `logic [MOD_W-1:0]` (24 bits) and class param `logic [W-1:0]` (12 bits).
  EXPECT_TRUE(has_type_spec("cfg_db", sv::syntax::BaseTypeKind::kLogic, 24u));
  EXPECT_TRUE(has_type_spec("rsrc_box", sv::syntax::BaseTypeKind::kLogic, 24u));
  EXPECT_TRUE(has_type_spec("cfg_db", sv::syntax::BaseTypeKind::kLogic, 12u));
  EXPECT_TRUE(has_type_spec("rsrc_box", sv::syntax::BaseTypeKind::kLogic, 12u));
  EXPECT_TRUE(!has_type_spec("cfg_db", sv::syntax::BaseTypeKind::kLogic, 1u));

  // Generate if/else and generate for discovery (+ out-of-block method transitive `rsrc_box`).
  EXPECT_TRUE(has_type_spec("cfg_db", sv::syntax::BaseTypeKind::kLogic, 20u));
  EXPECT_TRUE(has_type_spec("rsrc_box", sv::syntax::BaseTypeKind::kLogic, 20u));
  EXPECT_TRUE(has_type_spec("cfg_db", sv::syntax::BaseTypeKind::kLogic, 28u));
  EXPECT_TRUE(has_type_spec("rsrc_box", sv::syntax::BaseTypeKind::kLogic, 28u));

  // Parameterized virtual interface canonical names match `FormatVirtualInterfaceTypeName`.
  EXPECT_TRUE(has_type_spec("cfg_db", sv::syntax::BaseTypeKind::kVirtualInterface, 64u,
                            "bus_if#(.DATA_W=32)"));
  EXPECT_TRUE(has_type_spec("rsrc_box", sv::syntax::BaseTypeKind::kVirtualInterface, 64u,
                            "bus_if#(.DATA_W=32)"));
  EXPECT_TRUE(has_type_spec("cfg_db", sv::syntax::BaseTypeKind::kVirtualInterface, 64u,
                            "bus_if#(.DATA_W=24)"));
  EXPECT_TRUE(has_type_spec("rsrc_box", sv::syntax::BaseTypeKind::kVirtualInterface, 64u,
                            "bus_if#(.DATA_W=24)"));
}

void TestSolveBeforeThisSuperAndIndexedSelects() {
  const char* src = R"sv(
class base_item;
  rand bit [7:0] x;
endclass

class sub_item extends base_item;
  rand bit [7:0]  a [4];
  rand bit [7:0]  b [4];
  rand bit [7:0]  y;
  rand bit [15:0] arr [2][4];
  rand bit [3:0]  mat [2][2];
  rand bit [15:0] vec;

  constraint c_order {
    foreach (arr[i, j]) {
      solve this.a[j] before this.b[j];
      solve super.x before this.y;
    }
    solve mat[0, 1] before vec[7:0], vec[0 +: 4], vec[15 -: 4];
  }
endclass

module top_solve_refs;
  sub_item item;
endmodule
)sv";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  const sv::syntax::FeatureFlags flags{.enable_crv = true};
  auto cu = sv::syntax::ParseSourceString(sm, "solve_this_super.sv", src, {}, flags, &diags);
  if (!cu.has_value()) {
    std::fprintf(stderr, "TestSolveBeforeThisSuperAndIndexedSelects parse error: %s\n",
                 cu.error().message.c_str());
  }
  EXPECT_TRUE(cu.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!cu.has_value()) {
    return;
  }

  const sv::syntax::ClassDecl* sub_cls = nullptr;
  for (const auto& item : cu->unit_items) {
    if (const auto* cls = std::get_if<sv::syntax::ClassDecl>(&item.node);
        cls != nullptr && cls->name == "sub_item") {
      sub_cls = cls;
      break;
    }
  }
  EXPECT_TRUE(sub_cls != nullptr);
  if (sub_cls != nullptr) {
    EXPECT_TRUE(sub_cls->constraints.size() == 1u);
    if (!sub_cls->constraints.empty()) {
      const auto& citems = sub_cls->constraints[0].items;
      EXPECT_TRUE(citems.size() == 2u);
      if (citems.size() == 2u) {
        const auto* fe = std::get_if<sv::syntax::AstForeachConstraint>(&citems[0].node);
        EXPECT_TRUE(fe != nullptr);
        if (fe != nullptr) {
          EXPECT_TRUE(fe->iter_vars.size() == 2u);
          EXPECT_TRUE(fe->body.size() == 2u);
          if (fe->body.size() == 2u) {
            const auto* s0 = std::get_if<sv::syntax::AstSolveOrder>(&fe->body[0].node);
            const auto* s1 = std::get_if<sv::syntax::AstSolveOrder>(&fe->body[1].node);
            EXPECT_TRUE(s0 != nullptr && s0->before.size() == 1u && s0->after.size() == 1u);
            if (s0 != nullptr && s0->before.size() == 1u && s0->after.size() == 1u) {
              EXPECT_TRUE(s0->before[0] == "this.a[]");
              EXPECT_TRUE(s0->after[0] == "this.b[]");
            }
            EXPECT_TRUE(s1 != nullptr && s1->before.size() == 1u && s1->after.size() == 1u);
            if (s1 != nullptr && s1->before.size() == 1u && s1->after.size() == 1u) {
              EXPECT_TRUE(s1->before[0] == "super.x");
              EXPECT_TRUE(s1->after[0] == "this.y");
            }
          }
        }
        const auto* s2 = std::get_if<sv::syntax::AstSolveOrder>(&citems[1].node);
        EXPECT_TRUE(s2 != nullptr && s2->before.size() == 1u && s2->after.size() == 3u);
        if (s2 != nullptr && s2->before.size() == 1u && s2->after.size() == 3u) {
          EXPECT_TRUE(s2->before[0] == "mat[]");
          EXPECT_TRUE(s2->after[0] == "vec[]");
          EXPECT_TRUE(s2->after[1] == "vec[]");
          EXPECT_TRUE(s2->after[2] == "vec[]");
        }
      }
    }
  }

  sv::sema::ElaborateOptions opts;
  opts.top_module = "top_solve_refs";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*cu, opts);
  EXPECT_TRUE(elab.has_value());
  EXPECT_TRUE(!diags.HasErrors());
}

}  // namespace

int main() {
  TestNonAnsiBodyDeclsAndAnsiNonShadowing();
  TestArrayQueryFunctionsIeee20_7();
  TestInsideExprAndCaseInsideConstFunc();
  TestTimeLiteralElabConst();
  TestPackedStructAndArrayAssignPatternFills();
  TestMultiDimPackedSliceWidth();
  TestWireEnumAndPackedStructNetKind();
  TestLocalparamStringConcatFormatAndMethods();
  TestClassSpecManglingAndDiscovery();
  TestSolveBeforeThisSuperAndIndexedSelects();
  if (g_failures != 0) {
    std::fprintf(stderr, "elab_nonansi_query_inside_test: %d failure(s)\n", g_failures);
    return 1;
  }
  std::printf("elab_nonansi_query_inside_test: ALL PASSED\n");
  return 0;
}
