/// @file
/// @brief Targeted regression tests for Layer-0 JSON/range-span utilities and hardening bug fixes.

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "sv/base/json.hpp"
#include "sv/base/logic4.hpp"
#include "sv/base/range_span.hpp"
#include "sv/ir_rtl/lower.hpp"
#include "sv/kdb/kdb.hpp"
#include "sv/lint/linter.hpp"
#include "sv/lsp/server.hpp"
#include "sv/query/filelist.hpp"
#include "sv/query/host.hpp"
#include "sv/sema/design_index.hpp"
#include "sv/sema/elab.hpp"
#include "sv/sema/type_resolver.hpp"
#include "sv/spine/design_graph.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/preprocessor.hpp"
#include "sv/syntax/protect.hpp"
#include "sv/syntax/source.hpp"
#include "svsdk/c_api.h"

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
  if (!cond) {
    std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
    ++g_failures;
  }
}

#define EXPECT_TRUE(x) Check(static_cast<bool>(x), #x, __LINE__)

void TestSharedJson() {
  using sv::base::EscapeJson;
  using sv::base::JsonValue;
  using sv::base::ParseJson;

  // RFC 8259 control-char escaping for all bytes < 0x20.
  std::string raw_ctrl;
  raw_ctrl.push_back('\x00');
  raw_ctrl.push_back('\x01');
  raw_ctrl.push_back('\b');
  raw_ctrl.push_back('\f');
  raw_ctrl.push_back('\n');
  raw_ctrl.push_back('\r');
  raw_ctrl.push_back('\t');
  raw_ctrl.push_back('\x1f');
  raw_ctrl.push_back('"');
  raw_ctrl.push_back('\\');
  const std::string escaped = EscapeJson(raw_ctrl);
  EXPECT_TRUE(escaped == R"("\u0000\u0001\b\f\n\r\t\u001f\"\\")");

  // Round-trip parse of escaped control characters + UTF-16 surrogate pair.
  auto parsed_str = ParseJson(escaped);
  EXPECT_TRUE(parsed_str.has_value());
  if (parsed_str.has_value()) {
    EXPECT_TRUE(parsed_str->IsString());
    EXPECT_TRUE(parsed_str->str_val == raw_ctrl);
  }

  auto parsed_obj = ParseJson(
      R"({"s":"hello\u0020world","n":-42,"u":99,"d":3.5,"b":true,"a":["x","y"],"nullv":null})");
  EXPECT_TRUE(parsed_obj.has_value());
  if (parsed_obj.has_value()) {
    EXPECT_TRUE(parsed_obj->GetString("s") == std::string_view("hello world"));
    EXPECT_TRUE(parsed_obj->GetInt("n") == -42);
    EXPECT_TRUE(parsed_obj->GetUint("u") == 99u);
    EXPECT_TRUE(parsed_obj->GetBool("b") == true);
    auto arr = parsed_obj->GetStringArray("a");
    EXPECT_TRUE(arr.has_value() && arr->size() == 2u && (*arr)[0] == "x" && (*arr)[1] == "y");
    EXPECT_TRUE(parsed_obj->Find("nullv") != nullptr && parsed_obj->Find("nullv")->IsNull());
  }

  // Recursion depth limit protection (exact boundary, no off-by-one or wrap).
  std::string deep(128u, '[');
  deep.append(128u, ']');
  EXPECT_TRUE(!ParseJson(deep, 32u).has_value());
  EXPECT_TRUE(ParseJson("[]", 1u).has_value());
  EXPECT_TRUE(!ParseJson("[[]]", 1u).has_value());
  EXPECT_TRUE(!ParseJson("{}", 0u).has_value());

  // Lone UTF-16 surrogates must be rejected rather than emitting ill-formed UTF-8.
  EXPECT_TRUE(!ParseJson(R"("\uD800")").has_value());
  EXPECT_TRUE(!ParseJson(R"("\uD800a")").has_value());
  EXPECT_TRUE(!ParseJson(R"("\uDC00")").has_value());
  EXPECT_TRUE(!ParseJson(R"("\uD800\u0041")").has_value());
  EXPECT_TRUE(ParseJson(R"("\uD83D\uDE00")").has_value());

  // Unescaped control character and trailing garbage must be rejected.
  std::string bad_ctrl = "\"a";
  bad_ctrl.push_back('\x07');
  bad_ctrl.push_back('"');
  EXPECT_TRUE(!ParseJson(bad_ctrl).has_value());
  EXPECT_TRUE(!ParseJson(R"({"a":1} trailing)").has_value());
}

void TestCheckedRangeSpan() {
  using sv::base::CheckedRangeSpan;
  using sv::base::ClampedRangeSpan;

  EXPECT_TRUE(CheckedRangeSpan(7, 0) == 8u);
  EXPECT_TRUE(CheckedRangeSpan(0, 7) == 8u);
  EXPECT_TRUE(CheckedRangeSpan(-4, 3) == 8u);
  EXPECT_TRUE(CheckedRangeSpan(3, -4) == 8u);
  EXPECT_TRUE(CheckedRangeSpan(0, 0) == 1u);

  // Extreme int64 bounds must not trigger UB and must return nullopt / clamp.
  const int64_t imin = std::numeric_limits<int64_t>::min();
  const int64_t imax = std::numeric_limits<int64_t>::max();
  EXPECT_TRUE(!CheckedRangeSpan(imax, imin).has_value());
  EXPECT_TRUE(!CheckedRangeSpan(imin, imax).has_value());
  EXPECT_TRUE(!CheckedRangeSpan(0, imin).has_value());
  EXPECT_TRUE(CheckedRangeSpan(imin, imin) == 1u);
  EXPECT_TRUE(CheckedRangeSpan(imax, imax) == 1u);
  EXPECT_TRUE(ClampedRangeSpan(imax, imin, 1024u) == 1024u);
}

void TestLogic4ParseSvLiteralHardening() {
  using sv::Logic4;

  // Reject huge width that would otherwise OOM.
  EXPECT_TRUE(!Logic4::ParseSvLiteral("4294967295'b0").has_value());
  EXPECT_TRUE(!Logic4::ParseSvLiteral("2000000'b0").has_value());

  // Validate ALL digits even beyond explicit width.
  EXPECT_TRUE(!Logic4::ParseSvLiteral("4'hG0").has_value());
  EXPECT_TRUE(!Logic4::ParseSvLiteral("4'b2000").has_value());
  EXPECT_TRUE(!Logic4::ParseSvLiteral("4'o90").has_value());
  EXPECT_TRUE(Logic4::ParseSvLiteral("4'hF0").has_value());

  // Properly size >32-bit unsized based & plain decimal literals.
  auto hex64 = Logic4::ParseSvLiteral("'h1_0000_0000");
  EXPECT_TRUE(hex64.has_value());
  if (hex64.has_value()) {
    EXPECT_TRUE(hex64->Width() >= 33u);
    EXPECT_TRUE(hex64->ToU64() == 0x100000000ULL);
  }

  auto bin40 = Logic4::ParseSvLiteral("'b1000000000000000000000000000000000000000");
  EXPECT_TRUE(bin40.has_value());
  if (bin40.has_value()) {
    EXPECT_TRUE(bin40->Width() == 40u);
    EXPECT_TRUE(bin40->ToU64() == (1ULL << 39u));
  }

  auto dec_big = Logic4::ParseSvLiteral("'d5000000000");
  EXPECT_TRUE(dec_big.has_value());
  if (dec_big.has_value()) {
    EXPECT_TRUE(dec_big->Width() >= 33u);
    EXPECT_TRUE(dec_big->ToU64() == 5000000000ULL);
  }

  auto plain_big = Logic4::ParseSvLiteral("5000000000");
  EXPECT_TRUE(plain_big.has_value());
  if (plain_big.has_value()) {
    EXPECT_TRUE(plain_big->Width() == 64u);
    EXPECT_TRUE(plain_big->ToU64() == 5000000000ULL);
  }
}

void TestLinterNullArgAndStmtWalk() {
  // Omitted named argument `sem.get(.n())` must not segfault.
  const std::string omitted_arg_sv = R"sv(
module m;
  semaphore sem;
  initial begin
    sem.get(.n());
  end
endmodule
)sv";
  const sv::lint::LintResult r1 = sv::lint::LintBuffer("omitted.sv", omitted_arg_sv);
  (void)r1;
  EXPECT_TRUE(true);

  // ForeachStmt, DelayStmt, CycleDelayStmt, ImmediateAssertStmt must be walked.
  const std::string walk_sv = R"sv(
module m(input logic clk, input logic [3:0] d, output logic [3:0] q);
  logic [3:0] arr [0:1];
  always_ff @(posedge clk) begin
    foreach (arr[i]) begin
      arr[i] = d;
    end
  end
  always_comb begin
    assert (d != 0) q <= d;
  end
endmodule
)sv";
  sv::lint::LintOptions opts;
  opts.select = {"RTL-BLK-001", "RTL-BLK-002"};
  const sv::lint::LintResult r2 = sv::lint::LintBuffer("walk.sv", walk_sv, opts);
  bool saw_blk_ff = false;
  bool saw_nba_comb = false;
  for (const auto& f : r2.findings) {
    if (f.rule_id == "RTL-BLK-001") {
      saw_blk_ff = true;
    }
    if (f.rule_id == "RTL-BLK-002") {
      saw_nba_comb = true;
    }
  }
  EXPECT_TRUE(saw_blk_ff);
  EXPECT_TRUE(saw_nba_comb);
}

void TestLspStrictJsonParsing() {
  sv::lsp::LspServer srv;
  // Document text intentionally contains `"uri":"bogus"` to prove substring search is gone.
  const std::string open_msg =
      R"({"jsonrpc":"2.0","method":"textDocument/didOpen","params":{"textDocument":{"uri":"file:///real.sv","version":1,"text":"// \"uri\":\"bogus\"\nmodule real_mod; logic a; endmodule\n"}}})";
  const auto replies = srv.HandleJsonRpc(open_msg);
  EXPECT_TRUE(replies.size() == 1u);
  if (!replies.empty()) {
    EXPECT_TRUE(replies[0].find("file:///real.sv") != std::string::npos);
    EXPECT_TRUE(replies[0].find("bogus") == std::string::npos);
  }
}

void TestKdbDeserializationHardening() {
  // Build a valid serialized KDB snapshot, then mutate fields and recompute its FNV-1a checksum.
  sv::kdb::KdbSnapshot snap;
  snap.netlist.top_name = "top";
  auto bytes_res = sv::kdb::SerializeKdb(snap);
  EXPECT_TRUE(bytes_res.has_value());
  if (!bytes_res.has_value()) {
    return;
  }

  auto patch_checksum = [](std::vector<uint8_t>& buf) {
    const size_t payload_len = buf.size() - 8u;
    uint64_t h = 0xcbf29ce484222325ULL;
    for (size_t i = 0; i < payload_len; ++i) {
      h ^= static_cast<uint64_t>(buf[i]);
      h *= 0x100000001b3ULL;
    }
    for (uint32_t i = 0; i < 8u; ++i) {
      buf[payload_len + i] = static_cast<uint8_t>((h >> (i * 8u)) & 0xffu);
    }
  };

  // Layout after 8-byte magic: u32 format_version (4), str producer (4+len), str top_name (4+3),
  // u32 nvals (4)...
  std::vector<uint8_t> inflated = *bytes_res;
  // Find `top` string then overwrite the following u32 `nvals` with 0x01000000.
  const std::string_view sv_view(reinterpret_cast<const char*>(inflated.data()), inflated.size());
  const size_t top_pos = sv_view.find("top");
  EXPECT_TRUE(top_pos != std::string_view::npos);
  if (top_pos != std::string_view::npos) {
    const size_t nvals_off = top_pos + 3u;
    inflated[nvals_off + 0u] = 0x00u;
    inflated[nvals_off + 1u] = 0x00u;
    inflated[nvals_off + 2u] = 0x00u;
    inflated[nvals_off + 3u] = 0x01u;
    patch_checksum(inflated);
    EXPECT_TRUE(!sv::kdb::DeserializeKdb(inflated).has_value());
  }

  // Also test invalid enum tag in ValueNode::kind.
  sv::kdb::KdbSnapshot snap_with_val;
  snap_with_val.netlist.top_name = "top";
  (void)snap_with_val.netlist.AddConst(sv::Logic4::Zero(1u, false));
  auto val_bytes = sv::kdb::SerializeKdb(snap_with_val);
  EXPECT_TRUE(val_bytes.has_value());
  if (val_bytes.has_value()) {
    std::vector<uint8_t> bad_enum = *val_bytes;
    const std::string_view vv(reinterpret_cast<const char*>(bad_enum.data()), bad_enum.size());
    const size_t tp = vv.find("top");
    EXPECT_TRUE(tp != std::string_view::npos);
    if (tp != std::string_view::npos) {
      const size_t kind_off = tp + 3u + 4u;  // right after nvals u32
      bad_enum[kind_off] = 0xFFu;
      patch_checksum(bad_enum);
      EXPECT_TRUE(!sv::kdb::DeserializeKdb(bad_enum).has_value());
    }
  }
}

void TestSemaReplicateAndBitsAndExprType() {
  // 1. Negative replication count rejected in elaboration.
  {
    sv::syntax::SourceManager sm;
    const std::string neg_rep = R"sv(
module top;
  localparam int N = -2;
  localparam logic [7:0] X = {N{4'hA}};
endmodule
)sv";
    auto cu = sv::syntax::ParseSourceString(sm, "neg_rep.sv", neg_rep);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      auto elab = sv::sema::Elaborate(*cu, sv::sema::ElaborateOptions{.top_module = "top"});
      EXPECT_TRUE(!elab.has_value());
    }
  }

  // 2. `$bits(expr)` infers expression width instead of hardcoded 32.
  {
    sv::syntax::SourceManager sm;
    const std::string bits_sv = R"sv(
module top;
  logic [15:0] bus;
  localparam int W_BUS = $bits(bus);
  localparam int W_SLICE = $bits(bus[7:0]);
  localparam int W_CONCAT = $bits({bus[3:0], bus[1:0]});
endmodule
)sv";
    auto cu = sv::syntax::ParseSourceString(sm, "bits_expr.sv", bits_sv);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      auto elab = sv::sema::Elaborate(*cu, sv::sema::ElaborateOptions{.top_module = "top"});
      EXPECT_TRUE(elab.has_value());
      if (elab.has_value() && !elab->roots.empty()) {
        const auto& root = elab->roots[0];
        auto find_p = [&](std::string_view nm) -> uint64_t {
          if (const auto* v = root.FindParam(std::string(nm)); v != nullptr) {
            if (const auto* lv = std::get_if<sv::Logic4>(v); lv != nullptr) {
              return lv->ToU64().value_or(0u);
            }
          }
          return 0u;
        };
        EXPECT_TRUE(find_p("W_BUS") == 16u);
        EXPECT_TRUE(find_p("W_SLICE") == 8u);
        EXPECT_TRUE(find_p("W_CONCAT") == 6u);
      }
    }
  }

  // 3. `BinaryOp::kPow` width is self-determined LHS width (IEEE §11.8.1 Table 11-21),
  //    and zero-count `ReplicateExpr` does not clamp to 1.
  {
    sv::syntax::SourceManager sm;
    const std::string expr_sv = R"sv(
package p;
  function void f();
    logic [7:0] a;
    logic [31:0] b;
    logic [7:0] c;
    c = a ** b;
    c = {0{a}};
  endfunction
endpackage
)sv";
    auto cu = sv::syntax::ParseSourceString(sm, "expr_t.sv", expr_sv);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      const sv::sema::DesignIndex idx = sv::sema::DesignIndex::Build(*cu);
      const sv::sema::TypeResolver tr(idx);
      const auto* pkg = idx.FindPackage("p");
      EXPECT_TRUE(pkg != nullptr);
      if (pkg != nullptr && !cu->packages.empty()) {
        for (const auto& item : cu->packages[0].items) {
          if (const auto* sub = std::get_if<sv::syntax::SubprogramDecl>(&item.node);
              sub != nullptr && sub->name == "f") {
            const sv::sema::ScopeContext ctx{.package_id = pkg->id, .subprogram_decl = sub};
            // Find the two AssignStmt RHS expressions (`a ** b` and `{0{a}}`).
            std::vector<const sv::syntax::Expr*> rhs_exprs;
            for (const auto& st : sub->body) {
              if (st != nullptr) {
                if (const auto* as = std::get_if<sv::syntax::AssignStmt>(&st->node);
                    as != nullptr && as->rhs != nullptr) {
                  rhs_exprs.push_back(as->rhs.get());
                }
              }
            }
            EXPECT_TRUE(rhs_exprs.size() == 2u);
            if (rhs_exprs.size() == 2u) {
              const auto pow_t = tr.TypeOf(*rhs_exprs[0], ctx);
              EXPECT_TRUE(pow_t.type.width == 8u);
              const auto rep0_t = tr.TypeOf(*rhs_exprs[1], ctx);
              EXPECT_TRUE(rep0_t.type.width == 0u);
            }
          }
        }
      }
    }
  }
}

void TestDesignGraphDrivers() {
  sv::syntax::SourceManager sm;
  const std::string src = R"sv(
module top(
  input  logic [1:0] idx,
  input  logic [7:0] val,
  input  logic [7:0] din,
  output logic [7:0] arr [0:3],
  output logic [7:0] dout
);
  always_comb begin
    arr[idx] = val;
    while (idx != 2'd3) begin
      dout = din;
    end
  end
endmodule
)sv";
  auto cu = sv::syntax::ParseSourceString(sm, "dg.sv", src);
  EXPECT_TRUE(cu.has_value());
  if (!cu.has_value()) {
    return;
  }
  auto elab = sv::sema::Elaborate(*cu, sv::sema::ElaborateOptions{.top_module = "top"});
  EXPECT_TRUE(elab.has_value());
  if (!elab.has_value()) {
    return;
  }
  auto g_res = sv::spine::DesignGraph::Build(&*elab, nullptr, nullptr);
  EXPECT_TRUE(g_res.has_value());
  if (!g_res.has_value()) {
    return;
  }
  const sv::spine::DesignGraph& g = *g_res;
  const auto arr_id = g.FindByPath("/top/arr");
  const auto idx_id = g.FindByPath("/top/idx");
  const auto val_id = g.FindByPath("/top/val");
  const auto din_id = g.FindByPath("/top/din");
  const auto dout_id = g.FindByPath("/top/dout");
  EXPECT_TRUE(arr_id.has_value() && idx_id.has_value() && val_id.has_value() &&
              din_id.has_value() && dout_id.has_value());
  if (arr_id && idx_id && val_id && din_id && dout_id) {
    auto has_drive = [&](sv::EntityId from_id, sv::EntityId to_id) {
      for (const auto& e : g.Edges()) {
        if (e.kind == "drives" && e.src == from_id && e.dst == to_id) {
          return true;
        }
      }
      return false;
    };
    // `arr` is driven by `val` and `idx`, while `idx` must NOT be driven by `val`.
    EXPECT_TRUE(!has_drive(*val_id, *idx_id));
    EXPECT_TRUE(has_drive(*val_id, *arr_id));
    EXPECT_TRUE(has_drive(*idx_id, *arr_id));
    // `while` body driver `din -> dout` must be captured.
    EXPECT_TRUE(has_drive(*din_id, *dout_id));
  }
}

void TestCApiFixes() {
  // 1. `svsdk_snapshot_lint_file_json` forwards `defines` and `include_dirs`.
  svsdk_host_t* host = svsdk_host_create();
  EXPECT_TRUE(host != nullptr);
  if (host == nullptr) {
    return;
  }
  svsdk_error_t* err = nullptr;
  const char* def_sv = "`ifdef USE_REG\nmodule m; reg x; endmodule\n`endif\n";
  EXPECT_TRUE(svsdk_host_add_define(host, "USE_REG", "1", &err) == SVSDK_OK);
  EXPECT_TRUE(svsdk_host_set_file(host, "def_test.sv", def_sv, std::strlen(def_sv),
                                  SVSDK_DURABILITY_LOW, &err) == SVSDK_OK);
  svsdk_snapshot_t* snap = nullptr;
  EXPECT_TRUE(svsdk_host_snapshot_take(host, &snap, &err) == SVSDK_OK);
  EXPECT_TRUE(snap != nullptr);
  char* lint_json = nullptr;
  EXPECT_TRUE(svsdk_snapshot_lint_file_json(snap, "def_test.sv", &lint_json, &err) == SVSDK_OK);
  EXPECT_TRUE(lint_json != nullptr);
  if (lint_json != nullptr) {
    // Because USE_REG is forwarded, `reg x;` is active and triggers SVL-BAN-001.
    EXPECT_TRUE(std::string_view(lint_json).find("SVL-BAN-001") != std::string_view::npos);
    svsdk_string_destroy(lint_json);
  }
  svsdk_snapshot_destroy(snap);

  // 2. Atomic revision check on `AnalysisHost::ApplyChangeIfRevision`.
  {
    sv::query::AnalysisHost qhost;
    const sv::Revision r1 = qhost.SetFile("a.sv", "module a; endmodule\n");
    const sv::Revision r2 = qhost.SetFile("a.sv", "module a; logic x; endmodule\n");
    EXPECT_TRUE(r2 > r1);
    const sv::query::FileDelta delta{.path = "a.sv",
                                     .content = std::string("module a; logic y; endmodule\n")};
    // Stale expected revision `r1` must be rejected.
    EXPECT_TRUE(!qhost.ApplyChangeIfRevision(r1, {&delta, 1u}).has_value());
    // Current expected revision `r2` succeeds.
    EXPECT_TRUE(qhost.ApplyChangeIfRevision(r2, {&delta, 1u}).has_value());
  }

  // 3. `svsdk_graph_save_svdb` / `svsdk_graph_load_svdb` preserves `power_intents`.
  {
    svsdk_host_t* phost = svsdk_host_create();
    EXPECT_TRUE(phost != nullptr);
    const char* sv_src = "module top(input logic a, output logic y); assign y = a; endmodule\n";
    const char* upf_src =
        "upf_version 3.1\ncreate_power_domain PD_TOP -include_scope\n"
        "set_isolation iso0 -domain PD_TOP -clamp_value 0 -isolation_signal en\n";
    EXPECT_TRUE(svsdk_host_set_file(phost, "top.sv", sv_src, std::strlen(sv_src),
                                    SVSDK_DURABILITY_LOW, &err) == SVSDK_OK);
    EXPECT_TRUE(svsdk_host_set_file(phost, "top.upf", upf_src, std::strlen(upf_src),
                                    SVSDK_DURABILITY_LOW, &err) == SVSDK_OK);
    svsdk_snapshot_t* psnap = nullptr;
    EXPECT_TRUE(svsdk_host_snapshot_take(phost, &psnap, &err) == SVSDK_OK);
    svsdk_graph_t* g = nullptr;
    EXPECT_TRUE(svsdk_snapshot_build_graph(psnap, "top", &g, &err) == SVSDK_OK);
    EXPECT_TRUE(g != nullptr);
    if (g != nullptr) {
      const auto tmp_path =
          std::filesystem::temp_directory_path() / "svlang_hardening_power_roundtrip.svdb";
      EXPECT_TRUE(svsdk_graph_save_svdb(g, tmp_path.c_str(), &err) == SVSDK_OK);
      svsdk_graph_t* loaded = nullptr;
      EXPECT_TRUE(svsdk_graph_load_svdb(tmp_path.c_str(), &loaded, &err) == SVSDK_OK);
      EXPECT_TRUE(loaded != nullptr);
      if (loaded != nullptr) {
        char* cx_json = nullptr;
        EXPECT_TRUE(svsdk_graph_power_crossings_json(loaded, &cx_json, &err) == SVSDK_OK);
        EXPECT_TRUE(cx_json != nullptr);
        svsdk_string_destroy(cx_json);
        svsdk_graph_destroy(loaded);
      }
      std::error_code ec;
      std::filesystem::remove(tmp_path, ec);
      svsdk_graph_destroy(g);
    }
    svsdk_snapshot_destroy(psnap);
    svsdk_host_destroy(phost);
  }

  svsdk_host_destroy(host);
}

