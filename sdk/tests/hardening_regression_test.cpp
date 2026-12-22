/// @file
/// @brief Targeted regression tests for Layer-0 JSON/range-span utilities and hardening bug fixes.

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
        const auto& params = elab->roots[0].params;
        auto find_p = [&](std::string_view nm) -> uint64_t {
          for (const auto& [k, v] : params) {
            if (k == nm) {
              if (const auto* lv = std::get_if<sv::Logic4>(&v); lv != nullptr) {
                return lv->ToU64().value_or(0u);
              }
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
    const auto it = inst->params.find(std::string(name));
    EXPECT_TRUE(it != inst->params.end());
    if (it == inst->params.end()) {
      return;
    }
    const auto* lv = std::get_if<sv::Logic4>(&it->second);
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
    const auto it = inst->params.find(std::string(name));
    EXPECT_TRUE(it != inst->params.end());
    if (it == inst->params.end()) {
      return;
    }
    const auto* sv_str = std::get_if<std::string>(&it->second);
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
    const auto it = inst->params.find(std::string(name));
    EXPECT_TRUE(it != inst->params.end());
    if (it == inst->params.end()) {
      return;
    }
    const auto* lv = std::get_if<sv::Logic4>(&it->second);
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
    const auto it = top_i->params.find("RT");
    EXPECT_TRUE(it != top_i->params.end());
    if (it != top_i->params.end()) {
      const auto* dv = std::get_if<double>(&it->second);
      EXPECT_TRUE(dv != nullptr && *dv == 2.5);
    }
    // Huge real override on packed parameter safely saturates without UB.
    const auto hit = top_i->params.find("HUGE_PACKED");
    EXPECT_TRUE(hit != top_i->params.end());
    if (hit != top_i->params.end()) {
      const auto* lv = std::get_if<sv::Logic4>(&hit->second);
      EXPECT_TRUE(lv != nullptr && lv->Width() == 8u && !lv->IsSigned());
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
  if (g_failures != 0) {
    std::fprintf(stderr, "hardening_regression_test: %d failure(s)\n", g_failures);
    return 1;
  }
  std::printf("hardening_regression_test: ALL PASSED\n");
  return 0;
}
