/// @file
/// @brief Unit & integration tests for canonical 128-bit `TypeGUID`, per-module/package `.svbmi`
///        early-cutoff hashes, two-level `PartitionedElabCache`, AST ordinal rebinding,
///        Thin-Elab, and `.svdb` v3 `SectionKind::kSemaPartition` CAS persistence.

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "sv/base/hash.hpp"
#include "sv/base/logic4.hpp"
#include "sv/db/sema_cas.hpp"
#include "sv/db/svdb.hpp"
#include "sv/db/unit_cas.hpp"
#include "sv/ir_rtl/emit.hpp"
#include "sv/ir_rtl/lower.hpp"
#include "sv/ir_rtl/netlist.hpp"
#include "sv/sema/elab.hpp"
#include "sv/sema/elab_const_value.hpp"
#include "sv/sema/sema_partition.hpp"
#include "sv/sema/type_guid.hpp"
#include "sv/syntax/ast.hpp"
#include "sv/syntax/interface_summary.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/preprocessor.hpp"
#include "sv/syntax/source.hpp"

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
  if (!cond) {
    std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, line, expr);
    ++g_failures;
  }
}

#define EXPECT_TRUE(expr) Check(static_cast<bool>(expr), #expr, __LINE__)
#define EXPECT_EQ(a, b)                                                             \
  do {                                                                              \
    const auto& lhs_val = (a);                                                      \
    const auto& rhs_val = (b);                                                      \
    if (!(lhs_val == rhs_val)) {                                                    \
      std::fprintf(stderr, "FAIL [%s:%d]: %s != %s\n", __FILE__, __LINE__, #a, #b); \
      ++g_failures;                                                                 \
    }                                                                               \
  } while (0)

struct TempDirGuard {
  std::filesystem::path path;
  explicit TempDirGuard(std::string_view tag) {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    path = std::filesystem::temp_directory_path() /
           ("svlang_" + std::string(tag) + "_" + std::to_string(stamp));
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
  }
  ~TempDirGuard() {
    std::error_code ec;
    std::filesystem::remove_all(path, ec);
  }
  TempDirGuard(const TempDirGuard&) = delete;
  TempDirGuard& operator=(const TempDirGuard&) = delete;
};

struct ParsedSession {
  sv::syntax::SourceManager sm;
  sv::syntax::PreprocessOutput pp;
  sv::syntax::CompilationUnit unit;
};

[[nodiscard]] std::optional<ParsedSession> ParseSource(std::string_view filename,
                                                       std::string_view src) {
  ParsedSession sess;
  const uint32_t fid = sess.sm.AddBuffer(std::string(filename), std::string(src));
  sv::syntax::Preprocessor preproc(sess.sm);
  auto pp_res = preproc.PreprocessFiles({fid});
  if (!pp_res.has_value()) {
    std::fprintf(stderr, "Preprocess failed: %s\n", pp_res.error().message.c_str());
    return std::nullopt;
  }
  sess.pp = std::move(*pp_res);
  auto cu_res = sv::syntax::ParseTokens(sess.pp);
  if (!cu_res.has_value()) {
    std::fprintf(stderr, "ParseTokens failed: %s\n", cu_res.error().message.c_str());
    return std::nullopt;
  }
  sess.unit = std::move(*cu_res);
  return sess;
}

[[nodiscard]] const sv::sema::ElaboratedSignal* FindSignal(const sv::sema::ElaboratedInstance& inst,
                                                           std::string_view name) noexcept {
  for (const auto& p : inst.Ports()) {
    if (p.name == name) {
      return &p;
    }
  }
  for (const auto& s : inst.Signals()) {
    if (s.name == name) {
      return &s;
    }
  }
  return nullptr;
}

[[nodiscard]] const sv::sema::ElaboratedInstance* FindChild(
    const sv::sema::ElaboratedInstance& inst, std::string_view name) noexcept {
  for (const auto& ch : inst.children) {
    if (ch.inst_name == name) {
      return &ch;
    }
  }
  return nullptr;
}

// =============================================================================
// Test 1: Cross-CU TypeGUID Determinism & IEEE §6.22.1 Nominal vs Structural
// =============================================================================

void TestTypeGuidAndClassGuid() {
  constexpr std::string_view kSrcA = R"(
package pkg_a;
  typedef logic [7:0] byte_a_t;
  typedef enum logic [1:0] { IDLE = 2'd0, RUN = 2'd1 } state_e;
  typedef struct packed { logic [7:0] hi; logic [7:0] lo; } pkt_t;
  typedef struct { int a; int b; } cfg_s;
  class Box #(type T = int, int N = 4);
    T data;
  endclass
  class CfgBox #(parameter cfg_s C = '{a: 1, b: 2});
    int x;
  endclass
endpackage

package pkg_b;
  typedef logic [7:0] byte_b_t;
  typedef enum logic [1:0] { IDLE = 2'd0, RUN = 2'd1 } state_e;
  typedef struct packed { logic [7:0] hi; logic [7:0] lo; } pkt_t;
  typedef pkg_a::state_e alias_state_e;
endpackage

module top;
  logic [7:0] raw_byte;
  pkg_a::byte_a_t ba;
  pkg_b::byte_b_t bb;
  pkg_a::state_e sa;
  pkg_b::state_e sb;
  pkg_b::alias_state_e sa_alias;
  pkg_a::pkt_t pa;
  pkg_b::pkt_t pb;
  pkg_a::Box #(pkg_a::state_e, 8) box_a;
  pkg_a::Box #(pkg_b::state_e, 8) box_b;
  pkg_a::Box #(pkg_a::state_e, 16) box_a16;
  pkg_a::CfgBox #('{a: 1, b: 2}) cfg1;
  pkg_a::CfgBox #('{a: 1, b: 3}) cfg2;
endmodule
)";

  // Identical semantics with shifted line numbers, comments, and a different filename.
  const std::string src_b =
      std::string("// leading comment\n\n\n/* shifted */\n") + std::string(kSrcA);

  auto sess_a = ParseSource("dir_one/design.sv", kSrcA);
  auto sess_b = ParseSource("dir_two/other_path.sv", src_b);
  EXPECT_TRUE(sess_a.has_value());
  EXPECT_TRUE(sess_b.has_value());
  if (!sess_a.has_value() || !sess_b.has_value()) {
    return;
  }

  auto des_a = sv::sema::Elaborate(sess_a->unit, {.top_module = "top"});
  auto des_b = sv::sema::Elaborate(sess_b->unit, {.top_module = "top"});
  EXPECT_TRUE(des_a.has_value());
  EXPECT_TRUE(des_b.has_value());
  if (!des_a.has_value() || !des_b.has_value()) {
    return;
  }

  const auto& top_a = des_a->roots[0];
  const auto& top_b = des_b->roots[0];

  const auto* raw_a = FindSignal(top_a, "raw_byte");
  const auto* ba_a = FindSignal(top_a, "ba");
  const auto* bb_a = FindSignal(top_a, "bb");
  const auto* sa_a = FindSignal(top_a, "sa");
  const auto* sb_a = FindSignal(top_a, "sb");
  const auto* salias_a = FindSignal(top_a, "sa_alias");
  const auto* pa_a = FindSignal(top_a, "pa");
  const auto* pb_a = FindSignal(top_a, "pb");
  EXPECT_TRUE(raw_a != nullptr && ba_a != nullptr && bb_a != nullptr && sa_a != nullptr &&
              sb_a != nullptr && salias_a != nullptr && pa_a != nullptr && pb_a != nullptr);
  if (raw_a == nullptr || ba_a == nullptr || bb_a == nullptr || sa_a == nullptr ||
      sb_a == nullptr || salias_a == nullptr || pa_a == nullptr || pb_a == nullptr) {
    return;
  }

  // All elaborated ResolvedTypes must have non-zero TypeGUIDs.
  EXPECT_TRUE(!raw_a->type.type_guid.IsZero());
  EXPECT_TRUE(!sa_a->type.type_guid.IsZero());
  EXPECT_TRUE(!pa_a->type.type_guid.IsZero());

  // Structural typedef aliases match each other and raw `logic [7:0]` (IEEE §6.22.1).
  EXPECT_EQ(raw_a->type.type_guid, ba_a->type.type_guid);
  EXPECT_EQ(ba_a->type.type_guid, bb_a->type.type_guid);

  // Distinct nominal enums and structs in different packages MUST have distinct TypeGUIDs,
  // while sharing identical layout-pure StructuralTypeGUIDs.
  EXPECT_TRUE(sa_a->type.type_guid != sb_a->type.type_guid);
  EXPECT_EQ(sv::sema::ComputeStructuralTypeGUID(sa_a->type),
            sv::sema::ComputeStructuralTypeGUID(sb_a->type));
  EXPECT_TRUE(pa_a->type.type_guid != pb_a->type.type_guid);
  EXPECT_EQ(sv::sema::ComputeStructuralTypeGUID(pa_a->type),
            sv::sema::ComputeStructuralTypeGUID(pb_a->type));

  // Typedef alias of a nominal type preserves the aliased TypeGUID (IEEE §6.22.1).
  EXPECT_EQ(sa_a->type.type_guid, salias_a->type.type_guid);

  // Cross-CU determinism across different file paths and line offsets.
  for (const std::string_view name : {"raw_byte", "ba", "bb", "sa", "sb", "sa_alias", "pa", "pb"}) {
    const auto* s1 = FindSignal(top_a, name);
    const auto* s2 = FindSignal(top_b, name);
    EXPECT_TRUE(s1 != nullptr && s2 != nullptr);
    if (s1 != nullptr && s2 != nullptr) {
      EXPECT_EQ(s1->type.type_guid, s2->type.type_guid);
      EXPECT_EQ(sv::sema::ComputeSignalTypeGUID(*s1), sv::sema::ComputeSignalTypeGUID(*s2));
    }
  }

  // ClassSpecialization GUIDs: deterministic across CUs, distinct across type/value/aggregate args.
  const auto* box_a_sig = FindSignal(top_a, "box_a");
  const auto* box_b_sig = FindSignal(top_a, "box_b");
  const auto* box_a16_sig = FindSignal(top_a, "box_a16");
  const auto* cfg1_sig = FindSignal(top_a, "cfg1");
  const auto* cfg2_sig = FindSignal(top_a, "cfg2");
  EXPECT_TRUE(box_a_sig != nullptr && box_b_sig != nullptr && box_a16_sig != nullptr &&
              cfg1_sig != nullptr && cfg2_sig != nullptr);
  if (box_a_sig != nullptr && box_b_sig != nullptr && box_a16_sig != nullptr &&
      cfg1_sig != nullptr && cfg2_sig != nullptr) {
    const auto it_ba = des_a->class_specializations.find(box_a_sig->type.type_name);
    const auto it_bb = des_a->class_specializations.find(box_b_sig->type.type_name);
    const auto it_ba16 = des_a->class_specializations.find(box_a16_sig->type.type_name);
    const auto it_c1 = des_a->class_specializations.find(cfg1_sig->type.type_name);
    const auto it_c2 = des_a->class_specializations.find(cfg2_sig->type.type_name);
    EXPECT_TRUE(it_ba != des_a->class_specializations.end());
    EXPECT_TRUE(it_bb != des_a->class_specializations.end());
    EXPECT_TRUE(it_ba16 != des_a->class_specializations.end());
    EXPECT_TRUE(it_c1 != des_a->class_specializations.end());
    EXPECT_TRUE(it_c2 != des_a->class_specializations.end());
    if (it_ba != des_a->class_specializations.end() &&
        it_bb != des_a->class_specializations.end() &&
        it_ba16 != des_a->class_specializations.end() &&
        it_c1 != des_a->class_specializations.end() &&
        it_c2 != des_a->class_specializations.end()) {
      EXPECT_TRUE(!it_ba->second.class_guid.IsZero());
      EXPECT_TRUE(!it_c1->second.class_guid.IsZero());
      // Distinct nominal type params -> distinct class GUIDs!
      EXPECT_TRUE(it_ba->second.class_guid != it_bb->second.class_guid);
      // Distinct value params -> distinct class GUIDs!
      EXPECT_TRUE(it_ba->second.class_guid != it_ba16->second.class_guid);
      // Distinct aggregate params -> distinct class GUIDs!
      EXPECT_TRUE(it_c1->second.class_guid != it_c2->second.class_guid);

      // Cross-CU match on class specialization GUID.
      const auto it_ba_b = des_b->class_specializations.find(box_a_sig->type.type_name);
      EXPECT_TRUE(it_ba_b != des_b->class_specializations.end());
      if (it_ba_b != des_b->class_specializations.end()) {
        EXPECT_EQ(it_ba->second.class_guid, it_ba_b->second.class_guid);
      }
    }
  }

  // ClassDecl GUID determinism across CUs.
  const sv::syntax::ClassDecl* cls_a = nullptr;
  const sv::syntax::ClassDecl* cls_b = nullptr;
  for (const auto& item : sess_a->unit.packages[0].items) {
    if (const auto* c = std::get_if<sv::syntax::ClassDecl>(&item.node); c != nullptr) {
      cls_a = c;
      break;
    }
  }
  for (const auto& item : sess_b->unit.packages[0].items) {
    if (const auto* c = std::get_if<sv::syntax::ClassDecl>(&item.node); c != nullptr) {
      cls_b = c;
      break;
    }
  }
  EXPECT_TRUE(cls_a != nullptr && cls_b != nullptr);
  if (cls_a != nullptr && cls_b != nullptr) {
    const auto g1 = sv::sema::ComputeClassDeclGUID(*cls_a, "pkg_a");
    const auto g2 = sv::sema::ComputeClassDeclGUID(*cls_b, "pkg_a");
    const auto g3 = sv::sema::ComputeClassDeclGUID(*cls_a, "pkg_other");
    EXPECT_TRUE(!g1.IsZero());
    EXPECT_EQ(g1, g2);
    EXPECT_TRUE(g1 != g3);
  }
}

