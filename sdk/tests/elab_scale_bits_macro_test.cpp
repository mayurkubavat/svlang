/**
 * @file elab_scale_bits_macro_test.cpp
 * @brief Regression and scaling tests for Flyweight elaboration + `$unit` delta-scoping,
 *        multi-dimensional packed / packed-struct `$bits(...)` constant evaluation, and
 *        preprocessor `max_macro_depth` limits.
 */
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#if defined(__APPLE__)
#include <mach/mach.h>
#elif defined(__linux__)
#include <sys/resource.h>
#endif

#include "sv/sema/elab.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/preprocessor.hpp"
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

uint64_t CurrentRssBytes() {
#if defined(__APPLE__)
  mach_task_basic_info_data_t info{};
  mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
  if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info),
                &count) == KERN_SUCCESS) {
    return static_cast<uint64_t>(info.resident_size);
  }
  return 0u;
#elif defined(__linux__)
  struct rusage ru{};
  if (getrusage(RUSAGE_SELF, &ru) == 0) {
    return static_cast<uint64_t>(ru.ru_maxrss) * 1024u;
  }
  return 0u;
#else
  return 0u;
#endif
}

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
  const auto val = lv->ToU64();
  if (!val.has_value() || *val != expected) {
    std::fprintf(stderr, "FAIL param '%.*s' in '%s': expected %llu, got %s\n",
                 static_cast<int>(name.size()), name.data(), inst->full_path.c_str(),
                 static_cast<unsigned long long>(expected),
                 val.has_value() ? std::to_string(*val).c_str() : "unknown");
    ++g_failures;
  }
}

void TestFlyweightUnitScopeScalingAndShadowing() {
  // Build a heavy `-mfcu` `$unit` (2,500 params, 200 typedefs, 200 enums) and instantiate
  // 4,096 repeated leaf cells (16 banks x 16 groups x 16 cells) plus a shadowing cell.
  std::string src;
  src.reserve(256u * 1024u);
  for (int i = 0; i < 2500; ++i) {
    src += "localparam int U_P_" + std::to_string(i) + " = " + std::to_string(i + 1) + ";\n";
  }
  for (int i = 0; i < 200; ++i) {
    src += "typedef logic [7:0] u_td_" + std::to_string(i) + "_t;\n";
  }
  src += "typedef enum int {\n";
  for (int i = 0; i < 200; ++i) {
    src += "  U_E_" + std::to_string(i) + " = " + std::to_string(1000 + i);
    src += (i + 1 < 200) ? ",\n" : "\n";
  }
  src += "} u_enum_t;\n";

  src += R"sv(
module leaf_cell #(parameter int WIDTH = U_P_7) (
  input  u_td_199_t din,
  output logic [WIDTH-1:0] dout
);
  localparam int FROM_UNIT = U_P_2499 + U_E_199;
  assign dout = din;
endmodule

module shadow_cell;
  localparam int U_P_0 = 9999;
  localparam int CHECK = U_P_0 + U_P_1;
endmodule

module cell_group;
  u_td_199_t d;
  logic [7:0] q [0:15];
  genvar k;
  generate
    for (k = 0; k < 16; k = k + 1) begin : g_cell
      leaf_cell u_leaf (.din(d), .dout(q[k]));
    end
  endgenerate
endmodule

module bank_block;
  genvar j;
  generate
    for (j = 0; j < 16; j = j + 1) begin : g_grp
      cell_group u_grp ();
    end
  endgenerate
endmodule

module top;
  genvar b;
  generate
    for (b = 0; b < 16; b = b + 1) begin : g_bank
      bank_block u_bank ();
    end
  endgenerate
  shadow_cell u_shadow ();
endmodule
)sv";

  sv::syntax::SourceManager sm;
  auto cu = sv::syntax::ParseSourceString(sm, "flyweight_scale.sv", src);
  EXPECT_TRUE(cu.has_value());
  if (!cu.has_value()) {
    return;
  }

  const uint64_t rss_before = CurrentRssBytes();
  sv::sema::ElaborateOptions opts;
  opts.top_module = "top";
  auto elab = sv::sema::Elaborate(*cu, opts);
  const uint64_t rss_after = CurrentRssBytes();
  EXPECT_TRUE(elab.has_value());
  if (!elab.has_value()) {
    return;
  }

  // Count leaf_cell instances and collect distinct CanonicalInstanceBody pointers.
  size_t leaf_count = 0u;
  std::unordered_set<const sv::sema::CanonicalInstanceBody*> leaf_bodies;
  const sv::sema::ElaboratedInstance* sample_leaf = nullptr;

  std::vector<const sv::sema::ElaboratedInstance*> stack;
  for (const auto& r : elab->roots) {
    stack.push_back(&r);
  }
  while (!stack.empty()) {
    const auto* cur = stack.back();
    stack.pop_back();
    if (cur->module_name == "leaf_cell") {
      ++leaf_count;
      leaf_bodies.insert(cur->canonical_body.get());
      if (sample_leaf == nullptr) {
        sample_leaf = cur;
      }
    }
    for (const auto& c : cur->children) {
      stack.push_back(&c);
    }
  }

  EXPECT_TRUE(leaf_count == 4096u);
  EXPECT_TRUE(leaf_bodies.size() == 1u);
  EXPECT_TRUE(sample_leaf != nullptr);
  if (sample_leaf != nullptr) {
    // Module-local maps must NOT contain `$unit` copies.
    EXPECT_TRUE(sample_leaf->Params().size() <= 4u);
    EXPECT_TRUE(sample_leaf->Typedefs().empty());
    EXPECT_TRUE(sample_leaf->EnumConstants().empty());
    EXPECT_TRUE(sample_leaf->UnitScope() != nullptr);
    EXPECT_TRUE(sample_leaf->UnitScope() == elab->unit_scope.get());

    // `$unit` symbols must still resolve transparently through Find*.
    ExpectParamU64(sample_leaf, "WIDTH", 8u);
    ExpectParamU64(sample_leaf, "FROM_UNIT", 2500u + 1199u);
    ExpectParamU64(sample_leaf, "U_P_0", 1u);
    ExpectParamU64(sample_leaf, "U_P_2499", 2500u);
    EXPECT_TRUE(sample_leaf->FindTypedef("u_td_199_t") != nullptr);
    const auto* ec = sample_leaf->FindEnumConstant("U_E_199");
    EXPECT_TRUE(ec != nullptr && ec->ToU64() == std::optional<uint64_t>(1199u));
  }

  // Module-local shadowing of a `$unit` parameter must win over `UnitScope()`.
  const auto* shadow = FindInst(*elab, "top.u_shadow");
  ExpectParamU64(shadow, "U_P_0", 9999u);
  ExpectParamU64(shadow, "U_P_1", 2u);
  ExpectParamU64(shadow, "CHECK", 10001u);

  // Sanity guard against regression back to O(instances * unit_symbols) memory blowup.
  if (rss_after > rss_before) {
    const uint64_t delta_mb = (rss_after - rss_before) / (1024u * 1024u);
    std::printf("  [scale] 4096 leaves x 2900 $unit symbols: RSS delta = %llu MB\n",
                static_cast<unsigned long long>(delta_mb));
    EXPECT_TRUE(delta_mb < 256u);
  }
}