void TestHierarchicalParamOverridesAndTypeCasting() {
  sv::syntax::SourceManager sm;
  const char* src = R"sv(
module leaf #(
  parameter int D = 1,
  parameter logic [3:0] CP = 4'd0,
  parameter string CMODE = "SLOW"
);
  localparam int CP_BITS = $bits(CP);
endmodule

module sub #(
  parameter int P = 3,
  parameter logic [3:0] MASK = 4'd1,
  parameter string MODE = "INIT"
);
  localparam int MASK_BITS = $bits(MASK);
  leaf u_leaf();
endmodule

module body_param_mod;
  parameter logic [3:0] BP = 4'd0;
  localparam int BP_BITS = $bits(BP);
endmodule

module top #(
  parameter logic [3:0] P = 4'd0,
  parameter logic signed [3:0] SP = 4'sd0,
  parameter bit [3:0] TWOSTATE = 4'b0000,
  parameter string MODE = "SLOW",
  parameter TAG = "OLD"
);
  localparam int P_BITS = $bits(P);
  localparam int SP_BITS = $bits(SP);
  sub #(.P(7)) u_sub();
  sub #(.P(7)) u_sub2();
  body_param_mod u_body();
  defparam u_sub.P = 5;
endmodule
)sv";
  auto cu = sv::syntax::ParseSourceString(sm, "hier_param.sv", src);
  EXPECT_TRUE(cu.has_value());
  if (!cu.has_value()) {
    return;
  }

  // Parse CLI flags end-to-end through `ParseFilelistArgs` and feed into `ElaborateOptions`.
  const std::vector<std::string_view> cli = {
      "-G",
      "P=18",
      "-G",
      "SP=13",
      "-G",
      "TWOSTATE=4'b1x01",
      "-G",
      "MODE=\"FAST\"",
      "-G",
      "TAG=\"NEW\"",
      "-pvalue+top.u_sub.P=9",
      "-G",
      "u_sub.P=77",  // Rooted `top.u_sub.P=9` must win deterministically over root-relative.
      "-G",
      "u_sub2.P=11",
      "-pvalue+top.u_sub.MASK=18",
      "-G",
      "u_sub.MODE=\"TURBO\"",
      "-pvalue+top.u_sub.u_leaf.D=19",
      "-pvalue+u_sub.u_leaf.CP=18",
      "-G",
      "u_sub.u_leaf.CMODE=\"LEAF_FAST\"",
      "-pvalue+top.u_body.BP=18",
  };
  auto fl = sv::query::ParseFilelistArgs(cli);
  EXPECT_TRUE(fl.has_value());
  if (!fl.has_value()) {
    return;
  }
  EXPECT_TRUE(fl->diagnostics.empty());

  sv::sema::ElaborateOptions opts;
  opts.top_module = "top";
  for (const auto& [k, v] : fl->param_overrides) {
    opts.param_overrides.insert_or_assign(k, v);
  }

  auto elab = sv::sema::Elaborate(*cu, opts);
  EXPECT_TRUE(elab.has_value());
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

  auto check_logic_u = [&](const sv::sema::ElaboratedInstance* inst, std::string_view name,
                           uint32_t width, bool is_signed, uint64_t val) {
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
      EXPECT_TRUE(lv->Width() == width);
      EXPECT_TRUE(lv->IsSigned() == is_signed);
      EXPECT_TRUE(lv->IsKnown());
      EXPECT_TRUE(lv->ToU64() == std::optional<uint64_t>(val));
    }
  };

  auto check_str = [&](const sv::sema::ElaboratedInstance* inst, std::string_view name,
                       std::string_view expected) {
    EXPECT_TRUE(inst != nullptr);
    if (inst == nullptr) {
      return;
    }
    const auto* pv = inst->FindParam(std::string(name));
    EXPECT_TRUE(pv != nullptr);
    if (pv == nullptr) {
      return;
    }
    const auto* sv_str = std::get_if<std::string>(pv);
    EXPECT_TRUE(sv_str != nullptr && *sv_str == expected);
  };

  const auto* top_i = find_inst("top");
  const auto* sub_i = find_inst("top.u_sub");
  const auto* sub2_i = find_inst("top.u_sub2");
  const auto* leaf_i = find_inst("top.u_sub.u_leaf");
  const auto* body_i = find_inst("top.u_body");

  // Top typed casts & unquoted strings.
  check_logic_u(top_i, "P", 4u, false, 2u);         // 18 truncated to 4-bit unsigned -> 4'd2
  check_logic_u(top_i, "P_BITS", 32u, true, 4u);    // $bits(P) == 4
  check_logic_u(top_i, "SP", 4u, true, 13u);        // 4-bit signed 4'sd-3 (raw bits 4'b1101)
  check_logic_u(top_i, "SP_BITS", 32u, true, 4u);   // $bits(SP) == 4
  check_logic_u(top_i, "TWOSTATE", 4u, false, 9u);  // 4'b1x01 -> 2-state 4'b1001 (9)
  check_str(top_i, "MODE", "FAST");                 // surrounding quotes stripped
  check_str(top_i, "TAG", "NEW");                   // untyped quoted override stripped

  // Hierarchical overrides on child instances (CLI beats both `#(...)` and `defparam`).
  check_logic_u(sub_i, "P", 32u, true, 9u);
  check_logic_u(sub_i, "MASK", 4u, false, 2u);
  check_logic_u(sub_i, "MASK_BITS", 32u, true, 4u);
  check_str(sub_i, "MODE", "TURBO");

  // Sibling child overridden via root-relative path without touching `u_sub`.
  check_logic_u(sub2_i, "P", 32u, true, 11u);
  check_logic_u(sub2_i, "MASK", 4u, false, 1u);

  // Grandchild hierarchical override + typed cast + string unquoting.
  check_logic_u(leaf_i, "D", 32u, true, 19u);
  check_logic_u(leaf_i, "CP", 4u, false, 2u);
  check_logic_u(leaf_i, "CP_BITS", 32u, true, 4u);
  check_str(leaf_i, "CMODE", "LEAF_FAST");

  // Non-ANSI body parameter hierarchical override + typed cast.
  check_logic_u(body_i, "BP", 4u, false, 2u);
  check_logic_u(body_i, "BP_BITS", 32u, true, 4u);
}

void TestRangelessSignedUnsignedParamOverridesAndRealSafety() {
  sv::syntax::SourceManager sm;
  const char* src = R"sv(
typedef real real_t;

module child #(
  parameter signed S = 8'sd0,
  parameter unsigned U = 8'd0
);
  localparam int S_BITS = $bits(S);
  localparam int U_BITS = $bits(U);
endmodule

module top #(
  parameter signed S = 8'sd0,
  parameter unsigned U = 8'd0,
  parameter real_t RT = 0.0,
  parameter logic [7:0] HUGE_PACKED = 8'd0
);
  localparam int S_BITS = $bits(S);
  localparam int U_BITS = $bits(U);
  child #(.S(18), .U(18)) u_child();
endmodule
)sv";
  auto cu = sv::syntax::ParseSourceString(sm, "rangeless_param.sv", src);
  EXPECT_TRUE(cu.has_value());
  if (!cu.has_value()) {
    return;
  }

  sv::sema::ElaborateOptions opts;
  opts.top_module = "top";
  opts.param_overrides.insert_or_assign("S", "18");
  opts.param_overrides.insert_or_assign("U", "18");
  opts.param_overrides.insert_or_assign("RT", "\"2.5\"");
  opts.param_overrides.insert_or_assign("HUGE_PACKED", "1e300");

  auto elab = sv::sema::Elaborate(*cu, opts);
  EXPECT_TRUE(elab.has_value());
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

  auto check_logic_u = [&](const sv::sema::ElaboratedInstance* inst, std::string_view name,
                           uint32_t width, bool is_signed, uint64_t val) {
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
      EXPECT_TRUE(lv->Width() == width);
      EXPECT_TRUE(lv->IsSigned() == is_signed);
      EXPECT_TRUE(lv->IsKnown());
      EXPECT_TRUE(lv->ToU64() == std::optional<uint64_t>(val));
    }
  };

  const auto* top_i = find_inst("top");
  const auto* child_i = find_inst("top.u_child");

  // IEEE 1800-2023 §6.20.2: rangeless `parameter signed`/`unsigned` keeps override width (32)
  // and applies declared signedness for both `-G` and `#(...)` overrides.
  check_logic_u(top_i, "S", 32u, true, 18u);
  check_logic_u(top_i, "U", 32u, false, 18u);
  check_logic_u(top_i, "S_BITS", 32u, true, 32u);
  check_logic_u(top_i, "U_BITS", 32u, true, 32u);
  check_logic_u(child_i, "S", 32u, true, 18u);
  check_logic_u(child_i, "U", 32u, false, 18u);
  check_logic_u(child_i, "S_BITS", 32u, true, 32u);
  check_logic_u(child_i, "U_BITS", 32u, true, 32u);

  // `typedef real` string fallback parses `"2.5"` into `double(2.5)`.
  EXPECT_TRUE(top_i != nullptr);
  if (top_i != nullptr) {
    const auto* pv = top_i->FindParam("RT");
    EXPECT_TRUE(pv != nullptr);
    if (pv != nullptr) {
      const auto* dv = std::get_if<double>(pv);
      EXPECT_TRUE(dv != nullptr && *dv == 2.5);
    }
    // Huge real override on packed parameter safely saturates without UB.
    const auto* hpv = top_i->FindParam("HUGE_PACKED");
    EXPECT_TRUE(hpv != nullptr);
    if (hpv != nullptr) {
      const auto* lv = std::get_if<sv::Logic4>(hpv);
      EXPECT_TRUE(lv != nullptr && lv->Width() == 8u && !lv->IsSigned());
    }
  }
}

void TestRecoveringTimescaleTargetRaii() {
  // ISM-1: early return from `ParseModuleDecl()` on malformed header in recovering mode must not
  // leave `active_timeunit_exp_`/`active_timeprecision_exp_` dangling on a destroyed stack frame.
  {
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    const std::string src = R"sv(
module 123; endmodule
timeunit 1ns;
module ok; endmodule
)sv";
    const uint32_t fid = sm.AddBuffer("ism1_stray_endmod.sv", src);
    sv::syntax::Preprocessor pp(sm);
    auto pp_out = pp.PreprocessFiles({fid});
    EXPECT_TRUE(pp_out.has_value());
    if (!pp_out.has_value()) {
      return;
    }
    const auto res = sv::syntax::ParseTokensRecovering(*pp_out, {}, &sm, diags);
    EXPECT_TRUE(res.had_errors);
    EXPECT_TRUE(diags.HasErrors());
    EXPECT_TRUE(res.unit.modules.size() == 1u);
    if (res.unit.modules.size() == 1u) {
      EXPECT_TRUE(res.unit.modules[0].name == "ok");
    }
  }

  // Directly exercise `*active_timeunit_exp_` write immediately after malformed `ParseModuleDecl()`
  // early return (reproduces stack-use-after-return without `ScopedTimeScaleTarget`).
  {
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    const std::string src = R"sv(
module 123;
timeunit 1ns;
module ok; endmodule
)sv";
    const uint32_t fid = sm.AddBuffer("ism1.sv", src);
    sv::syntax::Preprocessor pp(sm);
    auto pp_out = pp.PreprocessFiles({fid});
    EXPECT_TRUE(pp_out.has_value());
    if (!pp_out.has_value()) {
      return;
    }
    const auto res = sv::syntax::ParseTokensRecovering(*pp_out, {}, &sm, diags);
    EXPECT_TRUE(res.had_errors);
    EXPECT_TRUE(diags.HasErrors());
    EXPECT_TRUE(res.unit.unit_timeunit_exp == std::optional<int32_t>{-9});
    EXPECT_TRUE(res.unit.modules.size() == 1u);
    if (res.unit.modules.size() == 1u) {
      EXPECT_TRUE(res.unit.modules[0].name == "ok");
      EXPECT_TRUE(res.unit.modules[0].timescale.has_value());
      if (res.unit.modules[0].timescale.has_value()) {
        EXPECT_TRUE(res.unit.modules[0].timescale->unit_exp == -9);
      }
    }
  }

  // Nested malformed module inside a valid outer module restores outer module's timescale target.
  {
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    const std::string src = R"sv(
module outer;
  module 456;
  timeunit 10ps / 1ps;
endmodule
)sv";
    const uint32_t fid = sm.AddBuffer("ism1_nested.sv", src);
    sv::syntax::Preprocessor pp(sm);
    auto pp_out = pp.PreprocessFiles({fid});
    EXPECT_TRUE(pp_out.has_value());
    if (!pp_out.has_value()) {
      return;
    }
    const auto res = sv::syntax::ParseTokensRecovering(*pp_out, {}, &sm, diags);
    EXPECT_TRUE(res.had_errors);
    EXPECT_TRUE(diags.HasErrors());
    bool found_outer = false;
    for (const auto& m : res.unit.modules) {
      if (m.name == "outer") {
        found_outer = true;
        EXPECT_TRUE(m.timescale.has_value());
        if (m.timescale.has_value()) {
          EXPECT_TRUE(m.timescale->unit_exp == -11);
          EXPECT_TRUE(m.timescale->precision_exp == -12);
        }
      }
    }
    EXPECT_TRUE(found_outer);
  }
}

void TestPragmaProtectCrossFileNoBleed() {
  // ISM-4 (no key store): unclosed `pragma protect begin_protected in file 1 emits a diagnostic
  // at file 1 EOF and resets envelope state so file 2 parses cleanly.
  {
    sv::syntax::SourceManager sm;
    const uint32_t f1 = sm.AddBuffer("f1.sv", "`pragma protect begin_protected\n");
    const uint32_t f2 = sm.AddBuffer(
        "f2.sv", "module ok(input logic a, output logic b);\n  assign b = a;\nendmodule\n");
    sv::DiagnosticBag diags;
    sv::syntax::PreprocessOptions opts;
    opts.diagnostics = &diags;
    sv::syntax::Preprocessor pp(sm, opts);
    auto pp_out = pp.PreprocessFiles({f1, f2});
    EXPECT_TRUE(pp_out.has_value());
    EXPECT_TRUE(diags.HasErrors());
    bool saw_unclosed = false;
    for (const auto& d : diags.Diagnostics()) {
      if (d.message.find("end_protected") != std::string::npos) {
        saw_unclosed = true;
        EXPECT_TRUE(d.span.file_id == f1);
      }
    }
    EXPECT_TRUE(saw_unclosed);
    if (pp_out.has_value()) {
      auto cu = sv::syntax::ParseTokens(*pp_out, {}, &sm);
      EXPECT_TRUE(cu.has_value());
      if (cu.has_value()) {
        EXPECT_TRUE(cu->modules.size() == 1u && cu->modules[0].name == "ok");
      }
    }
  }

  // ISM-4 (with key store): leaked key_owner / error_handling / decrypt_license from an unclosed
  // envelope in file 1 must NOT bleed into file 2.
  {
    sv::syntax::SourceManager sm;
    const uint32_t f1 = sm.AddBuffer("unclosed_ip.sv",
                                     "`pragma protect begin_protected\n"
                                     "`pragma protect key_keyowner = \"leaked_owner\"\n"
                                     "`pragma protect error_handling = \"silent\"\n"
                                     "`pragma protect decrypt_license = \"denied_lic\"\n");
    const uint32_t f2 = sm.AddBuffer("clean.sv", "module clean_mod; endmodule\n");

    auto store = std::make_shared<sv::syntax::ProtectKeyStore>();
    store->check_license = [](std::string_view) { return false; };
    sv::DiagnosticBag diags;
    sv::syntax::PreprocessOptions opts;
    opts.protect_key_store = store;
    opts.diagnostics = &diags;
    sv::syntax::Preprocessor pp(sm, opts);
    auto pp_out = pp.PreprocessFiles({f1, f2});
    EXPECT_TRUE(pp_out.has_value());
    EXPECT_TRUE(diags.HasErrors());
    bool saw_unclosed = false;
    for (const auto& d : diags.Diagnostics()) {
      if (d.message.find("end_protected") != std::string::npos) {
        saw_unclosed = true;
        EXPECT_TRUE(d.span.file_id == f1);
      }
    }
    EXPECT_TRUE(saw_unclosed);
    if (pp_out.has_value()) {
      EXPECT_TRUE(pp_out->protected_regions.empty());
      auto cu = sv::syntax::ParseTokens(*pp_out, {}, &sm);
      EXPECT_TRUE(cu.has_value());
      if (cu.has_value()) {
        EXPECT_TRUE(cu->modules.size() == 1u && cu->modules[0].name == "clean_mod");
      }
    }
  }

  // ISM-4 (nested `pragma protect` / stray `end_protected` inside decrypted `data_block`):
  // must snapshot envelope by value and isolate `protect_state_` across recursive `ExpandText()`
  // so inner pragmas cannot UAF or clobber the outer envelope.
  {
    const std::vector<uint8_t> aes_key = {0x10, 0x21, 0x32, 0x43, 0x54, 0x65, 0x76, 0x87,
                                          0x98, 0xa9, 0xba, 0xcb, 0xdc, 0xed, 0xfe, 0x0f};
    const std::array<uint8_t, 16> iv = {0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
                                        0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10};
    auto store = std::make_shared<sv::syntax::ProtectKeyStore>();
    store->resolve_key =
        [aes_key](const sv::syntax::ProtectKeyRequest& req) -> std::optional<std::vector<uint8_t>> {
      if (req.key_owner == "acme_ip" && req.key_name == "k_nest") {
        return aes_key;
      }
      return std::nullopt;
    };
    sv::syntax::ProtectRights plain_rights;
    plain_rights.error_handling = sv::syntax::ProtectErrorHandling::kPlain;
    plain_rights.debug_allowed = true;

    // 1. Stray `end_protected` inside decrypted payload must not UAF `record_region` or clobber
    //    outer envelope state.
    const std::string stray_end_payload =
        "`pragma protect end_protected\n"
        "module inside_stray_end; endmodule\n";
    auto env_stray = sv::syntax::EncryptProtectEnvelope(
        "acme_ip", "k_nest", "aes128-cbc", sv::syntax::ProtectEncoding::kBase64, aes_key, iv,
        plain_rights, stray_end_payload);
    EXPECT_TRUE(env_stray.has_value());
    if (env_stray.has_value()) {
      sv::syntax::SourceManager sm;
      const uint32_t fid = sm.AddBuffer("stray_inner_end.sv", *env_stray);
      sv::DiagnosticBag diags;
      sv::syntax::PreprocessOptions opts;
      opts.protect_key_store = store;
      opts.diagnostics = &diags;
      sv::syntax::Preprocessor pp(sm, opts);
      auto pp_out = pp.PreprocessFiles({fid});
      EXPECT_TRUE(pp_out.has_value());
      EXPECT_TRUE(!diags.HasErrors());
      if (pp_out.has_value()) {
        EXPECT_TRUE(pp_out->protected_regions.size() == 1u);
        if (pp_out->protected_regions.size() == 1u) {
          EXPECT_TRUE(pp_out->protected_regions[0].decrypted);
          EXPECT_TRUE(pp_out->protected_regions[0].key_owner == "acme_ip");
          EXPECT_TRUE(pp_out->protected_regions[0].key_name == "k_nest");
        }
        auto cu = sv::syntax::ParseTokens(*pp_out, {}, &sm);
        EXPECT_TRUE(cu.has_value());
        if (cu.has_value()) {
          EXPECT_TRUE(cu->modules.size() == 1u && cu->modules[0].name == "inside_stray_end");
        }
      }
    }

    // 2. Complete nested encrypted envelope inside outer decrypted payload.
    auto inner_env = sv::syntax::EncryptProtectEnvelope(
        "acme_ip", "k_nest", "aes128-cbc", sv::syntax::ProtectEncoding::kBase64, aes_key, iv,
        plain_rights, "module deeply_nested; endmodule\n");
    EXPECT_TRUE(inner_env.has_value());
    if (inner_env.has_value()) {
      const std::string outer_payload = "module outer_plain; endmodule\n" + *inner_env;
      auto outer_env = sv::syntax::EncryptProtectEnvelope("acme_ip", "k_nest", "aes128-cbc",
                                                          sv::syntax::ProtectEncoding::kBase64,
                                                          aes_key, iv, plain_rights, outer_payload);
      EXPECT_TRUE(outer_env.has_value());
      if (outer_env.has_value()) {
        sv::syntax::SourceManager sm;
        const uint32_t fid = sm.AddBuffer("nested_env.sv", *outer_env);
        sv::DiagnosticBag diags;
        sv::syntax::PreprocessOptions opts;
        opts.protect_key_store = store;
        opts.diagnostics = &diags;
        sv::syntax::Preprocessor pp(sm, opts);
        auto pp_out = pp.PreprocessFiles({fid});
        EXPECT_TRUE(pp_out.has_value());
        EXPECT_TRUE(!diags.HasErrors());
        if (pp_out.has_value()) {
          EXPECT_TRUE(pp_out->protected_regions.size() == 2u);
          auto cu = sv::syntax::ParseTokens(*pp_out, {}, &sm);
          EXPECT_TRUE(cu.has_value());
          if (cu.has_value()) {
            EXPECT_TRUE(cu->modules.size() == 2u);
            if (cu->modules.size() == 2u) {
              EXPECT_TRUE(cu->modules[0].name == "outer_plain");
              EXPECT_TRUE(cu->modules[1].name == "deeply_nested");
            }
          }
        }
      }
    }

    // 3. Unclosed nested `begin_protected` inside decrypted payload emits diagnostic without
    //    corrupting outer envelope.
    auto unclosed_inner_env = sv::syntax::EncryptProtectEnvelope(
        "acme_ip", "k_nest", "aes128-cbc", sv::syntax::ProtectEncoding::kBase64, aes_key, iv,
        plain_rights, "`pragma protect begin_protected\nmodule m_unclosed_inner; endmodule\n");
    EXPECT_TRUE(unclosed_inner_env.has_value());
    if (unclosed_inner_env.has_value()) {
      sv::syntax::SourceManager sm;
      const uint32_t fid = sm.AddBuffer("unclosed_inner.sv", *unclosed_inner_env);
      sv::DiagnosticBag diags;
      sv::syntax::PreprocessOptions opts;
      opts.protect_key_store = store;
      opts.diagnostics = &diags;
      sv::syntax::Preprocessor pp(sm, opts);
      auto pp_out = pp.PreprocessFiles({fid});
      EXPECT_TRUE(pp_out.has_value());
      EXPECT_TRUE(diags.HasErrors());
      bool saw_inner_unclosed = false;
      for (const auto& d : diags.Diagnostics()) {
        if (d.message.find("end_protected") != std::string::npos) {
          saw_inner_unclosed = true;
        }
      }
      EXPECT_TRUE(saw_inner_unclosed);
    }

    // 4. `pragma protect reset` and standalone source-encryptor pragmas (`author`) do not trigger
    //    spurious unclosed-envelope diagnostics when a key store is configured.
    {
      sv::syntax::SourceManager sm;
      const uint32_t f1 = sm.AddBuffer("reset_and_meta.sv",
                                       "`pragma protect author = \"acme\"\n"
                                       "`pragma protect begin_protected\n"
                                       "`pragma protect reset\n"
                                       "module m_meta; endmodule\n");
      const uint32_t f2 = sm.AddBuffer("meta_only.sv",
                                       "`pragma protect author = \"acme\"\n"
                                       "module m_meta2; endmodule\n");
      sv::DiagnosticBag diags;
      sv::syntax::PreprocessOptions opts;
      opts.protect_key_store = store;
      opts.diagnostics = &diags;
      sv::syntax::Preprocessor pp(sm, opts);
      auto pp_out = pp.PreprocessFiles({f1, f2});
      EXPECT_TRUE(pp_out.has_value());
      EXPECT_TRUE(!diags.HasErrors());
      if (pp_out.has_value()) {
        auto cu = sv::syntax::ParseTokens(*pp_out, {}, &sm);
        EXPECT_TRUE(cu.has_value());
        if (cu.has_value()) {
          EXPECT_TRUE(cu->modules.size() == 2u);
        }
      }
    }
  }
}