// =============================================================================
// Test 2: Cross-Process .svdb SemaPartitionCasStore Round-Trip & RTL Lowering
// =============================================================================

void TestCrossProcessSemaCasAndRtlLowering() {
  TempDirGuard tmp("sema_cas_rt");
  constexpr std::string_view kRtlSrc = R"(
package rtl_pkg;
  localparam int DATA_W = 8;
  typedef struct packed {
    logic [3:0] hi;
    logic [3:0] lo;
  } split_t;
endpackage

module leaf #(parameter int W = 8, parameter bit INV = 1'b0) (
  input  logic         clk,
  input  logic [W-1:0] d_i,
  output logic [W-1:0] q_o
);
  logic [W-1:0] r_q;
  always_ff @(posedge clk) begin
    r_q <= d_i;
  end
  generate
    if (INV) begin : g_inv
      assign q_o = ~r_q;
    end else begin : g_dir
      assign q_o = r_q;
    end
  endgenerate
endmodule

module top (
  input  logic       clk,
  input  logic [7:0] a_i,
  output logic [7:0] y_o
);
  import rtl_pkg::*;
  logic [DATA_W-1:0] mid_w;
  split_t packed_v;
  assign packed_v = a_i;
  leaf #(.W(DATA_W), .INV(1'b1)) u_l0 (.clk(clk), .d_i(packed_v), .q_o(mid_w));
  leaf #(.W(DATA_W), .INV(1'b0)) u_l1 (.clk(clk), .d_i(mid_w), .q_o(y_o));
endmodule
)";

  // Compute clean oracle RTL netlist dump for bit-exact comparison.
  std::string oracle_rtl_json;
  {
    auto sess = ParseSource("oracle/rtl.sv", kRtlSrc);
    EXPECT_TRUE(sess.has_value());
    if (!sess.has_value()) {
      return;
    }
    auto des = sv::sema::Elaborate(sess->unit, {.top_module = "top", .sources = &sess->sm});
    EXPECT_TRUE(des.has_value());
    if (!des.has_value()) {
      return;
    }
    auto nl = sv::ir_rtl::LowerToNetlist(*des);
    EXPECT_TRUE(nl.has_value());
    if (!nl.has_value()) {
      return;
    }
    oracle_rtl_json = sv::ir_rtl::DumpNetlist(*nl);
  }

  // Process 1: Cold run populating disk `SemaPartitionCasStore`.
  {
    auto sess1 = ParseSource("proc1/rtl.sv", kRtlSrc);
    EXPECT_TRUE(sess1.has_value());
    if (!sess1.has_value()) {
      return;
    }
    sv::db::SemaPartitionCasStore store(tmp.path);
    sv::sema::PartitionedElabCache cache1;
    cache1.SetBackingStore(&store);

    auto des1 = sv::sema::Elaborate(
        sess1->unit, {.top_module = "top", .sources = &sess1->sm, .partition_cache = &cache1});
    EXPECT_TRUE(des1.has_value());
    if (!des1.has_value()) {
      return;
    }
    EXPECT_EQ(des1->partition_cache_hits, size_t{0u});
    EXPECT_TRUE(des1->partition_cache_misses >= 3u);

    // Also verify `SavePartitionedElabCache` / `LoadPartitionedElabCache`.
    EXPECT_TRUE(sv::db::SavePartitionedElabCache(cache1, tmp.path / "bulk").has_value());
    sv::sema::PartitionedElabCache loaded_cache;
    auto load_res = sv::db::LoadPartitionedElabCache(loaded_cache, tmp.path / "bulk");
    EXPECT_TRUE(load_res.has_value());
    if (load_res.has_value()) {
      EXPECT_TRUE(*load_res >= 3u);
    }
  }

  // Process 2: Completely fresh SourceManager (extra dummy files shifting FileIds), fresh
  // CompilationUnit, and fresh empty PartitionedElabCache backed by the SAME disk CAS!
  {
    ParsedSession sess2;
    (void)sess2.sm.AddBuffer("dummy_shift_1.sv", "module dummy1; endmodule");
    (void)sess2.sm.AddBuffer("dummy_shift_2.sv", "module dummy2; endmodule");
    const uint32_t fid = sess2.sm.AddBuffer("proc2/rtl.sv", std::string(kRtlSrc));
    sv::syntax::Preprocessor preproc2(sess2.sm);
    auto pp2 = preproc2.PreprocessFiles({fid});
    EXPECT_TRUE(pp2.has_value());
    if (!pp2.has_value()) {
      return;
    }
    sess2.pp = std::move(*pp2);
    auto cu2 = sv::syntax::ParseTokens(sess2.pp);
    EXPECT_TRUE(cu2.has_value());
    if (!cu2.has_value()) {
      return;
    }
    sess2.unit = std::move(*cu2);

    sv::db::SemaPartitionCasStore store2(tmp.path);
    sv::sema::PartitionedElabCache cache2;
    cache2.SetBackingStore(&store2);

    auto des2 = sv::sema::Elaborate(
        sess2.unit, {.top_module = "top", .sources = &sess2.sm, .partition_cache = &cache2});
    EXPECT_TRUE(des2.has_value());
    if (!des2.has_value()) {
      return;
    }

    // Must hit disk CAS at root `top` in O(1) without elaborating any canonical bodies!
    EXPECT_EQ(des2->partition_cache_hits, size_t{1u});
    EXPECT_EQ(des2->partition_disk_hits, size_t{1u});
    EXPECT_EQ(des2->canonical_body_misses, size_t{0u});
    EXPECT_EQ(des2->TotalInstances(), size_t{3u});

    // Verify AST pointers were rebound to LIVE nodes inside `sess2.unit`.
    const auto& top2 = des2->roots[0];
    EXPECT_TRUE(top2.decl == &sess2.unit.modules[1]);
    EXPECT_TRUE(!top2.Assigns().empty() && top2.Assigns()[0] != nullptr);
    const auto* u0 = FindChild(top2, "u_l0");
    const auto* u1 = FindChild(top2, "u_l1");
    EXPECT_TRUE(u0 != nullptr && u1 != nullptr);
    if (u0 != nullptr && u1 != nullptr) {
      EXPECT_TRUE(u0->decl == &sess2.unit.modules[0]);
      EXPECT_TRUE(u1->decl == &sess2.unit.modules[0]);
      EXPECT_TRUE(u0->inst_ast != nullptr);
      EXPECT_TRUE(u1->inst_ast != nullptr);
      EXPECT_TRUE(!u0->Processes().empty() && u0->Processes()[0] != nullptr);
      EXPECT_TRUE(!u0->Assigns().empty() && u0->Assigns()[0] != nullptr);
    }

    // Lower the disk-rebound ElaboratedDesign to RTL netlist and assert bit-identical JSON!
    auto nl2 = sv::ir_rtl::LowerToNetlist(*des2);
    EXPECT_TRUE(nl2.has_value());
    if (nl2.has_value()) {
      EXPECT_EQ(sv::ir_rtl::DumpNetlist(*nl2), oracle_rtl_json);
    }
  }
}

// =============================================================================
// Test 3: .svbmi Early-Cutoff Oracle (top -> mid -> leaf + package)
// =============================================================================