void TestSfcuIsolatedUnitScope() {
  sv::syntax::SourceManager sm;
  const char* src_a = R"sv(
localparam int UNIT_K = 11;
typedef logic [UNIT_K-1:0] unit_bus_t;
module mod_a;
  unit_bus_t sig_a;
  localparam int MY_K = UNIT_K;
  localparam int MY_W = $bits(sig_a);
endmodule
)sv";
  const char* src_b = R"sv(
localparam int UNIT_K = 22;
typedef logic [UNIT_K-1:0] unit_bus_t;
module mod_b;
  unit_bus_t sig_b;
  localparam int MY_K = UNIT_K;
  localparam int MY_W = $bits(sig_b);
endmodule
module top_sfcu;
  mod_a u_a();
  mod_b u_b();
endmodule
)sv";

  auto cu_a = sv::syntax::ParseSourceString(sm, "sfcu_a.sv", src_a);
  auto cu_b = sv::syntax::ParseSourceString(sm, "sfcu_b.sv", src_b);
  EXPECT_TRUE(cu_a.has_value() && cu_b.has_value());
  if (!cu_a.has_value() || !cu_b.has_value()) {
    return;
  }

  sv::syntax::CompilationUnit merged;
  merged.isolated_unit_items.push_back(std::move(cu_a->unit_items));
  for (auto& mod : cu_a->modules) {
    mod.compilation_unit_id = 1u;
    merged.modules.push_back(std::move(mod));
  }
  merged.isolated_unit_items.push_back(std::move(cu_b->unit_items));
  for (auto& mod : cu_b->modules) {
    mod.compilation_unit_id = 2u;
    merged.modules.push_back(std::move(mod));
  }

  sv::sema::ElaborateOptions opts;
  opts.top_module = "top_sfcu";
  auto elab = sv::sema::Elaborate(merged, opts);
  EXPECT_TRUE(elab.has_value());
  if (!elab.has_value()) {
    return;
  }

  const auto* inst_a = FindInst(*elab, "top_sfcu.u_a");
  const auto* inst_b = FindInst(*elab, "top_sfcu.u_b");
  ExpectParamU64(inst_a, "MY_K", 11u);
  ExpectParamU64(inst_a, "MY_W", 11u);
  ExpectParamU64(inst_a, "UNIT_K", 11u);
  ExpectParamU64(inst_b, "MY_K", 22u);
  ExpectParamU64(inst_b, "MY_W", 22u);
  ExpectParamU64(inst_b, "UNIT_K", 22u);
  EXPECT_TRUE(inst_a != nullptr && inst_b != nullptr && inst_a->UnitScope() != inst_b->UnitScope());
}