void TestGenerateLexicalScoping() {
  // ISM-5: `if` / `else` / `case` / `begin` generate blocks must create child lexical scopes so
  // `localparam` / `typedef` / signal names do not leak into the parent module or sibling blocks.
  {
    sv::syntax::SourceManager sm;
    const std::string src = R"sv(
module leaf #(parameter int W = 1) (
  input logic [W-1:0] d
);
endmodule

module top #(parameter int SEL = 1) (
  input logic [7:0] din
);
  localparam int OUTER = 10;

  if (1) begin : g_a
    localparam int P = 1;
    typedef logic [P-1:0] word_t;
    word_t s;
    leaf #(.W(P)) u_leaf (.d(din[0]));
  end

  if (1) begin : g_b
    localparam int P = 2;
    typedef logic [P-1:0] word_t;
    word_t s;
    leaf #(.W(P)) u_leaf (.d(din[1:0]));
  end

  if (0) begin : g_unused
    localparam int P = 99;
  end else begin : g_else
    localparam int P = 3;
    logic [P-1:0] s_else;
    leaf #(.W(P)) u_leaf (.d(din[2:0]));
  end

  case (SEL)
    0: begin : g_c0
      localparam int P = 4;
      logic [P-1:0] s_case;
    end
    1: begin : g_c1
      localparam int P = 5;
      logic [P-1:0] s_case;
      leaf #(.W(P)) u_leaf (.d(din[4:0]));
    end
    default: begin : g_cd
      localparam int P = 6;
    end
  endcase

  begin : g_direct
    localparam int P = 7;
    localparam int OUTER = 77;
    logic [P-1:0] s_dir;
    leaf #(.W(OUTER)) u_shadow (.d(din[0]));
  end

  localparam int CHECK_OUTER = OUTER;
endmodule
)sv";
    auto unit = sv::syntax::ParseSourceString(sm, "gen_scope.sv", src);
    EXPECT_TRUE(unit.has_value());
    if (!unit.has_value()) {
      return;
    }
    auto elab = sv::sema::Elaborate(*unit, {.top_module = "top"});
    EXPECT_TRUE(elab.has_value());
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

    auto param_i64 = [&](const sv::sema::ElaboratedInstance* inst,
                         std::string_view pname) -> std::optional<int64_t> {
      if (inst == nullptr) {
        return std::nullopt;
      }
      const auto* pv = inst->FindParam(std::string(pname));
      if (pv == nullptr) {
        return std::nullopt;
      }
      const auto* lv = std::get_if<sv::Logic4>(pv);
      if (lv == nullptr) {
        return std::nullopt;
      }
      auto u = lv->ToU64();
      if (!u.has_value()) {
        return std::nullopt;
      }
      return static_cast<int64_t>(*u);
    };

    const auto* top_i = find_inst("top");
    EXPECT_TRUE(top_i != nullptr);
    if (top_i != nullptr) {
      // Generate-block localparams and typedefs must not leak into parent module scope.
      EXPECT_TRUE(top_i->FindParam("P") == nullptr);
      EXPECT_TRUE(top_i->FindTypedef("word_t") == nullptr);
      // Enclosing module `OUTER` must not be clobbered by `g_direct`'s shadowed `OUTER`.
      EXPECT_TRUE(param_i64(top_i, "OUTER") == std::optional<int64_t>{10});
      EXPECT_TRUE(param_i64(top_i, "CHECK_OUTER") == std::optional<int64_t>{10});

      auto sig_width = [&](std::string_view sname) -> std::optional<uint32_t> {
        for (const auto& s : top_i->Signals()) {
          if (s.name == sname) {
            return s.type.width;
          }
        }
        return std::nullopt;
      };
      EXPECT_TRUE(sig_width("g_a.s") == std::optional<uint32_t>{1u});
      EXPECT_TRUE(sig_width("g_b.s") == std::optional<uint32_t>{2u});
      EXPECT_TRUE(sig_width("g_else.s_else") == std::optional<uint32_t>{3u});
      EXPECT_TRUE(sig_width("g_direct.s_dir") == std::optional<uint32_t>{7u});
    }

    EXPECT_TRUE(param_i64(find_inst("top.g_a.u_leaf"), "W") == std::optional<int64_t>{1});
    EXPECT_TRUE(param_i64(find_inst("top.g_b.u_leaf"), "W") == std::optional<int64_t>{2});
    EXPECT_TRUE(param_i64(find_inst("top.g_else.u_leaf"), "W") == std::optional<int64_t>{3});
    EXPECT_TRUE(param_i64(find_inst("top.g_direct.u_shadow"), "W") == std::optional<int64_t>{77});

    // Verify the `case` arm instantiated its child with W == 5.
    const sv::sema::ElaboratedInstance* case_leaf = nullptr;
    if (top_i != nullptr) {
      for (const auto& c : top_i->children) {
        if (c.inst_name.find("g_c1.u_leaf") != std::string::npos) {
          case_leaf = &c;
          break;
        }
      }
    }
    EXPECT_TRUE(param_i64(case_leaf, "W") == std::optional<int64_t>{5});
  }

  // Negative check: referencing a generate-if localparam from the enclosing module must fail.
  {
    sv::syntax::SourceManager sm;
    const std::string bad_src = R"sv(
module bad_leak;
  if (1) begin
    localparam int SECRET = 4;
  end
  localparam int LEAKED = SECRET;
endmodule
)sv";
    auto unit = sv::syntax::ParseSourceString(sm, "bad_leak.sv", bad_src);
    EXPECT_TRUE(unit.has_value());
    if (unit.has_value()) {
      auto elab = sv::sema::Elaborate(*unit, {.top_module = "bad_leak"});
      EXPECT_TRUE(!elab.has_value());
    }
  }
}

void TestNestedIsolatedAndPkgImportClassSpecializationDiscovery() {
  // 1. Nested parameterized class inside a class and inside a package with `import Q::*;`
  //    visibility into Q's typedefs and parameters during specialization discovery.
  {
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    const std::string src = R"sv(
package q_types_pkg;
  typedef logic [23:0] q_word_t;
  localparam int Q_WIDTH = 40;
endpackage

package p_env_pkg;
  import q_types_pkg::*;

  class probe_box #(type T = int);
    T val;
  endclass

  class outer_holder #(int SCALE = 1);
    class analysis_imp_sfx #(type T = int, type IMP = int);
      T item;
      IMP parent_imp;
    endclass

    probe_box #(q_word_t) q_typed_box;
    probe_box #(logic [Q_WIDTH-1:0]) q_param_box;
    analysis_imp_sfx #(q_word_t, outer_holder#(SCALE)) imp_h;
  endclass

  class my_consumer;
    outer_holder::analysis_imp_sfx #(logic [15:0], my_consumer) qual_imp;
  endclass
endpackage

module top;
  import p_env_pkg::*;
  outer_holder #(2) u_holder;
  my_consumer u_cons;
endmodule
)sv";
    auto unit = sv::syntax::ParseSourceString(sm, "nested_pkg_imp.sv", src, {}, {}, &diags);
    EXPECT_TRUE(unit.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (unit.has_value()) {
      auto elab =
          sv::sema::Elaborate(*unit, {.top_module = "top", .sources = &sm, .diagnostics = &diags});
      EXPECT_TRUE(elab.has_value());
      EXPECT_TRUE(!diags.HasErrors());
      if (elab.has_value()) {
        bool found_q_word_probe = false;
        bool found_q_param_probe = false;
        bool found_bare_nested_imp = false;
        bool found_qual_nested_imp = false;
        for (const auto& [mangled, spec] : elab->class_specializations) {
          (void)mangled;
          if (spec.base_class_name == "probe_box" && spec.args.size() == 1u &&
              spec.args[0].is_type) {
            if (spec.args[0].type_val.width == 24u) {
              found_q_word_probe = true;
            }
            if (spec.args[0].type_val.width == 40u) {
              found_q_param_probe = true;
            }
          }
          if (spec.base_class_name == "analysis_imp_sfx" && spec.args.size() == 2u &&
              spec.args[0].is_type && spec.args[0].type_val.width == 24u) {
            found_bare_nested_imp = true;
          }
          if (spec.base_class_name == "outer_holder::analysis_imp_sfx" && spec.args.size() == 2u &&
              spec.args[0].is_type && spec.args[0].type_val.width == 16u) {
            found_qual_nested_imp = true;
          }
        }
        EXPECT_TRUE(found_q_word_probe);
        EXPECT_TRUE(found_q_param_probe);
        EXPECT_TRUE(found_bare_nested_imp);
        EXPECT_TRUE(found_qual_nested_imp);
      }
    }
  }

  // 2. Direct SDK `isolated_unit_items` (`-sfcu` separate compilation units) with a
  //    parameterized class and nested class declared at compilation-unit scope.
  {
    sv::syntax::SourceManager sm;
    const std::string unit_a_src = R"sv(
localparam int ISO_W = 20;

class iso_imp_decl #(type T = int, int W = ISO_W);
  class iso_inner #(type U = T);
    U payload;
  endclass
  T data;
  iso_inner #(logic [W-1:0]) inner_h;
endclass

class iso_user;
  iso_imp_decl #(logic [11:0], ISO_W) port_h;
endclass
)sv";
    const std::string unit_b_src = R"sv(
module top_iso;
  logic sig;
endmodule
)sv";
    auto cu_a = sv::syntax::ParseSourceString(sm, "iso_a.sv", unit_a_src);
    auto cu_b = sv::syntax::ParseSourceString(sm, "iso_b.sv", unit_b_src);
    EXPECT_TRUE(cu_a.has_value());
    EXPECT_TRUE(cu_b.has_value());
    if (cu_a.has_value() && cu_b.has_value()) {
      sv::syntax::CompilationUnit merged;
      merged.isolated_unit_items.push_back(std::move(cu_a->unit_items));
      merged.modules = std::move(cu_b->modules);

      sv::DiagnosticBag diags;
      auto elab = sv::sema::Elaborate(
          merged, {.top_module = "top_iso", .sources = &sm, .diagnostics = &diags});
      EXPECT_TRUE(elab.has_value());
      EXPECT_TRUE(!diags.HasErrors());
      if (elab.has_value()) {
        EXPECT_TRUE(elab->unit_classes.contains("iso_imp_decl"));
        EXPECT_TRUE(elab->unit_classes.contains("iso_imp_decl::iso_inner"));
        EXPECT_TRUE(elab->unit_classes.contains("iso_inner"));

        bool found_iso_imp = false;
        bool found_iso_inner = false;
        for (const auto& [mangled, spec] : elab->class_specializations) {
          (void)mangled;
          if (spec.base_class_name == "iso_imp_decl" && spec.args.size() == 2u &&
              spec.args[0].is_type && spec.args[0].type_val.width == 12u && !spec.args[1].is_type &&
              spec.args[1].value_val.ToU64() == std::optional<uint64_t>{20u}) {
            found_iso_imp = true;
          }
          if (spec.base_class_name == "iso_inner" && spec.args.size() == 1u &&
              spec.args[0].is_type && spec.args[0].type_val.width == 20u) {
            found_iso_inner = true;
          }
        }
        EXPECT_TRUE(found_iso_imp);
        EXPECT_TRUE(found_iso_inner);
      }
    }
  }

  // 3. Nested class bare-name alias declared BEFORE a top-level class of the same name must NOT
  //    shadow or block the top-level class in `unit_classes` or `class_specializations`.
  {
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    const std::string src = R"sv(
class Outer;
  class item;
    int nested_only;
  endclass
endclass

class item #(int W = 8);
  logic [W-1:0] data;
endclass

module top_shadow;
  item #(16) h16;
  item #() h8;
  Outer::item nested_h;
endmodule
)sv";
    auto unit = sv::syntax::ParseSourceString(sm, "nested_no_shadow.sv", src, {}, {}, &diags);
    EXPECT_TRUE(unit.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (unit.has_value()) {
      auto elab = sv::sema::Elaborate(
          *unit, {.top_module = "top_shadow", .sources = &sm, .diagnostics = &diags});
      EXPECT_TRUE(elab.has_value());
      EXPECT_TRUE(!diags.HasErrors());
      if (elab.has_value()) {
        // `unit_classes["item"]` must point to the top-level parameterized `item`, while
        // `unit_classes["Outer::item"]` points to the nested class.
        const auto it_top = elab->unit_classes.find("item");
        const auto it_nested = elab->unit_classes.find("Outer::item");
        EXPECT_TRUE(it_top != elab->unit_classes.end() && it_top->second != nullptr &&
                    it_top->second->params.size() == 1u);
        EXPECT_TRUE(it_nested != elab->unit_classes.end() && it_nested->second != nullptr &&
                    it_nested->second->params.empty());

        bool found_item_16 = false;
        bool found_item_8 = false;
        for (const auto& [mangled, spec] : elab->class_specializations) {
          (void)mangled;
          if (spec.base_class_name == "item" && spec.args.size() == 1u && !spec.args[0].is_type) {
            if (spec.args[0].value_val.ToU64() == std::optional<uint64_t>{16u}) {
              found_item_16 = true;
            } else if (spec.args[0].value_val.ToU64() == std::optional<uint64_t>{8u}) {
              found_item_8 = true;
            }
          }
        }
        EXPECT_TRUE(found_item_16);
        EXPECT_TRUE(found_item_8);
      }
    }
  }

  // 4. Required restricted type parameter with no default (`type class T`) must NOT emit a
  //    spurious error or bogus `T0_1_u_` specialization on a bare/partial reference, while an
  //    explicit specialization `req_cls #(my_cls)` specializes cleanly.
  {
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    const std::string src = R"sv(
class my_cls;
  int x;
endclass

class req_cls #(type class T);
  T obj;
endclass

module top_req_type;
  req_cls #(my_cls) ok_h;
  req_cls bare_h;
endmodule
)sv";
    auto unit = sv::syntax::ParseSourceString(sm, "req_type_no_default.sv", src, {}, {}, &diags);
    EXPECT_TRUE(unit.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (unit.has_value()) {
      auto elab = sv::sema::Elaborate(
          *unit, {.top_module = "top_req_type", .sources = &sm, .diagnostics = &diags});
      EXPECT_TRUE(elab.has_value());
      EXPECT_TRUE(!diags.HasErrors());
      if (elab.has_value()) {
        bool found_valid = false;
        bool found_bogus_logic = false;
        for (const auto& [mangled, spec] : elab->class_specializations) {
          (void)mangled;
          if (spec.base_class_name == "req_cls") {
            if (spec.args.size() == 1u && spec.args[0].is_type &&
                spec.args[0].type_val.type_name == "my_cls") {
              found_valid = true;
            } else {
              found_bogus_logic = true;
            }
          }
        }
        EXPECT_TRUE(found_valid);
        EXPECT_TRUE(!found_bogus_logic);
      }
    }
  }
}