void TestSvbmiEarlyCutoffOracle() {
  TempDirGuard tmp("early_cutoff");

  auto make_src = [](std::string_view pkg_fn_ret, std::string_view pkg_task_stmt,
                     std::string_view pkg_cls_ret, std::string_view leaf_port_w,
                     std::string_view leaf_body, std::string_view leaf_extra_item) -> std::string {
    std::string s;
    s += "package p_pkg;\n";
    s += "  function automatic int calc_w(input int x);\n";
    s += "    return " + std::string(pkg_fn_ret) + ";\n";
    s += "  endfunction\n";
    s += "  task automatic helper_task(input int x);\n";
    s += "    " + std::string(pkg_task_stmt) + ";\n";
    s += "  endtask\n";
    s += "  class Helper;\n";
    s += "    function int run(int v);\n";
    s += "      return " + std::string(pkg_cls_ret) + ";\n";
    s += "    endfunction\n";
    s += "  endclass\n";
    s += "endpackage\n\n";
    s += "module observer (input logic x); endmodule\n\n";
    s += "module leaf #(parameter int W = p_pkg::calc_w(4)) (\n";
    s += "  input  logic clk,\n";
    s += "  input  logic [" + std::string(leaf_port_w) + "] d_i,\n";
    s += "  output logic [" + std::string(leaf_port_w) + "] q_o\n";
    s += ");\n";
    s += "  import p_pkg::*;\n";
    s += "  logic [" + std::string(leaf_port_w) + "] r_q;\n";
    s += std::string(leaf_body);
    s += std::string(leaf_extra_item);
    s += "endmodule\n\n";
    s += "module mid #(parameter int W = p_pkg::calc_w(4)) (\n";
    s += "  input  logic clk,\n";
    s += "  input  logic [W-1:0] d_i,\n";
    s += "  output logic [W-1:0] q_o\n";
    s += ");\n";
    s += "  import p_pkg::*;\n";
    s += "  leaf #(.W(W)) u_leaf (.clk(clk), .d_i(d_i), .q_o(q_o));\n";
    s += "endmodule\n\n";
    s += "module top (\n";
    s += "  input  logic clk,\n";
    s += "  input  logic [7:0] a_i,\n";
    s += "  output logic [7:0] y_o\n";
    s += ");\n";
    s += "  import p_pkg::*;\n";
    s += "  localparam int TOP_W = p_pkg::calc_w(4);\n";
    s += "  mid #(.W(TOP_W)) u_mid (.clk(clk), .d_i(a_i), .q_o(y_o));\n";
    s += "endmodule\n";
    return s;
  };

  constexpr std::string_view kLeafBodyV0 =
      "  always_ff @(posedge clk) r_q <= d_i;\n"
      "  assign q_o = r_q;\n";
  constexpr std::string_view kLeafBodyV1 =
      "  always_ff @(posedge clk) r_q <= ~d_i;\n"
      "  assign q_o = r_q ^ 8'h5a;\n";

  const std::string src_v0 =
      make_src("x * 2", "int y; y = x + 1", "v + 1", "W-1:0", kLeafBodyV0, "");
  sv::db::SemaPartitionCasStore store(tmp.path);
  sv::sema::PartitionedElabCache cache;
  cache.SetBackingStore(&store);

  // Baseline cold run.
  auto sess0 = ParseSource("design.sv", src_v0);
  EXPECT_TRUE(sess0.has_value());
  if (!sess0.has_value()) {
    return;
  }
  const auto leaf_bmi_v0 = sv::syntax::ComputeModuleInterfaceHash(sess0->unit.modules[1]);
  const auto pkg_bmi_v0 = sv::syntax::ComputePackageInterfaceHash(sess0->unit.packages[0]);

  auto des0 = sv::sema::Elaborate(
      sess0->unit, {.top_module = "top", .sources = &sess0->sm, .partition_cache = &cache});
  EXPECT_TRUE(des0.has_value());
  if (!des0.has_value()) {
    return;
  }
  auto nl0 = sv::ir_rtl::LowerToNetlist(*des0);
  EXPECT_TRUE(nl0.has_value());

  // Mutation A: Edit `leaf` internal `always_ff` & `assign` body ONLY.
  // `mid` & `top` MUST hit body-level early-cutoff cache (`partition_body_hits == 2`)!
  {
    const std::string src_v1 =
        make_src("x * 2", "int y; y = x + 1", "v + 1", "W-1:0", kLeafBodyV1, "");
    auto sess1 = ParseSource("design.sv", src_v1);
    EXPECT_TRUE(sess1.has_value());
    if (!sess1.has_value()) {
      return;
    }
    EXPECT_EQ(sv::syntax::ComputeModuleInterfaceHash(sess1->unit.modules[1]), leaf_bmi_v0);

    auto des1 = sv::sema::Elaborate(
        sess1->unit, {.top_module = "top", .sources = &sess1->sm, .partition_cache = &cache});
    EXPECT_TRUE(des1.has_value());
    if (!des1.has_value()) {
      return;
    }
    EXPECT_EQ(des1->partition_cache_hits, size_t{0u});
    EXPECT_EQ(des1->partition_body_hits, size_t{2u});     // top + mid both hit body early cutoff!
    EXPECT_EQ(des1->partition_cache_misses, size_t{1u});  // only leaf missed!
    EXPECT_EQ(des1->canonical_body_misses, size_t{1u});   // only leaf ran ElaborateCanonicalBody!

    // Lowering MUST succeed and reflect the edited leaf RTL (different from nl0)!
    auto nl1 = sv::ir_rtl::LowerToNetlist(*des1);
    EXPECT_TRUE(nl1.has_value());
    if (nl0.has_value() && nl1.has_value()) {
      EXPECT_TRUE(sv::ir_rtl::DumpNetlist(*nl1) != sv::ir_rtl::DumpNetlist(*nl0));
    }
  }

  // Mutation B: Edit package `task` body and `class` method body -> package `.svbmi` UNCHANGED ->
  // body-level early cutoff STILL hits for `top`, `mid`, AND `leaf`!
  {
    const std::string src_pkg_task =
        make_src("x * 2", "int y; y = x * 99", "v * 7 + 3", "W-1:0", kLeafBodyV1, "");
    auto sess_pt = ParseSource("design.sv", src_pkg_task);
    EXPECT_TRUE(sess_pt.has_value());
    if (!sess_pt.has_value()) {
      return;
    }
    EXPECT_EQ(sv::syntax::ComputePackageInterfaceHash(sess_pt->unit.packages[0]), pkg_bmi_v0);

    auto des_pt = sv::sema::Elaborate(
        sess_pt->unit, {.top_module = "top", .sources = &sess_pt->sm, .partition_cache = &cache});
    EXPECT_TRUE(des_pt.has_value());
    if (des_pt.has_value()) {
      EXPECT_EQ(des_pt->partition_body_hits, size_t{3u});
      EXPECT_EQ(des_pt->canonical_body_misses, size_t{0u});
    }
  }

  // Mutation C: Edit `leaf` port width -> `leaf` `.svbmi` CHANGES -> `mid` & `top` soundly MISS!
  {
    const std::string src_port =
        make_src("x * 2", "int y; y = x + 1", "v + 1", "W:0", kLeafBodyV1, "");
    auto sess_p = ParseSource("design.sv", src_port);
    EXPECT_TRUE(sess_p.has_value());
    if (!sess_p.has_value()) {
      return;
    }
    EXPECT_TRUE(sv::syntax::ComputeModuleInterfaceHash(sess_p->unit.modules[1]) != leaf_bmi_v0);

    auto des_p = sv::sema::Elaborate(
        sess_p->unit, {.top_module = "top", .sources = &sess_p->sm, .partition_cache = &cache});
    EXPECT_TRUE(des_p.has_value());
    if (des_p.has_value()) {
      EXPECT_EQ(des_p->partition_cache_hits, size_t{0u});
      EXPECT_EQ(des_p->partition_body_hits, size_t{0u});
      EXPECT_EQ(des_p->partition_cache_misses, size_t{3u});
    }
  }

  // Re-prime baseline before D/E/F so we test against clean baseline entries.
  cache.Clear();
  {
    sv::db::SemaPartitionCasStore fresh_store(tmp.path / "def");
    cache.SetBackingStore(&fresh_store);
    auto des_re = sv::sema::Elaborate(
        sess0->unit, {.top_module = "top", .sources = &sess0->sm, .partition_cache = &cache});
    EXPECT_TRUE(des_re.has_value());

    // Mutation D: Add `defparam` in `leaf` -> `leaf` `.svbmi` CHANGES -> `mid` & `top` MISS!
    {
      const std::string src_dp = make_src("x * 2", "int y; y = x + 1", "v + 1", "W-1:0",
                                          kLeafBodyV0, "  defparam u_dummy.P = 1;\n");
      auto sess_dp = ParseSource("design.sv", src_dp);
      EXPECT_TRUE(sess_dp.has_value());
      if (sess_dp.has_value()) {
        EXPECT_TRUE(sv::syntax::ComputeModuleInterfaceHash(sess_dp->unit.modules[1]) !=
                    leaf_bmi_v0);
        sv::sema::PartitionedElabCache cache_d = cache;
        cache_d.SetBackingStore(&fresh_store);
        auto des_dp = sv::sema::Elaborate(
            sess_dp->unit,
            {.top_module = "top", .sources = &sess_dp->sm, .partition_cache = &cache_d});
        EXPECT_TRUE(des_dp.has_value());
        if (des_dp.has_value()) {
          EXPECT_EQ(des_dp->partition_cache_hits, size_t{0u});
          EXPECT_EQ(des_dp->partition_body_hits, size_t{0u});
        }
      }
    }

    // Mutation E: Add `bind` in `leaf` -> `leaf` `.svbmi` CHANGES -> `mid` & `top` MISS!
    {
      const std::string src_bd = make_src("x * 2", "int y; y = x + 1", "v + 1", "W-1:0",
                                          kLeafBodyV0, "  bind leaf observer u_obs (.x(clk));\n");
      auto sess_bd = ParseSource("design.sv", src_bd);
      EXPECT_TRUE(sess_bd.has_value());
      if (sess_bd.has_value()) {
        EXPECT_TRUE(sv::syntax::ComputeModuleInterfaceHash(sess_bd->unit.modules[1]) !=
                    leaf_bmi_v0);
        sv::sema::PartitionedElabCache cache_e = cache;
        cache_e.SetBackingStore(&fresh_store);
        auto des_bd = sv::sema::Elaborate(
            sess_bd->unit,
            {.top_module = "top", .sources = &sess_bd->sm, .partition_cache = &cache_e});
        EXPECT_TRUE(des_bd.has_value());
        if (des_bd.has_value()) {
          EXPECT_EQ(des_bd->partition_cache_hits, size_t{0u});
          EXPECT_EQ(des_bd->partition_body_hits, size_t{0u});
        }
      }
    }

    // Mutation F: Edit constant-callable package `function` body (`x * 2` -> `x * 4`) ->
    // `ComputePackageInterfaceHash` CHANGES -> `mid` & `top` soundly MISS!
    {
      const std::string src_fn =
          make_src("x * 4", "int y; y = x + 1", "v + 1", "W-1:0", kLeafBodyV0, "");
      auto sess_fn = ParseSource("design.sv", src_fn);
      EXPECT_TRUE(sess_fn.has_value());
      if (sess_fn.has_value()) {
        EXPECT_TRUE(sv::syntax::ComputePackageInterfaceHash(sess_fn->unit.packages[0]) !=
                    pkg_bmi_v0);
        sv::sema::PartitionedElabCache cache_f = cache;
        cache_f.SetBackingStore(&fresh_store);
        auto des_fn = sv::sema::Elaborate(
            sess_fn->unit,
            {.top_module = "top", .sources = &sess_fn->sm, .partition_cache = &cache_f});
        EXPECT_TRUE(des_fn.has_value());
        if (des_fn.has_value()) {
          EXPECT_EQ(des_fn->partition_cache_hits, size_t{0u});
          EXPECT_EQ(des_fn->partition_body_hits, size_t{0u});
          const auto* mid_inst = FindChild(des_fn->roots[0], "u_mid");
          EXPECT_TRUE(mid_inst != nullptr);
          if (mid_inst != nullptr) {
            const auto* dp = FindSignal(*mid_inst, "d_i");
            EXPECT_TRUE(dp != nullptr);
            if (dp != nullptr) {
              EXPECT_EQ(dp->type.width, 16u);
            }
          }
        }
      }
    }
  }

  // Mutation G: Interface `generate if` surface edit changes `ComputeModuleInterfaceHash`.
  {
    constexpr std::string_view kIfV0 = R"(
interface bus_if #(parameter bit EXTRA = 1'b1);
  logic [7:0] data;
  generate
    if (EXTRA) begin : g_ext
      logic [3:0] tag;
    end
  endgenerate
endinterface
)";
    constexpr std::string_view kIfV1 = R"(
interface bus_if #(parameter bit EXTRA = 1'b1);
  logic [7:0] data;
  generate
    if (EXTRA) begin : g_ext
      logic [7:0] tag;
    end
  endgenerate
endinterface
)";
    auto s0 = ParseSource("if0.sv", kIfV0);
    auto s1 = ParseSource("if1.sv", kIfV1);
    EXPECT_TRUE(s0.has_value() && s1.has_value());
    if (s0.has_value() && s1.has_value()) {
      EXPECT_TRUE(sv::syntax::ComputeModuleInterfaceHash(s0->unit.modules[0]) !=
                  sv::syntax::ComputeModuleInterfaceHash(s1->unit.modules[0]));
    }
  }
}