void TestBitsOnMultiDimPackedAndStructArrays() {
  const char* src = R"sv(
typedef struct packed {
  logic [3:0]  tag;
  logic [11:0] payload;
} inner_t;

typedef struct packed {
  inner_t     lane;
  logic [7:0] meta;
} outer_t;

module top_bits #(parameter int N = 2);
  logic [N:0][4:1][15:0] a3d;
  outer_t [3:0]          parr;
  outer_t [1:0][2:0]     parr2d;
  outer_t                uarr [3:0];
  int     [3:0]          ivec;

  // 3D packed array indexing & slicing.
  localparam int B_A3D        = $bits(a3d);
  localparam int B_A3D_0      = $bits(a3d[0]);
  localparam int B_A3D_0_1    = $bits(a3d[0][1]);
  localparam int B_A3D_0_1_2  = $bits(a3d[0][1][2]);
  localparam int B_A3D_SLICE1 = $bits(a3d[1:0]);
  localparam int B_A3D_SLICE2 = $bits(a3d[0][3:2]);

  // Packed array of nested packed structs: index, nested member, and slice.
  localparam int B_PARR             = $bits(parr);
  localparam int B_PARR_0           = $bits(parr[0]);
  localparam int B_PARR_0_LANE      = $bits(parr[0].lane);
  localparam int B_PARR_0_PAYLOAD   = $bits(parr[0].lane.payload);
  localparam int B_PARR_0_META      = $bits(parr[0].meta);
  localparam int B_PARR_SLICE       = $bits(parr[2:1]);

  // 2D packed array of nested packed structs.
  localparam int B_PARR2D           = $bits(parr2d);
  localparam int B_PARR2D_1         = $bits(parr2d[1]);
  localparam int B_PARR2D_1_2       = $bits(parr2d[1][2]);
  localparam int B_PARR2D_1_2_TAG   = $bits(parr2d[1][2].lane.tag);
  localparam int B_PARR2D_1_SLICE   = $bits(parr2d[1][2:1]);

  // Unpacked array of nested packed structs.
  outer_t                c_mat [2][4];
  logic [7:0]            c_uarr [4];
  localparam int B_UARR             = $bits(uarr);
  localparam int B_UARR_0           = $bits(uarr[0]);
  localparam int B_UARR_0_PAYLOAD   = $bits(uarr[0].lane.payload);
  localparam int B_UARR_SLICE       = $bits(uarr[2:1]);
  localparam int B_C_UARR           = $bits(c_uarr);
  localparam int B_C_MAT            = $bits(c_mat);
  localparam int B_C_MAT_PAY        = $bits(c_mat[0][1].lane.payload);

  // Packed array of packed-vector typedefs (outer-first packed_dims ordering).
  typedef logic [7:0] byte_t;
  typedef logic [3:0][7:0] mat_t;
  byte_t [3:0] bparr;
  mat_t  [1:0] mparr;
  localparam int B_BPARR            = $bits(bparr);
  localparam int B_BPARR_0          = $bits(bparr[0]);
  localparam int B_BPARR_0_0        = $bits(bparr[0][0]);
  localparam int B_MPARR_0          = $bits(mparr[0]);
  localparam int B_MPARR_0_0        = $bits(mparr[0][0]);
  localparam int B_MPARR_0_SLICE    = $bits(mparr[0][2:1]);

  // Packed array of 32-bit `int`.
  localparam int B_IVEC             = $bits(ivec);
  localparam int B_IVEC_0           = $bits(ivec[0]);
  localparam int B_IVEC_SLICE       = $bits(ivec[2:1]);

  // Using `$bits(...)` directly inside a signal declaration range.
  logic [$bits(parr[0].lane.payload)-1:0] derived_bus;
endmodule
)sv";

  sv::syntax::SourceManager sm;
  auto cu = sv::syntax::ParseSourceString(sm, "bits_packed_struct.sv", src);
  EXPECT_TRUE(cu.has_value());
  if (!cu.has_value()) {
    return;
  }

  sv::sema::ElaborateOptions opts;
  opts.top_module = "top_bits";
  auto elab = sv::sema::Elaborate(*cu, opts);
  EXPECT_TRUE(elab.has_value());
  if (!elab.has_value()) {
    return;
  }

  const auto* top = FindInst(*elab, "top_bits");
  ExpectParamU64(top, "B_A3D", 192u);
  ExpectParamU64(top, "B_A3D_0", 64u);
  ExpectParamU64(top, "B_A3D_0_1", 16u);
  ExpectParamU64(top, "B_A3D_0_1_2", 1u);
  ExpectParamU64(top, "B_A3D_SLICE1", 128u);
  ExpectParamU64(top, "B_A3D_SLICE2", 32u);

  ExpectParamU64(top, "B_PARR", 96u);
  ExpectParamU64(top, "B_PARR_0", 24u);
  ExpectParamU64(top, "B_PARR_0_LANE", 16u);
  ExpectParamU64(top, "B_PARR_0_PAYLOAD", 12u);
  ExpectParamU64(top, "B_PARR_0_META", 8u);
  ExpectParamU64(top, "B_PARR_SLICE", 48u);

  ExpectParamU64(top, "B_PARR2D", 144u);
  ExpectParamU64(top, "B_PARR2D_1", 72u);
  ExpectParamU64(top, "B_PARR2D_1_2", 24u);
  ExpectParamU64(top, "B_PARR2D_1_2_TAG", 4u);
  ExpectParamU64(top, "B_PARR2D_1_SLICE", 48u);

  ExpectParamU64(top, "B_UARR", 96u);
  ExpectParamU64(top, "B_UARR_0", 24u);
  ExpectParamU64(top, "B_UARR_0_PAYLOAD", 12u);
  ExpectParamU64(top, "B_UARR_SLICE", 48u);
  ExpectParamU64(top, "B_C_UARR", 32u);
  ExpectParamU64(top, "B_C_MAT", 192u);
  ExpectParamU64(top, "B_C_MAT_PAY", 12u);
  ExpectParamU64(top, "B_BPARR", 32u);
  ExpectParamU64(top, "B_BPARR_0", 8u);
  ExpectParamU64(top, "B_BPARR_0_0", 1u);
  ExpectParamU64(top, "B_MPARR_0", 32u);
  ExpectParamU64(top, "B_MPARR_0_0", 8u);
  ExpectParamU64(top, "B_MPARR_0_SLICE", 16u);

  ExpectParamU64(top, "B_IVEC", 128u);
  ExpectParamU64(top, "B_IVEC_0", 32u);
  ExpectParamU64(top, "B_IVEC_SLICE", 64u);

  // Check `derived_bus` elaborated width == 12.
  EXPECT_TRUE(top != nullptr);
  if (top != nullptr) {
    bool found_bus = false;
    for (const auto& s : top->Signals()) {
      if (s.name == "derived_bus") {
        found_bus = true;
        EXPECT_TRUE(s.type.width == 12u);
      }
    }
    EXPECT_TRUE(found_bus);
  }
}

void TestMaxMacroDepthDefaultAndLimit() {
  sv::syntax::PreprocessOptions default_opts;
  EXPECT_TRUE(default_opts.max_macro_depth == 512u);

  // Construct a 128-deep nested macro chain (`M0` -> `M1` -> ... -> `M128` = 42).
  std::string src;
  src += "`define M128 42\n";
  for (int i = 127; i >= 0; --i) {
    src += "`define M" + std::to_string(i) + " `M" + std::to_string(i + 1) + "\n";
  }
  src += "module top_macro; localparam int V = `M0; endmodule\n";

  {
    sv::syntax::SourceManager sm;
    auto cu = sv::syntax::ParseSourceString(sm, "macro_deep.sv", src, default_opts);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      sv::sema::ElaborateOptions eopts;
      eopts.top_module = "top_macro";
      auto elab = sv::sema::Elaborate(*cu, eopts);
      EXPECT_TRUE(elab.has_value());
      if (elab.has_value()) {
        ExpectParamU64(FindInst(*elab, "top_macro"), "V", 42u);
      }
    }
  }

  // Lowering `max_macro_depth` below 128 must cleanly reject the chain.
  {
    sv::syntax::SourceManager sm;
    sv::syntax::PreprocessOptions tight_opts;
    tight_opts.max_macro_depth = 32u;
    auto cu = sv::syntax::ParseSourceString(sm, "macro_too_deep.sv", src, tight_opts);
    EXPECT_TRUE(!cu.has_value());
  }
}