void TestStructWideClassParamsAndRealPatternCoercion() {
  // 1. Unpacked struct class parameter + real-to-integral coercion (`1e4` -> `10000`) +
  //    default vs overridden specialization distinctness + nested `analysis_imp_sfx` resolution +
  //    member select `cfg.address` in class body.
  {
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    const std::string src = R"sv(
package bus_pkg;
  typedef struct {
    int address;
    int data;
    int pready_limit;
  } bus_cfg_t;

  parameter bus_cfg_t my_cfg = '{address: 64, data: 64, pready_limit: 1e4};

  class width_probe #(type T = int);
    T v;
  endclass

  class bus_item #(parameter bus_cfg_t cfg = '{address: 32, data: 32, pready_limit: 100});
    logic [cfg.address-1:0] PADDR;
    width_probe #(logic [cfg.address-1:0]) addr_probe;
  endclass

  class analysis_imp_sfx #(type T = int, type IMP = int);
    T item;
    IMP parent_imp;
  endclass

  class my_scb;
    bus_item #() def_item;
    bus_item #(my_cfg) cfg_item;
    bus_item #(.cfg(my_cfg)) named_cfg_item;
    bus_item #('{address: 64, data: 64, pready_limit: 1e4}) lit_cfg_item;
    analysis_imp_sfx #(bus_item #(my_cfg), my_scb) imp_custom;
    analysis_imp_sfx #(bus_item #(), my_scb) imp_default;
  endclass
endpackage

module top_unpacked_struct;
  import bus_pkg::*;
  localparam int REAL_ARR[2] = '{1e4, 2.5};
  localparam logic [1:0][15:0] PACKED_REAL_ARR = '{1e4, 2.5};
  localparam int CHECK_ARR0 = REAL_ARR[0];
  localparam int CHECK_ARR1 = REAL_ARR[1];
  localparam int CHECK_PARR0 = PACKED_REAL_ARR[1];
  localparam int CHECK_PARR1 = PACKED_REAL_ARR[0];
  my_scb u_scb;
endmodule
)sv";
    auto unit = sv::syntax::ParseSourceString(sm, "unpacked_struct_param.sv", src, {}, {}, &diags);
    EXPECT_TRUE(unit.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (unit.has_value()) {
      auto elab = sv::sema::Elaborate(
          *unit, {.top_module = "top_unpacked_struct", .sources = &sm, .diagnostics = &diags});
      EXPECT_TRUE(elab.has_value());
      EXPECT_TRUE(!diags.HasErrors());
      if (elab.has_value()) {
        // Check array real-to-integral coercion in both unpacked and packed arrays.
        EXPECT_TRUE(elab->roots.size() == 1u);
        if (!elab->roots.empty()) {
          auto get_i64 = [&](const std::string& name) -> std::optional<int64_t> {
            const auto* pv = elab->roots[0].FindParam(name);
            if (pv == nullptr) {
              return std::nullopt;
            }
            const auto* lv = std::get_if<sv::Logic4>(pv);
            if (lv == nullptr || !lv->IsKnown()) {
              return std::nullopt;
            }
            auto u = lv->Resize(64u, true).ToU64();
            return u.has_value() ? std::optional<int64_t>{static_cast<int64_t>(*u)} : std::nullopt;
          };
          EXPECT_TRUE(get_i64("CHECK_ARR0") == std::optional<int64_t>{10000});
          EXPECT_TRUE(get_i64("CHECK_ARR1") == std::optional<int64_t>{3});
          EXPECT_TRUE(get_i64("CHECK_PARR0") == std::optional<int64_t>{10000});
          EXPECT_TRUE(get_i64("CHECK_PARR1") == std::optional<int64_t>{3});
        }

        // Check `bus_item` specializations: default (address=32) vs custom (address=64,
        // pready_limit=10000), and canonical deduplication of positional/named/literal overrides.
        std::string def_mangled;
        std::string custom_mangled;
        size_t bus_item_spec_count = 0;
        bool found_addr_probe_32 = false;
        bool found_addr_probe_64 = false;
        bool found_imp_custom = false;
        bool found_imp_default = false;

        auto struct_field_i64 = [](const sv::sema::AggregateConstValue& agg,
                                   std::string_view fname) -> std::optional<int64_t> {
          const auto* sv = agg.AsStruct();
          if (sv == nullptr) {
            return std::nullopt;
          }
          for (const auto& [k, v] : sv->fields) {
            if (k == fname) {
              if (const auto* lv = v.AsLogic(); lv != nullptr && lv->IsKnown()) {
                if (auto u = lv->Resize(64u, true).ToU64(); u.has_value()) {
                  return static_cast<int64_t>(*u);
                }
              }
            }
          }
          return std::nullopt;
        };

        for (const auto& [mangled, spec] : elab->class_specializations) {
          if (spec.base_class_name == "bus_item") {
            ++bus_item_spec_count;
            EXPECT_TRUE(spec.args.size() == 1u);
            if (spec.args.size() == 1u) {
              EXPECT_TRUE(!spec.args[0].is_type);
              EXPECT_TRUE(spec.args[0].is_aggregate);
              EXPECT_TRUE(spec.args[0].aggregate_val != nullptr);
              if (spec.args[0].aggregate_val != nullptr) {
                const auto addr = struct_field_i64(*spec.args[0].aggregate_val, "address");
                const auto data = struct_field_i64(*spec.args[0].aggregate_val, "data");
                const auto lim = struct_field_i64(*spec.args[0].aggregate_val, "pready_limit");
                if (addr == std::optional<int64_t>{64} && data == std::optional<int64_t>{64} &&
                    lim == std::optional<int64_t>{10000}) {
                  custom_mangled = mangled;
                } else if (addr == std::optional<int64_t>{32} &&
                           data == std::optional<int64_t>{32} &&
                           lim == std::optional<int64_t>{100}) {
                  def_mangled = mangled;
                }
              }
            }
          } else if (spec.base_class_name == "width_probe" && spec.args.size() == 1u &&
                     spec.args[0].is_type) {
            if (spec.args[0].type_val.width == 32u) {
              found_addr_probe_32 = true;
            } else if (spec.args[0].type_val.width == 64u) {
              found_addr_probe_64 = true;
            }
          }
        }

        EXPECT_TRUE(!custom_mangled.empty());
        EXPECT_TRUE(!def_mangled.empty());
        EXPECT_TRUE(custom_mangled != def_mangled);
        EXPECT_TRUE(bus_item_spec_count == 2u);
        EXPECT_TRUE(found_addr_probe_32);
        EXPECT_TRUE(found_addr_probe_64);

        for (const auto& [mangled, spec] : elab->class_specializations) {
          (void)mangled;
          if (spec.base_class_name == "analysis_imp_sfx" && spec.args.size() == 2u &&
              spec.args[0].is_type && spec.args[1].is_type &&
              spec.args[1].type_val.type_name == "my_scb") {
            if (!custom_mangled.empty() && spec.args[0].type_val.type_name == custom_mangled) {
              found_imp_custom = true;
            }
            if (!def_mangled.empty() && spec.args[0].type_val.type_name == def_mangled) {
              found_imp_default = true;
            }
          }
        }
        EXPECT_TRUE(found_imp_custom);
        EXPECT_TRUE(found_imp_default);
      }
    }
  }

  // 2. Wide (>64-bit) packed struct class parameter: verify full 96-bit preservation,
  //    real-to-integral coercion inside packed struct pattern (`1e4` -> `10000`),
  //    and distinct mangled names when two configs differ only in bits [95:64].
  {
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    const std::string src = R"sv(
package wide_cfg_pkg;
  typedef struct packed {
    int address;
    int data;
    int limit;
  } packed_cfg_t;

  parameter packed_cfg_t cfg_a = '{address: 64, data: 32, limit: 1e4};
  parameter packed_cfg_t cfg_b = '{address: 128, data: 32, limit: 1e4};

  class wide_probe #(type T = int);
    T v;
  endclass

  class wide_item #(parameter packed_cfg_t cfg = '{address: 16, data: 32, limit: 100});
    logic [cfg.address-1:0] addr;
    wide_probe #(logic [cfg.address-1:0]) probe_h;
  endclass
endpackage

module top_wide_packed;
  import wide_cfg_pkg::*;
  wide_item #(cfg_a) item_a;
  wide_item #(cfg_b) item_b;
  wide_item #() item_def;
endmodule
)sv";
    auto unit = sv::syntax::ParseSourceString(sm, "wide_packed_param.sv", src, {}, {}, &diags);
    EXPECT_TRUE(unit.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (unit.has_value()) {
      auto elab = sv::sema::Elaborate(
          *unit, {.top_module = "top_wide_packed", .sources = &sm, .diagnostics = &diags});
      EXPECT_TRUE(elab.has_value());
      EXPECT_TRUE(!diags.HasErrors());
      if (elab.has_value()) {
        std::string mangled_a;
        std::string mangled_b;
        std::string mangled_def;
        bool found_probe_16 = false;
        bool found_probe_64 = false;
        bool found_probe_128 = false;

        for (const auto& [mangled, spec] : elab->class_specializations) {
          if (spec.base_class_name == "wide_item") {
            EXPECT_TRUE(spec.args.size() == 1u);
            if (spec.args.size() == 1u) {
              const auto& a = spec.args[0];
              EXPECT_TRUE(!a.is_type);
              EXPECT_TRUE(!a.is_aggregate);
              EXPECT_TRUE(a.value_val.Width() == 96u);
              EXPECT_TRUE(mangled.find("W96_") != std::string::npos);
              // Extract [95:64] (`address`) and [31:0] (`limit`).
              const auto words = a.value_val.ValWords();
              EXPECT_TRUE(words.size() >= 3u);
              if (words.size() >= 3u) {
                const uint32_t limit_w = words[0];
                const uint32_t data_w = words[1];
                const uint32_t addr_w = words[2];
                if (addr_w == 64u && data_w == 32u && limit_w == 10000u) {
                  mangled_a = mangled;
                } else if (addr_w == 128u && data_w == 32u && limit_w == 10000u) {
                  mangled_b = mangled;
                } else if (addr_w == 16u && data_w == 32u && limit_w == 100u) {
                  mangled_def = mangled;
                }
              }
            }
          } else if (spec.base_class_name == "wide_probe" && spec.args.size() == 1u &&
                     spec.args[0].is_type) {
            if (spec.args[0].type_val.width == 16u) {
              found_probe_16 = true;
            } else if (spec.args[0].type_val.width == 64u) {
              found_probe_64 = true;
            } else if (spec.args[0].type_val.width == 128u) {
              found_probe_128 = true;
            }
          }
        }

        EXPECT_TRUE(!mangled_a.empty());
        EXPECT_TRUE(!mangled_b.empty());
        EXPECT_TRUE(!mangled_def.empty());
        EXPECT_TRUE(mangled_a != mangled_b);
        EXPECT_TRUE(mangled_a != mangled_def);
        EXPECT_TRUE(mangled_b != mangled_def);
        EXPECT_TRUE(found_probe_16);
        EXPECT_TRUE(found_probe_64);
        EXPECT_TRUE(found_probe_128);
      }
    }
  }
}

void TestWave2BHotPathCorrectness() {
  // 1. Deeply nested parenthesized SVA sequences & properties (must parse linearly, no blowup).
  {
    std::string nested_seq = "a ##1 b";
    for (int i = 0; i < 24; ++i) {
      nested_seq = "(" + nested_seq + ")";
    }
    const std::string src =
        "module top(input logic clk, input logic a, input logic b, input logic c);\n"
        "  property p_deep;\n"
        "    @(posedge clk) " +
        nested_seq +
        " |-> c;\n"
        "  endproperty\n"
        "  property p_paren_impl;\n"
        "    @(posedge clk) ((a ##1 b) |-> (b ##1 c));\n"
        "  endproperty\n"
        "  property p_paren_implies;\n"
        "    @(posedge clk) (a implies b) until c;\n"
        "  endproperty\n"
        "  assert property (p_deep);\n"
        "  assert property (p_paren_impl);\n"
        "  assert property (p_paren_implies);\n"
        "endmodule\n";
    sv::syntax::SourceManager sm;
    auto cu = sv::syntax::ParseSourceString(sm, "sva_nested.sv", src);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      EXPECT_TRUE(cu->modules.size() == 1u);
    }
  }

  // 2. Binary-searched `IsInCelldefine` and `ActiveTimescale` with back-to-back directives.
  {
    const std::string src = R"sv(
`celldefine
`endcelldefine
`celldefine
`timescale 1ns/1ps
`timescale 10ns/100ps
module m_cell;
endmodule
`endcelldefine
`resetall
module m_plain;
endmodule
`timescale 1us/1ns
module m_us;
endmodule
)sv";
    sv::syntax::SourceManager sm;
    auto cu = sv::syntax::ParseSourceString(sm, "cell_ts.sv", src);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      EXPECT_TRUE(cu->modules.size() == 3u);
      if (cu->modules.size() == 3u) {
        EXPECT_TRUE(cu->modules[0].name == "m_cell");
        EXPECT_TRUE(cu->modules[0].is_cell);
        EXPECT_TRUE(cu->modules[0].timescale.has_value());
        if (cu->modules[0].timescale.has_value()) {
          EXPECT_TRUE(cu->modules[0].timescale->unit_exp == -8);
          EXPECT_TRUE(cu->modules[0].timescale->precision_exp == -10);
        }
        EXPECT_TRUE(cu->modules[1].name == "m_plain");
        EXPECT_TRUE(!cu->modules[1].is_cell);
        EXPECT_TRUE(!cu->modules[1].timescale.has_value());
        EXPECT_TRUE(cu->modules[2].name == "m_us");
        EXPECT_TRUE(!cu->modules[2].is_cell);
        EXPECT_TRUE(cu->modules[2].timescale.has_value());
        if (cu->modules[2].timescale.has_value()) {
          EXPECT_TRUE(cu->modules[2].timescale->unit_exp == -6);
          EXPECT_TRUE(cu->modules[2].timescale->precision_exp == -9);
        }
      }
    }
  }

  // 3. Zero-copy `ProcessFile` stability across 20 newly appended `` `include `` files (VFS).
  {
    sv::VfsOverlay vfs_overlay;
    for (int i = 0; i < 20; ++i) {
      std::string body =
          "localparam int INC_P_" + std::to_string(i) + " = " + std::to_string(i + 1) + ";\n";
      if (i + 1 < 20) {
        body += "`include \"inc_" + std::to_string(i + 1) + ".svh\"\n";
      }
      vfs_overlay.SetFile("/inc/inc_" + std::to_string(i) + ".svh", std::move(body));
    }
    vfs_overlay.SetFile("/inc/top.sv",
                        "module top;\n"
                        "`include \"inc_0.svh\"\n"
                        "localparam int SUM = INC_P_0 + INC_P_19;\n"
                        "endmodule\n");
    auto vfs = vfs_overlay.Freeze(1);
    sv::syntax::SourceManager sm;
    sm.SetVfsSnapshot(vfs);
    sm.AddIncludeDir("/inc");
    auto fid = sm.LoadFile("/inc/top.sv");
    EXPECT_TRUE(fid.has_value());
    if (fid.has_value()) {
      sv::syntax::Preprocessor pp(sm, sv::syntax::PreprocessOptions{.vfs = vfs});
      auto pp_res = pp.PreprocessFiles({*fid});
      EXPECT_TRUE(pp_res.has_value());
      if (pp_res.has_value()) {
        auto cu = sv::syntax::ParseTokens(*pp_res);
        EXPECT_TRUE(cu.has_value());
        if (cu.has_value()) {
          auto elab = sv::sema::Elaborate(*cu, sv::sema::ElaborateOptions{.top_module = "top"});
          EXPECT_TRUE(elab.has_value() && !elab->roots.empty());
          if (elab.has_value() && !elab->roots.empty()) {
            const auto* sum = elab->roots[0].FindParam("SUM");
            EXPECT_TRUE(sum != nullptr);
            if (sum != nullptr) {
              const auto* lv = std::get_if<sv::Logic4>(sum);
              EXPECT_TRUE(lv != nullptr && lv->ToU64() == std::optional<uint64_t>(21u));
            }
          }
        }
      }
    }
  }

  // 4. Moved package symbols remain intact in `ElaboratedDesign` (including no-module path).
  {
    const std::string src = R"sv(
package move_pkg;
  localparam int P_VAL = 42;
  typedef enum int { E_A = 10, E_B = 20 } e_t;
  typedef logic [15:0] word_t;
  localparam int ARR [0:1] = '{7, 9};
  class box #(int W = P_VAL);
    logic [W-1:0] data;
  endclass
  box #(16) b16;
endpackage
)sv";
    sv::syntax::SourceManager sm;
    auto cu = sv::syntax::ParseSourceString(sm, "move_pkg.sv", src);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      sv::sema::ElaborateOptions opts;
      opts.allow_no_modules = true;
      auto elab = sv::sema::Elaborate(*cu, opts);
      EXPECT_TRUE(elab.has_value());
      if (elab.has_value()) {
        EXPECT_TRUE(elab->package_params.contains("move_pkg") &&
                    elab->package_params.at("move_pkg").contains("P_VAL"));
        EXPECT_TRUE(elab->package_enums.contains("move_pkg") &&
                    elab->package_enums.at("move_pkg").contains("E_B"));
        EXPECT_TRUE(elab->package_typedefs.contains("move_pkg") &&
                    elab->package_typedefs.at("move_pkg").contains("word_t"));
        EXPECT_TRUE(elab->package_aggregate_params.contains("move_pkg") &&
                    elab->package_aggregate_params.at("move_pkg").contains("ARR"));
        EXPECT_TRUE(!elab->class_specializations.empty());
      }
    }
  }

  // 5. Duplicate package names in `unit_.packages` must not double-move / wipe exported symbols.
  {
    const std::string src = R"sv(
package dup_pkg;
  localparam int P_OLD = 1;
  typedef logic [7:0] old_t;
endpackage

package dup_pkg;
  localparam int P_WIN = 99;
  typedef logic [15:0] win_t;
  typedef enum int { E_WIN = 7 } e_win_t;
  localparam int ARR_WIN [0:1] = '{3, 4};
endpackage

module top;
  import dup_pkg::*;
  localparam int X = P_WIN + E_WIN;
endmodule
)sv";
    sv::syntax::SourceManager sm;
    auto cu = sv::syntax::ParseSourceString(sm, "dup_pkg.sv", src);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      auto elab = sv::sema::Elaborate(*cu, sv::sema::ElaborateOptions{.top_module = "top"});
      EXPECT_TRUE(elab.has_value());
      if (elab.has_value()) {
        EXPECT_TRUE(elab->package_params.contains("dup_pkg") &&
                    elab->package_params.at("dup_pkg").contains("P_WIN"));
        EXPECT_TRUE(elab->package_typedefs.contains("dup_pkg") &&
                    elab->package_typedefs.at("dup_pkg").contains("win_t"));
        EXPECT_TRUE(elab->package_enums.contains("dup_pkg") &&
                    elab->package_enums.at("dup_pkg").contains("E_WIN"));
        EXPECT_TRUE(elab->package_aggregate_params.contains("dup_pkg") &&
                    elab->package_aggregate_params.at("dup_pkg").contains("ARR_WIN"));
        if (elab->package_params.contains("dup_pkg") &&
            elab->package_params.at("dup_pkg").contains("P_WIN")) {
          const auto* lv = std::get_if<sv::Logic4>(&elab->package_params.at("dup_pkg").at("P_WIN"));
          EXPECT_TRUE(lv != nullptr && lv->ToU64() == std::optional<uint64_t>(99u));
        }
      }
    }
  }
}