// =============================================================================
// Test 4: Thin-Elab Mode with UnitCasStore::ReadInterfaceSummary (.svbmi)
// =============================================================================

void TestThinElabWithExternalBmiHashes() {
  TempDirGuard tmp("thin_elab");

  constexpr std::string_view kLeafSrc = R"(
module ext_leaf #(parameter int W = 8) (
  input  logic [W-1:0] a_i,
  output logic [W-1:0] y_o
);
  assign y_o = ~a_i;
endmodule
)";
  constexpr std::string_view kTopSrc = R"(
module thin_top (
  input  logic [7:0] in_v,
  output logic [7:0] out_v
);
  ext_leaf #(.W(8)) u_ext (.a_i(in_v), .y_o(out_v));
endmodule
)";

  // 1. Publish `ext_leaf` into `UnitCasStore` and verify `.svdb` v2 `kInterfaceSummary` carries
  //    `module_interface_hashes`.
  sv::db::UnitCasStore unit_cas(tmp.path / "unit_cas");
  sv::Digest256 leaf_cas_key{};
  {
    auto leaf_sess = ParseSource("ext_leaf.sv", kLeafSrc);
    EXPECT_TRUE(leaf_sess.has_value());
    if (!leaf_sess.has_value()) {
      return;
    }
    const auto bmi = sv::syntax::ExtractReducedInterfaceSummary(leaf_sess->unit);
    EXPECT_EQ(bmi.module_interface_hashes.size(), size_t{1u});
    EXPECT_EQ(bmi.module_interface_hashes[0].first, std::string("ext_leaf"));

    sv::db::UnitCasKeyInput kin;
    kin.canonical_source_path = "ext_leaf.sv";
    kin.source_content_digest = sv::Blake3Hasher::Hash256(kLeafSrc);
    leaf_cas_key = sv::db::ComputeUnitCasKey(kin);
    EXPECT_TRUE(unit_cas.Put(leaf_cas_key, leaf_sess->pp, leaf_sess->sm, bmi).has_value());
  }

  // 2. Full elaboration populates `SemaPartitionCasStore` with `thin_top` + `ext_leaf`.
  sv::db::SemaPartitionCasStore sema_cas(tmp.path / "sema_cas");
  {
    const std::string combined = std::string(kLeafSrc) + "\n" + std::string(kTopSrc);
    auto full_sess = ParseSource("combined.sv", combined);
    EXPECT_TRUE(full_sess.has_value());
    if (!full_sess.has_value()) {
      return;
    }
    auto des = sv::sema::Elaborate(
        full_sess->unit,
        {.top_module = "thin_top", .sources = &full_sess->sm, .backing_store = &sema_cas});
    EXPECT_TRUE(des.has_value());
  }

  // 3. Thin-Elab session: read ONLY `ext_leaf`'s `.svbmi` from `UnitCasStore` and parse ONLY
  //    `thin_top` (no `ext_leaf` AST in CompilationUnit!).
  auto bmi_opt_res = unit_cas.ReadInterfaceSummary(leaf_cas_key);
  EXPECT_TRUE(bmi_opt_res.has_value() && bmi_opt_res->has_value());
  if (!bmi_opt_res.has_value() || !bmi_opt_res->has_value()) {
    return;
  }
  std::unordered_map<std::string, sv::StableHash128> ext_mod_hashes;
  for (const auto& [mname, mhash] : (*bmi_opt_res)->module_interface_hashes) {
    ext_mod_hashes.emplace(mname, mhash);
  }
  EXPECT_TRUE(ext_mod_hashes.contains("ext_leaf"));

  auto top_only = ParseSource("thin_top.sv", kTopSrc);
  EXPECT_TRUE(top_only.has_value());
  if (!top_only.has_value()) {
    return;
  }
  sv::sema::PartitionedElabCache thin_cache;
  auto thin_des =
      sv::sema::Elaborate(top_only->unit, {.top_module = "thin_top",
                                           .sources = &top_only->sm,
                                           .partition_cache = &thin_cache,
                                           .backing_store = &sema_cas,
                                           .thin_elab = true,
                                           .external_module_bmi_hashes = &ext_mod_hashes});
  EXPECT_TRUE(thin_des.has_value());
  if (thin_des.has_value()) {
    EXPECT_EQ(thin_des->partition_cache_hits, size_t{1u});
    EXPECT_EQ(thin_des->partition_disk_hits, size_t{1u});
    EXPECT_EQ(thin_des->TotalInstances(), size_t{2u});
    const auto* ext_ch = FindChild(thin_des->roots[0], "u_ext");
    EXPECT_TRUE(ext_ch != nullptr);
    if (ext_ch != nullptr) {
      EXPECT_EQ(ext_ch->module_name, std::string("ext_leaf"));
      const auto* yp = FindSignal(*ext_ch, "y_o");
      EXPECT_TRUE(yp != nullptr && yp->type.width == 8u);
    }
  }

  // 4. Perturb `ext_leaf`'s `.svbmi` hash -> Thin-Elab MUST soundly miss (and fail because
  //    `ext_leaf` AST is absent rather than serving stale semantic cache!).
  ext_mod_hashes["ext_leaf"].lo ^= 0x12345678ULL;
  sv::sema::PartitionedElabCache thin_cache_miss;
  auto stale_des =
      sv::sema::Elaborate(top_only->unit, {.top_module = "thin_top",
                                           .sources = &top_only->sm,
                                           .partition_cache = &thin_cache_miss,
                                           .backing_store = &sema_cas,
                                           .thin_elab = true,
                                           .external_module_bmi_hashes = &ext_mod_hashes});
  EXPECT_TRUE(!stale_des.has_value());
}

// =============================================================================
// Test 5: Corrupt / Truncated .svdb Resilience, v1 BMI Compat, & Rebinder Fail-Closed
// =============================================================================