void TestShadowingNestedGenBindConstAssocAndSfcuCache() {
  // 1. Cross-category `$unit` vs module-local shadowing in `$bits(...)` and const-function
  //    associative-array iteration on a `$unit`/module parameter, plus nested `generate-for` bind.
  const char* src = R"sv(
localparam int SHADOW_V = 1;
typedef logic [15:0] SHADOW_T;
localparam logic [15:0] SHADOW_P = 16'h1234;
typedef logic [23:0] SHADOW_E;
localparam int UNIT_MAP [string] = '{"a": 10, "b": 25};

module chk #(parameter int I = 0, parameter int J = 0);
  localparam int SUM = I * 10 + J;
endmodule

module leaf;
endmodule

module top_edge;
  logic [7:0] SHADOW_V;
  logic [5:0] SHADOW_T;
  localparam SHADOW_P = 8'hFF;
  typedef enum logic [3:0] { SHADOW_E = 4'd3 } local_e_t;

  localparam int W_SV = $bits(SHADOW_V);
  localparam int W_ST = $bits(SHADOW_T);
  localparam int W_SP = $bits(SHADOW_P);
  localparam int W_SE = $bits(SHADOW_E);

  function automatic int sum_unit_map();
    string k;
    int acc;
    acc = 0;
    if (UNIT_MAP.first(k)) begin
      do begin
        acc = acc + UNIT_MAP[k];
      end while (UNIT_MAP.next(k));
    end
    return acc;
  endfunction
  localparam int MAP_SUM = sum_unit_map();

  genvar i, j;
  generate
    for (i = 0; i < 2; i = i + 1) begin : g_outer
      for (j = 0; j < 2; j = j + 1) begin : g_inner
        leaf u_leaf();
        bind u_leaf chk #(.I(i), .J(j)) u_chk();
      end
    end
  endgenerate
endmodule
)sv";

  sv::syntax::SourceManager sm;
  auto cu = sv::syntax::ParseSourceString(sm, "shadow_bind_assoc.sv", src);
  EXPECT_TRUE(cu.has_value());
  if (cu.has_value()) {
    sv::sema::ElaborateOptions opts;
    opts.top_module = "top_edge";
    auto elab = sv::sema::Elaborate(*cu, opts);
    EXPECT_TRUE(elab.has_value());
    if (elab.has_value()) {
      const auto* top = FindInst(*elab, "top_edge");
      ExpectParamU64(top, "W_SV", 8u);
      ExpectParamU64(top, "W_ST", 6u);
      ExpectParamU64(top, "W_SP", 8u);
      ExpectParamU64(top, "W_SE", 4u);
      ExpectParamU64(top, "MAP_SUM", 35u);
      const auto* b11 = FindInst(*elab, "top_edge.g_outer[1].g_inner[1].u_leaf.u_chk");
      ExpectParamU64(b11, "I", 1u);
      ExpectParamU64(b11, "J", 1u);
      ExpectParamU64(b11, "SUM", 11u);
    }
  }

  // 2. `PartitionedElabCache` must invalidate when an `-sfcu` isolated `$unit` param changes,
  //    and `-sfcu` `bind` must resolve isolated `$unit` parameters.
  sv::sema::PartitionedElabCache cache;
  auto run_sfcu = [&](int unit_val) -> std::optional<uint64_t> {
    sv::syntax::SourceManager lsm;
    const std::string sa =
        "localparam int ISO_P = " + std::to_string(unit_val) +
        ";\nlocalparam int G = 99;\n"
        "module bchk #(parameter int V = 0, parameter int GI = 0); localparam int OUT = V; "
        "localparam int GOUT = GI; endmodule\n"
        "module sub; localparam int MINE = ISO_P; endmodule\n"
        "module holder; genvar G; generate for (G = 0; G < 1; G = G + 1) begin : g_i "
        "sub u_sub(); bind u_sub bchk #(.V(ISO_P), .GI(G)) u_bchk(); end endgenerate endmodule\n";
    auto cua = sv::syntax::ParseSourceString(lsm, "iso.sv", sa);
    EXPECT_TRUE(cua.has_value());
    if (!cua.has_value()) {
      return std::nullopt;
    }
    auto merged = std::make_shared<sv::syntax::CompilationUnit>();
    merged->isolated_unit_items.push_back(std::move(cua->unit_items));
    for (auto& m : cua->modules) {
      m.compilation_unit_id = 1u;
      merged->modules.push_back(std::move(m));
    }
    sv::sema::ElaborateOptions opts;
    opts.top_module = "holder";
    opts.partition_cache = &cache;
    auto elab = sv::sema::Elaborate(merged, opts);
    EXPECT_TRUE(elab.has_value());
    if (!elab.has_value()) {
      return std::nullopt;
    }
    const auto* sub_i = FindInst(*elab, "holder.g_i[0].u_sub");
    const auto* chk_i = FindInst(*elab, "holder.g_i[0].u_sub.u_bchk");
    ExpectParamU64(sub_i, "MINE", static_cast<uint64_t>(unit_val));
    ExpectParamU64(chk_i, "OUT", static_cast<uint64_t>(unit_val));
    ExpectParamU64(chk_i, "GOUT", 0u);
    if (sub_i == nullptr) {
      return std::nullopt;
    }
    const auto* pv = sub_i->FindParam("MINE");
    if (pv == nullptr) {
      return std::nullopt;
    }
    const auto* lv = std::get_if<sv::Logic4>(pv);
    return lv != nullptr ? lv->ToU64() : std::nullopt;
  };
  EXPECT_TRUE(run_sfcu(17) == std::optional<uint64_t>(17u));
  EXPECT_TRUE(run_sfcu(42) == std::optional<uint64_t>(42u));
}