void TestBindEnumNestedPkgCollisionAndSolveExprs() {
  // 1. Item 1: `ElaboratedInstance::is_bind` tagging.
  {
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    const std::string src = R"sv(
module dut_leaf(input logic clk);
  logic q;
endmodule

module mon_leaf(input logic clk);
  logic seen;
endmodule

bind dut_leaf mon_leaf u_mon(.clk(clk));

module top_bind;
  logic clk;
  dut_leaf u_dut(.clk(clk));
endmodule
)sv";
    auto cu = sv::syntax::ParseSourceString(sm, "bind_tag.sv", src, {}, {}, &diags);
    EXPECT_TRUE(cu.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (cu.has_value()) {
      auto elab = sv::sema::Elaborate(
          *cu, {.top_module = "top_bind", .sources = &sm, .diagnostics = &diags});
      EXPECT_TRUE(elab.has_value());
      EXPECT_TRUE(!diags.HasErrors());
      if (elab.has_value() && !elab->roots.empty()) {
        const sv::sema::ElaboratedInstance& root = elab->roots[0];
        EXPECT_TRUE(!root.is_bind);
        EXPECT_TRUE(root.children.size() == 1u);
        if (root.children.size() == 1u) {
          const sv::sema::ElaboratedInstance& dut = root.children[0];
          EXPECT_TRUE(dut.inst_name == "u_dut");
          EXPECT_TRUE(!dut.is_bind);
          EXPECT_TRUE(dut.children.size() == 1u);
          if (dut.children.size() == 1u) {
            EXPECT_TRUE(dut.children[0].inst_name == "u_mon");
            EXPECT_TRUE(dut.children[0].is_bind);
          }
        }
      }
    }
  }

  // 2. Item 2: Enclosing-class enum constants & nested parameterized class `local_env`.
  {
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    const std::string src = R"sv(
class spec_box #(int W = 1);
  logic [W-1:0] payload;
endclass

class outer_cfg;
  localparam int EXTRA = 100;
  typedef enum int { MODE_BASE = 12, MODE_NEXT } mode_e;
  enum int { TAG_A = 4, TAG_B = 20 } tag_f;

  class inner_plain;
    localparam int W_INNER = MODE_NEXT + TAG_B;
    spec_box #(W_INNER) b_plain;
  endclass

  class inner_param #(int EXTRA = MODE_BASE);
    localparam int W_PARAM = EXTRA + TAG_A;
    spec_box #(W_PARAM) b_param;
  endclass

  class mid_shadow #(int EXTRA = 7);
    localparam int W_INNER = 99;
    class deep_param #(int D = 1);
      typedef enum logic [1:0] { E0 = 0, E1 = 3 } [3:0] packed_e_f;
      localparam int W_INNER = E1 + EXTRA + D;
      spec_box #(W_INNER) b_deep;
    endclass
    deep_param #(2) d_h;
  endclass

  inner_param #() p_def;
  inner_param #(6) p_six;
  mid_shadow #() m_h;
endclass

module top_nested_enum;
  outer_cfg cfg_h;
endmodule
)sv";
    auto cu = sv::syntax::ParseSourceString(sm, "nested_enum_cls.sv", src, {}, {}, &diags);
    EXPECT_TRUE(cu.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (cu.has_value()) {
      auto elab = sv::sema::Elaborate(
          *cu, {.top_module = "top_nested_enum", .sources = &sm, .diagnostics = &diags});
      EXPECT_TRUE(elab.has_value());
      EXPECT_TRUE(!diags.HasErrors());
      if (elab.has_value()) {
        bool found_33 = false;
        bool found_16 = false;
        bool found_10 = false;
        bool found_12 = false;
        for (const auto& [mangled, spec] : elab->class_specializations) {
          (void)mangled;
          if (spec.base_class_name == "spec_box" && spec.args.size() == 1u &&
              !spec.args[0].is_type) {
            const auto v = spec.args[0].value_val.ToU64();
            if (v == std::optional<uint64_t>{33u}) {
              found_33 = true;
            } else if (v == std::optional<uint64_t>{16u}) {
              found_16 = true;
            } else if (v == std::optional<uint64_t>{10u}) {
              found_10 = true;
            } else if (v == std::optional<uint64_t>{12u}) {
              found_12 = true;
            }
          }
        }
        EXPECT_TRUE(found_33);
        EXPECT_TRUE(found_16);
        EXPECT_TRUE(found_10);
        EXPECT_TRUE(found_12);
      }
    }
  }

  // 3. Item 3: Collision-aware per-package class registration & lookup.
  {
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    const std::string src = R"sv(
package pkg_a;
  class shared_item #(int W = 4);
    logic [W-1:0] a_data;
  endclass
  typedef shared_item #(12) a_item_t;

  class shared_plain;
    int a_only;
  endclass
  typedef shared_plain a_plain_t;

  class helper_cls;
    int from_a;
  endclass
  class default_box #(type T = helper_cls);
    T obj;
  endclass
  class only_in_a;
    int a_val;
  endclass
endpackage

package pkg_b;
  class shared_item #(int W = 8);
    logic [W-1:0] b_data;
  endclass
  typedef shared_item #(20) b_item_t;

  class b_holder;
    shared_item #() def_h;
  endclass

  class shared_plain;
    int b_only;
  endclass
  typedef shared_plain b_plain_t;

  class helper_cls;
    int from_b;
  endclass
  typedef pkg_a::default_box #() a_def_box_t;
  typedef pkg_b::only_in_a missing_from_b_t;
endpackage

module top_pkg_coll;
  import pkg_b::*;
  shared_item #(24) imp_h;
  pkg_a::shared_item #(16) qual_a;
  pkg_b::shared_plain plain_b;
endmodule
)sv";
    auto cu = sv::syntax::ParseSourceString(sm, "pkg_cls_coll.sv", src, {}, {}, &diags);
    EXPECT_TRUE(cu.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (cu.has_value()) {
      auto elab = sv::sema::Elaborate(
          *cu, {.top_module = "top_pkg_coll", .sources = &sm, .diagnostics = &diags});
      EXPECT_TRUE(elab.has_value());
      EXPECT_TRUE(!diags.HasErrors());
      if (elab.has_value()) {
        bool found_a_12 = false;
        bool found_a_16 = false;
        bool found_b_8 = false;
        bool found_b_20 = false;
        bool found_b_24 = false;
        for (const auto& [mangled, spec] : elab->class_specializations) {
          (void)mangled;
          if (spec.args.size() == 1u && !spec.args[0].is_type) {
            const auto v = spec.args[0].value_val.ToU64();
            if (spec.base_class_name == "pkg_a::shared_item") {
              if (v == std::optional<uint64_t>{12u}) {
                found_a_12 = true;
              } else if (v == std::optional<uint64_t>{16u}) {
                found_a_16 = true;
              }
            } else if (spec.base_class_name == "pkg_b::shared_item") {
              if (v == std::optional<uint64_t>{8u}) {
                found_b_8 = true;
              } else if (v == std::optional<uint64_t>{20u}) {
                found_b_20 = true;
              } else if (v == std::optional<uint64_t>{24u}) {
                found_b_24 = true;
              }
            }
          }
        }
        EXPECT_TRUE(found_a_12);
        EXPECT_TRUE(found_a_16);
        EXPECT_TRUE(found_b_8);
        EXPECT_TRUE(found_b_20);
        EXPECT_TRUE(found_b_24);

        EXPECT_TRUE(elab->package_typedefs.contains("pkg_a") &&
                    elab->package_typedefs.at("pkg_a").contains("a_plain_t") &&
                    elab->package_typedefs.at("pkg_a").at("a_plain_t").type_name ==
                        "pkg_a::shared_plain");
        EXPECT_TRUE(elab->package_typedefs.contains("pkg_b") &&
                    elab->package_typedefs.at("pkg_b").contains("b_plain_t") &&
                    elab->package_typedefs.at("pkg_b").at("b_plain_t").type_name ==
                        "pkg_b::shared_plain");
        EXPECT_TRUE(elab->package_typedefs.contains("pkg_b") &&
                    elab->package_typedefs.at("pkg_b").contains("a_def_box_t"));
        if (elab->package_typedefs.contains("pkg_b") &&
            elab->package_typedefs.at("pkg_b").contains("a_def_box_t")) {
          const std::string& box_tn =
              elab->package_typedefs.at("pkg_b").at("a_def_box_t").type_name;
          EXPECT_TRUE(box_tn.find("pkg_a::helper_cls") != std::string::npos);
          EXPECT_TRUE(box_tn.find("pkg_b::helper_cls") == std::string::npos);
        }
        EXPECT_TRUE(elab->package_typedefs.contains("pkg_b") &&
                    elab->package_typedefs.at("pkg_b").contains("missing_from_b_t") &&
                    elab->package_typedefs.at("pkg_b").at("missing_from_b_t").type_name ==
                        "pkg_b::only_in_a");

        if (!elab->roots.empty()) {
          bool checked_imp = false;
          bool checked_plain = false;
          for (const sv::sema::ElaboratedSignal& sig : elab->roots[0].Signals()) {
            if (sig.name == "imp_h") {
              EXPECT_TRUE(sig.type.type_name.starts_with("pkg_b::shared_item#("));
              checked_imp = true;
            } else if (sig.name == "plain_b") {
              EXPECT_TRUE(sig.type.type_name == "pkg_b::shared_plain");
              checked_plain = true;
            }
          }
          EXPECT_TRUE(checked_imp);
          EXPECT_TRUE(checked_plain);
        }
      }
    }
  }

  // 4. Item 4: Packed array of enums elaborates as packed vector (`kLogic`/`kBit`), not `kEnum`.
  {
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    const std::string src = R"sv(
typedef enum logic [1:0] { E_IDLE = 0, E_BUSY = 1, E_DONE = 2 } state_e;
typedef enum bit [2:0] { B_ZERO = 0, B_ONE = 1 } bstate_e;

module top_enum_arr;
  state_e st_s;
  state_e [3:0] st_arr;
  bstate_e [1:0] bst_arr;
  enum logic [1:0] { I_A = 0, I_B = 3 } [1:0] inline_arr;
  localparam int CHECK_IB = I_B;
endmodule
)sv";
    auto cu = sv::syntax::ParseSourceString(sm, "packed_enum_arr.sv", src, {}, {}, &diags);
    EXPECT_TRUE(cu.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (cu.has_value()) {
      auto elab = sv::sema::Elaborate(
          *cu, {.top_module = "top_enum_arr", .sources = &sm, .diagnostics = &diags});
      EXPECT_TRUE(elab.has_value());
      EXPECT_TRUE(!diags.HasErrors());
      if (elab.has_value() && !elab->roots.empty()) {
        const sv::sema::ElaboratedInstance& root = elab->roots[0];
        bool saw_s = false;
        bool saw_arr = false;
        bool saw_barr = false;
        bool saw_inline = false;
        for (const sv::sema::ElaboratedSignal& sig : root.Signals()) {
          if (sig.name == "st_s") {
            saw_s = true;
            EXPECT_TRUE(sig.type.kind == sv::syntax::BaseTypeKind::kEnum);
            EXPECT_TRUE(sig.type.width == 2u);
            EXPECT_TRUE(!sig.type.enum_members.empty());
          } else if (sig.name == "st_arr") {
            saw_arr = true;
            EXPECT_TRUE(sig.type.kind == sv::syntax::BaseTypeKind::kLogic);
            EXPECT_TRUE(sig.type.width == 8u);
            EXPECT_TRUE(sig.type.packed_elem_width == 2u);
            EXPECT_TRUE(sig.type.enum_members.empty());
          } else if (sig.name == "bst_arr") {
            saw_barr = true;
            EXPECT_TRUE(sig.type.kind == sv::syntax::BaseTypeKind::kBit);
            EXPECT_TRUE(sig.type.width == 6u);
            EXPECT_TRUE(sig.type.packed_elem_width == 3u);
            EXPECT_TRUE(sig.type.enum_members.empty());
          } else if (sig.name == "inline_arr") {
            saw_inline = true;
            EXPECT_TRUE(sig.type.kind == sv::syntax::BaseTypeKind::kLogic);
            EXPECT_TRUE(sig.type.width == 4u);
            EXPECT_TRUE(sig.type.packed_elem_width == 2u);
            EXPECT_TRUE(sig.type.enum_members.empty());
          }
        }
        EXPECT_TRUE(saw_s);
        EXPECT_TRUE(saw_arr);
        EXPECT_TRUE(saw_barr);
        EXPECT_TRUE(saw_inline);
        const sv::sema::ConstValue* check_ib = root.FindParam("CHECK_IB");
        EXPECT_TRUE(check_ib != nullptr);
        if (check_ib != nullptr) {
          const auto* lv = std::get_if<sv::Logic4>(check_ib);
          EXPECT_TRUE(lv != nullptr && lv->ToU64() == std::optional<uint64_t>{3u});
        }
      }
    }
  }

  // 5. Item 6: `AstSolveOrder` preserves parsed AST expressions (`before_exprs` / `after_exprs`).
  {
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    const std::string src = R"sv(
class solve_expr_cls;
  rand bit [7:0] arr[4];
  rand bit [7:0] other[4];
  rand bit [7:0] mat[2][3];
  rand bit [15:0] vec;
  rand bit [7:0] q[$];
  constraint c {
    foreach (arr[j]) {
      solve arr[j] before other[j];
    }
    solve mat[1, 2] before vec[7:4], vec[0+:4], q.size();
  }
endclass
)sv";
    const sv::syntax::FeatureFlags flags{.enable_crv = true};
    auto cu = sv::syntax::ParseSourceString(sm, "solve_exprs.sv", src, {}, flags, &diags);
    EXPECT_TRUE(cu.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (cu.has_value()) {
      const sv::syntax::ClassDecl* cls = nullptr;
      for (const auto& item : cu->unit_items) {
        if (const auto* c = std::get_if<sv::syntax::ClassDecl>(&item.node);
            c != nullptr && c->name == "solve_expr_cls") {
          cls = c;
          break;
        }
      }
      EXPECT_TRUE(cls != nullptr && cls->constraints.size() == 1u);
      if (cls != nullptr && cls->constraints.size() == 1u) {
        const auto& citems = cls->constraints[0].items;
        EXPECT_TRUE(citems.size() == 2u);
        if (citems.size() == 2u) {
          const auto* fe = std::get_if<sv::syntax::AstForeachConstraint>(&citems[0].node);
          EXPECT_TRUE(fe != nullptr && fe->body.size() == 1u);
          if (fe != nullptr && fe->body.size() == 1u) {
            const auto* so = std::get_if<sv::syntax::AstSolveOrder>(&fe->body[0].node);
            EXPECT_TRUE(so != nullptr && so->before.size() == 1u && so->after.size() == 1u &&
                        so->before_exprs.size() == 1u && so->after_exprs.size() == 1u);
            if (so != nullptr && so->before_exprs.size() == 1u && so->after_exprs.size() == 1u) {
              EXPECT_TRUE(so->before_exprs[0] != nullptr);
              EXPECT_TRUE(so->after_exprs[0] != nullptr);
              const auto* b_idx = std::get_if<sv::syntax::IndexExpr>(&so->before_exprs[0]->node);
              const auto* a_idx = std::get_if<sv::syntax::IndexExpr>(&so->after_exprs[0]->node);
              EXPECT_TRUE(b_idx != nullptr && b_idx->base != nullptr && b_idx->index != nullptr);
              EXPECT_TRUE(a_idx != nullptr && a_idx->base != nullptr && a_idx->index != nullptr);
              if (b_idx != nullptr && b_idx->base != nullptr && b_idx->index != nullptr) {
                const auto* bb = std::get_if<sv::syntax::IdentExpr>(&b_idx->base->node);
                const auto* bi = std::get_if<sv::syntax::IdentExpr>(&b_idx->index->node);
                EXPECT_TRUE(bb != nullptr && bb->name == "arr");
                EXPECT_TRUE(bi != nullptr && bi->name == "j");
              }
              if (a_idx != nullptr && a_idx->base != nullptr && a_idx->index != nullptr) {
                const auto* ab = std::get_if<sv::syntax::IdentExpr>(&a_idx->base->node);
                const auto* ai = std::get_if<sv::syntax::IdentExpr>(&a_idx->index->node);
                EXPECT_TRUE(ab != nullptr && ab->name == "other");
                EXPECT_TRUE(ai != nullptr && ai->name == "j");
              }
            }
          }

          const auto* so2 = std::get_if<sv::syntax::AstSolveOrder>(&citems[1].node);
          EXPECT_TRUE(so2 != nullptr && so2->before_exprs.size() == 1u &&
                      so2->after_exprs.size() == 3u);
          if (so2 != nullptr && so2->before_exprs.size() == 1u && so2->after_exprs.size() == 3u) {
            const auto* outer_ix = std::get_if<sv::syntax::IndexExpr>(&so2->before_exprs[0]->node);
            EXPECT_TRUE(outer_ix != nullptr && outer_ix->base != nullptr &&
                        std::holds_alternative<sv::syntax::IndexExpr>(outer_ix->base->node));
            const auto* sl0 = std::get_if<sv::syntax::SliceExpr>(&so2->after_exprs[0]->node);
            EXPECT_TRUE(sl0 != nullptr && sl0->kind == sv::syntax::SliceKind::kConstRange);
            const auto* sl1 = std::get_if<sv::syntax::SliceExpr>(&so2->after_exprs[1]->node);
            EXPECT_TRUE(sl1 != nullptr && sl1->kind == sv::syntax::SliceKind::kIndexedPlus);
            const auto* call2 = std::get_if<sv::syntax::CallExpr>(&so2->after_exprs[2]->node);
            EXPECT_TRUE(call2 != nullptr && call2->callee != nullptr);
            if (call2 != nullptr && call2->callee != nullptr) {
              const auto* mem = std::get_if<sv::syntax::MemberExpr>(&call2->callee->node);
              EXPECT_TRUE(mem != nullptr && mem->member == "size");
            }
          }
        }
      }
    }
  }
}

void TestReplicateExprUnpackedArrayFlattening() {
  // Package and module elaboration of `{2{SUB}}`, `{E0, {2{SUB}}}`, `{2{E0, E2}}`, and `{0{SUB}}`.
  {
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    const std::string src = R"sv(
package rep_arr_pkg;
  typedef enum logic [3:0] { E0 = 4'h1, E1 = 4'h2, E2 = 4'h3 } op_t;
  localparam op_t SUB[3] = '{E0, E1, E2};
  localparam op_t ARR[6] = {2{SUB}};
  localparam op_t MIX[7] = {E0, {2{SUB}}};
  localparam op_t PAIRS[4] = {2{E0, E2}};
  localparam op_t ZMIX[1] = {E1, {0{SUB}}};
  localparam int PKG_ARR_0 = ARR[0];
  localparam int PKG_ARR_2 = ARR[2];
  localparam int PKG_ARR_3 = ARR[3];
  localparam int PKG_ARR_5 = ARR[5];
  localparam int PKG_MIX_0 = MIX[0];
  localparam int PKG_MIX_1 = MIX[1];
  localparam int PKG_MIX_4 = MIX[4];
  localparam int PKG_MIX_6 = MIX[6];
  localparam int PKG_PAIRS_3 = PAIRS[3];
  localparam int PKG_ZMIX_0 = ZMIX[0];
endpackage

module top_rep_arr;
  import rep_arr_pkg::*;
  localparam op_t MOD_SUB[3] = '{E2, E1, E0};
  localparam op_t MOD_ARR[6] = {2{MOD_SUB}};
  localparam op_t MOD_MIX[7] = {E0, {2{MOD_SUB}}};
  localparam int M_ARR_0 = MOD_ARR[0];
  localparam int M_ARR_3 = MOD_ARR[3];
  localparam int M_ARR_5 = MOD_ARR[5];
  localparam int M_MIX_0 = MOD_MIX[0];
  localparam int M_MIX_1 = MOD_MIX[1];
  localparam int M_MIX_6 = MOD_MIX[6];
  localparam int P_CHECK = PKG_ARR_5 + PKG_MIX_6 + PKG_PAIRS_3 + PKG_ZMIX_0;
endmodule
)sv";
    auto cu = sv::syntax::ParseSourceString(sm, "rep_arr_flat.sv", src, {}, {}, &diags);
    EXPECT_TRUE(cu.has_value());
    EXPECT_TRUE(!diags.HasErrors());
    if (cu.has_value()) {
      auto elab = sv::sema::Elaborate(
          *cu, {.top_module = "top_rep_arr", .sources = &sm, .diagnostics = &diags});
      EXPECT_TRUE(elab.has_value());
      EXPECT_TRUE(!diags.HasErrors());
      if (elab.has_value()) {
        auto check_pkg = [&](std::string_view name, uint64_t expected) {
          EXPECT_TRUE(elab->package_params.contains("rep_arr_pkg"));
          if (!elab->package_params.contains("rep_arr_pkg")) {
            return;
          }
          const auto& pmap = elab->package_params.at("rep_arr_pkg");
          EXPECT_TRUE(pmap.contains(std::string(name)));
          if (const auto it = pmap.find(std::string(name)); it != pmap.end()) {
            const auto* lv = std::get_if<sv::Logic4>(&it->second);
            EXPECT_TRUE(lv != nullptr && lv->ToU64() == std::optional<uint64_t>{expected});
          }
        };
        check_pkg("PKG_ARR_0", 1u);
        check_pkg("PKG_ARR_2", 3u);
        check_pkg("PKG_ARR_3", 1u);
        check_pkg("PKG_ARR_5", 3u);
        check_pkg("PKG_MIX_0", 1u);
        check_pkg("PKG_MIX_1", 1u);
        check_pkg("PKG_MIX_4", 1u);
        check_pkg("PKG_MIX_6", 3u);
        check_pkg("PKG_PAIRS_3", 3u);
        check_pkg("PKG_ZMIX_0", 2u);

        EXPECT_TRUE(!elab->roots.empty());
        if (!elab->roots.empty()) {
          const sv::sema::ElaboratedInstance& root = elab->roots[0];
          auto check_mod = [&](std::string_view name, uint64_t expected) {
            const sv::sema::ConstValue* cv = root.FindParam(std::string(name));
            EXPECT_TRUE(cv != nullptr);
            if (cv != nullptr) {
              const auto* lv = std::get_if<sv::Logic4>(cv);
              EXPECT_TRUE(lv != nullptr && lv->ToU64() == std::optional<uint64_t>{expected});
            }
          };
          check_mod("M_ARR_0", 3u);
          check_mod("M_ARR_3", 3u);
          check_mod("M_ARR_5", 1u);
          check_mod("M_MIX_0", 1u);
          check_mod("M_MIX_1", 3u);
          check_mod("M_MIX_6", 1u);
          check_mod("P_CHECK", 11u);
        }
      }
    }
  }

  // Element limit guard (> 4096 elements) fails cleanly without excessive allocation.
  {
    sv::syntax::SourceManager sm;
    sv::DiagnosticBag diags;
    const std::string src = R"sv(
module top_rep_limit;
  localparam int BASE[4] = '{1, 2, 3, 4};
  localparam int TOO_BIG[4100] = {1025{BASE}};
endmodule
)sv";
    auto cu = sv::syntax::ParseSourceString(sm, "rep_limit.sv", src, {}, {}, &diags);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      auto elab = sv::sema::Elaborate(
          *cu, {.top_module = "top_rep_limit", .sources = &sm, .diagnostics = &diags});
      EXPECT_TRUE(!elab.has_value() || diags.HasErrors());
    }
  }
}

void TestConfigurableConstFuncStepsAndGenerateIters() {
  // 1. Constant function exceeding legacy 4096 step cap succeeds with default 1048576 cap,
  //    and fails cleanly when a tight custom `max_const_func_steps` is set.
  {
    sv::syntax::SourceManager sm;
    const std::string src = R"sv(
package step_pkg;
  function automatic int sum_to(input int n);
    int acc;
    int i;
    acc = 0;
    for (i = 0; i < n; i = i + 1) begin
      acc = acc + i;
    end
    return acc;
  endfunction
  localparam int PKG_SUM = sum_to(3000);
endpackage

module top_steps;
  import step_pkg::*;
  localparam int MOD_SUM = sum_to(3000);
endmodule
)sv";
    auto cu = sv::syntax::ParseSourceString(sm, "const_steps.sv", src);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      sv::DiagnosticBag diags_ok;
      sv::sema::ElaborateOptions opts_ok;
      opts_ok.top_module = "top_steps";
      opts_ok.sources = &sm;
      opts_ok.diagnostics = &diags_ok;
      auto elab_ok = sv::sema::Elaborate(*cu, opts_ok);
      EXPECT_TRUE(elab_ok.has_value());
      EXPECT_TRUE(!diags_ok.HasErrors());
      if (elab_ok.has_value() && !elab_ok->roots.empty()) {
        const auto* v = elab_ok->roots[0].FindParam("MOD_SUM");
        EXPECT_TRUE(v != nullptr);
        if (v != nullptr) {
          const auto* lv = std::get_if<sv::Logic4>(v);
          EXPECT_TRUE(lv != nullptr && lv->ToU64() == std::optional<uint64_t>{4498500u});
        }
      }

      sv::DiagnosticBag diags_tight;
      sv::sema::ElaborateOptions opts_tight;
      opts_tight.top_module = "top_steps";
      opts_tight.max_const_func_steps = 100u;
      opts_tight.sources = &sm;
      opts_tight.diagnostics = &diags_tight;
      auto elab_tight = sv::sema::Elaborate(*cu, opts_tight);
      EXPECT_TRUE(!elab_tight.has_value() || diags_tight.HasErrors());
    }
  }

  // 2. Generate-for loop exceeding legacy 4096 iter cap succeeds with default 65536 cap,
  //    and fails cleanly when a tight custom `max_generate_iters` is set.
  {
    sv::syntax::SourceManager sm;
    const std::string src = R"sv(
module top_gen_iters #(parameter int COUNT = 5000);
  genvar i;
  generate
    for (i = 0; i < COUNT; i = i + 1) begin : g_loop
    end
  endgenerate
endmodule
)sv";
    auto cu = sv::syntax::ParseSourceString(sm, "gen_iters.sv", src);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      sv::DiagnosticBag diags_ok;
      sv::sema::ElaborateOptions opts_ok;
      opts_ok.top_module = "top_gen_iters";
      opts_ok.sources = &sm;
      opts_ok.diagnostics = &diags_ok;
      auto elab_ok = sv::sema::Elaborate(*cu, opts_ok);
      EXPECT_TRUE(elab_ok.has_value());
      EXPECT_TRUE(!diags_ok.HasErrors());

      sv::DiagnosticBag diags_tight;
      sv::sema::ElaborateOptions opts_tight;
      opts_tight.top_module = "top_gen_iters";
      opts_tight.max_generate_iters = 50u;
      opts_tight.sources = &sm;
      opts_tight.diagnostics = &diags_tight;
      auto elab_tight = sv::sema::Elaborate(*cu, opts_tight);
      EXPECT_TRUE(!elab_tight.has_value() || diags_tight.HasErrors());
    }
  }
}