void TestCorruptSvdbAndFailClosedRebind() {
  TempDirGuard tmp("corrupt_resilience");

  constexpr std::string_view kSrc = R"(
module m (
  input  logic [3:0] a,
  output logic [3:0] b
);
  assign b = a;
endmodule
)";

  auto sess = ParseSource("m.sv", kSrc);
  EXPECT_TRUE(sess.has_value());
  if (!sess.has_value()) {
    return;
  }

  sv::db::SemaPartitionCasStore store(tmp.path);
  sv::sema::PartitionedElabCache cache;
  cache.SetBackingStore(&store);

  auto des1 = sv::sema::Elaborate(
      sess->unit, {.top_module = "m", .sources = &sess->sm, .partition_cache = &cache});
  EXPECT_TRUE(des1.has_value());
  const auto* entry = cache.Find("m");
  EXPECT_TRUE(entry != nullptr && !entry->partition_key.IsZero());
  if (entry == nullptr) {
    return;
  }
  const sv::Digest256 pkey = entry->partition_key;
  const std::filesystem::path cas_file = store.EntryPath(pkey);
  EXPECT_TRUE(std::filesystem::is_regular_file(cas_file));

  // 1. Truncate the `.svdb` file on disk -> Load MUST return std::nullopt with zero crashes.
  {
    std::ofstream ofs(cas_file, std::ios::binary | std::ios::trunc);
    constexpr std::array<char, 12> kPartial = {'S', 'V', 'D', 'B', 0, 0, 3, 0, 1, 2, 3, 4};
    ofs.write(kPartial.data(), static_cast<std::streamsize>(kPartial.size()));
  }
  EXPECT_TRUE(!store.Load(pkey).has_value());

  // 2. Elaborate with fresh cache -> cleanly misses, recomputes, and HEALS the corrupt file!
  sv::sema::PartitionedElabCache healed_cache;
  healed_cache.SetBackingStore(&store);
  auto des_healed = sv::sema::Elaborate(
      sess->unit, {.top_module = "m", .sources = &sess->sm, .partition_cache = &healed_cache});
  EXPECT_TRUE(des_healed.has_value());
  EXPECT_EQ(des_healed->partition_disk_hits, size_t{0u});
  EXPECT_TRUE(store.Load(pkey).has_value());

  // 3. Flip a payload byte in the serialized buffer -> DeserializeSemaPartitionSvdb rejects
  // cleanly.
  if (auto loaded = store.Load(pkey); loaded.has_value()) {
    auto ser = sv::db::SerializeSemaPartitionSvdb(*loaded);
    EXPECT_TRUE(ser.has_value());
    if (ser.has_value() && ser->size() > 100u) {
      std::vector<uint8_t> bad = *ser;
      bad[bad.size() - 17u] ^= 0xffu;
      EXPECT_TRUE(!sv::db::DeserializeSemaPartitionSvdb(bad).has_value());
      std::vector<uint8_t> trunc(ser->begin(), ser->begin() + 40);
      EXPECT_TRUE(!sv::db::DeserializeSemaPartitionSvdb(trunc).has_value());
    }
  }

  // 4. RebindPartitionAstPointers fails closed on out-of-bounds ordinal and kind mismatch.
  if (entry->persisted != nullptr) {
    auto mat = sv::sema::MaterializePersistedSemaPartition(*entry->persisted);
    EXPECT_TRUE(mat.has_value() && !mat->bodies.empty());
    if (mat.has_value() && !mat->bodies.empty()) {
      // Out-of-bounds ordinal index -> must return false.
      sv::sema::AstOrdinalTable bad_oob = entry->persisted->body_ordinals[0];
      EXPECT_TRUE(!bad_oob.assign_paths.empty());
      if (!bad_oob.assign_paths.empty()) {
        bad_oob.assign_paths[0].steps[0].index = 9999u;
        EXPECT_TRUE(
            !sv::sema::RebindPartitionAstPointers(*mat->bodies[0], sess->unit.modules[0], bad_oob));
      }

      // Kind mismatch (module has a VarDecl instead of ContinuousAssignDecl at index 0) -> false.
      auto wrong_sess = ParseSource(
          "wrong.sv", "module m(input logic [3:0] a, output logic [3:0] b); logic x; endmodule");
      EXPECT_TRUE(wrong_sess.has_value());
      if (wrong_sess.has_value()) {
        EXPECT_TRUE(!sv::sema::RebindPartitionAstPointers(
            *mat->bodies[0], wrong_sess->unit.modules[0], entry->persisted->body_ordinals[0]));
      }
    }
  }

  // 5. Verify `.svdb` v2 `kInterfaceSummary` round-trip AND v1 backward-compatibility decode.
  {
    sv::db::SvdbSnapshot snap;
    snap.interface_summary = sv::syntax::ExtractReducedInterfaceSummary(sess->unit);
    auto buf = sv::db::SerializeSvdb(snap);
    EXPECT_TRUE(buf.has_value());
    if (buf.has_value()) {
      auto dec = sv::db::DeserializeSvdb(*buf);
      EXPECT_TRUE(dec.has_value() && dec->interface_summary.has_value());
      if (dec.has_value() && dec->interface_summary.has_value()) {
        EXPECT_EQ(*dec->interface_summary, *snap.interface_summary);
        EXPECT_EQ(dec->interface_summary->module_interface_hashes.size(), size_t{1u});
      }
    }

    // Craft a valid `.svdb` v3 container carrying a legacy v1 `kInterfaceSummary` section
    // (blob version == 1u without per-module/package maps) and verify clean decode!
    std::vector<uint8_t> v1_bmi;
    auto push_u32 = [](std::vector<uint8_t>& b, uint32_t v) {
      for (uint32_t i = 0; i < 4u; ++i) {
        b.push_back(static_cast<uint8_t>((v >> (i * 8u)) & 0xffu));
      }
    };
    auto push_u64 = [](std::vector<uint8_t>& b, uint64_t v) {
      for (uint32_t i = 0; i < 8u; ++i) {
        b.push_back(static_cast<uint8_t>((v >> (i * 8u)) & 0xffu));
      }
    };
    auto push_str = [&](std::vector<uint8_t>& b, std::string_view s) {
      push_u32(b, static_cast<uint32_t>(s.size()));
      for (const char c : s) {
        b.push_back(static_cast<uint8_t>(c));
      }
    };
    push_u32(v1_bmi, 1u);                     // blob_version == 1
    push_u64(v1_bmi, 0x1122334455667788ULL);  // interface_hash.lo
    push_u64(v1_bmi, 0x99aabbccddeeff00ULL);  // interface_hash.hi
    push_u32(v1_bmi, 0u);                     // defined_packages
    push_u32(v1_bmi, 0u);                     // imported_packages
    push_u32(v1_bmi, 1u);                     // defined_units
    push_str(v1_bmi, "legacy_m");
    push_u32(v1_bmi, 0u);  // referenced_units
    push_u32(v1_bmi, 0u);  // included_files
    v1_bmi.push_back(0u);  // had_errors = false

    std::vector<uint8_t> meta_sec;
    push_str(meta_sec, "svlang-sdk 0.8.0");
    push_u64(meta_sec, 0u);  // source_tree_hash
    push_u64(meta_sec, 0u);  // entity_count
    push_u64(meta_sec, 0u);  // sidecar_count
    push_u64(meta_sec, 0u);  // trace_count

    auto align16 = [](size_t n) -> size_t { return (n + 15u) & ~size_t{15u}; };
    const uint64_t sec_table_off = sv::db::kSvdbHeaderBytes;
    const uint64_t meta_off = align16(sec_table_off + (2u * sv::db::kSvdbSectionEntryBytes));
    const uint64_t bmi_off = align16(meta_off + meta_sec.size());
    const uint64_t total_sz = align16(bmi_off + v1_bmi.size());

    sv::Blake3Hasher ch = sv::Blake3Hasher::WithDomain("sv.svdb.v3.content");
    ch.UpdateU32(static_cast<uint32_t>(sv::db::SectionKind::kMetadata));
    ch.UpdateU64(static_cast<uint64_t>(meta_sec.size()));
    ch.Update(meta_sec);
    ch.UpdateU32(static_cast<uint32_t>(sv::db::SectionKind::kInterfaceSummary));
    ch.UpdateU64(static_cast<uint64_t>(v1_bmi.size()));
    ch.Update(v1_bmi);
    const sv::StableHash128 cdig = ch.Finalize128();

    std::vector<uint8_t> v1_container;
    v1_container.insert(v1_container.end(), sv::db::kSvdbMagic.begin(), sv::db::kSvdbMagic.end());
    push_u32(v1_container, sv::db::kSvdbFormatVersion);
    push_u32(v1_container, sv::db::kSvdbFlagBlake3);
    push_u32(v1_container, 2u);
    push_u32(v1_container, 0u);
    push_u64(v1_container, cdig.lo);
    push_u64(v1_container, total_sz);
    push_u64(v1_container, sec_table_off);
    push_u64(v1_container, 0u);  // header_checksum placeholder
    push_u64(v1_container, cdig.hi);

    const uint64_t hdr_csum = sv::Blake3Hasher::Hash128(v1_container).lo;
    for (size_t i = 0; i < 8u; ++i) {
      v1_container[48u + i] = static_cast<uint8_t>((hdr_csum >> (i * 8u)) & 0xffu);
    }

    // Section directory entries.
    push_u32(v1_container, static_cast<uint32_t>(sv::db::SectionKind::kMetadata));
    push_u32(v1_container, 0u);
    push_u64(v1_container, meta_off);
    push_u64(v1_container, meta_sec.size());
    push_u64(v1_container, sv::Blake3Hasher::Hash128(meta_sec).lo);

    push_u32(v1_container, static_cast<uint32_t>(sv::db::SectionKind::kInterfaceSummary));
    push_u32(v1_container, 0u);
    push_u64(v1_container, bmi_off);
    push_u64(v1_container, v1_bmi.size());
    push_u64(v1_container, sv::Blake3Hasher::Hash128(v1_bmi).lo);

    v1_container.resize(static_cast<size_t>(meta_off), 0u);
    v1_container.insert(v1_container.end(), meta_sec.begin(), meta_sec.end());
    v1_container.resize(static_cast<size_t>(bmi_off), 0u);
    v1_container.insert(v1_container.end(), v1_bmi.begin(), v1_bmi.end());
    v1_container.resize(static_cast<size_t>(total_sz), 0u);

    auto v1_dec = sv::db::DeserializeSvdb(v1_container);
    EXPECT_TRUE(v1_dec.has_value() && v1_dec->interface_summary.has_value());
    if (v1_dec.has_value() && v1_dec->interface_summary.has_value()) {
      EXPECT_EQ(v1_dec->interface_summary->interface_hash.lo, 0x1122334455667788ULL);
      EXPECT_EQ(v1_dec->interface_summary->interface_hash.hi, 0x99aabbccddeeff00ULL);
      EXPECT_EQ(v1_dec->interface_summary->defined_units, std::vector<std::string>{"legacy_m"});
      EXPECT_TRUE(v1_dec->interface_summary->module_interface_hashes.empty());
      EXPECT_TRUE(v1_dec->interface_summary->package_interface_hashes.empty());
    }
  }
}

// =============================================================================
// Test 6: Thin-Elab Hardening (Body Hit, active_binds, CAS Poisoning, Mixed Deps)
// =============================================================================

void TestThinElabHardening() {
  TempDirGuard tmp("thin_elab_hardening");

  // 6A. Thin-Elab body-level hit on local child edit must rebind AST cleanly (no crash),
  //     and must NOT write thin_elab entries into disk CAS or overwrite full-elab entries.
  {
    constexpr std::string_view kChildV0 = R"(
module loc_child (
  input  logic [7:0] a,
  output logic [7:0] y
);
  assign y = a;
endmodule
)";
    constexpr std::string_view kChildV1 = R"(
module loc_child (
  input  logic [7:0] a,
  output logic [7:0] y
);
  assign y = ~a;
endmodule
)";
    constexpr std::string_view kParentSrc = R"(
module loc_top (
  input  logic [7:0] in_v,
  output logic [7:0] out_v
);
  loc_child u_ch (.a(in_v), .y(out_v));
endmodule
)";

    sv::db::SemaPartitionCasStore store(tmp.path / "cas_6a");
    sv::sema::PartitionedElabCache full_cache;
    full_cache.SetBackingStore(&store);

    auto sess_v0 = ParseSource("v0.sv", std::string(kChildV0) + "\n" + std::string(kParentSrc));
    EXPECT_TRUE(sess_v0.has_value());
    if (!sess_v0.has_value()) {
      return;
    }
    auto des_v0 = sv::sema::Elaborate(
        sess_v0->unit,
        {.top_module = "loc_top", .sources = &sess_v0->sm, .partition_cache = &full_cache});
    EXPECT_TRUE(des_v0.has_value());
    const auto* top_entry = full_cache.Find("loc_top");
    EXPECT_TRUE(top_entry != nullptr && !top_entry->partition_key.IsZero());
    if (top_entry == nullptr) {
      return;
    }
    const sv::Digest256 top_key = top_entry->partition_key;

    // Directly test `SemaPartitionCasStore::Store` refuses to overwrite a full-elab entry with a
    // `kSemaPartitionFlagThinElab` entry.
    if (auto full_loaded = store.Load(top_key); full_loaded.has_value()) {
      EXPECT_EQ(full_loaded->flags & sv::sema::kSemaPartitionFlagThinElab, 0u);
      sv::sema::PersistedSemaPartition thin_fake = *full_loaded;
      thin_fake.flags |= sv::sema::kSemaPartitionFlagThinElab;
      thin_fake.subtree_hash.lo ^= 0xdeadbeefULL;
      EXPECT_TRUE(store.Store(top_key, thin_fake).has_value());
      auto after_store = store.Load(top_key);
      EXPECT_TRUE(after_store.has_value());
      if (after_store.has_value()) {
        EXPECT_EQ(after_store->flags & sv::sema::kSemaPartitionFlagThinElab, 0u);
        EXPECT_EQ(after_store->subtree_hash, full_loaded->subtree_hash);
      }
    }

    // Thin-Elab with edited `loc_child`: triggers body-level hit on `loc_top` from disk CAS!
    // Must rebind AST pointers cleanly (no null-deref crash!) and reflect edited child.
    auto sess_v1 = ParseSource("v1.sv", std::string(kChildV1) + "\n" + std::string(kParentSrc));
    EXPECT_TRUE(sess_v1.has_value());
    if (!sess_v1.has_value()) {
      return;
    }
    sv::sema::PartitionedElabCache thin_cache;
    auto thin_v1 = sv::sema::Elaborate(sess_v1->unit, {.top_module = "loc_top",
                                                       .sources = &sess_v1->sm,
                                                       .partition_cache = &thin_cache,
                                                       .backing_store = &store,
                                                       .thin_elab = true});
    EXPECT_TRUE(thin_v1.has_value());
    if (thin_v1.has_value()) {
      EXPECT_EQ(thin_v1->partition_body_hits, size_t{1u});
      EXPECT_EQ(thin_v1->TotalInstances(), size_t{2u});
    }

    // Thin-Elab against an empty disk CAS must write zero `.svdb` files.
    sv::db::SemaPartitionCasStore empty_store(tmp.path / "cas_thin_empty");
    auto thin_empty = sv::sema::Elaborate(sess_v1->unit, {.top_module = "loc_top",
                                                          .sources = &sess_v1->sm,
                                                          .backing_store = &empty_store,
                                                          .thin_elab = true});
    EXPECT_TRUE(thin_empty.has_value());
    EXPECT_TRUE(!empty_store.Contains(top_key));
  }

  // 6B. Thin-Elab + `active_binds`: must reject subtree reuse without AST rebinding and never
  //     dereference null `BindDecl*` in `ApplyBindDirectives`.
  {
    constexpr std::string_view kLeafSrc = R"(
module bind_leaf (
  input  logic a,
  output logic y
);
  assign y = a;
endmodule
)";
    constexpr std::string_view kObsSrc = R"(