void TestUnconnectedPortsAndGenerateAliasGenCtx() {
  const std::string src = R"sv(
    `default_nettype none
    module leaf #(parameter int P = 7) (
      input  logic a,
      output logic b,
      inout  wire  io
    );
      assign b = a;
    endmodule

    module top;
      logic a, b;
      wire  io;
      // Comma-separated instances with empty `.P()` param override and `.port()` + `.*`.
      leaf #(.P()) u0 (.io(), .*), u1 (.*, .io());
      // Explicit unconnected `.port()` on signal with no parent match must not act as `.a`.
      leaf u2 (.a(), .b(), .io());

      // Module-scope `alias` (`AliasGenCtxs()[0] == nullptr`) + generate-loop `alias`
      // (`AliasGenCtxs()[1..4]` carry `(r, c)` genvars).
      wire [7:0] mod_w0, mod_w1;
      alias mod_w0 = mod_w1;
      wire [7:0] arr_a [2][2];
      wire [7:0] arr_b [2][2];
      for (genvar r = 0; r < 2; ++r) begin : g_row
        for (genvar c = 0; c < 2; ++c) begin : g_col
          alias arr_a[r][c] = arr_b[r][c];
        end
      end
    endmodule
    `default_nettype wire
  )sv";

  sv::syntax::SourceManager sm;
  auto cu = sv::syntax::ParseSourceString(sm, "unconn_alias_gen.sv", src);
  EXPECT_TRUE(cu.has_value());
  if (!cu.has_value()) {
    return;
  }
  sv::sema::ElaborateOptions opts;
  opts.top_module = "top";
  auto elab = sv::sema::Elaborate(*cu, opts);
  EXPECT_TRUE(elab.has_value());
  if (!elab.has_value()) {
    return;
  }

  const auto* u0 = FindInst(*elab, "top.u0");
  const auto* u1 = FindInst(*elab, "top.u1");
  const auto* u2 = FindInst(*elab, "top.u2");
  EXPECT_TRUE(u0 != nullptr && u1 != nullptr && u2 != nullptr);
  if (u0 != nullptr && u1 != nullptr && u2 != nullptr) {
    ExpectParamU64(u0, "P", 7u);
    ExpectParamU64(u1, "P", 7u);
    EXPECT_TRUE(u1->inst_ast != nullptr && u1->inst_ast->param_overrides.size() == 1u &&
                u1->inst_ast->param_overrides[0].is_unconnected);
    // `io` must be omitted from port_bindings on u0, u1, u2; u2 has zero bindings.
    auto has_binding = [](const sv::sema::ElaboratedInstance* inst, std::string_view p) {
      for (const auto& pb : inst->port_bindings) {
        if (pb.port_name == p) {
          return true;
        }
      }
      return false;
    };
    EXPECT_TRUE(!has_binding(u0, "io") && has_binding(u0, "a") && has_binding(u0, "b"));
    EXPECT_TRUE(!has_binding(u1, "io") && has_binding(u1, "a") && has_binding(u1, "b"));
    EXPECT_TRUE(u2->port_bindings.empty());
  }

  const auto* top_i = FindInst(*elab, "top");
  EXPECT_TRUE(top_i != nullptr);
  if (top_i != nullptr) {
    EXPECT_TRUE(top_i->Aliases().size() == 5u);
    EXPECT_TRUE(top_i->AliasGenCtxs().size() == 5u);
    EXPECT_TRUE(top_i->AliasGenCtxs()[0] == nullptr);
    for (size_t i = 1; i < top_i->AliasGenCtxs().size(); ++i) {
      EXPECT_TRUE(top_i->AliasGenCtxs()[i] != nullptr);
      if (top_i->AliasGenCtxs()[i] != nullptr) {
        EXPECT_TRUE(top_i->AliasGenCtxs()[i]->params.contains("r"));
        EXPECT_TRUE(top_i->AliasGenCtxs()[i]->params.contains("c"));
      }
    }
  }
}

void TestLocalImportsAndLocalparamAst() {
  const char* src = R"sv(
package p_ast;
  localparam int K = 4;
endpackage
module m_ast;
  function automatic int f(input int x);
    import p_ast::*;
    import p_ast::K;
    localparam int LP = 8;
    int v = x;
    begin
      import p_ast::*;
      localparam int BLP = 2;
      int bv = v;
      v = bv + BLP;
    end
    return v + LP;
  endfunction
  task automatic t();
    fork
      import p_ast::*;
      localparam int FLP = 3;
      int fv = FLP;
      begin
        fv = fv + 1;
      end
    join
  endtask
endmodule
)sv";
  sv::syntax::SourceManager sm;
  auto cu = sv::syntax::ParseSourceString(sm, "local_imports_lp.sv", src);
  EXPECT_TRUE(cu.has_value());
  if (!cu.has_value() || cu->modules.empty()) {
    return;
  }
  bool checked_fn = false;
  bool checked_task = false;
  for (const auto& item : cu->modules[0].items) {
    const auto* sub = std::get_if<sv::syntax::SubprogramDecl>(&item.node);
    if (sub == nullptr) {
      continue;
    }
    if (sub->name == "f") {
      checked_fn = true;
      EXPECT_TRUE(sub->local_imports.size() == 2u);
      EXPECT_TRUE(sub->local_imports[0].package_name == "p_ast" &&
                  sub->local_imports[0].symbol_name == "*");
      EXPECT_TRUE(sub->local_imports[1].package_name == "p_ast" &&
                  sub->local_imports[1].symbol_name == "K");
      EXPECT_TRUE(sub->local_vars.size() == 2u);
      EXPECT_TRUE(sub->local_vars[0].name == "LP" && sub->local_vars[0].is_localparam);
      EXPECT_TRUE(sub->local_vars[1].name == "v" && !sub->local_vars[1].is_localparam);
      const auto* blk =
          !sub->body.empty() ? std::get_if<sv::syntax::BlockStmt>(&sub->body[0]->node) : nullptr;
      EXPECT_TRUE(blk != nullptr);
      if (blk != nullptr) {
        EXPECT_TRUE(blk->local_imports.size() == 1u &&
                    blk->local_imports[0].package_name == "p_ast" &&
                    blk->local_imports[0].symbol_name == "*");
        EXPECT_TRUE(blk->local_vars.size() == 2u && blk->local_vars[0].is_localparam &&
                    !blk->local_vars[1].is_localparam);
      }
    } else if (sub->name == "t") {
      checked_task = true;
      const auto* fk =
          !sub->body.empty() ? std::get_if<sv::syntax::ForkStmt>(&sub->body[0]->node) : nullptr;
      EXPECT_TRUE(fk != nullptr);
      if (fk != nullptr) {
        EXPECT_TRUE(fk->local_imports.size() == 1u &&
                    fk->local_imports[0].package_name == "p_ast" &&
                    fk->local_imports[0].symbol_name == "*");
        EXPECT_TRUE(fk->locals.size() == 2u && fk->locals[0].is_localparam &&
                    !fk->locals[1].is_localparam);
      }
    }
  }
  EXPECT_TRUE(checked_fn && checked_task);
}