void TestChildParamOverrideOrderAndPreviewScope() {
  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  const std::string src = R"sv(
package arr_fn_pkg;
  typedef int arr8_t[8];
  function automatic arr8_t f_arr();
    arr8_t r;
    for (int i = 0; i < 8; i = i + 1) begin
      r[i] = i + 10;
    end
    return r;
  endfunction
endpackage

module child_arr #(
  parameter int N = 4,
  localparam int M = N,
  parameter int Arr[M] = '{default: 0}
);
  localparam int A0 = Arr[0];
  localparam int A7 = Arr[7];
  localparam int SUM = A0 + A7;
endmodule

module child_body_arr;
  parameter int N = 2;
  typedef logic [7:0] elem_t;
  parameter elem_t ARR[N] = '{default: 8'h0};
  localparam int LAST = ARR[3];
endmodule

module top_child_ov;
  import arr_fn_pkg::*;
  localparam int N = 8;
  localparam int K = 2;

  // Out-of-order named override: `.Arr` listed before `.N(8)`.
  child_arr #(.Arr(f_arr()), .N(8)) u_ooo();

  // In-order override using parent `N` inside pattern while child `Arr[M]` resolves `M=8`.
  child_arr #(.N(8), .Arr('{N{32'sd1}})) u_rep();

  // Parent-scope isolation: parent `N` (=8) is evaluated in parent scope even when child
  // overrides `.N(8)` and parent expression references parent `K` (=2).
  child_arr #(.Arr('{K{32'sd3, 32'sd4, 32'sd5, 32'sd6}}), .N(8)) u_iso();

  // Body-parameter module without `#(...)` header port list, with interleaved typedef.
  child_body_arr #(.ARR('{8'h11, 8'h22, 8'h33, 8'h44}), .N(4)) u_body();
endmodule
)sv";
  auto cu = sv::syntax::ParseSourceString(sm, "child_param_ov.sv", src, {}, {}, &diags);
  EXPECT_TRUE(cu.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!cu.has_value()) {
    return;
  }
  sv::sema::ElaborateOptions opts;
  opts.top_module = "top_child_ov";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*cu, opts);
  EXPECT_TRUE(elab.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!elab.has_value() || elab->roots.empty()) {
    return;
  }

  auto find_child = [&](std::string_view name) -> const sv::sema::ElaboratedInstance* {
    for (const auto& ch : elab->roots[0].children) {
      if (ch.inst_name == name) {
        return &ch;
      }
    }
    return nullptr;
  };
  auto check_u64 = [&](const sv::sema::ElaboratedInstance* inst, std::string_view p, uint64_t exp) {
    EXPECT_TRUE(inst != nullptr);
    if (inst == nullptr) {
      return;
    }
    const auto* v = inst->FindParam(std::string(p));
    EXPECT_TRUE(v != nullptr);
    if (v != nullptr) {
      const auto* lv = std::get_if<sv::Logic4>(v);
      EXPECT_TRUE(lv != nullptr && lv->ToU64() == std::optional<uint64_t>{exp});
    }
  };

  check_u64(find_child("u_ooo"), "A0", 10u);
  check_u64(find_child("u_ooo"), "A7", 17u);
  check_u64(find_child("u_ooo"), "SUM", 27u);

  check_u64(find_child("u_rep"), "A0", 1u);
  check_u64(find_child("u_rep"), "A7", 1u);
  check_u64(find_child("u_rep"), "SUM", 2u);

  check_u64(find_child("u_iso"), "A0", 3u);
  check_u64(find_child("u_iso"), "A7", 6u);
  check_u64(find_child("u_iso"), "SUM", 9u);

  check_u64(find_child("u_body"), "LAST", 0x44u);
}

void TestNamedTypeParamArrayOverrides() {
  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  const std::string src = R"sv(
package type_ov_pkg;
  typedef logic [7:0] elem_t;
  typedef logic [7:0] unpacked_elem_t [0:1];
endpackage

module type_ov_child #(
  parameter type array_t = logic [7:0]
);
  localparam int BITS = $bits(array_t);
endmodule

module top_type_ov;
  type_ov_child #(.array_t(type_ov_pkg::elem_t [3:0])) u_1d();
  type_ov_child #(.array_t(type_ov_pkg::elem_t [3:0][7:0])) u_2d();
  type_ov_child #(.array_t(type_ov_pkg::elem_t [5])) u_sz();
  type_ov_child #(.array_t(type_ov_pkg::unpacked_elem_t [2:0])) u_unpacked();
endmodule
)sv";
  auto cu = sv::syntax::ParseSourceString(sm, "type_param_arr.sv", src, {}, {}, &diags);
  EXPECT_TRUE(cu.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!cu.has_value()) {
    return;
  }
  sv::sema::ElaborateOptions opts;
  opts.top_module = "top_type_ov";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*cu, opts);
  EXPECT_TRUE(elab.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!elab.has_value() || elab->roots.empty()) {
    return;
  }

  auto find_child = [&](std::string_view name) -> const sv::sema::ElaboratedInstance* {
    for (const auto& ch : elab->roots[0].children) {
      if (ch.inst_name == name) {
        return &ch;
      }
    }
    return nullptr;
  };
  auto check_bits = [&](std::string_view inst_name, uint64_t expected_bits) {
    const auto* ch = find_child(inst_name);
    EXPECT_TRUE(ch != nullptr);
    if (ch == nullptr) {
      return;
    }
    const auto* pv = ch->FindParam("BITS");
    EXPECT_TRUE(pv != nullptr);
    if (pv != nullptr) {
      const auto* lv = std::get_if<sv::Logic4>(pv);
      EXPECT_TRUE(lv != nullptr && lv->ToU64() == std::optional<uint64_t>{expected_bits});
    }
  };

  check_bits("u_1d", 32u);
  check_bits("u_2d", 256u);
  check_bits("u_sz", 40u);

  const auto* u_2d = find_child("u_2d");
  EXPECT_TRUE(u_2d != nullptr);
  if (u_2d != nullptr) {
    const auto* td = u_2d->FindTypedef("array_t");
    EXPECT_TRUE(td != nullptr);
    if (td != nullptr) {
      EXPECT_TRUE(td->width == 256u);
      EXPECT_TRUE(td->packed_dims.size() == 3u);
      if (td->packed_dims.size() == 3u) {
        EXPECT_TRUE(td->packed_dims[0].first == 3 && td->packed_dims[0].second == 0);
        EXPECT_TRUE(td->packed_dims[1].first == 7 && td->packed_dims[1].second == 0);
        EXPECT_TRUE(td->packed_dims[2].first == 7 && td->packed_dims[2].second == 0);
      }
    }
  }

  const auto* u_unp = find_child("u_unpacked");
  EXPECT_TRUE(u_unp != nullptr);
  if (u_unp != nullptr) {
    const auto* td = u_unp->FindTypedef("array_t");
    EXPECT_TRUE(td != nullptr);
    if (td != nullptr) {
      EXPECT_TRUE(td->unpacked_dims.size() == 2u);
      if (td->unpacked_dims.size() == 2u) {
        EXPECT_TRUE(td->unpacked_dims[0].count == 3u);
        EXPECT_TRUE(td->unpacked_dims[1].count == 2u);
      }
    }
  }
}

void TestPkgEnumVarImportAndMethods() {
  sv::syntax::SourceManager sm;
  sv::DiagnosticBag diags;
  const std::string src = R"sv(
package enum_var_pkg;
  typedef enum logic [2:0] {
    ST_IDLE = 3'd0,
    ST_RUN  = 3'd2,
    ST_DONE = 3'd5
  } state_e;
  state_e cur_state;
  localparam state_e INIT_ST = ST_RUN;
endpackage

module sub_explicit_imp;
  import enum_var_pkg::cur_state;
  localparam int EXP_NUM = cur_state.num();
  localparam int EXP_FIRST = cur_state.first();
  localparam int EXP_LAST = cur_state.last();
endmodule

module top_enum_methods;
  import enum_var_pkg::*;
  localparam int NUM_WC = cur_state.num();
  localparam int FIRST_WC = cur_state.first();
  localparam int LAST_WC = cur_state.last();
  localparam int QUAL_NUM = enum_var_pkg::cur_state.num();
  localparam int TYPE_NUM = state_e.num();
  localparam int NEXT_1 = INIT_ST.next();
  localparam int NEXT_WRAP = INIT_ST.next(2);
  localparam int PREV_1 = INIT_ST.prev();
  localparam int PREV_WRAP = INIT_ST.prev(2);
  localparam string NAME_RUN = INIT_ST.name();
  sub_explicit_imp u_exp();
endmodule
)sv";
  auto cu = sv::syntax::ParseSourceString(sm, "pkg_enum_var.sv", src, {}, {}, &diags);
  EXPECT_TRUE(cu.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!cu.has_value()) {
    return;
  }
  sv::sema::ElaborateOptions opts;
  opts.top_module = "top_enum_methods";
  opts.sources = &sm;
  opts.diagnostics = &diags;
  auto elab = sv::sema::Elaborate(*cu, opts);
  EXPECT_TRUE(elab.has_value());
  EXPECT_TRUE(!diags.HasErrors());
  if (!elab.has_value() || elab->roots.empty()) {
    return;
  }

  auto check_u64 = [&](const sv::sema::ElaboratedInstance& inst, std::string_view p, uint64_t exp) {
    const auto* v = inst.FindParam(std::string(p));
    EXPECT_TRUE(v != nullptr);
    if (v != nullptr) {
      const auto* lv = std::get_if<sv::Logic4>(v);
      EXPECT_TRUE(lv != nullptr && lv->ToU64() == std::optional<uint64_t>{exp});
    }
  };

  const auto& root = elab->roots[0];
  check_u64(root, "NUM_WC", 3u);
  check_u64(root, "FIRST_WC", 0u);
  check_u64(root, "LAST_WC", 5u);
  check_u64(root, "QUAL_NUM", 3u);
  check_u64(root, "TYPE_NUM", 3u);
  check_u64(root, "NEXT_1", 5u);
  check_u64(root, "NEXT_WRAP", 0u);
  check_u64(root, "PREV_1", 0u);
  check_u64(root, "PREV_WRAP", 5u);

  const auto* name_v = root.FindParam("NAME_RUN");
  EXPECT_TRUE(name_v != nullptr);
  if (name_v != nullptr) {
    const auto* sv_str = std::get_if<std::string>(name_v);
    EXPECT_TRUE(sv_str != nullptr && *sv_str == "ST_RUN");
  }

  EXPECT_TRUE(root.children.size() == 1u);
  if (!root.children.empty()) {
    check_u64(root.children[0], "EXP_NUM", 3u);
    check_u64(root.children[0], "EXP_FIRST", 0u);
    check_u64(root.children[0], "EXP_LAST", 5u);
  }
}

void TestLegacyCompatRelaxations() {
  // 1. IEEE §6.21 implicit-static procedural variable initializer: strict fails, compat passes.
  {
    sv::syntax::SourceManager sm;
    const std::string src = R"sv(
module top_imp_static;
  initial begin
    int x = 1;
  end
endmodule
)sv";
    auto cu = sv::syntax::ParseSourceString(sm, "imp_static.sv", src);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      sv::DiagnosticBag diags_strict;
      sv::sema::ElaborateOptions opts_strict;
      opts_strict.top_module = "top_imp_static";
      opts_strict.vcs_compat = false;
      opts_strict.sources = &sm;
      opts_strict.diagnostics = &diags_strict;
      auto elab_strict = sv::sema::Elaborate(*cu, opts_strict);
      EXPECT_TRUE(!elab_strict.has_value() || diags_strict.HasErrors());

      sv::DiagnosticBag diags_compat;
      sv::sema::ElaborateOptions opts_compat;
      opts_compat.top_module = "top_imp_static";
      opts_compat.vcs_compat = true;
      opts_compat.sources = &sm;
      opts_compat.diagnostics = &diags_compat;
      auto elab_compat = sv::sema::Elaborate(*cu, opts_compat);
      EXPECT_TRUE(elab_compat.has_value());
      EXPECT_TRUE(!diags_compat.HasErrors());
    }
  }

  // 2. IEEE §23.3.3.3 non-lvalue `inout` port connection: strict fails, compat passes.
  {
    sv::syntax::SourceManager sm;
    const std::string src = R"sv(
module sub_io(inout wire a);
endmodule

module top_io;
  sub_io u_io(.a(1'b0));
endmodule
)sv";
    auto cu = sv::syntax::ParseSourceString(sm, "non_lval_inout.sv", src);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      sv::DiagnosticBag diags_strict;
      sv::sema::ElaborateOptions opts_strict;
      opts_strict.top_module = "top_io";
      opts_strict.vcs_compat = false;
      opts_strict.sources = &sm;
      opts_strict.diagnostics = &diags_strict;
      auto elab_strict = sv::sema::Elaborate(*cu, opts_strict);
      EXPECT_TRUE(!elab_strict.has_value() || diags_strict.HasErrors());

      sv::DiagnosticBag diags_compat;
      sv::sema::ElaborateOptions opts_compat;
      opts_compat.top_module = "top_io";
      opts_compat.vcs_compat = true;
      opts_compat.sources = &sm;
      opts_compat.diagnostics = &diags_compat;
      auto elab_compat = sv::sema::Elaborate(*cu, opts_compat);
      EXPECT_TRUE(elab_compat.has_value());
      EXPECT_TRUE(!diags_compat.HasErrors());
    }
  }
}

void TestConstFuncBudgetDepthAndWidthWraparound() {
  // 1. Direct unbounded recursion aborts cleanly via `max_const_func_depth` (no stack overflow).
  {
    sv::syntax::SourceManager sm;
    const std::string src = R"sv(
module top_direct_rec;
  function automatic int inf_rec(input int n);
    return inf_rec(n + 1);
  endfunction
  localparam int R = inf_rec(0);
endmodule
)sv";
    auto cu = sv::syntax::ParseSourceString(sm, "direct_rec.sv", src);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      sv::DiagnosticBag diags;
      sv::sema::ElaborateOptions opts;
      opts.top_module = "top_direct_rec";
      opts.max_const_func_depth = 16u;
      opts.sources = &sm;
      opts.diagnostics = &diags;
      auto elab = sv::sema::Elaborate(*cu, opts);
      EXPECT_TRUE(!elab.has_value() || diags.HasErrors());
    }
  }

  // 2. Mutual recursion aborts cleanly via `max_const_func_depth` (no stack overflow).
  {
    sv::syntax::SourceManager sm;
    const std::string src = R"sv(
module top_mutual_rec;
  function automatic int ping(input int n);
    return pong(n + 1);
  endfunction
  function automatic int pong(input int n);
    return ping(n + 1);
  endfunction
  localparam int R = ping(0);
endmodule
)sv";
    auto cu = sv::syntax::ParseSourceString(sm, "mutual_rec.sv", src);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      sv::DiagnosticBag diags;
      sv::sema::ElaborateOptions opts;
      opts.top_module = "top_mutual_rec";
      opts.max_const_func_depth = 16u;
      opts.sources = &sm;
      opts.diagnostics = &diags;
      auto elab = sv::sema::Elaborate(*cu, opts);
      EXPECT_TRUE(!elab.has_value() || diags.HasErrors());
    }
  }

  // 3. Branching recursion shares a single step budget across the entire evaluation tree,
  //    so `max_const_func_steps` cannot be bypassed by shallow per-frame step counts.
  {
    sv::syntax::SourceManager sm;
    const std::string src = R"sv(
module top_branch_steps;
  function automatic int fib(input int n);
    if (n <= 1) begin
      return n;
    end
    return fib(n - 1) + fib(n - 2);
  endfunction
  localparam int F12 = fib(12);
endmodule
)sv";
    auto cu = sv::syntax::ParseSourceString(sm, "branch_steps.sv", src);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      // Generous step budget succeeds (`fib(12) == 144`).
      sv::DiagnosticBag diags_ok;
      sv::sema::ElaborateOptions opts_ok;
      opts_ok.top_module = "top_branch_steps";
      opts_ok.max_const_func_depth = 32u;
      opts_ok.max_const_func_steps = 100000u;
      opts_ok.sources = &sm;
      opts_ok.diagnostics = &diags_ok;
      auto elab_ok = sv::sema::Elaborate(*cu, opts_ok);
      EXPECT_TRUE(elab_ok.has_value());
      EXPECT_TRUE(!diags_ok.HasErrors());
      if (elab_ok.has_value() && !elab_ok->roots.empty()) {
        const auto* v = elab_ok->roots[0].FindParam("F12");
        EXPECT_TRUE(v != nullptr);
        if (v != nullptr) {
          const auto* lv = std::get_if<sv::Logic4>(v);
          EXPECT_TRUE(lv != nullptr && lv->ToU64() == std::optional<uint64_t>{144u});
        }
      }

      // Tight shared step budget aborts even though depth (12) < max_depth (32) and each frame
      // executes at most 3 statements.
      sv::DiagnosticBag diags_tight;
      sv::sema::ElaborateOptions opts_tight;
      opts_tight.top_module = "top_branch_steps";
      opts_tight.max_const_func_depth = 32u;
      opts_tight.max_const_func_steps = 50u;
      opts_tight.sources = &sm;
      opts_tight.diagnostics = &diags_tight;
      auto elab_tight = sv::sema::Elaborate(*cu, opts_tight);
      EXPECT_TRUE(!elab_tight.has_value() || diags_tight.HasErrors());
    }
  }

  // 4. Width-aware `i++` / `i--` wraparound and 2-state masking on `bit [3:0]` locals & exprs.
  {
    sv::syntax::SourceManager sm;
    const std::string src = R"sv(
module top_inc_wrap;
  function automatic bit [3:0] test_inc_wrap();
    bit [3:0] i = 4'd15;
    i++;
    return i;
  endfunction

  function automatic bit [3:0] test_dec_wrap();
    bit [3:0] i = 4'd0;
    i--;
    return i;
  endfunction

  function automatic int test_expr_inc();
    bit [3:0] i = 4'd15;
    bit [3:0] a;
    bit [3:0] b;
    a = i++;
    b = ++i;
    return int'(a) * 16 + int'(b);
  endfunction

  function automatic bit [3:0] test_two_state_mask();
    bit [3:0] x = 4'b10x1;
    return x;
  endfunction

  localparam int INC_W = test_inc_wrap();
  localparam int DEC_W = test_dec_wrap();
  localparam int EXPR_W = test_expr_inc();
  localparam int TWO_ST = test_two_state_mask();
endmodule
)sv";
    auto cu = sv::syntax::ParseSourceString(sm, "inc_wrap.sv", src);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      sv::DiagnosticBag diags;
      sv::sema::ElaborateOptions opts;
      opts.top_module = "top_inc_wrap";
      opts.sources = &sm;
      opts.diagnostics = &diags;
      auto elab = sv::sema::Elaborate(*cu, opts);
      EXPECT_TRUE(elab.has_value());
      EXPECT_TRUE(!diags.HasErrors());
      if (elab.has_value() && !elab->roots.empty()) {
        auto check_u64 = [&](std::string_view p, uint64_t exp) {
          const auto* v = elab->roots[0].FindParam(std::string(p));
          EXPECT_TRUE(v != nullptr);
          if (v != nullptr) {
            const auto* lv = std::get_if<sv::Logic4>(v);
            EXPECT_TRUE(lv != nullptr && lv->ToU64() == std::optional<uint64_t>{exp});
          }
        };
        check_u64("INC_W", 0u);
        check_u64("DEC_W", 15u);
        // a = 15 (post-inc wraps i to 0), b = 1 (pre-inc wraps 0 to 1) => 15*16 + 1 = 241.
        check_u64("EXPR_W", 241u);
        // 4'b10x1 masked to 2-state => 4'b1001 == 9.
        check_u64("TWO_ST", 9u);
      }
    }
  }

  // 5. `InferConstType` signedness/width propagation for `++`/`--` and `mut_env` forwarding
  //    through `CastExpr`, `TernaryExpr`, and constant function call arguments.
  {
    sv::syntax::SourceManager sm;
    const std::string src = R"sv(
module top_inc_signed_and_mut;
  function automatic int test_signed_cmp();
    int i = -1;
    return (i++) < 0;
  endfunction

  function automatic int test_byte_add();
    byte b = -1;
    int x = (b++) + 0;
    return x;
  endfunction

  function automatic int test_ashr();
    int i = -2;
    return (i++) >>> 1;
  endfunction

  function automatic int test_cast_mut();
    bit [3:0] i = 4'd15;
    int a = int'(i++);
    int b = const'(i++);
    return a * 100 + b * 10 + int'(i);
  endfunction

  function automatic int test_ternary_mut(input bit cond);
    int i = 10;
    int j = 20;
    int r = cond ? i++ : j++;
    return r * 10000 + i * 100 + j;
  endfunction

  function automatic int helper(input int v);
    return v * 3;
  endfunction

  function automatic int test_call_arg_mut();
    int i = 5;
    int r = helper(i++);
    return r * 10 + i;
  endfunction

  localparam int P_CMP = test_signed_cmp();
  localparam int P_BYTE = test_byte_add();
  localparam int P_ASHR = test_ashr();
  localparam int P_CAST = test_cast_mut();
  localparam int P_TERN_T = test_ternary_mut(1'b1);
  localparam int P_TERN_F = test_ternary_mut(1'b0);
  localparam int P_CALL = test_call_arg_mut();
endmodule
)sv";
    auto cu = sv::syntax::ParseSourceString(sm, "inc_signed_mut.sv", src);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      sv::DiagnosticBag diags;
      sv::sema::ElaborateOptions opts;
      opts.top_module = "top_inc_signed_and_mut";
      opts.sources = &sm;
      opts.diagnostics = &diags;
      auto elab = sv::sema::Elaborate(*cu, opts);
      EXPECT_TRUE(elab.has_value());
      EXPECT_TRUE(!diags.HasErrors());
      if (elab.has_value() && !elab->roots.empty()) {
        auto check_i64 = [&](std::string_view p, int64_t exp) {
          const auto* v = elab->roots[0].FindParam(std::string(p));
          EXPECT_TRUE(v != nullptr);
          if (v != nullptr) {
            const auto* lv = std::get_if<sv::Logic4>(v);
            EXPECT_TRUE(lv != nullptr);
            if (lv != nullptr) {
              const auto u = lv->Resize(64, lv->IsSigned()).ToU64();
              EXPECT_TRUE(u.has_value() && static_cast<int64_t>(*u) == exp);
            }
          }
        };
        check_i64("P_CMP", 1);
        check_i64("P_BYTE", -1);
        check_i64("P_ASHR", -1);
        // a = 15 (i wraps to 0), b = 0 (i becomes 1), final i = 1 => 1500 + 0 + 1 = 1501.
        check_i64("P_CAST", 1501);
        // cond=1: r=10, i=11, j=20 => 101120.
        check_i64("P_TERN_T", 101120);
        // cond=0: r=20, i=10, j=21 => 201021.
        check_i64("P_TERN_F", 201021);
        // helper(5) = 15, i = 6 => 156.
        check_i64("P_CALL", 156);
      }
    }
  }

  // 6. Negative tests: `pkg::P++`, `LOCALPARAM++`, and `ENUM_LIT++` must be rejected cleanly.
  {
    const std::pair<const char*, const char*> neg_cases[] = {
        {"pkg_param_inc.sv", R"sv(
package p_ro;
  localparam int P = 1;
endpackage
module top_ro;
  function automatic int f();
    return p_ro::P++;
  endfunction
  localparam int R = f();
endmodule
)sv"},
        {"localparam_inc.sv", R"sv(
module top_ro;
  localparam int LP = 2;
  function automatic int f();
    return LP++;
  endfunction
  localparam int R = f();
endmodule
)sv"},
        {"enum_lit_inc.sv", R"sv(
module top_ro;
  typedef enum int { E0 = 0, E1 = 1 } e_t;
  function automatic int f();
    return E0++;
  endfunction
  localparam int R = f();
endmodule
)sv"},
    };
    for (const auto& [fname, src] : neg_cases) {
      sv::syntax::SourceManager sm;
      auto cu = sv::syntax::ParseSourceString(sm, fname, src);
      EXPECT_TRUE(cu.has_value());
      if (cu.has_value()) {
        sv::DiagnosticBag diags;
        sv::sema::ElaborateOptions opts;
        opts.top_module = "top_ro";
        opts.sources = &sm;
        opts.diagnostics = &diags;
        auto elab = sv::sema::Elaborate(*cu, opts);
        EXPECT_TRUE(!elab.has_value() || diags.HasErrors());
      }
    }
  }
}