module bind_obs (input logic x);
endmodule
)";
    constexpr std::string_view kTopSrc = R"(
module bind_top (
  input  logic a,
  output logic y
);
  bind_leaf u_leaf (.a(a), .y(y));
  bind bind_leaf bind_obs u_obs (.x(a));
endmodule
)";

    sv::db::SemaPartitionCasStore store(tmp.path / "cas_6b");
    auto full_sess =
        ParseSource("full_bind.sv", std::string(kLeafSrc) + "\n" + std::string(kObsSrc) + "\n" +
                                        std::string(kTopSrc));
    EXPECT_TRUE(full_sess.has_value());
    if (!full_sess.has_value()) {
      return;
    }
    const auto leaf_bmi = sv::syntax::ComputeModuleInterfaceHash(full_sess->unit.modules[0]);
    const auto obs_bmi = sv::syntax::ComputeModuleInterfaceHash(full_sess->unit.modules[1]);

    auto full_des = sv::sema::Elaborate(
        full_sess->unit,
        {.top_module = "bind_top", .sources = &full_sess->sm, .backing_store = &store});
    EXPECT_TRUE(full_des.has_value());

    // Thin-Elab with ONLY `bind_top` parsed (`bind_leaf` & `bind_obs` absent, external BMI
    // supplied): subtree has `active_binds`, so thin_elab MUST reject subtree reuse and fail
    // cleanly (no crash).
    auto top_only = ParseSource("top_bind.sv", kTopSrc);
    EXPECT_TRUE(top_only.has_value());
    if (!top_only.has_value()) {
      return;
    }
    std::unordered_map<std::string, sv::StableHash128> ext_hashes = {
        {"bind_leaf", leaf_bmi},
        {"bind_obs", obs_bmi},
    };
    auto thin_bind =
        sv::sema::Elaborate(top_only->unit, {.top_module = "bind_top",
                                             .sources = &top_only->sm,
                                             .backing_store = &store,
                                             .thin_elab = true,
                                             .external_module_bmi_hashes = &ext_hashes});
    EXPECT_TRUE(!thin_bind.has_value());
  }

  // 6C. Thin-Elab mixed local + external children MUST NOT blindly bypass `subtree_hash` when a
  //     local child is edited.
  {
    constexpr std::string_view kExtSrc = R"(
module mix_ext (
  input  logic [7:0] a,
  output logic [7:0] y
);
  assign y = a;
endmodule
)";
    constexpr std::string_view kLocV0 = R"(
module mix_loc (
  input  logic [7:0] a,
  output logic [7:0] y
);
  assign y = a;
endmodule
)";
    constexpr std::string_view kLocV1 = R"(
module mix_loc (
  input  logic [7:0] a,
  output logic [7:0] y
);
  assign y = ~a ^ 8'h33;
endmodule
)";
    constexpr std::string_view kMixTop = R"(
module mix_top (
  input  logic [7:0] a,
  output logic [7:0] y0,
  output logic [7:0] y1
);
  mix_ext u_ext (.a(a), .y(y0));
  mix_loc u_loc (.a(a), .y(y1));
endmodule
)";

    sv::db::SemaPartitionCasStore store(tmp.path / "cas_6c");
    auto full_sess = ParseSource("mix_full.sv", std::string(kExtSrc) + "\n" + std::string(kLocV0) +
                                                    "\n" + std::string(kMixTop));
    EXPECT_TRUE(full_sess.has_value());
    if (!full_sess.has_value()) {
      return;
    }
    const auto ext_bmi = sv::syntax::ComputeModuleInterfaceHash(full_sess->unit.modules[0]);
    auto full_des = sv::sema::Elaborate(
        full_sess->unit,
        {.top_module = "mix_top", .sources = &full_sess->sm, .backing_store = &store});
    EXPECT_TRUE(full_des.has_value());

    // Session 2 (thin_elab): `mix_top` + EDITED `mix_loc` + external `mix_ext` BMI.
    // Must NOT hit stale `mix_top` subtree from disk CAS!
    auto mixed_edited =
        ParseSource("mix_edited.sv", std::string(kLocV1) + "\n" + std::string(kMixTop));
    EXPECT_TRUE(mixed_edited.has_value());
    if (!mixed_edited.has_value()) {
      return;
    }
    std::unordered_map<std::string, sv::StableHash128> ext_hashes = {{"mix_ext", ext_bmi}};
    auto thin_mixed =
        sv::sema::Elaborate(mixed_edited->unit, {.top_module = "mix_top",
                                                 .sources = &mixed_edited->sm,
                                                 .backing_store = &store,
                                                 .thin_elab = true,
                                                 .external_module_bmi_hashes = &ext_hashes});
    EXPECT_TRUE(!thin_mixed.has_value());
  }
}

// =============================================================================
// Test 7: Descendant `defparam` Must Not Be Elided on Subtree Cache Hit
// =============================================================================

void TestDescendantDefparamNotElided() {
  TempDirGuard tmp("desc_defparam");

  auto make_src = [](std::string_view branch_b_extra) -> std::string {
    std::string s = R"(
module other #(parameter int P = 8) (
  output logic [P-1:0] q
);
  assign q = '0;
endmodule

module mid;
  defparam top.u_b.u_other.P = 16;
endmodule

module branch_a;
  mid u_mid();
endmodule

module branch_b (
  output logic [15:0] out_q
);
  other u_other (.q(out_q));
)";
    s += std::string(branch_b_extra);
    s += R"(
endmodule

module top (
  output logic [15:0] y
);
  branch_a u_a();
  branch_b u_b(.out_q(y));
endmodule
)";
    return s;
  };

  sv::db::SemaPartitionCasStore store(tmp.path);
  sv::sema::PartitionedElabCache cache;
  cache.SetBackingStore(&store);

  // Run 1: baseline elaboration.
  auto sess1 = ParseSource("dp1.sv", make_src("  logic dummy0;\n"));
  EXPECT_TRUE(sess1.has_value());
  if (!sess1.has_value()) {
    return;
  }
  auto des1 = sv::sema::Elaborate(
      sess1->unit, {.top_module = "top", .sources = &sess1->sm, .partition_cache = &cache});
  EXPECT_TRUE(des1.has_value());
  if (!des1.has_value()) {
    return;
  }
  const auto* ub1 = FindChild(des1->roots[0], "u_b");
  EXPECT_TRUE(ub1 != nullptr);
  if (ub1 != nullptr) {
    const auto* uo1 = FindChild(*ub1, "u_other");
    EXPECT_TRUE(uo1 != nullptr);
    if (uo1 != nullptr) {
      const auto* q1 = FindSignal(*uo1, "q");
      EXPECT_TRUE(q1 != nullptr && q1->type.width == 16u);
    }
  }

  // Run 2: edit `branch_b` while `branch_a -> mid` is UNCHANGED.
  // `branch_a` MUST NOT serve a subtree cache hit that skips `mid`'s `defparam`!
  auto sess2 = ParseSource("dp2.sv", make_src("  logic dummy1;\n  logic dummy2;\n"));
  EXPECT_TRUE(sess2.has_value());
  if (!sess2.has_value()) {
    return;
  }
  auto des2 = sv::sema::Elaborate(
      sess2->unit, {.top_module = "top", .sources = &sess2->sm, .partition_cache = &cache});
  EXPECT_TRUE(des2.has_value());
  if (!des2.has_value()) {
    return;
  }
  const auto* ub2 = FindChild(des2->roots[0], "u_b");
  EXPECT_TRUE(ub2 != nullptr);
  if (ub2 != nullptr) {
    const auto* uo2 = FindChild(*ub2, "u_other");
    EXPECT_TRUE(uo2 != nullptr);
    if (uo2 != nullptr) {
      const auto* q2 = FindSignal(*uo2, "q");
      EXPECT_TRUE(q2 != nullptr);
      if (q2 != nullptr) {
        EXPECT_EQ(q2->type.width, 16u);
      }
    }
  }
}

// =============================================================================
// Test 8: IEEE 1800-2023 §6.22.1 TypeGUID Edge Cases
// =============================================================================