void TestEarlyPkgUnitClassVirtualInterfaceCanonicalization() {
  // Package typedef, `$unit` typedef, and parameterized class defaults all reference
  // `my_if` declared later in the compilation unit. Because `modules_` must be populated
  // before package/`$unit`/class pre-indexing, positional `virtual my_if#(16)` and
  // `virtual my_if#(8)` must canonicalize identically to module-scope `virtual my_if#(.W(16))`.
  const char* src = R"sv(
package vif_pkg;
  typedef virtual my_if#(16) vif16_t;
  class drv #(type VIF = virtual my_if#(8));
    VIF bus;
  endclass
  typedef drv#() drv_def_t;
  typedef drv#(virtual my_if#(16)) drv16_t;
endpackage

typedef virtual my_if#(16) unit_vif16_t;
class unit_drv #(type VIF = virtual my_if#(8));
  VIF bus;
endclass
typedef unit_drv#() unit_drv_def_t;

interface my_if #(parameter int W = 8, parameter int D = 4);
  logic [W-1:0] data;
endinterface

module top_early_vif;
  import vif_pkg::*;
  my_if #(.W(16)) u_if16();
  my_if #(.W(8))  u_if8();
  virtual my_if #(.W(16)) mod_vif16;
  virtual my_if #(.W(8))  mod_vif8;
  drv #() mod_drv_def;
  drv #(.VIF(virtual my_if #(.W(16)))) mod_drv16;
endmodule
)sv";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto cu = sv::syntax::ParseSourceString(sm, "early_vif_canon.sv", src, {}, {}, &diags);
  EXPECT_TRUE(cu.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!cu.has_value()) {
    return;
  }

  sv::sema::ElaborateOptions opts;
  opts.top_module = "top_early_vif";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*cu, opts);
  EXPECT_TRUE(elab.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!elab.has_value()) {
    return;
  }

  // `my_if` must be present in `module_decls` as an interface.
  const auto mit = elab->module_decls.find("my_if");
  EXPECT_TRUE(mit != elab->module_decls.end() && mit->second != nullptr &&
              mit->second->is_interface);

  const auto* top = FindInst(*elab, "top_early_vif");
  EXPECT_TRUE(top != nullptr);
  if (top == nullptr) {
    return;
  }

  auto find_sig_type = [&](std::string_view name) -> const sv::sema::ResolvedType* {
    for (const auto& s : top->Signals()) {
      if (s.name == name) {
        return &s.type;
      }
    }
    return nullptr;
  };

  const auto* mod_vif16 = find_sig_type("mod_vif16");
  const auto* mod_vif8 = find_sig_type("mod_vif8");
  const auto* mod_drv_def = find_sig_type("mod_drv_def");
  const auto* mod_drv16 = find_sig_type("mod_drv16");
  EXPECT_TRUE(mod_vif16 != nullptr && mod_vif8 != nullptr);
  EXPECT_TRUE(mod_drv_def != nullptr && mod_drv16 != nullptr);
  if (mod_vif16 == nullptr || mod_vif8 == nullptr || mod_drv_def == nullptr ||
      mod_drv16 == nullptr) {
    return;
  }

  EXPECT_TRUE(mod_vif16->kind == sv::syntax::BaseTypeKind::kVirtualInterface);
  EXPECT_TRUE(mod_vif16->type_name == "my_if#(.W=16,.D=4)");
  EXPECT_TRUE(mod_vif8->kind == sv::syntax::BaseTypeKind::kVirtualInterface);
  EXPECT_TRUE(mod_vif8->type_name == "my_if#(.W=8,.D=4)");

  // Package typedefs (`vif16_t`, `drv_def_t`, `drv16_t`) must match module-scope canonicalization.
  const auto pkg_it = elab->package_typedefs.find("vif_pkg");
  EXPECT_TRUE(pkg_it != elab->package_typedefs.end());
  if (pkg_it != elab->package_typedefs.end()) {
    const auto& ptds = pkg_it->second;
    const auto vif16_it = ptds.find("vif16_t");
    EXPECT_TRUE(vif16_it != ptds.end());
    if (vif16_it != ptds.end()) {
      EXPECT_TRUE(vif16_it->second.kind == sv::syntax::BaseTypeKind::kVirtualInterface);
      EXPECT_TRUE(vif16_it->second.type_name == mod_vif16->type_name);
    }

    const auto drv_def_it = ptds.find("drv_def_t");
    EXPECT_TRUE(drv_def_it != ptds.end());
    if (drv_def_it != ptds.end()) {
      EXPECT_TRUE(drv_def_it->second.type_name == mod_drv_def->type_name);
      const auto spec_it = elab->class_specializations.find(drv_def_it->second.type_name);
      EXPECT_TRUE(spec_it != elab->class_specializations.end());
      if (spec_it != elab->class_specializations.end()) {
        EXPECT_TRUE(spec_it->second.args.size() == 1u && spec_it->second.args[0].is_type);
        if (spec_it->second.args.size() == 1u && spec_it->second.args[0].is_type) {
          EXPECT_TRUE(spec_it->second.args[0].type_val.kind ==
                      sv::syntax::BaseTypeKind::kVirtualInterface);
          EXPECT_TRUE(spec_it->second.args[0].type_val.type_name == mod_vif8->type_name);
        }
      }
    }

    const auto drv16_it = ptds.find("drv16_t");
    EXPECT_TRUE(drv16_it != ptds.end());
    if (drv16_it != ptds.end()) {
      EXPECT_TRUE(drv16_it->second.type_name == mod_drv16->type_name);
      const auto spec_it = elab->class_specializations.find(drv16_it->second.type_name);
      EXPECT_TRUE(spec_it != elab->class_specializations.end());
      if (spec_it != elab->class_specializations.end()) {
        EXPECT_TRUE(spec_it->second.args.size() == 1u && spec_it->second.args[0].is_type);
        if (spec_it->second.args.size() == 1u && spec_it->second.args[0].is_type) {
          EXPECT_TRUE(spec_it->second.args[0].type_val.kind ==
                      sv::syntax::BaseTypeKind::kVirtualInterface);
          EXPECT_TRUE(spec_it->second.args[0].type_val.type_name == mod_vif16->type_name);
        }
      }
    }
  }

  // `$unit` typedefs (`unit_vif16_t`, `unit_drv_def_t`) must also canonicalize identically.
  EXPECT_TRUE(elab->unit_scope != nullptr);
  if (elab->unit_scope != nullptr) {
    const auto& utds = elab->unit_scope->typedefs;
    const auto uvif_it = utds.find("unit_vif16_t");
    EXPECT_TRUE(uvif_it != utds.end());
    if (uvif_it != utds.end()) {
      EXPECT_TRUE(uvif_it->second.kind == sv::syntax::BaseTypeKind::kVirtualInterface);
      EXPECT_TRUE(uvif_it->second.type_name == mod_vif16->type_name);
    }

    const auto udrv_it = utds.find("unit_drv_def_t");
    EXPECT_TRUE(udrv_it != utds.end());
    if (udrv_it != utds.end()) {
      const auto spec_it = elab->class_specializations.find(udrv_it->second.type_name);
      EXPECT_TRUE(spec_it != elab->class_specializations.end());
      if (spec_it != elab->class_specializations.end()) {
        EXPECT_TRUE(spec_it->second.args.size() == 1u && spec_it->second.args[0].is_type);
        if (spec_it->second.args.size() == 1u && spec_it->second.args[0].is_type) {
          EXPECT_TRUE(spec_it->second.args[0].type_val.kind ==
                      sv::syntax::BaseTypeKind::kVirtualInterface);
          EXPECT_TRUE(spec_it->second.args[0].type_val.type_name == mod_vif8->type_name);
        }
      }
    }
  }

  // Ensure no uncanonicalized positional fallback (`.p0=`) leaked into class specializations.
  for (const auto& [mangled, spec] : elab->class_specializations) {
    EXPECT_TRUE(mangled.find(".p0=") == std::string::npos);
    for (const auto& arg : spec.args) {
      if (arg.is_type) {
        EXPECT_TRUE(arg.type_val.type_name.find(".p0=") == std::string::npos);
      }
    }
  }
}