void TestGenerateScopedEnums() {
  auto find_gen_param_i64 = [](const sv::sema::GenerateContext* gctx,
                               std::string_view name) -> std::optional<int64_t> {
    if (gctx == nullptr) {
      return std::nullopt;
    }
    const auto it = gctx->params.find(std::string(name));
    if (it == gctx->params.end()) {
      return std::nullopt;
    }
    const auto* lv = std::get_if<sv::Logic4>(&it->second);
    if (lv == nullptr) {
      return std::nullopt;
    }
    const auto u = lv->Resize(64, lv->IsSigned()).ToU64();
    if (!u.has_value()) {
      return std::nullopt;
    }
    return static_cast<int64_t>(*u);
  };

  auto check_enum_param_type = [](const sv::sema::GenerateContext* gctx, std::string_view name,
                                  uint32_t expected_width, bool expected_signed) {
    EXPECT_TRUE(gctx != nullptr);
    if (gctx == nullptr) {
      return;
    }
    const auto it = gctx->param_types.find(std::string(name));
    EXPECT_TRUE(it != gctx->param_types.end());
    if (it != gctx->param_types.end()) {
      EXPECT_TRUE(it->second.kind == sv::syntax::BaseTypeKind::kEnum);
      EXPECT_TRUE(it->second.width == expected_width);
      EXPECT_TRUE(it->second.is_signed == expected_signed);
    }
  };

  // 1. `typedef enum { S0, S1 } st_e;` inside `if (COND) begin : g_blk ... end` used in
  //    `localparam`, `assign`, `always_comb`, and a generate-local function, with an untaken
  //    branch that must not leak enum literals.
  {
    const std::string src = R"sv(
module top_gen_typedef_enum #(parameter int COND = 1) (
  input logic sel,
  output logic [31:0] y_assign,
  output logic [31:0] y_comb
);
  if (COND) begin : g_blk
    typedef enum { S0, S1 } st_e;
    function automatic st_e next_st(input st_e cur);
      return (cur == S0) ? S1 : S0;
    endfunction
    localparam int LP_SUM = S0 + S1;
    localparam st_e LP_VAL = S1;
    localparam st_e LP_FN = next_st(S0);
    assign y_assign = sel ? S1 : S0;
    always_comb begin
      if (sel) begin
        y_comb = S1;
      end else begin
        y_comb = S0;
      end
    end
  end else begin : g_untaken
    typedef enum { S0 = 99, DEAD_ENUM = 42 } dead_e;
  end
endmodule
)sv";
    sv::syntax::SourceManager sm;
    auto cu = sv::syntax::ParseSourceString(sm, "gen_typedef_enum.sv", src);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      sv::DiagnosticBag diags;
      sv::sema::ElaborateOptions opts;
      opts.top_module = "top_gen_typedef_enum";
      opts.sources = &sm;
      opts.diagnostics = &diags;
      auto elab = sv::sema::Elaborate(*cu, opts);
      EXPECT_TRUE(elab.has_value());
      EXPECT_TRUE(!diags.HasErrors());
      if (elab.has_value() && !elab->roots.empty()) {
        const sv::sema::ElaboratedInstance& root = elab->roots[0];
        // Generate-scoped enum literals must not leak into module scope.
        EXPECT_TRUE(root.FindEnumConstant("S0") == nullptr);
        EXPECT_TRUE(root.FindEnumConstant("S1") == nullptr);
        EXPECT_TRUE(root.FindEnumConstant("DEAD_ENUM") == nullptr);
        EXPECT_TRUE(root.FindParam("S0") == nullptr);

        auto verify_gblk = [&](const sv::sema::GenerateContext* gctx) {
          EXPECT_TRUE(gctx != nullptr);
          if (gctx == nullptr) {
            return;
          }
          EXPECT_TRUE(gctx->prefix == "g_blk");
          EXPECT_TRUE(find_gen_param_i64(gctx, "S0") == std::optional<int64_t>{0});
          EXPECT_TRUE(find_gen_param_i64(gctx, "S1") == std::optional<int64_t>{1});
          EXPECT_TRUE(find_gen_param_i64(gctx, "LP_SUM") == std::optional<int64_t>{1});
          EXPECT_TRUE(find_gen_param_i64(gctx, "LP_VAL") == std::optional<int64_t>{1});
          EXPECT_TRUE(find_gen_param_i64(gctx, "LP_FN") == std::optional<int64_t>{1});
          EXPECT_TRUE(!gctx->params.contains("DEAD_ENUM"));
          check_enum_param_type(gctx, "S0", 32u, true);
          check_enum_param_type(gctx, "S1", 32u, true);
        };

        EXPECT_TRUE(root.AssignGenCtxs().size() == 1u);
        if (!root.AssignGenCtxs().empty()) {
          verify_gblk(root.AssignGenCtxs()[0].get());
        }
        EXPECT_TRUE(root.ProcessGenCtxs().size() == 1u);
        if (!root.ProcessGenCtxs().empty()) {
          verify_gblk(root.ProcessGenCtxs()[0].get());
        }
        EXPECT_TRUE(root.SubprogramGenCtxs().size() == 1u);
        if (!root.SubprogramGenCtxs().empty()) {
          verify_gblk(root.SubprogramGenCtxs()[0].get());
        }

        sv::DiagnosticBag rtl_diags;
        auto nl = sv::ir_rtl::LowerToNetlist(*elab, {}, &rtl_diags);
        EXPECT_TRUE(nl.has_value());
        EXPECT_TRUE(!rtl_diags.HasErrors());
      }
    }
  }

  // 2. `enum logic [1:0] { A = g + 1, B } v;` inside `for (genvar g = 0; g < 2; g++)` with
  //    a `genvar`-dependent value and a nested `if` generate block.
  {
    const std::string src = R"sv(
module top_gen_for_enum (
  input logic [1:0] sel,
  output logic [1:0] out_a [0:1],
  output logic [1:0] out_inner
);
  for (genvar g = 0; g < 2; g++) begin : g_lane
    enum logic [1:0] { A = g + 1, B } v;
    enum logic [1:0] { K0 = 2'd1, K1 = 2'd2 } w;
    localparam logic [1:0] LP_A = A;
    localparam logic [1:0] LP_B = B;
    assign v = sel[g] ? B : A;
    assign w = sel[g] ? K1 : K0;
    assign out_a[g] = v;
    if (g == 1) begin : g_hi
      typedef enum logic [1:0] { INNER = 2'd3 } inner_e;
      localparam logic [1:0] LP_INHERITED_A = A;
      localparam logic [1:0] LP_INHERITED_B = B;
      localparam logic [1:0] LP_INNER = INNER;
      assign out_inner = sel[1] ? INNER : A;
    end else begin : g_lo
      localparam logic [1:0] LP_LO_A = A;
      localparam logic [1:0] LP_LO_K = K1;
      logic [1:0] tmp_lo;
      assign tmp_lo = A;
    end
  end
endmodule
)sv";
    sv::syntax::SourceManager sm;
    auto cu = sv::syntax::ParseSourceString(sm, "gen_for_enum.sv", src);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      sv::DiagnosticBag diags;
      sv::sema::ElaborateOptions opts;
      opts.top_module = "top_gen_for_enum";
      opts.sources = &sm;
      opts.diagnostics = &diags;
      auto elab = sv::sema::Elaborate(*cu, opts);
      EXPECT_TRUE(elab.has_value());
      EXPECT_TRUE(!diags.HasErrors());
      if (elab.has_value() && !elab->roots.empty()) {
        const sv::sema::ElaboratedInstance& root = elab->roots[0];
        EXPECT_TRUE(root.FindEnumConstant("A") == nullptr);
        EXPECT_TRUE(root.FindEnumConstant("B") == nullptr);
        EXPECT_TRUE(root.FindEnumConstant("INNER") == nullptr);

        auto find_ctx_by_prefix = [&](std::string_view pfx) -> const sv::sema::GenerateContext* {
          for (const auto& gctx : root.AssignGenCtxs()) {
            if (gctx != nullptr && gctx->prefix == pfx) {
              return gctx.get();
            }
          }
          return nullptr;
        };

        const sv::sema::GenerateContext* lane0 = find_ctx_by_prefix("g_lane[0]");
        const sv::sema::GenerateContext* lane1 = find_ctx_by_prefix("g_lane[1]");
        const sv::sema::GenerateContext* lane0_lo = find_ctx_by_prefix("g_lane[0].g_lo");
        const sv::sema::GenerateContext* lane1_hi = find_ctx_by_prefix("g_lane[1].g_hi");
        EXPECT_TRUE(lane0 != nullptr);
        EXPECT_TRUE(lane1 != nullptr);
        EXPECT_TRUE(lane0_lo != nullptr);
        EXPECT_TRUE(lane1_hi != nullptr);

        if (lane0 != nullptr) {
          EXPECT_TRUE(find_gen_param_i64(lane0, "A") == std::optional<int64_t>{1});
          EXPECT_TRUE(find_gen_param_i64(lane0, "B") == std::optional<int64_t>{2});
          EXPECT_TRUE(find_gen_param_i64(lane0, "K0") == std::optional<int64_t>{1});
          EXPECT_TRUE(find_gen_param_i64(lane0, "K1") == std::optional<int64_t>{2});
          EXPECT_TRUE(find_gen_param_i64(lane0, "LP_A") == std::optional<int64_t>{1});
          EXPECT_TRUE(find_gen_param_i64(lane0, "LP_B") == std::optional<int64_t>{2});
          EXPECT_TRUE(!lane0->params.contains("INNER"));
          check_enum_param_type(lane0, "A", 2u, false);
          check_enum_param_type(lane0, "B", 2u, false);
        }
        if (lane1 != nullptr) {
          EXPECT_TRUE(find_gen_param_i64(lane1, "A") == std::optional<int64_t>{2});
          EXPECT_TRUE(find_gen_param_i64(lane1, "B") == std::optional<int64_t>{3});
          EXPECT_TRUE(find_gen_param_i64(lane1, "LP_A") == std::optional<int64_t>{2});
          EXPECT_TRUE(find_gen_param_i64(lane1, "LP_B") == std::optional<int64_t>{3});
          EXPECT_TRUE(!lane1->params.contains("INNER"));
          check_enum_param_type(lane1, "A", 2u, false);
          check_enum_param_type(lane1, "B", 2u, false);
        }
        if (lane0_lo != nullptr) {
          EXPECT_TRUE(find_gen_param_i64(lane0_lo, "A") == std::optional<int64_t>{1});
          EXPECT_TRUE(find_gen_param_i64(lane0_lo, "LP_LO_A") == std::optional<int64_t>{1});
          EXPECT_TRUE(find_gen_param_i64(lane0_lo, "LP_LO_K") == std::optional<int64_t>{2});
          EXPECT_TRUE(!lane0_lo->params.contains("INNER"));
        }
        if (lane1_hi != nullptr) {
          EXPECT_TRUE(find_gen_param_i64(lane1_hi, "A") == std::optional<int64_t>{2});
          EXPECT_TRUE(find_gen_param_i64(lane1_hi, "B") == std::optional<int64_t>{3});
          EXPECT_TRUE(find_gen_param_i64(lane1_hi, "INNER") == std::optional<int64_t>{3});
          EXPECT_TRUE(find_gen_param_i64(lane1_hi, "LP_INHERITED_A") == std::optional<int64_t>{2});
          EXPECT_TRUE(find_gen_param_i64(lane1_hi, "LP_INHERITED_B") == std::optional<int64_t>{3});
          EXPECT_TRUE(find_gen_param_i64(lane1_hi, "LP_INNER") == std::optional<int64_t>{3});
          check_enum_param_type(lane1_hi, "INNER", 2u, false);
        }

        sv::DiagnosticBag rtl_diags;
        auto nl = sv::ir_rtl::LowerToNetlist(*elab, {}, &rtl_diags);
        EXPECT_TRUE(nl.has_value());
        EXPECT_TRUE(!rtl_diags.HasErrors());
      }
    }
  }

  // 3. Sibling generate blocks declaring different values for the same enum literal name
  //    (`S0 = 1` vs `S0 = 2`) without collision/leakage, including `bind` parameter overrides
  //    and shadowing an outer module `localparam S0 = 99`.
  {
    const std::string src = R"sv(
module bind_chk #(parameter int VAL = 0) ();
endmodule

module sub_tgt ();
endmodule

module top_gen_sibling_enums (
  output logic [3:0] y_left,
  output logic [3:0] y_right
);
  localparam int S0 = 99;
  sub_tgt u_l ();
  sub_tgt u_r ();

  if (1) begin : g_left
    typedef enum logic [3:0] { S0 = 4'd1, S1 = 4'd5 } st_e;
    localparam logic [3:0] LP_S0 = S0;
    assign y_left = S0;
    bind u_l bind_chk #(.VAL(S0)) u_chk_l ();
  end

  if (1) begin : g_right
    typedef enum logic [3:0] { S0 = 4'd2, S1 = 4'd6 } st_e;
    localparam logic [3:0] LP_S0 = S0;
    assign y_right = S0;
    bind u_r bind_chk #(.VAL(S0)) u_chk_r ();
  end

  localparam int CHECK_OUTER_S0 = S0;
endmodule
)sv";
    sv::syntax::SourceManager sm;
    auto cu = sv::syntax::ParseSourceString(sm, "gen_sibling_enums.sv", src);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      sv::DiagnosticBag diags;
      sv::sema::ElaborateOptions opts;
      opts.top_module = "top_gen_sibling_enums";
      opts.sources = &sm;
      opts.diagnostics = &diags;
      auto elab = sv::sema::Elaborate(*cu, opts);
      EXPECT_TRUE(elab.has_value());
      EXPECT_TRUE(!diags.HasErrors());
      if (elab.has_value() && !elab->roots.empty()) {
        const sv::sema::ElaboratedInstance& root = elab->roots[0];
        EXPECT_TRUE(root.FindEnumConstant("S0") == nullptr);
        EXPECT_TRUE(root.FindEnumConstant("S1") == nullptr);

        auto inst_param_i64 = [](const sv::sema::ElaboratedInstance* inst,
                                 std::string_view pname) -> std::optional<int64_t> {
          if (inst == nullptr) {
            return std::nullopt;
          }
          const auto* pv = inst->FindParam(std::string(pname));
          if (pv == nullptr) {
            return std::nullopt;
          }
          const auto* lv = std::get_if<sv::Logic4>(pv);
          if (lv == nullptr) {
            return std::nullopt;
          }
          const auto u = lv->Resize(64, lv->IsSigned()).ToU64();
          return u.has_value() ? std::optional<int64_t>{static_cast<int64_t>(*u)} : std::nullopt;
        };

        EXPECT_TRUE(inst_param_i64(&root, "S0") == std::optional<int64_t>{99});
        EXPECT_TRUE(inst_param_i64(&root, "CHECK_OUTER_S0") == std::optional<int64_t>{99});

        const sv::sema::GenerateContext* left_ctx = nullptr;
        const sv::sema::GenerateContext* right_ctx = nullptr;
        for (const auto& gctx : root.AssignGenCtxs()) {
          if (gctx != nullptr && gctx->prefix == "g_left") {
            left_ctx = gctx.get();
          } else if (gctx != nullptr && gctx->prefix == "g_right") {
            right_ctx = gctx.get();
          }
        }
        EXPECT_TRUE(left_ctx != nullptr);
        EXPECT_TRUE(right_ctx != nullptr);
        if (left_ctx != nullptr) {
          EXPECT_TRUE(find_gen_param_i64(left_ctx, "S0") == std::optional<int64_t>{1});
          EXPECT_TRUE(find_gen_param_i64(left_ctx, "S1") == std::optional<int64_t>{5});
          EXPECT_TRUE(find_gen_param_i64(left_ctx, "LP_S0") == std::optional<int64_t>{1});
          check_enum_param_type(left_ctx, "S0", 4u, false);
        }
        if (right_ctx != nullptr) {
          EXPECT_TRUE(find_gen_param_i64(right_ctx, "S0") == std::optional<int64_t>{2});
          EXPECT_TRUE(find_gen_param_i64(right_ctx, "S1") == std::optional<int64_t>{6});
          EXPECT_TRUE(find_gen_param_i64(right_ctx, "LP_S0") == std::optional<int64_t>{2});
          check_enum_param_type(right_ctx, "S0", 4u, false);
        }

        // Verify bound checker instances received distinct generate-scoped enum values.
        const sv::sema::ElaboratedInstance* chk_l = nullptr;
        const sv::sema::ElaboratedInstance* chk_r = nullptr;
        std::vector<const sv::sema::ElaboratedInstance*> stack{&root};
        while (!stack.empty()) {
          const auto* cur = stack.back();
          stack.pop_back();
          if (cur->inst_name == "u_chk_l") {
            chk_l = cur;
          } else if (cur->inst_name == "u_chk_r") {
            chk_r = cur;
          }
          for (const auto& c : cur->children) {
            stack.push_back(&c);
          }
        }
        EXPECT_TRUE(chk_l != nullptr);
        EXPECT_TRUE(chk_r != nullptr);
        EXPECT_TRUE(inst_param_i64(chk_l, "VAL") == std::optional<int64_t>{1});
        EXPECT_TRUE(inst_param_i64(chk_r, "VAL") == std::optional<int64_t>{2});

        sv::DiagnosticBag rtl_diags;
        auto nl = sv::ir_rtl::LowerToNetlist(*elab, {}, &rtl_diags);
        EXPECT_TRUE(nl.has_value());
        EXPECT_TRUE(!rtl_diags.HasErrors());
      }
    }
  }

  // 4. Generate-local function must continue to shadow wildcard `import util_pkg::*;` per
  //    IEEE 1800-2023 §26.3 both before and after its lexical declaration, while non-shadowed
  //    package functions remain visible.
  {
    const std::string src = R"sv(
package util_pkg;
  function automatic int f();
    return 1;
  endfunction
  function automatic int g();
    return 7;
  endfunction
endpackage

module top_gen_func_shadow_wildcard (
  output logic [31:0] y
);
  if (1) begin : g_fn
    import util_pkg::*;
    localparam int Y = f();
    localparam int Z = g();
    function automatic int f();
      return 2;
    endfunction
    localparam int Y_AFTER = f();
    assign y = Y + Z + Y_AFTER;
  end
endmodule
)sv";
    sv::syntax::SourceManager sm;
    auto cu = sv::syntax::ParseSourceString(sm, "gen_func_shadow_wildcard.sv", src);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      sv::DiagnosticBag diags;
      sv::sema::ElaborateOptions opts;
      opts.top_module = "top_gen_func_shadow_wildcard";
      opts.sources = &sm;
      opts.diagnostics = &diags;
      auto elab = sv::sema::Elaborate(*cu, opts);
      EXPECT_TRUE(elab.has_value());
      EXPECT_TRUE(!diags.HasErrors());
      if (elab.has_value() && !elab->roots.empty()) {
        const sv::sema::ElaboratedInstance& root = elab->roots[0];
        EXPECT_TRUE(root.AssignGenCtxs().size() == 1u);
        if (!root.AssignGenCtxs().empty() && root.AssignGenCtxs()[0] != nullptr) {
          const sv::sema::GenerateContext* gctx = root.AssignGenCtxs()[0].get();
          EXPECT_TRUE(gctx->prefix == "g_fn");
          EXPECT_TRUE(find_gen_param_i64(gctx, "Y") == std::optional<int64_t>{2});
          EXPECT_TRUE(find_gen_param_i64(gctx, "Y_AFTER") == std::optional<int64_t>{2});
          EXPECT_TRUE(find_gen_param_i64(gctx, "Z") == std::optional<int64_t>{7});
        }
        sv::DiagnosticBag rtl_diags;
        auto nl = sv::ir_rtl::LowerToNetlist(*elab, {}, &rtl_diags);
        EXPECT_TRUE(nl.has_value());
        EXPECT_TRUE(!rtl_diags.HasErrors());
      }
    }
  }

  // 5. Nested generate `bind` must resolve innermost-wins across imports and untyped localparams:
  //    inner `import p_inner::*;` (`P = 42`) shadows outer `localparam int P = 1`, and inner
  //    untyped `localparam Q = 55` does not inherit outer `logic [3:0] Q`'s type.
  {
    const std::string src = R"sv(
package p_inner;
  localparam int P = 42;
endpackage

module bind_chk_nested #(parameter int VAL = 0) ();
endmodule

module sub_tgt_nested ();
endmodule

module top_gen_nested_bind_import;
  sub_tgt_nested u_t ();
  if (1) begin : g_outer
    localparam int P = 1;
    localparam logic [3:0] Q = 4'd3;
    if (1) begin : g_inner
      import p_inner::*;
      localparam Q = 55;
      bind u_t bind_chk_nested #(.VAL(P)) u_chk ();
      bind u_t bind_chk_nested #(.VAL(Q)) u_chk_q ();
    end
  end
endmodule
)sv";
    sv::syntax::SourceManager sm;
    auto cu = sv::syntax::ParseSourceString(sm, "gen_nested_bind_import.sv", src);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      sv::DiagnosticBag diags;
      sv::sema::ElaborateOptions opts;
      opts.top_module = "top_gen_nested_bind_import";
      opts.sources = &sm;
      opts.diagnostics = &diags;
      auto elab = sv::sema::Elaborate(*cu, opts);
      EXPECT_TRUE(elab.has_value());
      EXPECT_TRUE(!diags.HasErrors());
      if (elab.has_value() && !elab->roots.empty()) {
        const sv::sema::ElaboratedInstance& root = elab->roots[0];
        auto inst_param_i64 = [](const sv::sema::ElaboratedInstance* inst,
                                 std::string_view pname) -> std::optional<int64_t> {
          if (inst == nullptr) {
            return std::nullopt;
          }
          const auto* pv = inst->FindParam(std::string(pname));
          if (pv == nullptr) {
            return std::nullopt;
          }
          const auto* lv = std::get_if<sv::Logic4>(pv);
          if (lv == nullptr) {
            return std::nullopt;
          }
          const auto u = lv->Resize(64, lv->IsSigned()).ToU64();
          return u.has_value() ? std::optional<int64_t>{static_cast<int64_t>(*u)} : std::nullopt;
        };

        const sv::sema::ElaboratedInstance* chk_p = nullptr;
        const sv::sema::ElaboratedInstance* chk_q = nullptr;
        std::vector<const sv::sema::ElaboratedInstance*> stack{&root};
        while (!stack.empty()) {
          const auto* cur = stack.back();
          stack.pop_back();
          if (cur->inst_name == "u_chk") {
            chk_p = cur;
          } else if (cur->inst_name == "u_chk_q") {
            chk_q = cur;
          }
          for (const auto& c : cur->children) {
            stack.push_back(&c);
          }
        }
        EXPECT_TRUE(chk_p != nullptr);
        EXPECT_TRUE(chk_q != nullptr);
        EXPECT_TRUE(inst_param_i64(chk_p, "VAL") == std::optional<int64_t>{42});
        EXPECT_TRUE(inst_param_i64(chk_q, "VAL") == std::optional<int64_t>{55});
        for (const auto& ab : root.ActiveBinds()) {
          EXPECT_TRUE(!ab.bind_param_types.contains("Q"));
        }
      }
    }
  }

  // 6. Packed array of enum (`enum logic [1:0] { E0 = 2'd1, E1 = 2'd2 } [1:0] pa;`) and unpacked
  //    array of enum (`enum logic [1:0] { U0 = 2'd1, U1 = 2'd2 } ua[2];`) inside a generate block
  //    must bind scalar 2-bit enum literals in `GenerateContext` without leaking to module scope.
  {
    const std::string src = R"sv(
module top_gen_array_enums (
  input logic sel,
  output logic [1:0] y_pa,
  output logic [1:0] y_ua
);
  if (1) begin : g_arr
    enum logic [1:0] { E0 = 2'd1, E1 = 2'd2 } [1:0] pa;
    enum logic [1:0] { U0 = 2'd1, U1 = 2'd2 } ua[2];
    localparam logic [1:0] LP_E0 = E0;
    localparam logic [1:0] LP_E1 = E1;
    localparam logic [1:0] LP_U0 = U0;
    localparam logic [1:0] LP_U1 = U1;
    assign pa[0] = sel ? E1 : E0;
    assign pa[1] = E0;
    assign ua[0] = sel ? U1 : U0;
    assign ua[1] = U0;
    assign y_pa = pa[0];
    assign y_ua = ua[0];
  end
endmodule
)sv";
    sv::syntax::SourceManager sm;
    auto cu = sv::syntax::ParseSourceString(sm, "gen_array_enums.sv", src);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      sv::DiagnosticBag diags;
      sv::sema::ElaborateOptions opts;
      opts.top_module = "top_gen_array_enums";
      opts.sources = &sm;
      opts.diagnostics = &diags;
      auto elab = sv::sema::Elaborate(*cu, opts);
      EXPECT_TRUE(elab.has_value());
      EXPECT_TRUE(!diags.HasErrors());
      if (elab.has_value() && !elab->roots.empty()) {
        const sv::sema::ElaboratedInstance& root = elab->roots[0];
        EXPECT_TRUE(root.FindEnumConstant("E0") == nullptr);
        EXPECT_TRUE(root.FindEnumConstant("E1") == nullptr);
        EXPECT_TRUE(root.FindEnumConstant("U0") == nullptr);
        EXPECT_TRUE(root.FindEnumConstant("U1") == nullptr);

        const sv::sema::GenerateContext* gctx = nullptr;
        for (const auto& ctx : root.AssignGenCtxs()) {
          if (ctx != nullptr && ctx->prefix == "g_arr") {
            gctx = ctx.get();
            break;
          }
        }
        EXPECT_TRUE(gctx != nullptr);
        if (gctx != nullptr) {
          EXPECT_TRUE(find_gen_param_i64(gctx, "E0") == std::optional<int64_t>{1});
          EXPECT_TRUE(find_gen_param_i64(gctx, "E1") == std::optional<int64_t>{2});
          EXPECT_TRUE(find_gen_param_i64(gctx, "U0") == std::optional<int64_t>{1});
          EXPECT_TRUE(find_gen_param_i64(gctx, "U1") == std::optional<int64_t>{2});
          EXPECT_TRUE(find_gen_param_i64(gctx, "LP_E0") == std::optional<int64_t>{1});
          EXPECT_TRUE(find_gen_param_i64(gctx, "LP_E1") == std::optional<int64_t>{2});
          EXPECT_TRUE(find_gen_param_i64(gctx, "LP_U0") == std::optional<int64_t>{1});
          EXPECT_TRUE(find_gen_param_i64(gctx, "LP_U1") == std::optional<int64_t>{2});
          check_enum_param_type(gctx, "E0", 2u, false);
          check_enum_param_type(gctx, "E1", 2u, false);
          check_enum_param_type(gctx, "U0", 2u, false);
          check_enum_param_type(gctx, "U1", 2u, false);
          if (const auto it = gctx->param_types.find("E0"); it != gctx->param_types.end()) {
            EXPECT_TRUE(it->second.packed_dims.empty());
            EXPECT_TRUE(it->second.unpacked_dims.empty());
          }
          if (const auto it = gctx->param_types.find("U0"); it != gctx->param_types.end()) {
            EXPECT_TRUE(it->second.unpacked_dims.empty());
          }
        }

        bool found_pa = false;
        bool found_ua = false;
        for (const auto& s : root.Signals()) {
          if (s.name == "g_arr.pa") {
            found_pa = true;
            EXPECT_TRUE(s.type.width == 4u);
            EXPECT_TRUE(s.unpacked_dims.empty());
          } else if (s.name == "g_arr.ua") {
            found_ua = true;
            EXPECT_TRUE(s.type.width == 2u);
            EXPECT_TRUE(s.unpacked_dims.size() == 1u);
          }
        }
        EXPECT_TRUE(found_pa);
        EXPECT_TRUE(found_ua);

        sv::DiagnosticBag rtl_diags;
        auto nl = sv::ir_rtl::LowerToNetlist(*elab, {}, &rtl_diags);
        EXPECT_TRUE(nl.has_value());
        EXPECT_TRUE(!rtl_diags.HasErrors());
      }
    }
  }
}