void TestTypeGuidIeee6221Compliance() {
  constexpr std::string_view kSrc = R"(
package pkg_a;
  typedef struct packed { logic [7:0] hi; logic [7:0] lo; } pkt_t;
  class Cfg;
    typedef logic [7:0] u8_t;
  endclass
endpackage

package pkg_b;
  typedef struct packed { logic [7:0] hi; logic [7:0] lo; } pkt_t;
endpackage

module top;
  int                v_int;
  bit signed [31:0]  v_bit32s;
  integer            v_integer;
  logic signed [31:0] v_logic32s;
  byte               v_byte;
  bit signed [7:0]   v_bit8s;
  shortint           v_shortint;
  bit signed [15:0]  v_bit16s;
  longint            v_longint;
  bit signed [63:0]  v_bit64s;
  time               v_time;
  logic [63:0]       v_logic64;

  typedef logic [7:0] mem_t [0:3];
  mem_t              a_mem;
  logic [7:0]        b_mem [0:3];
  logic [7:0]        scalar_byte;

  typedef pkg_a::pkt_t pkt_arr_t [0:3];
  pkt_arr_t          pa_arr;
  pkg_a::pkt_t       pb_arr [0:3];
  pkg_b::pkt_t       pc_arr [0:3];

  pkg_a::pkt_t [1:0] pa_packed2;
  pkg_b::pkt_t [1:0] pb_packed2;

  typedef type(b_mem)       type_of_b_mem_t;
  typedef type(scalar_byte) type_of_scalar_t;
  type_of_b_mem_t           c_mem;

  pkg_a::Cfg::u8_t        cls_u8;
  pkg_a::Cfg::u8_t signed cls_s8;
endmodule
)";

  auto sess = ParseSource("ieee_6221.sv", kSrc);
  EXPECT_TRUE(sess.has_value());
  if (!sess.has_value()) {
    return;
  }
  auto des = sv::sema::Elaborate(sess->unit, {.top_module = "top"});
  EXPECT_TRUE(des.has_value());
  if (!des.has_value()) {
    return;
  }
  const auto& top = des->roots[0];

  auto check_same_type = [&](std::string_view n1, std::string_view n2) {
    const auto* s1 = FindSignal(top, n1);
    const auto* s2 = FindSignal(top, n2);
    EXPECT_TRUE(s1 != nullptr && s2 != nullptr);
    if (s1 != nullptr && s2 != nullptr) {
      EXPECT_EQ(s1->type.type_guid, s2->type.type_guid);
      EXPECT_EQ(sv::sema::ComputeStructuralTypeGUID(s1->type),
                sv::sema::ComputeStructuralTypeGUID(s2->type));
    }
  };

  // Predefined integral types match their explicit simple bit vectors (IEEE §6.22.1(c)).
  check_same_type("v_int", "v_bit32s");
  check_same_type("v_integer", "v_logic32s");
  check_same_type("v_byte", "v_bit8s");
  check_same_type("v_shortint", "v_bit16s");
  check_same_type("v_longint", "v_bit64s");
  check_same_type("v_time", "v_logic64");

  // Unpacked-array typedef `mem_t a` == `logic [7:0] b [0:3]`.
  const auto* a_mem = FindSignal(top, "a_mem");
  const auto* b_mem = FindSignal(top, "b_mem");
  const auto* c_mem = FindSignal(top, "c_mem");
  EXPECT_TRUE(a_mem != nullptr && b_mem != nullptr && c_mem != nullptr);
  if (a_mem != nullptr && b_mem != nullptr && c_mem != nullptr) {
    EXPECT_EQ(a_mem->type.type_guid, b_mem->type.type_guid);
    EXPECT_EQ(sv::sema::ComputeSignalTypeGUID(*a_mem), sv::sema::ComputeSignalTypeGUID(*b_mem));
    EXPECT_EQ(c_mem->type.type_guid, b_mem->type.type_guid);
    EXPECT_EQ(sv::sema::ComputeSignalTypeGUID(*c_mem), sv::sema::ComputeSignalTypeGUID(*b_mem));
  }

  // Nominal unpacked-array typedef preserves nominal identity.
  const auto* pa_arr = FindSignal(top, "pa_arr");
  const auto* pb_arr = FindSignal(top, "pb_arr");
  const auto* pc_arr = FindSignal(top, "pc_arr");
  EXPECT_TRUE(pa_arr != nullptr && pb_arr != nullptr && pc_arr != nullptr);
  if (pa_arr != nullptr && pb_arr != nullptr && pc_arr != nullptr) {
    EXPECT_EQ(pa_arr->type.type_guid, pb_arr->type.type_guid);
    EXPECT_EQ(sv::sema::ComputeSignalTypeGUID(*pa_arr), sv::sema::ComputeSignalTypeGUID(*pb_arr));
    EXPECT_TRUE(pa_arr->type.type_guid != pc_arr->type.type_guid);
  }

  // `type(b_mem)` != scalar `logic [7:0]`, and `type(b_mem)` == `mem_t`.
  const auto& tds = top.Typedefs();
  const auto it_mem = tds.find("mem_t");
  const auto it_tb = tds.find("type_of_b_mem_t");
  const auto it_ts = tds.find("type_of_scalar_t");
  EXPECT_TRUE(it_mem != tds.end() && it_tb != tds.end() && it_ts != tds.end());
  if (it_mem != tds.end() && it_tb != tds.end() && it_ts != tds.end()) {
    EXPECT_TRUE(it_tb->second.type_guid != it_ts->second.type_guid);
    EXPECT_EQ(it_tb->second.type_guid, it_mem->second.type_guid);
  }

  // Packed array of nominal struct preserves nominal identity:
  // `pkg_a::pkt_t [1:0]` != `pkg_b::pkt_t [1:0]`, while structural GUIDs match!
  const auto* pa2 = FindSignal(top, "pa_packed2");
  const auto* pb2 = FindSignal(top, "pb_packed2");
  EXPECT_TRUE(pa2 != nullptr && pb2 != nullptr);
  if (pa2 != nullptr && pb2 != nullptr) {
    EXPECT_TRUE(pa2->type.type_guid != pb2->type.type_guid);
    EXPECT_EQ(sv::sema::ComputeStructuralTypeGUID(pa2->type),
              sv::sema::ComputeStructuralTypeGUID(pb2->type));
  }

  // Class-scoped typedef with explicit `signed` recomputes `type_guid`.
  const auto* cls_u8 = FindSignal(top, "cls_u8");
  const auto* cls_s8 = FindSignal(top, "cls_s8");
  EXPECT_TRUE(cls_u8 != nullptr && cls_s8 != nullptr);
  if (cls_u8 != nullptr && cls_s8 != nullptr) {
    EXPECT_TRUE(cls_u8->type.type_guid != cls_s8->type.type_guid);
  }
}

// =============================================================================
// Test 9: Module Interface Hash (Constant Function Body & Non-ANSI Port Order)
// =============================================================================

void TestModuleInterfaceHashSoundness() {
  // 9A. Module constant function body edit invalidates `ComputeModuleInterfaceHash`.
  {
    constexpr std::string_view kFnV0 = R"(
module m_fn #(parameter int N = 4) (
  input  logic [calc_w(N)-1:0] d_i,
  output logic [calc_w(N)-1:0] q_o
);
  function automatic int calc_w(input int x);
    return x * 2;
  endfunction
  assign q_o = d_i;
endmodule
)";
    constexpr std::string_view kFnV1 = R"(
module m_fn #(parameter int N = 4) (
  input  logic [calc_w(N)-1:0] d_i,
  output logic [calc_w(N)-1:0] q_o
);
  function automatic int calc_w(input int x);
    return x * 4;
  endfunction
  assign q_o = d_i;
endmodule
)";
    auto s0 = ParseSource("fn0.sv", kFnV0);
    auto s1 = ParseSource("fn1.sv", kFnV1);
    EXPECT_TRUE(s0.has_value() && s1.has_value());
    if (s0.has_value() && s1.has_value()) {
      EXPECT_TRUE(sv::syntax::ComputeModuleInterfaceHash(s0->unit.modules[0]) !=
                  sv::syntax::ComputeModuleInterfaceHash(s1->unit.modules[0]));
    }
  }

  // 9B. Non-ANSI port / `localparam` reorder invalidates `ComputeModuleInterfaceHash`.
  {
    constexpr std::string_view kNonAnsiV0 = R"(
module m_na (d, q);
  localparam int W = 8;
  input  [W-1:0] d;
  output [W-1:0] q;
  assign q = d;
endmodule
)";
    constexpr std::string_view kNonAnsiV1 = R"(
module m_na (d, q);
  input  [W-1:0] d;
  localparam int W = 8;
  output [W-1:0] q;
  assign q = d;
endmodule
)";
    auto s0 = ParseSource("na0.sv", kNonAnsiV0);
    auto s1 = ParseSource("na1.sv", kNonAnsiV1);
    EXPECT_TRUE(s0.has_value() && s1.has_value());
    if (s0.has_value() && s1.has_value()) {
      EXPECT_TRUE(sv::syntax::ComputeModuleInterfaceHash(s0->unit.modules[0]) !=
                  sv::syntax::ComputeModuleInterfaceHash(s1->unit.modules[0]));
    }
  }
}

// =============================================================================
// Test 10: Binary Codec & Materialization Hardening
// =============================================================================

void TestCodecAndMaterializationHardening() {
  TempDirGuard tmp("codec_hardening");

  // 10A. Reject duplicate and empty keys in v2 `.svbmi` `module_interface_hashes` and
  //      `package_interface_hashes`.
  {
    auto roundtrip_bmi = [](const sv::syntax::ReducedInterfaceSummary& bmi) {
      sv::db::SvdbSnapshot snap;
      snap.interface_summary = bmi;
      auto ser = sv::db::SerializeSvdb(snap);
      EXPECT_TRUE(ser.has_value());
      if (!ser.has_value()) {
        return false;
      }
      return sv::db::DeserializeSvdb(*ser).has_value();
    };

    sv::syntax::ReducedInterfaceSummary dup_mod;
    dup_mod.module_interface_hashes = {{"m", {.lo = 1u, .hi = 2u}}, {"m", {.lo = 3u, .hi = 4u}}};
    EXPECT_TRUE(!roundtrip_bmi(dup_mod));

    sv::syntax::ReducedInterfaceSummary empty_mod;
    empty_mod.module_interface_hashes = {{"", {.lo = 1u, .hi = 2u}}};
    EXPECT_TRUE(!roundtrip_bmi(empty_mod));

    sv::syntax::ReducedInterfaceSummary dup_pkg;
    dup_pkg.package_interface_hashes = {{"p", {.lo = 1u, .hi = 2u}}, {"p", {.lo = 3u, .hi = 4u}}};
    EXPECT_TRUE(!roundtrip_bmi(dup_pkg));

    sv::syntax::ReducedInterfaceSummary empty_pkg;
    empty_pkg.package_interface_hashes = {{"", {.lo = 1u, .hi = 2u}}};
    EXPECT_TRUE(!roundtrip_bmi(empty_pkg));
  }

  // 10B. Reject unknown reserved bits in `PersistedSemaPartition::flags`.
  {
    sv::sema::PersistedSemaPartition bad_flags;
    bad_flags.flags = sv::sema::kSemaPartitionFlagHasSubtree | (1u << 31u);
    bad_flags.module_name = "m";
    bad_flags.full_path = "m";
    auto ser = sv::db::SerializeSemaPartitionSvdb(bad_flags);
    EXPECT_TRUE(ser.has_value());
    if (ser.has_value()) {
      EXPECT_TRUE(!sv::db::DeserializeSemaPartitionSvdb(*ser).has_value());
    }
  }

  // 10C. Reject deep linear `PersistedInstanceNode` chain (> kMaxSemaPartitionDepth) without
  //      stack overflow.
  {
    constexpr uint32_t kChainLen = sv::sema::kMaxSemaPartitionDepth + 10u;
    sv::sema::PersistedSemaPartition deep;
    deep.flags = sv::sema::kSemaPartitionFlagHasSubtree;
    deep.module_name = "m";
    deep.full_path = "m";
    deep.strings = {"m", "work"};
    deep.instance_nodes.resize(kChainLen);
    for (uint32_t i = 0; i < kChainLen; ++i) {
      auto& n = deep.instance_nodes[i];
      n.inst_name_id = 0u;
      n.full_path_id = 0u;
      n.module_name_id = 0u;
      n.library_name_id = 1u;
      n.body_idx = sv::sema::kInvalidPartitionIndex;
      if (i + 1u < kChainLen) {
        n.child_node_indices = {i + 1u};
      }
    }
    EXPECT_TRUE(!sv::sema::MaterializePersistedSemaPartition(deep).has_value());
  }

  // 10D. Reject empty `body.module_name` in `RebindPartitionAstPointers`, reject non-bind child
  //      with `parent_child_spec_idx == kInvalidPartitionIndex` in `RebindSubtreeAstPointers`,
  //      reject unindexable `init_expr` in `ExtractPersistedSemaPartition`, and reject mismatched
  //      filename hex in `LoadPartitionedElabCache`.
  {
    auto sess = ParseSource("h.sv", R"(
module sub (input logic a); endmodule
module top (input logic a);
  sub u_sub (.a(a));
endmodule
)");
    EXPECT_TRUE(sess.has_value());
    if (!sess.has_value()) {
      return;
    }
    auto des = sv::sema::Elaborate(sess->unit, {.top_module = "top", .sources = &sess->sm});
    EXPECT_TRUE(des.has_value());
    if (!des.has_value()) {
      return;
    }

    const auto& top_inst = des->roots[0];
    sv::Digest256 key = sv::Blake3Hasher::Hash256("test_key_10d");
    auto part_res = sv::sema::ExtractPersistedSemaPartition(
        top_inst.Body(), &top_inst, key, {.lo = 1u, .hi = 2u}, {.lo = 3u, .hi = 4u},
        {.lo = 5u, .hi = 6u}, {.lo = 7u, .hi = 8u}, "top");
    EXPECT_TRUE(part_res.has_value());
    if (!part_res.has_value()) {
      return;
    }

    // Empty `body.module_name` must fail closed in `RebindPartitionAstPointers`.
    {
      auto mat = sv::sema::MaterializePersistedSemaPartition(*part_res);
      EXPECT_TRUE(mat.has_value() && !mat->bodies.empty());
      if (mat.has_value() && !mat->bodies.empty()) {
        mat->bodies[0]->module_name.clear();
        EXPECT_TRUE(!sv::sema::RebindPartitionAstPointers(*mat->bodies[0], sess->unit.modules[1],
                                                          part_res->body_ordinals[0]));
      }
    }

    // Non-bind child with `parent_child_spec_idx == kInvalidPartitionIndex` must fail closed.
    {
      sv::sema::PersistedSemaPartition bad_child_spec = *part_res;
      EXPECT_TRUE(bad_child_spec.instance_nodes.size() >= 2u);
      if (bad_child_spec.instance_nodes.size() >= 2u) {
        bad_child_spec.instance_nodes[1].is_bind = false;
        bad_child_spec.instance_nodes[1].parent_child_spec_idx = sv::sema::kInvalidPartitionIndex;
        auto mat = sv::sema::MaterializePersistedSemaPartition(bad_child_spec);
        EXPECT_TRUE(mat.has_value());
        if (mat.has_value()) {
          std::unordered_map<std::string, const sv::syntax::ModuleDecl*> mods = {
              {"sub", &sess->unit.modules[0]},
              {"top", &sess->unit.modules[1]},
          };
          std::unordered_map<std::string, const sv::syntax::ModuleDecl*> mods_by_lib;
          EXPECT_TRUE(!sv::sema::RebindSubtreeAstPointers(
              *mat, bad_child_spec, sess->unit.modules[1], nullptr, mods, mods_by_lib));
        }
      }
    }

    // Unindexable non-null `init_expr` must fail closed in `ExtractPersistedSemaPartition`.
    {
      sv::sema::CanonicalInstanceBody bad_body = top_inst.Body();
      sv::syntax::Expr foreign_expr;
      bad_body.ports[0].init_expr = &foreign_expr;
      auto fail_ext = sv::sema::ExtractPersistedSemaPartition(
          bad_body, nullptr, key, {.lo = 1u, .hi = 2u}, {.lo = 3u, .hi = 4u}, {.lo = 5u, .hi = 6u},
          {.lo = 7u, .hi = 8u}, "top");
      EXPECT_TRUE(!fail_ext.has_value());
    }

    // Filename stem hex mismatch must be skipped by `LoadPartitionedElabCache`.
    {
      const std::filesystem::path bad_cas = tmp.path / "bad_hex_cas";
      const std::filesystem::path bad_dir = bad_cas / "sema" / "00";
      std::error_code ec;
      std::filesystem::create_directories(bad_dir, ec);
      auto ser = sv::db::SerializeSemaPartitionSvdb(*part_res);
      EXPECT_TRUE(ser.has_value());
      if (ser.has_value()) {
        std::ofstream ofs(
            bad_dir / "0000000000000000000000000000000000000000000000000000000000000000.svdb",
            std::ios::binary);
        ofs.write(reinterpret_cast<const char*>(ser->data()),
                  static_cast<std::streamsize>(ser->size()));
      }
      sv::sema::PartitionedElabCache load_cache;
      auto loaded_cnt = sv::db::LoadPartitionedElabCache(load_cache, bad_cas);
      EXPECT_TRUE(loaded_cnt.has_value());
      if (loaded_cnt.has_value()) {
        EXPECT_EQ(*loaded_cnt, size_t{0u});
      }
    }
  }
}