void TestVifSpecScannerScopeSegments() {
  const char* src = R"sv(
interface my_if #(parameter int W = 8, parameter int D = 4);
  logic [W-1:0] data;
endinterface

class drv #(type VIF = virtual my_if#(8));
  typedef VIF vif_t;
endclass

module top_vif_seg;
  my_if #(.W(16)) u_if16();
  drv#(virtual my_if#(16))::vif_t v16;
endmodule
)sv";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto cu = sv::syntax::ParseSourceString(sm, "vif_scope_seg.sv", src, {}, {}, &diags);
  EXPECT_TRUE(cu.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!cu.has_value()) {
    return;
  }

  sv::sema::ElaborateOptions opts;
  opts.top_module = "top_vif_seg";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*cu, opts);
  EXPECT_TRUE(elab.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!elab.has_value()) {
    return;
  }

  const auto* top = FindInst(*elab, "top_vif_seg");
  EXPECT_TRUE(top != nullptr);
  if (top != nullptr) {
    bool found_v16 = false;
    for (const auto& s : top->Signals()) {
      if (s.name == "v16") {
        found_v16 = true;
        EXPECT_TRUE(s.type.kind == sv::syntax::BaseTypeKind::kVirtualInterface);
        EXPECT_TRUE(s.type.type_name == "my_if#(.W=16,.D=4)");
      }
    }
    EXPECT_TRUE(found_v16);
  }

  bool found_drv16_spec = false;
  for (const auto& [mangled, spec] : elab->class_specializations) {
    EXPECT_TRUE(mangled.find(".p0=") == std::string::npos);
    if (spec.base_class_name == "drv" && spec.args.size() == 1u && spec.args[0].is_type &&
        spec.args[0].type_val.kind == sv::syntax::BaseTypeKind::kVirtualInterface &&
        spec.args[0].type_val.type_name == "my_if#(.W=16,.D=4)") {
      found_drv16_spec = true;
    }
  }
  EXPECT_TRUE(found_drv16_spec);
}

void TestBindBitsAggregateOverridesAndHierarchicalBits() {
  const char* src = R"sv(
typedef struct packed {
  logic [7:0] a;
  logic [3:0] b;
} packed_cfg_t;

typedef struct {
  logic [7:0] a;
  int b;
} unpacked_cfg_t;

module leaf_dut (
  input logic [45:0] target_port,
  input logic [7:0]  aux_port
);
  logic [11:0] internal_sig;
endmodule

module bind_chk #(
  parameter int W = 1,
  parameter int W_SIG = 1,
  parameter packed_cfg_t PCFG = '0,
  parameter unpacked_cfg_t UCFG = '{a: 8'h00, b: 0}
) (
  input logic [W-1:0] target_port,
  input logic [7:0]   aux_port
);
  localparam int OUT_W = W;
  localparam int OUT_W_SIG = W_SIG;
  localparam logic [7:0] PCFG_A = PCFG.a;
  localparam logic [3:0] PCFG_B = PCFG.b;
  localparam logic [7:0] UCFG_A = UCFG.a;
  localparam int UCFG_B = UCFG.b;
endmodule

module arr_chk #(
  parameter int TBL [0:1] = '{0, 0}
);
  localparam int T0 = TBL[0];
  localparam int T1 = TBL[1];
endmodule

module sub_wide #(parameter int N = 48);
  logic [N-1:0] wide_sig;
endmodule

module hier_reader;
  localparam int CROSS_W = $bits(top_bind_hier.u_sub.wide_sig);
endmodule

module hier_chk #(parameter int HW = 1);
  localparam int OUT_HW = HW;
endmodule

module top_bind_hier;
  logic [45:0] p0;
  logic [7:0]  p1;
  leaf_dut u_dut (.target_port(p0), .aux_port(p1));
  leaf_dut u_dut_arr[0:1] (.target_port(p0), .aux_port(p1));
  sub_wide #(.N(48)) u_sub();
  hier_reader u_reader();

  localparam int REL_SUB_W = $bits(u_sub.wide_sig);
  localparam int ABS_SUB_W = $bits(top_bind_hier.u_sub.wide_sig);

  bind u_dut bind_chk #(
      .W($bits(target_port)),
      .W_SIG($bits(internal_sig)),
      .PCFG('{a: 8'hAA, b: 4'h4}),
      .UCFG('{a: 8'h55, b: 4})
  ) u_chk (.*);

  bind top_bind_hier hier_chk #(
      .HW($bits(top_bind_hier.u_sub.wide_sig))
  ) u_hchk ();

  genvar gi;
  generate
    for (gi = 0; gi < 2; gi = gi + 1) begin : g_bind_arr
      localparam int GEN_TBL [0:1] = '{gi * 10 + 3, gi * 10 + 7};
      bind u_dut_arr[gi] arr_chk #(.TBL(GEN_TBL)) u_achk ();
    end
  endgenerate