void TestPhase2StreamACompileElabWins() {
  // 1. Non-error diagnostics (`$warning`/`$info`) must NOT disable intra-run `InstanceBodyCache`
  //    across repeated identical module instances, while never poisoning cross-run
  //    `PartitionedElabCache` (even on `body_cache_` hits like `u1`..`u3`).
  {
    const std::string src = R"sv(
module warn_leaf #(parameter int W = 8) (
  input  logic [W-1:0] a,
  output logic [W-1:0] y
);
  $warning("warn_leaf width=%0d", W);
  $info("warn_leaf info=%0d", W);
  assign y = a;
endmodule

module top_body_cache_warn (
  input  logic [7:0] in0, in1, in2, in3,
  output logic [7:0] out0, out1, out2, out3
);
  warn_leaf #(.W(8)) u0 (.a(in0), .y(out0));
  warn_leaf #(.W(8)) u1 (.a(in1), .y(out1));
  warn_leaf #(.W(8)) u2 (.a(in2), .y(out2));
  warn_leaf #(.W(8)) u3 (.a(in3), .y(out3));
endmodule
)sv";
    sv::syntax::SourceManager sm;
    auto cu = sv::syntax::ParseSourceString(sm, "body_cache_warn.sv", src);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      sv::DiagnosticBag diags;
      sv::sema::PartitionedElabCache part_cache;
      sv::sema::ElaborateOptions opts;
      opts.top_module = "top_body_cache_warn";
      opts.sources = &sm;
      opts.diagnostics = &diags;
      opts.partition_cache = &part_cache;
      auto elab = sv::sema::Elaborate(*cu, opts);
      EXPECT_TRUE(elab.has_value());
      EXPECT_TRUE(!diags.HasErrors());
      bool saw_warn = false;
      bool saw_note = false;
      for (const sv::Diagnostic& d : diags.Diagnostics()) {
        if (d.code == sv::DiagnosticCode::kElabSeverityTask) {
          if (d.severity == sv::DiagnosticSeverity::kWarning) {
            saw_warn = true;
          } else if (d.severity == sv::DiagnosticSeverity::kNote) {
            saw_note = true;
          }
        }
      }
      EXPECT_TRUE(saw_warn);
      EXPECT_TRUE(saw_note);
      if (elab.has_value() && !elab->roots.empty()) {
        EXPECT_TRUE(elab->canonical_body_hits >= 3u);
        const auto& children = elab->roots[0].children;
        EXPECT_TRUE(children.size() == 4u);
        if (children.size() == 4u) {
          const auto* b0 = children[0].canonical_body.get();
          EXPECT_TRUE(b0 != nullptr);
          EXPECT_TRUE(children[1].canonical_body.get() == b0);
          EXPECT_TRUE(children[2].canonical_body.get() == b0);
          EXPECT_TRUE(children[3].canonical_body.get() == b0);
        }
      }

      // Second elaboration with the same `PartitionedElabCache` must NOT silently swallow
      // diagnostics from warning-bearing partitions (even for `u1`..`u3` that hit `body_cache_`),
      // so cross-run policy tightening like `-Werror` still observes them.
      EXPECT_TRUE(part_cache.Size() == 0u);
      sv::DiagnosticBag diags2;
      sv::DiagnosticFilter werror_filter;
      werror_filter.warnings_as_errors = true;
      diags2.SetFilter(werror_filter);
      opts.diagnostics = &diags2;
      auto elab2 = sv::sema::Elaborate(*cu, opts);
      (void)elab2;
      EXPECT_TRUE(diags2.HasErrors());
    }
  }

  // 2. `defparam` changing a child port width on 1 of 2 identical parent instances must still
  //    trigger `kWarnPortWidthMismatch` (`W3507`) even though both parents share `canonical_body`.
  {
    const std::string src = R"sv(
module leaf_w #(parameter int W = 8) (
  input logic [W-1:0] d
);
endmodule

module mid_w;
  logic [7:0] bus;
  leaf_w #(.W(8)) u_l (.d(bus));
endmodule

module top_defparam_width;
  mid_w u_m0 ();
  mid_w u_m1 ();
  defparam top_defparam_width.u_m1.u_l.W = 16;
endmodule
)sv";
    sv::syntax::SourceManager sm;
    auto cu = sv::syntax::ParseSourceString(sm, "defparam_width_warn.sv", src);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      sv::DiagnosticBag diags;
      sv::sema::ElaborateOptions opts;
      opts.top_module = "top_defparam_width";
      opts.sources = &sm;
      opts.diagnostics = &diags;
      auto elab = sv::sema::Elaborate(*cu, opts);
      EXPECT_TRUE(elab.has_value());
      EXPECT_TRUE(!diags.HasErrors());
      if (elab.has_value() && !elab->roots.empty()) {
        const auto& root = elab->roots[0];
        EXPECT_TRUE(root.children.size() == 2u);
        if (root.children.size() == 2u) {
          EXPECT_TRUE(root.children[0].canonical_body.get() ==
                      root.children[1].canonical_body.get());
          EXPECT_TRUE(root.children[0].children.size() == 1u);
          EXPECT_TRUE(root.children[1].children.size() == 1u);
          if (root.children[0].children.size() == 1u && root.children[1].children.size() == 1u) {
            EXPECT_TRUE(root.children[0].children[0].canonical_body.get() !=
                        root.children[1].children[0].canonical_body.get());
          }
        }
      }
      bool saw_port_width_warn = false;
      for (const sv::Diagnostic& d : diags.Diagnostics()) {
        if (d.code == sv::DiagnosticCode::kWarnPortWidthMismatch) {
          saw_port_width_warn = true;
        }
      }
      EXPECT_TRUE(saw_port_width_warn);
    }
  }

  // 3. Multi-instance module-targeted `bind`, instance-array `bind` (`u_sub[1]`), generate-prefix
  //    `bind`, wide fanout array `bind` (>= 32 children), chained `bind` targeting an instance
  //    created by an earlier `bind`, and >8 port binding indexing.
  {
    const std::string src = R"sv(
module sub_b #(parameter int ID = 0) (
  input logic clk,
  input logic p0, p1, p2, p3, p4, p5, p6, p7, p8, p9
);
endmodule

module mon_a #(parameter int TAG = 0) (
  input logic clk
);
endmodule

module mon_b #(parameter int TAG = 0) (
  input logic clk
);
endmodule

module top_bind_paths (
  input logic clk
);
  logic s0, s1, s2, s3, s4, s5, s6, s7, s8, s9;
  sub_b #(.ID(1)) u_sub [0:2] (
    .clk(clk), .p0(s0), .p1(s1), .p2(s2), .p3(s3), .p4(s4),
    .p5(s5), .p6(s6), .p7(s7), .p8(s8), .p9(s9)
  );
  sub_b #(.ID(2)) u_big [0:39] (
    .clk(clk), .p0(s0), .p1(s1), .p2(s2), .p3(s3), .p4(s4),
    .p5(s5), .p6(s6), .p7(s7), .p8(s8), .p9(s9)
  );
  generate
    for (genvar i = 0; i < 2; ++i) begin : g_blk
      sub_b #(.ID(10 + i)) u_g (
        .clk(clk), .p0(s0), .p1(s1), .p2(s2), .p3(s3), .p4(s4),
        .p5(s5), .p6(s6), .p7(s7), .p8(s8), .p9(s9)
      );
    end
  endgenerate

  bind sub_b mon_a #(.TAG(1)) u_mon_all (.clk(clk));
  bind top_bind_paths.u_sub[1] mon_b #(.TAG(2)) u_mon_arr1 (.clk(clk));
  bind top_bind_paths.g_blk[0].u_g mon_b #(.TAG(3)) u_mon_g0 (.clk(clk));
  bind top_bind_paths.u_sub[1].u_mon_all mon_b #(.TAG(4)) u_mon_chained (.clk(clk));
  bind top_bind_paths.u_big[37] mon_b #(.TAG(5)) u_mon_big37 (.clk(clk));
  bind top_bind_paths.u_big[37].u_mon_all mon_b #(.TAG(6)) u_mon_big37_chain (.clk(clk));
endmodule
)sv";
    sv::syntax::SourceManager sm;
    auto cu = sv::syntax::ParseSourceString(sm, "bind_path_segments.sv", src);
    EXPECT_TRUE(cu.has_value());
    if (cu.has_value()) {
      sv::DiagnosticBag diags;
      sv::sema::ElaborateOptions opts;
      opts.top_module = "top_bind_paths";
      opts.sources = &sm;
      opts.diagnostics = &diags;
      auto elab = sv::sema::Elaborate(*cu, opts);
      EXPECT_TRUE(elab.has_value());
      EXPECT_TRUE(!diags.HasErrors());
      if (elab.has_value() && !elab->roots.empty()) {
        auto find_inst = [](const sv::sema::ElaboratedInstance& root,
                            std::string_view full_path) -> const sv::sema::ElaboratedInstance* {
          auto dfs = [&](const sv::sema::ElaboratedInstance& cur,
                         auto& self) -> const sv::sema::ElaboratedInstance* {
            if (cur.full_path == full_path) {
              return &cur;
            }
            for (const auto& ch : cur.children) {
              if (const auto* f = self(ch, self); f != nullptr) {
                return f;
              }
            }
            return nullptr;
          };
          return dfs(root, dfs);
        };
        auto check_tag = [&](std::string_view path, int64_t expected_tag) {
          const auto* inst = find_inst(elab->roots[0], path);
          EXPECT_TRUE(inst != nullptr);
          if (inst != nullptr) {
            EXPECT_TRUE(inst->is_bind);
            const auto* pv = inst->FindParam("TAG");
            EXPECT_TRUE(pv != nullptr);
            if (pv != nullptr) {
              if (const auto* lv = std::get_if<sv::Logic4>(pv); lv != nullptr) {
                const auto u = lv->Resize(64, lv->IsSigned()).ToU64();
                EXPECT_TRUE(u.has_value() && static_cast<int64_t>(*u) == expected_tag);
              } else {
                EXPECT_TRUE(false);
              }
            }
          }
        };

        // Module-targeted bind attached to all 45 `sub_b` instances.
        check_tag("top_bind_paths.u_sub[0].u_mon_all", 1);
        check_tag("top_bind_paths.u_sub[1].u_mon_all", 1);
        check_tag("top_bind_paths.u_sub[2].u_mon_all", 1);
        check_tag("top_bind_paths.g_blk[0].u_g.u_mon_all", 1);
        check_tag("top_bind_paths.g_blk[1].u_g.u_mon_all", 1);
        check_tag("top_bind_paths.u_big[37].u_mon_all", 1);

        // Instance-array, generate-prefix, wide-array, and chained binds.
        check_tag("top_bind_paths.u_sub[1].u_mon_arr1", 2);
        check_tag("top_bind_paths.g_blk[0].u_g.u_mon_g0", 3);
        check_tag("top_bind_paths.u_sub[1].u_mon_all.u_mon_chained", 4);
        check_tag("top_bind_paths.u_big[37].u_mon_big37", 5);
        check_tag("top_bind_paths.u_big[37].u_mon_all.u_mon_big37_chain", 6);

        // Verify indexed >8-port bindings resolved cleanly on `u_sub[0]`.
        const auto* sub0 = find_inst(elab->roots[0], "top_bind_paths.u_sub[0]");
        EXPECT_TRUE(sub0 != nullptr);
        if (sub0 != nullptr) {
          EXPECT_TRUE(sub0->port_bindings.size() == 11u);
        }
      }
    }
  }
}

}  // namespace

int main() {
  TestSharedJson();
  TestCheckedRangeSpan();
  TestLogic4ParseSvLiteralHardening();
  TestLinterNullArgAndStmtWalk();
  TestLspStrictJsonParsing();
  TestKdbDeserializationHardening();
  TestSemaReplicateAndBitsAndExprType();
  TestDesignGraphDrivers();
  TestCApiFixes();
  TestHierarchicalParamOverridesAndTypeCasting();
  TestRangelessSignedUnsignedParamOverridesAndRealSafety();
  TestRecoveringTimescaleTargetRaii();
  TestPragmaProtectCrossFileNoBleed();
  TestGenerateLexicalScoping();
  TestNestedIsolatedAndPkgImportClassSpecializationDiscovery();
  TestStructWideClassParamsAndRealPatternCoercion();
  TestWave2BHotPathCorrectness();
  TestBindEnumNestedPkgCollisionAndSolveExprs();
  TestReplicateExprUnpackedArrayFlattening();
  TestConfigurableConstFuncStepsAndGenerateIters();
  TestChildParamOverrideOrderAndPreviewScope();
  TestNamedTypeParamArrayOverrides();
  TestPkgEnumVarImportAndMethods();
  TestLegacyCompatRelaxations();
  TestConstFuncBudgetDepthAndWidthWraparound();
  TestGenerateScopedEnums();
  TestPhase2StreamACompileElabWins();
  if (g_failures != 0) {
    std::fprintf(stderr, "hardening_regression_test: %d failure(s)\n", g_failures);
    return 1;
  }
  std::printf("hardening_regression_test: ALL PASSED\n");
  return 0;
}