void TestThinElabDiskHitDoesNotPoisonSharedMemoryCache() {
  TempDirGuard tmp("thin_elab_no_mem_poison");
  constexpr std::string_view kSrc = R"(
module sub_p (
  input  logic [7:0] a,
  output logic [7:0] y
);
  assign y = a ^ 8'h5a;
endmodule

module top_p (
  input  logic [7:0] in_v,
  output logic [7:0] out_v
);
  sub_p u_sub (.a(in_v), .y(out_v));
endmodule
)";

  sv::db::SemaPartitionCasStore sema_cas(tmp.path / "sema_cas");

  // 1. Seed full-elab disk CAS.
  {
    auto sess = ParseSource("p.sv", kSrc);
    EXPECT_TRUE(sess.has_value());
    if (!sess.has_value()) {
      return;
    }
    sv::sema::PartitionedElabCache seed_cache;
    seed_cache.SetBackingStore(&sema_cas);
    sv::sema::ElaborateOptions opts;
    opts.top_module = "top_p";
    opts.sources = &sess->sm;
    opts.partition_cache = &seed_cache;
    auto elab = sv::sema::Elaborate(sess->unit, opts);
    EXPECT_TRUE(elab.has_value());
  }

  // 2. Shared memory cache: run `thin_elab = true` via `shared_ptr<const CompilationUnit>`
  //    (which sets non-null `opts.ast_owner` automatically), hitting disk CAS.
  sv::sema::PartitionedElabCache shared_cache;
  shared_cache.SetBackingStore(&sema_cas);
  {
    auto sess = ParseSource("p.sv", kSrc);
    EXPECT_TRUE(sess.has_value());
    if (!sess.has_value()) {
      return;
    }
    auto cu_owner = std::make_shared<sv::syntax::CompilationUnit>(std::move(sess->unit));
    sv::sema::ElaborateOptions thin_opts;
    thin_opts.top_module = "top_p";
    thin_opts.sources = &sess->sm;
    thin_opts.partition_cache = &shared_cache;
    thin_opts.thin_elab = true;
    auto thin_res = sv::sema::Elaborate(cu_owner, thin_opts);
    EXPECT_TRUE(thin_res.has_value());
    if (thin_res.has_value()) {
      EXPECT_EQ(thin_res->partition_disk_hits, size_t{1u});
    }
  }

  // 3. Subsequent full-elab (`thin_elab = false`) on the SAME `shared_cache` must get a fully
  //    AST-bound subtree (`decl != nullptr`) that lowers cleanly to RTL netlist!
  {
    auto sess = ParseSource("p.sv", kSrc);
    EXPECT_TRUE(sess.has_value());
    if (!sess.has_value()) {
      return;
    }
    sv::sema::ElaborateOptions full_opts;
    full_opts.top_module = "top_p";
    full_opts.sources = &sess->sm;
    full_opts.partition_cache = &shared_cache;
    full_opts.thin_elab = false;
    auto full_res = sv::sema::Elaborate(sess->unit, full_opts);
    EXPECT_TRUE(full_res.has_value());
    if (!full_res.has_value()) {
      return;
    }
    EXPECT_TRUE(!full_res->roots.empty());
    if (full_res->roots.empty()) {
      return;
    }
    EXPECT_TRUE(full_res->roots[0].decl != nullptr);
    EXPECT_TRUE(full_res->roots[0].Body().decl != nullptr);
    EXPECT_TRUE(!full_res->roots[0].children.empty());
    if (!full_res->roots[0].children.empty()) {
      EXPECT_TRUE(full_res->roots[0].children[0].decl != nullptr);
      EXPECT_TRUE(!full_res->roots[0].children[0].Assigns().empty());
    }
    auto nl = sv::ir_rtl::LowerToNetlist(*full_res);
    EXPECT_TRUE(nl.has_value());
  }

  // 4. Parent miss + child `thin_elab` disk hit must NOT store a hybrid poisoned subtree
  //    (root `decl != nullptr`, child `decl == nullptr`) into `shared_cache`.
  constexpr std::string_view kEditedTopSrc = R"(
module sub_p (
  input  logic [7:0] a,
  output logic [7:0] y
);
  assign y = a ^ 8'h5a;
endmodule

module top_p (
  input  logic [7:0] in_v,
  output logic [7:0] out_v
);
  logic [7:0] mid_v;
  sub_p u_sub (.a(in_v), .y(mid_v));
  assign out_v = ~mid_v;
endmodule
)";
  {
    auto sess = ParseSource("p_edit.sv", kEditedTopSrc);
    EXPECT_TRUE(sess.has_value());
    if (!sess.has_value()) {
      return;
    }
    auto cu_owner = std::make_shared<sv::syntax::CompilationUnit>(std::move(sess->unit));
    sv::sema::ElaborateOptions thin_opts;
    thin_opts.top_module = "top_p";
    thin_opts.sources = &sess->sm;
    thin_opts.partition_cache = &shared_cache;
    thin_opts.thin_elab = true;
    auto thin_edit = sv::sema::Elaborate(cu_owner, thin_opts);
    EXPECT_TRUE(thin_edit.has_value());
  }
  {
    auto sess = ParseSource("p_edit.sv", kEditedTopSrc);
    EXPECT_TRUE(sess.has_value());
    if (!sess.has_value()) {
      return;
    }
    sv::sema::ElaborateOptions full_opts;
    full_opts.top_module = "top_p";
    full_opts.sources = &sess->sm;
    full_opts.partition_cache = &shared_cache;
    full_opts.thin_elab = false;
    auto full_edit = sv::sema::Elaborate(sess->unit, full_opts);
    EXPECT_TRUE(full_edit.has_value());
    if (!full_edit.has_value() || full_edit->roots.empty() ||
        full_edit->roots[0].children.empty()) {
      return;
    }
    EXPECT_TRUE(full_edit->roots[0].decl != nullptr);
    EXPECT_TRUE(full_edit->roots[0].children[0].decl != nullptr);
    EXPECT_TRUE(full_edit->roots[0].children[0].Body().decl != nullptr);
    EXPECT_TRUE(!full_edit->roots[0].children[0].Assigns().empty());
    auto nl = sv::ir_rtl::LowerToNetlist(*full_edit);
    EXPECT_TRUE(nl.has_value());
    if (nl.has_value()) {
      EXPECT_TRUE(!sv::ir_rtl::DumpNetlist(*nl).empty());
    }
  }
}

}  // namespace

int main() {
  TestTypeGuidAndClassGuid();
  TestCrossProcessSemaCasAndRtlLowering();
  TestSvbmiEarlyCutoffOracle();
  TestThinElabWithExternalBmiHashes();
  TestCorruptSvdbAndFailClosedRebind();
  TestThinElabHardening();
  TestDescendantDefparamNotElided();
  TestTypeGuidIeee6221Compliance();
  TestModuleInterfaceHashSoundness();
  TestCodecAndMaterializationHardening();
  TestThinElabDiskHitDoesNotPoisonSharedMemoryCache();

  if (g_failures > 0) {
    std::fprintf(stderr, "sema_partition_persist_test: %d failure(s)\n", g_failures);
    return 1;
  }
  std::printf("sema_partition_persist_test: ALL PASSED\n");
  return 0;
}