endmodule
)sv";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto cu = sv::syntax::ParseSourceString(sm, "bind_bits_hier.sv", src, {}, {}, &diags);
  EXPECT_TRUE(cu.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!cu.has_value()) {
    return;
  }

  sv::sema::ElaborateOptions opts;
  opts.top_module = "top_bind_hier";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*cu, opts);
  EXPECT_TRUE(elab.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!elab.has_value()) {
    return;
  }

  const auto* top = FindInst(*elab, "top_bind_hier");
  ExpectParamU64(top, "REL_SUB_W", 48u);
  ExpectParamU64(top, "ABS_SUB_W", 48u);

  const auto* reader = FindInst(*elab, "top_bind_hier.u_reader");
  ExpectParamU64(reader, "CROSS_W", 48u);

  const auto* chk = FindInst(*elab, "top_bind_hier.u_dut.u_chk");
  EXPECT_TRUE(chk != nullptr && chk->is_bind);
  ExpectParamU64(chk, "OUT_W", 46u);
  ExpectParamU64(chk, "OUT_W_SIG", 12u);
  ExpectParamU64(chk, "PCFG_A", 0xAAu);
  ExpectParamU64(chk, "PCFG_B", 4u);
  ExpectParamU64(chk, "UCFG_A", 0x55u);
  ExpectParamU64(chk, "UCFG_B", 4u);

  const auto* hchk = FindInst(*elab, "top_bind_hier.u_hchk");
  EXPECT_TRUE(hchk != nullptr && hchk->is_bind);
  ExpectParamU64(hchk, "OUT_HW", 48u);

  const auto* achk0 = FindInst(*elab, "top_bind_hier.u_dut_arr[0].u_achk");
  EXPECT_TRUE(achk0 != nullptr && achk0->is_bind);
  ExpectParamU64(achk0, "T0", 3u);
  ExpectParamU64(achk0, "T1", 7u);

  const auto* achk1 = FindInst(*elab, "top_bind_hier.u_dut_arr[1].u_achk");
  EXPECT_TRUE(achk1 != nullptr && achk1->is_bind);
  ExpectParamU64(achk1, "T0", 13u);
  ExpectParamU64(achk1, "T1", 17u);

  // Cycle safety: mutually referencing `$bits(...)` across sibling instances must terminate.
  const char* cyc_src = R"sv(
module cyc_a;
  localparam int WA = $bits(cyc_top.u_b.sb);
  logic [WA-1:0] sa;
endmodule
module cyc_b;
  localparam int WB = $bits(cyc_top.u_a.sa);
  logic [WB-1:0] sb;
endmodule
module cyc_top;
  cyc_a u_a();
  cyc_b u_b();
endmodule
)sv";
  sv::syntax::SourceManager cyc_sm;
  sv::DiagnosticBag cyc_diags;
  auto cyc_cu = sv::syntax::ParseSourceString(cyc_sm, "cyc_bits.sv", cyc_src, {}, {}, &cyc_diags);
  EXPECT_TRUE(cyc_cu.has_value());
  if (cyc_cu.has_value()) {
    sv::sema::ElaborateOptions cyc_opts;
    cyc_opts.top_module = "cyc_top";
    cyc_opts.sources = &cyc_sm;
    cyc_opts.diagnostics = &cyc_diags;
    auto cyc_elab = sv::sema::Elaborate(*cyc_cu, cyc_opts);
    EXPECT_TRUE(cyc_elab.has_value());
  }
}

void TestNestedGenerateForSvaDeclGenCtxs() {
  const char* src = R"sv(
module sva_nested_gen (
  input logic clk,
  input logic [1:0][1:0] req,
  input logic [1:0][1:0] ack
);
  genvar i, j;
  generate
    for (i = 0; i < 2; i = i + 1) begin : g_outer
      for (j = 0; j < 2; j = j + 1) begin : g_inner
        property p_req_ack;
          @(posedge clk) req[i][j] |-> ack[i][j];
        endproperty
        assert property (p_req_ack);
      end
    end
  endgenerate
endmodule
)sv";

  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  auto cu = sv::syntax::ParseSourceString(sm, "sva_nested_gen.sv", src, {}, {}, &diags);
  EXPECT_TRUE(cu.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!cu.has_value()) {
    return;
  }

  sv::sema::ElaborateOptions opts;
  opts.top_module = "sva_nested_gen";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*cu, opts);
  EXPECT_TRUE(elab.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!elab.has_value()) {
    return;
  }

  const auto* top = FindInst(*elab, "sva_nested_gen");
  EXPECT_TRUE(top != nullptr);
  if (top == nullptr) {
    return;
  }
  EXPECT_TRUE(top->SvaDecls().size() == 4u);
  EXPECT_TRUE(top->SvaDeclGenCtxs().size() == 4u);
  if (top->SvaDeclGenCtxs().size() != 4u) {
    return;
  }

  std::unordered_set<std::string> seen_pairs;
  for (size_t idx = 0; idx < top->SvaDeclGenCtxs().size(); ++idx) {
    const auto& ctx = top->SvaDeclGenCtxs()[idx];
    EXPECT_TRUE(ctx != nullptr);
    if (ctx == nullptr) {
      continue;
    }
    const auto i_it = ctx->params.find("i");
    const auto j_it = ctx->params.find("j");
    EXPECT_TRUE(i_it != ctx->params.end() && j_it != ctx->params.end());
    if (i_it == ctx->params.end() || j_it == ctx->params.end()) {
      continue;
    }
    const auto* iv = std::get_if<sv::Logic4>(&i_it->second);
    const auto* jv = std::get_if<sv::Logic4>(&j_it->second);
    EXPECT_TRUE(iv != nullptr && jv != nullptr);
    if (iv != nullptr && jv != nullptr) {
      const auto iu = iv->ToU64();
      const auto ju = jv->ToU64();
      EXPECT_TRUE(iu.has_value() && ju.has_value());
      if (iu.has_value() && ju.has_value()) {
        const std::string expected_prefix =
            "g_outer[" + std::to_string(*iu) + "].g_inner[" + std::to_string(*ju) + "]";
        EXPECT_TRUE(ctx->prefix == expected_prefix);
        seen_pairs.insert(std::to_string(*iu) + "," + std::to_string(*ju));
      }
    }
  }
  EXPECT_TRUE(seen_pairs.size() == 4u);
  EXPECT_TRUE(seen_pairs.contains("0,0"));
  EXPECT_TRUE(seen_pairs.contains("0,1"));
  EXPECT_TRUE(seen_pairs.contains("1,0"));
  EXPECT_TRUE(seen_pairs.contains("1,1"));
}

}  // namespace

int main() {
  TestFlyweightUnitScopeScalingAndShadowing();
  TestSfcuIsolatedUnitScope();
  TestBitsOnMultiDimPackedAndStructArrays();
  TestMaxMacroDepthDefaultAndLimit();
  TestShadowingNestedGenBindConstAssocAndSfcuCache();
  TestUnconnectedPortsAndGenerateAliasGenCtx();
  TestLocalImportsAndLocalparamAst();
  TestEarlyPkgUnitClassVirtualInterfaceCanonicalization();
  TestVifSpecScannerScopeSegments();
  TestBindBitsAggregateOverridesAndHierarchicalBits();
  TestNestedGenerateForSvaDeclGenCtxs();
  if (g_failures != 0) {
    std::fprintf(stderr, "elab_scale_bits_macro_test: %d failure(s)\n", g_failures);
    return 1;
  }
  std::printf("elab_scale_bits_macro_test: ALL PASSED\n");
  return 0;
}
