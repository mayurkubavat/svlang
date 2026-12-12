#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "sv/base/cancel.hpp"
#include "sv/base/diagnostic.hpp"
#include "sv/base/error.hpp"
#include "sv/base/vfs.hpp"
#include "sv/lint/linter.hpp"
#include "sv/refactor/atomic_change.hpp"
#include "sv/syntax/ast.hpp"
#include "sv/syntax/lexer.hpp"
#include "sv/syntax/parser.hpp"
#include "sv/syntax/rewriter.hpp"
#include "sv/syntax/source.hpp"

namespace {

int g_failures = 0;

void Check(bool cond, const char* expr, int line) {
  if (!cond) {
    std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
    ++g_failures;
  }
}

#define TEST_CHECK(x) Check(static_cast<bool>(x), #x, __LINE__)

bool HasConflictReason(const sv::refactor::ChangePreview& preview, std::string_view reason) {
  for (const auto& c : preview.conflicts) {
    if (c.reason == reason) {
      return true;
    }
  }
  return false;
}

bool HasRule(const sv::lint::LintResult& r, std::string_view id) {
  for (const auto& f : r.findings) {
    if (f.rule_id == id) {
      return true;
    }
  }
  return false;
}

void TestMultiFilePreviewDiffJsonAndAtomicApply() {
  sv::VfsOverlay vfs;
  const std::string src_b =
      "module b(input logic clk, input logic d, output reg q);\n"
      "  always_ff @(posedge clk) q <= d;\n"
      "endmodule\n";
  const std::string src_a =
      "module a(input logic x, output reg y);\n"
      "  assign y = x;\n"
      "endmodule\n";

  vfs.SetFile("rtl/b.sv", src_b, sv::Durability::kMedium, 1);
  vfs.SetFile("rtl/a.sv", src_a, sv::Durability::kLow, 1);

  sv::refactor::AtomicChange change("replace-reg-with-logic");
  // Deliberately add edits in reverse path order (`rtl/b.sv` before `./rtl/a.sv`).
  const size_t pos_b = src_b.find("reg");
  const size_t pos_a = src_a.find("reg");
  TEST_CHECK(pos_b != std::string::npos);
  TEST_CHECK(pos_a != std::string::npos);

  change.AddEdit(sv::refactor::FileEdit{
      .path = "rtl/b.sv",
      .byte_offset = static_cast<uint32_t>(pos_b),
      .byte_length = 3,
      .replacement = "logic",
      .safety = sv::lint::FixSafety::kSafe,
      .rule_id = "SVL-BAN-001",
      .rationale = "Replace legacy reg with logic",
  });
  change.AddEdit(sv::refactor::FileEdit{
      .path = "./rtl/a.sv",
      .byte_offset = static_cast<uint32_t>(pos_a),
      .byte_length = 3,
      .replacement = "logic",
      .safety = sv::lint::FixSafety::kSafe,
      .rule_id = "SVL-BAN-001",
      .rationale = "Replace legacy reg with logic",
  });

  TEST_CHECK(change.Title() == "replace-reg-with-logic");
  TEST_CHECK(change.Edits().size() == 2);

  // Dry-run preview against immutable snapshot.
  const auto snap_before = vfs.Freeze(1);
  const auto preview_res = change.Preview(*snap_before);
  TEST_CHECK(preview_res.has_value());
  if (!preview_res.has_value()) {
    return;
  }
  TEST_CHECK(preview_res->ok);
  TEST_CHECK(preview_res->conflicts.empty());
  TEST_CHECK(preview_res->files.size() == 2);
  // Deterministic lexicographical ordering by normalized path.
  TEST_CHECK(preview_res->files[0].path == "rtl/a.sv");
  TEST_CHECK(preview_res->files[1].path == "rtl/b.sv");
  TEST_CHECK(preview_res->files[0].applied_edits == 1);
  TEST_CHECK(preview_res->files[1].applied_edits == 1);
  TEST_CHECK(preview_res->files[0].syntax_valid_before);
  TEST_CHECK(preview_res->files[0].syntax_valid_after);
  TEST_CHECK(preview_res->files[1].syntax_valid_before);
  TEST_CHECK(preview_res->files[1].syntax_valid_after);
  TEST_CHECK(preview_res->files[0].unified_diff.find("--- a/rtl/a.sv") != std::string::npos);
  TEST_CHECK(preview_res->files[0].unified_diff.find("+module a(input logic x, output logic y);") !=
             std::string::npos);
  TEST_CHECK(preview_res->combined_unified_diff.find("--- a/rtl/a.sv") != std::string::npos);
  TEST_CHECK(preview_res->combined_unified_diff.find("--- a/rtl/b.sv") != std::string::npos);

  // Verify RFC 8259 JSON summary structure.
  const std::string json = preview_res->ToJson();
  TEST_CHECK(json.find("\"ok\": true") != std::string::npos);
  TEST_CHECK(json.find("\"title\": \"replace-reg-with-logic\"") != std::string::npos);
  TEST_CHECK(json.find("\"path\": \"rtl/a.sv\"") != std::string::npos);
  TEST_CHECK(json.find("\"path\": \"rtl/b.sv\"") != std::string::npos);
  TEST_CHECK(json.find("\"conflicts\": []") != std::string::npos);

  // Commit atomically to VFS at revision 2.
  const auto apply_res = change.ApplyToVfs(vfs, 2);
  TEST_CHECK(apply_res.has_value());
  if (!apply_res.has_value()) {
    return;
  }
  TEST_CHECK(apply_res->ok);

  const auto entry_a = vfs.GetEntry("rtl/a.sv");
  const auto entry_b = vfs.GetEntry("rtl/b.sv");
  TEST_CHECK(entry_a.has_value() && entry_a->content != nullptr);
  TEST_CHECK(entry_b.has_value() && entry_b->content != nullptr);
  if (entry_a.has_value() && entry_a->content != nullptr) {
    TEST_CHECK(entry_a->content->find("output logic y") != std::string::npos);
    TEST_CHECK(entry_a->modified_at == 2);
    TEST_CHECK(entry_a->durability == sv::Durability::kLow);
  }
  if (entry_b.has_value() && entry_b->content != nullptr) {
    TEST_CHECK(entry_b->content->find("output logic q") != std::string::npos);
    TEST_CHECK(entry_b->modified_at == 2);
    // Original durability tier must be preserved on update.
    TEST_CHECK(entry_b->durability == sv::Durability::kMedium);
  }
}

void TestOverlapConflictAndAtomicRollback() {
  sv::VfsOverlay vfs;
  const std::string src_clean =
      "module clean(input logic a, output reg y); assign y = a; endmodule\n";
  const std::string src_bad =
      "module overlap_m(input logic a, output reg y); assign y = a; endmodule\n";
  vfs.SetFile("clean.sv", src_clean, sv::Durability::kLow, 1);
  vfs.SetFile("overlap.sv", src_bad, sv::Durability::kLow, 1);

  const uint64_t hash_before = vfs.Freeze(1)->TreeHash();

  sv::refactor::AtomicChange change("overlap-tx");
  // Valid edit on clean.sv.
  const size_t clean_pos = src_clean.find("reg");
  TEST_CHECK(clean_pos != std::string::npos);
  change.AddEdit(sv::refactor::FileEdit{
      .path = "clean.sv",
      .byte_offset = static_cast<uint32_t>(clean_pos),
      .byte_length = 3,
      .replacement = "logic",
      .rule_id = "SVL-BAN-001",
  });

  // Two overlapping edits on overlap.sv covering "output reg".
  const size_t overlap_pos = src_bad.find("output reg");
  TEST_CHECK(overlap_pos != std::string::npos);
  change.AddEdit(sv::refactor::FileEdit{
      .path = "overlap.sv",
      .byte_offset = static_cast<uint32_t>(overlap_pos),
      .byte_length = 10,
      .replacement = "output logic",
      .rule_id = "RULE-A",
  });
  change.AddEdit(sv::refactor::FileEdit{
      .path = "overlap.sv",
      .byte_offset = static_cast<uint32_t>(overlap_pos + 7),
      .byte_length = 3,
      .replacement = "wire",
      .rule_id = "RULE-B",
  });

  const auto res = change.ApplyToVfs(vfs, 2);
  TEST_CHECK(res.has_value());
  if (!res.has_value()) {
    return;
  }
  TEST_CHECK(!res->ok);
  TEST_CHECK(HasConflictReason(*res, "overlap"));

  // VFS MUST remain completely untouched (even `clean.sv` must not be modified).
  const auto snap_after = vfs.Freeze(1);
  TEST_CHECK(snap_after->TreeHash() == hash_before);
  const auto clean_entry = vfs.GetEntry("clean.sv");
  TEST_CHECK(clean_entry.has_value() && clean_entry->content != nullptr &&
             *clean_entry->content == src_clean && clean_entry->modified_at == 1);
  const auto bad_entry = vfs.GetEntry("overlap.sv");
  TEST_CHECK(bad_entry.has_value() && bad_entry->content != nullptr &&
             *bad_entry->content == src_bad && bad_entry->modified_at == 1);
}

void TestMacroCallDropRejection() {
  sv::VfsOverlay vfs;
  const std::string macro_src = "module m; initial `MY_MAC(a); endmodule\n";
  vfs.SetFile("macro.sv", macro_src, sv::Durability::kLow, 1);
  const uint64_t hash_before = vfs.Freeze(1)->TreeHash();

  const size_t mac_pos = macro_src.find("`MY_MAC(a);");
  TEST_CHECK(mac_pos != std::string::npos);

  sv::refactor::AtomicChange drop_change("drop-macro");
  drop_change.AddEdit(sv::refactor::FileEdit{
      .path = "macro.sv",
      .byte_offset = static_cast<uint32_t>(mac_pos),
      .byte_length = 11,
      .replacement = "foo(a);",
      .rule_id = "SVL-STY-001",
  });

  const auto rejected = drop_change.ApplyToVfs(vfs, 2);
  TEST_CHECK(rejected.has_value());
  if (rejected.has_value()) {
    TEST_CHECK(!rejected->ok);
    TEST_CHECK(HasConflictReason(*rejected, "drops_macro_call"));
    TEST_CHECK(rejected->ToJson().find("\"drops_macro_call\"") != std::string::npos);
  }
  TEST_CHECK(vfs.Freeze(1)->TreeHash() == hash_before);

  // Preserving the macro invocation passes macro guard.
  sv::refactor::AtomicChange keep_change("keep-macro");
  keep_change.AddEdit(sv::refactor::FileEdit{
      .path = "macro.sv",
      .byte_offset = static_cast<uint32_t>(mac_pos),
      .byte_length = 11,
      .replacement = "`MY_MAC(b);",
      .rule_id = "SVL-STY-001",
  });
  sv::refactor::PreviewOptions opts;
  opts.verify_parse = false;  // Undefined macro cannot preprocess standalone.
  const auto kept = keep_change.Preview(*vfs.Freeze(1), opts);
  TEST_CHECK(kept.has_value() && kept->ok);
}

void TestSpeculativeParseVerificationRejectsBrokenSyntax() {
  sv::VfsOverlay vfs;
  const std::string valid_src =
      "module alu(input logic [7:0] a, input logic [7:0] b, output logic [7:0] y);\n"
      "  assign y = a + b;\n"
      "endmodule\n";
  vfs.SetFile("alu.sv", valid_src, sv::Durability::kLow, 1);
  const uint64_t hash_before = vfs.Freeze(1)->TreeHash();

  // Edit that corrupts valid syntax (`assign y = a + b;` -> `assign y = + ;`).
  const size_t assign_pos = valid_src.find("assign y = a + b;");
  TEST_CHECK(assign_pos != std::string::npos);

  sv::refactor::AtomicChange bad_change("corrupt-syntax");
  bad_change.AddEdit(sv::refactor::FileEdit{
      .path = "alu.sv",
      .byte_offset = static_cast<uint32_t>(assign_pos),
      .byte_length = 17,
      .replacement = "assign y = @@@ broken syntax",
      .rule_id = "TEST-SYN-001",
  });

  const auto res = bad_change.ApplyToVfs(vfs, 2);
  TEST_CHECK(res.has_value());
  if (!res.has_value()) {
    return;
  }
  TEST_CHECK(!res->ok);
  TEST_CHECK(HasConflictReason(*res, "introduces_parse_error"));
  TEST_CHECK(res->files.size() == 1);
  if (!res->files.empty()) {
    TEST_CHECK(res->files[0].syntax_valid_before);
    TEST_CHECK(!res->files[0].syntax_valid_after);
  }
  // VFS must remain completely untouched.
  TEST_CHECK(vfs.Freeze(1)->TreeHash() == hash_before);
}

void TestFromLintFindingsRoundTripAndSafetyConflicts() {
  sv::VfsOverlay vfs;
  const std::string src =
      "module m(input logic clk, input logic d, output reg q);\n"
      "  always_ff @(posedge clk) begin\n"
      "    q <= d;\n"
      "  end\n"
      "endmodule\n";
  vfs.SetFile("m.sv", src, sv::Durability::kLow, 1);

  const auto lint_before = sv::lint::LintBuffer("m.sv", src);
  TEST_CHECK(HasRule(lint_before, "SVL-BAN-001"));

  sv::lint::FixApplyOptions fix_opts;
  fix_opts.unsafe_ok = false;
  fix_opts.only_rules = {"SVL-BAN-*"};

  const auto change = sv::refactor::AtomicChange::FromLintFindings("m.sv", lint_before.findings,
                                                                   fix_opts, "lint-ban-fix");
  TEST_CHECK(!change.Edits().empty());
  TEST_CHECK(change.Title() == "lint-ban-fix");

  const auto apply_res = change.ApplyToVfs(vfs, 2);
  TEST_CHECK(apply_res.has_value());
  if (!apply_res.has_value()) {
    return;
  }
  TEST_CHECK(apply_res->ok);
  TEST_CHECK(apply_res->files.size() == 1);
  TEST_CHECK(apply_res->files[0].syntax_valid_before);
  TEST_CHECK(apply_res->files[0].syntax_valid_after);

  const auto updated_entry = vfs.GetEntry("m.sv");
  TEST_CHECK(updated_entry.has_value() && updated_entry->content != nullptr);
  if (updated_entry.has_value() && updated_entry->content != nullptr) {
    TEST_CHECK(updated_entry->content->find("output logic q") != std::string::npos);
    const auto lint_after = sv::lint::LintBuffer("m.sv", *updated_entry->content);
    TEST_CHECK(!HasRule(lint_after, "SVL-BAN-001"));
  }

  // Verify unsafe, display-only, out-of-bounds, and file-not-found conflicts.
  sv::refactor::AtomicChange conflict_bundle("policy-checks");
  conflict_bundle.AddEdit(sv::refactor::FileEdit{
      .path = "missing.sv",
      .byte_offset = 0,
      .byte_length = 1,
      .replacement = "x",
      .rule_id = "R-MISS",
  });
  conflict_bundle.AddEdit(sv::refactor::FileEdit{
      .path = "m.sv",
      .byte_offset = 0,
      .byte_length = 6,
      .replacement = "module",
      .safety = sv::lint::FixSafety::kUnsafe,
      .rule_id = "R-UNSAFE",
  });
  conflict_bundle.AddEdit(sv::refactor::FileEdit{
      .path = "m.sv",
      .byte_offset = 0,
      .byte_length = 6,
      .replacement = "module",
      .safety = sv::lint::FixSafety::kDisplayOnly,
      .rule_id = "R-DISPLAY",
  });
  conflict_bundle.AddEdit(sv::refactor::FileEdit{
      .path = "m.sv",
      .byte_offset = 99999,
      .byte_length = 5,
      .replacement = "x",
      .rule_id = "R-OOB",
  });

  const auto policy_preview = conflict_bundle.Preview(*vfs.Freeze(2));
  TEST_CHECK(policy_preview.has_value());
  if (policy_preview.has_value()) {
    TEST_CHECK(!policy_preview->ok);
    TEST_CHECK(HasConflictReason(*policy_preview, "file_not_found"));
    TEST_CHECK(HasConflictReason(*policy_preview, "unsafe_disallowed"));
    TEST_CHECK(HasConflictReason(*policy_preview, "display_only"));
    TEST_CHECK(HasConflictReason(*policy_preview, "out_of_bounds"));
  }
}

void TestCancellationReturnsCancelled() {
  sv::VfsOverlay vfs;
  const std::string src = "module c(input logic a, output reg y); assign y = a; endmodule\n";
  vfs.SetFile("c.sv", src, sv::Durability::kLow, 1);
  const uint64_t hash_before = vfs.Freeze(1)->TreeHash();

  sv::refactor::AtomicChange change("cancel-me");
  const size_t pos = src.find("reg");
  TEST_CHECK(pos != std::string::npos);
  change.AddEdit(sv::refactor::FileEdit{
      .path = "c.sv",
      .byte_offset = static_cast<uint32_t>(pos),
      .byte_length = 3,
      .replacement = "logic",
      .rule_id = "SVL-BAN-001",
  });

  sv::CancellationSource cancel_src;
  cancel_src.Cancel(sv::CancelReason::kUserRequested);
  const sv::CancellationToken token = cancel_src.Token();

  const auto preview_res = change.Preview(*vfs.Freeze(1), {}, token);
  TEST_CHECK(!preview_res.has_value());
  if (!preview_res.has_value()) {
    TEST_CHECK(preview_res.error().code == sv::ErrorCode::kCancelled);
  }

  const auto apply_res = change.ApplyToVfs(vfs, 2, {}, token);
  TEST_CHECK(!apply_res.has_value());
  if (!apply_res.has_value()) {
    TEST_CHECK(apply_res.error().code == sv::ErrorCode::kCancelled);
  }
  TEST_CHECK(vfs.Freeze(1)->TreeHash() == hash_before);
}

std::filesystem::path FindCorpusFile(std::string_view rel_path) {
  std::vector<std::filesystem::path> roots;
#ifdef SVLANG_REPO_ROOT
  roots.emplace_back(SVLANG_REPO_ROOT);
#endif
  if (const char* env_root = std::getenv("SVLANG_REPO_ROOT");
      env_root != nullptr && env_root[0] != '\0') {
    roots.emplace_back(env_root);
  }
  roots.push_back(std::filesystem::current_path());
  const std::filesystem::path this_file(__FILE__);
  if (this_file.has_parent_path()) {
    // sdk/tests/refactor_test.cpp -> repo root is 2 parents up from sdk/tests.
    roots.push_back(this_file.parent_path().parent_path().parent_path());
  }
  for (const auto& root : roots) {
    const std::filesystem::path candidate = root / rel_path;
    std::error_code ec;
    if (std::filesystem::exists(candidate, ec) && !ec) {
      return candidate;
    }
  }
  return {};
}

void TestLosslessRoundTripComplexSvAndCorpus() {
  const std::string complex_src =
      "/* Leading block comment\n"
      " * spanning multiple lines with\ttabs\n"
      " */\n"
      "`timescale 1ns/1ps\n"
      "`define ADD_ONE(x) \\\n"
      "  ((x) + 8 'h 01)\n"
      "`ifdef ENABLE_EXTRA\n"
      "  // conditional branch comment\n"
      "`endif\n"
      "module complex_rtl #(\n"
      "\tparameter int WIDTH = 8\n"
      ") (\n"
      "\tinput  logic             clk,   // clock input\n"
      "\tinput  logic [WIDTH-1:0] \\bus[0] ,\n"
      "\toutput logic [WIDTH-1:0] dout   /* inline block comment */\n"
      ");\n"
      "  localparam string MSG = \"hello\\n\\\"sv\\\"\\t\\\\path\";\n"
      "  localparam string MULTI = \"\"\"line_a\n"
      "line_b\"\"\";\n"
      "  (* full_case, parallel_case *)\n"
      "  always_ff @(posedge clk) begin\n"
      "    dout <= `ADD_ONE(\\bus[0] );\n"
      "  end\n"
      "endmodule : complex_rtl\n"
      "// trailing EOF comment without newline";

  // 1. SourceManager + LexLossless + PrintLossless byte-exact round-trip.
  sv::syntax::SourceManager sm;
  const uint32_t fid = sm.AddBuffer("complex_rtl.sv", complex_src);
  const auto lossless_res = sv::syntax::LexLossless(sm, fid);
  TEST_CHECK(lossless_res.has_value());
  if (lossless_res.has_value()) {
    TEST_CHECK(!lossless_res->tokens.empty());
    TEST_CHECK(!lossless_res->trailing_trivia.empty());
    TEST_CHECK(lossless_res->trailing_trivia.find("trailing EOF comment") != std::string::npos);
    const std::string printed = sv::syntax::PrintLossless(*lossless_res);
    TEST_CHECK(printed == complex_src);
  }

  // 2. String-overload LexLossless + PrintTokensLossless direct verification.
  const auto lossless_str = sv::syntax::LexLossless(complex_src);
  TEST_CHECK(lossless_str.has_value());
  if (lossless_str.has_value()) {
    TEST_CHECK(sv::syntax::PrintLossless(*lossless_str) == complex_src);
    TEST_CHECK(sv::syntax::PrintTokensLossless(lossless_str->tokens,
                                               lossless_str->trailing_trivia) == complex_src);
  }

  // 3. Raw LexBuffer(..., {.capture_trivia = true}) + PrintTokensLossless (with EOF token intact).
  const auto raw_toks =
      sv::syntax::LexBuffer(sm, fid, 0, 0, nullptr, sv::syntax::LexOptions{.capture_trivia = true});
  TEST_CHECK(raw_toks.has_value());
  if (raw_toks.has_value()) {
    TEST_CHECK(sv::syntax::PrintTokensLossless(*raw_toks) == complex_src);
  }

  // 4. Real industrial RTL corpus file byte-exact lossless round-trip when present on disk.
  const std::filesystem::path ibex_alu = FindCorpusFile("references/corpus/ibex/rtl/ibex_alu.sv");
  if (!ibex_alu.empty()) {
    std::ifstream ifs(ibex_alu, std::ios::binary);
    TEST_CHECK(ifs.good());
    std::ostringstream oss;
    oss << ifs.rdbuf();
    const std::string file_text = oss.str();
    TEST_CHECK(!file_text.empty());

    sv::syntax::SourceManager corpus_sm;
    const uint32_t corpus_fid = corpus_sm.AddBuffer(ibex_alu.string(), file_text);
    const auto corpus_lex = sv::syntax::LexLossless(corpus_sm, corpus_fid);
    TEST_CHECK(corpus_lex.has_value());
    if (corpus_lex.has_value()) {
      TEST_CHECK(sv::syntax::PrintLossless(*corpus_lex) == file_text);
    }
  }
}

void TestSyntaxRewriterRenameIdentifier() {
  const std::string src =
      "`define data_bus 8'hFF\n"
      "`ifdef data_bus\n"
      "module m(\n"
      "  input  logic [7:0] data_bus, // data_bus in line comment\n"
      "  output logic [7:0] out_bus   /* data_bus in block comment */\n"
      ");\n"
      "  localparam string TAG = \"data_bus\";\n"
      "  assign out_bus = data_bus & `data_bus;\n"
      "endmodule\n"
      "`endif\n";

  sv::syntax::SourceManager sm;
  auto parsed = sv::syntax::ParseSourceString(sm, "rename_id.sv", src);
  TEST_CHECK(parsed.has_value());
  if (!parsed.has_value()) {
    return;
  }

  sv::syntax::SyntaxRewriter rw(*parsed, src);
  // Reject invalid identifiers (e.g., IEEE 1800-2023 keyword).
  TEST_CHECK(!rw.RenameIdentifier("data_bus", "logic").has_value());
  TEST_CHECK(!rw.RenameIdentifier("data_bus", "1bad").has_value());

  const auto st = rw.RenameIdentifier("data_bus", "payload_bus");
  TEST_CHECK(st.has_value());
  TEST_CHECK(rw.Edits().size() == 2u);

  const auto rewritten = rw.ApplyToString(src);
  TEST_CHECK(rewritten.has_value());
  if (!rewritten.has_value()) {
    return;
  }

  // Identifiers renamed cleanly.
  TEST_CHECK(rewritten->find("input  logic [7:0] payload_bus,") != std::string::npos);
  TEST_CHECK(rewritten->find("assign out_bus = payload_bus & `data_bus;") != std::string::npos);
  // Comments, string literals, macro names, and macro invocations remain untouched.
  TEST_CHECK(rewritten->find("`define data_bus 8'hFF") != std::string::npos);
  TEST_CHECK(rewritten->find("`ifdef data_bus") != std::string::npos);
  TEST_CHECK(rewritten->find("// data_bus in line comment") != std::string::npos);
  TEST_CHECK(rewritten->find("/* data_bus in block comment */") != std::string::npos);
  TEST_CHECK(rewritten->find("localparam string TAG = \"data_bus\";") != std::string::npos);
}

void TestSyntaxRewriterInsertModulePort() {
  const std::string src =
      "module alu_unit #(\n"
      "  parameter int WIDTH = 8\n"
      ") (\n"
      "  input  logic             clk_i, // system clock\n"
      "  input  logic [WIDTH-1:0] a_i,   // operand A\n"
      "  output logic [WIDTH-1:0] y_o    // ALU result\n"
      "  // end of port list\n"
      ");\n"
      "  always_ff @(posedge clk_i) begin\n"
      "    y_o <= a_i;\n"
      "  end\n"
      "endmodule\n";

  sv::syntax::SourceManager sm;
  auto parsed = sv::syntax::ParseSourceString(sm, "alu_unit.sv", src);
  TEST_CHECK(parsed.has_value());
  if (!parsed.has_value()) {
    return;
  }

  sv::syntax::SyntaxRewriter rw(*parsed, src);
  TEST_CHECK(!rw.InsertModulePort("missing_mod", "input logic en_i").has_value());
  TEST_CHECK(rw.InsertModulePort("alu_unit", "input  logic             en_i").has_value());

  const auto rewritten = rw.ApplyToString(src);
  TEST_CHECK(rewritten.has_value());
  if (!rewritten.has_value()) {
    return;
  }

  // Inline comment stays on y_o, new port inserted with matching 2-space indent, trailing comment
  // preserved before closing paren.
  TEST_CHECK(rewritten->find("  output logic [WIDTH-1:0] y_o,    // ALU result\n"
                             "  input  logic             en_i\n"
                             "  // end of port list\n"
                             ");") != std::string::npos);

  // Verify rewritten SV parses cleanly and now declares 4 ports including `en_i`.
  sv::syntax::SourceManager sm_after;
  sv::DiagnosticBag diags_after;
  auto parsed_after =
      sv::syntax::ParseSourceString(sm_after, "alu_unit.sv", *rewritten, {}, {}, &diags_after);
  TEST_CHECK(parsed_after.has_value() && !diags_after.HasErrors());
  if (parsed_after.has_value()) {
    TEST_CHECK(parsed_after->modules.size() == 1u);
    TEST_CHECK(parsed_after->modules[0].ports.size() == 4u);
    TEST_CHECK(parsed_after->modules[0].ports[3].name == "en_i");
  }

  // Single-line ANSI header and empty ANSI header cases.
  const std::string compact_src =
      "module leaf(input logic a, output logic y);\n"
      "  assign y = a;\n"
      "endmodule\n"
      "module empty_m();\n"
      "endmodule\n";
  sv::syntax::SourceManager sm2;
  auto parsed2 = sv::syntax::ParseSourceString(sm2, "compact.sv", compact_src);
  TEST_CHECK(parsed2.has_value());
  if (parsed2.has_value()) {
    sv::syntax::SyntaxRewriter rw2(*parsed2, compact_src);
    TEST_CHECK(rw2.InsertModulePort("leaf", "input logic en").has_value());
    TEST_CHECK(rw2.InsertModulePort("empty_m", "input logic clk").has_value());
    const auto out2 = rw2.ApplyToString(compact_src);
    TEST_CHECK(out2.has_value());
    if (out2.has_value()) {
      TEST_CHECK(out2->find("module leaf(input logic a, output logic y, input logic en);") !=
                 std::string::npos);
      TEST_CHECK(out2->find("module empty_m(input logic clk);") != std::string::npos);
    }
  }
}

void TestSyntaxRewriterRenameModuleParam() {
  const std::string src =
      "module sub_mod #(parameter int WIDTH = 8) (input logic [WIDTH-1:0] d);\n"
      "endmodule\n"
      "module dut_core #(\n"
      "  parameter int WIDTH = 8,\n"
      "  parameter int DEPTH = 16\n"
      ") (\n"
      "  input  logic             clk,\n"
      "  input  logic [WIDTH-1:0] din,\n"
      "  output logic [WIDTH-1:0] dout\n"
      ");\n"
      "  // WIDTH comment stays untouched\n"
      "  localparam int MASK = (1 << WIDTH) - 1;\n"
      "  localparam string NAME = \"WIDTH\";\n"
      "  logic [WIDTH-1:0] q;\n"
      "  sub_mod #(.WIDTH(WIDTH)) u_sub (.d(din));\n"
      "  always_ff @(posedge clk) q <= din;\n"
      "  assign dout = q;\n"
      "endmodule\n";

  sv::syntax::SourceManager sm;
  auto parsed = sv::syntax::ParseSourceString(sm, "params.sv", src);
  TEST_CHECK(parsed.has_value());
  if (!parsed.has_value()) {
    return;
  }

  sv::syntax::SyntaxRewriter rw(*parsed, src);
  TEST_CHECK(!rw.RenameModuleParam("dut_core", "NO_SUCH_PARAM", "X").has_value());
  TEST_CHECK(rw.RenameModuleParam("dut_core", "WIDTH", "DATA_W").has_value());

  const auto rewritten = rw.ApplyToString(src);
  TEST_CHECK(rewritten.has_value());
  if (!rewritten.has_value()) {
    return;
  }

  // `sub_mod` outside `dut_core` must remain untouched.
  TEST_CHECK(rewritten->find("module sub_mod #(parameter int WIDTH = 8)") != std::string::npos);
  // `dut_core` parameter declaration and internal references renamed.
  TEST_CHECK(rewritten->find("  parameter int DATA_W = 8,") != std::string::npos);
  TEST_CHECK(rewritten->find("  input  logic [DATA_W-1:0] din,") != std::string::npos);
  TEST_CHECK(rewritten->find("  output logic [DATA_W-1:0] dout") != std::string::npos);
  TEST_CHECK(rewritten->find("  localparam int MASK = (1 << DATA_W) - 1;") != std::string::npos);
  TEST_CHECK(rewritten->find("  logic [DATA_W-1:0] q;") != std::string::npos);
  // Named child override preserves `.WIDTH(` while renaming argument `(DATA_W)`.
  TEST_CHECK(rewritten->find("  sub_mod #(.WIDTH(DATA_W)) u_sub (.d(din));") != std::string::npos);
  // Comment and string literal remain untouched.
  TEST_CHECK(rewritten->find("// WIDTH comment stays untouched") != std::string::npos);
  TEST_CHECK(rewritten->find("localparam string NAME = \"WIDTH\";") != std::string::npos);
}

void TestSyntaxRewriterReplaceSpanGuardsAndAtomicChangeBridge() {
  const std::string src =
      "module pipe #(\n"
      "  parameter int W = 8\n"
      ") (\n"
      "  input  logic         clk,\n"
      "  input  logic [W-1:0] d,\n"
      "  output logic [W-1:0] q  // registered output\n"
      ");\n"
      "  logic [W-1:0] stage0;\n"
      "  always_ff @(posedge clk) begin\n"
      "    stage0 <= d;\n"
      "    q <= stage0;\n"
      "  end\n"
      "endmodule\n";

  sv::syntax::SourceManager sm;
  auto parsed = sv::syntax::ParseSourceString(sm, "rtl/pipe.sv", src);
  TEST_CHECK(parsed.has_value());
  if (!parsed.has_value()) {
    return;
  }

  // 1. Surgical AST-node replacement via `ReplaceSpan` using `VarDecl::span`.
  TEST_CHECK(parsed->modules.size() == 1u);
  const auto* var_decl = std::get_if<sv::syntax::VarDecl>(&parsed->modules[0].items[0].node);
  TEST_CHECK(var_decl != nullptr && var_decl->span.IsKnown());
  if (var_decl != nullptr) {
    sv::syntax::SyntaxRewriter span_rw(*parsed, src);
    TEST_CHECK(span_rw.ReplaceSpan(var_decl->span, "stage0", "identity var span").has_value());
    const auto ok_res = span_rw.ApplyToString(src);
    TEST_CHECK(ok_res.has_value() && *ok_res == src);

    // Out-of-bounds span rejected by `ApplyToString`.
    sv::syntax::SyntaxRewriter oob_rw(*parsed, src);
    sv::SourceSpan oob_span;
    oob_span.start_offset = static_cast<uint32_t>(src.size() + 10);
    oob_span.end_offset = static_cast<uint32_t>(src.size() + 15);
    TEST_CHECK(oob_rw.ReplaceSpan(oob_span, "x").has_value());
    TEST_CHECK(!oob_rw.ApplyToString(src).has_value());

    // Overlapping spans rejected by `ApplyToString`.
    sv::syntax::SyntaxRewriter overlap_rw(*parsed, src);
    sv::SourceSpan sp1;
    sp1.start_offset = 0;
    sp1.end_offset = 6;
    sv::SourceSpan sp2;
    sp2.start_offset = 3;
    sp2.end_offset = 9;
    TEST_CHECK(overlap_rw.ReplaceSpan(sp1, "module").has_value());
    TEST_CHECK(overlap_rw.ReplaceSpan(sp2, "ule pi").has_value());
    TEST_CHECK(!overlap_rw.ApplyToString(src).has_value());

    // Syntax-breaking replacement rejected by `ApplyToString`.
    sv::syntax::SyntaxRewriter bad_syn_rw(*parsed, src);
    TEST_CHECK(bad_syn_rw.ReplaceSpan(var_decl->span, "@@@ broken").has_value());
    TEST_CHECK(!bad_syn_rw.ApplyToString(src).has_value());
  }

  // 2. Macro-call drop guard in `SyntaxRewriter::ApplyToString`.
  const std::string mac_src = "module m; initial `MY_MAC(a); endmodule\n";
  const size_t mac_pos = mac_src.find("`MY_MAC(a);");
  TEST_CHECK(mac_pos != std::string::npos);
  sv::syntax::CompilationUnit empty_cu;
  sv::syntax::SyntaxRewriter mac_rw(empty_cu, mac_src);
  sv::SourceSpan mac_span;
  mac_span.start_offset = static_cast<uint32_t>(mac_pos);
  mac_span.end_offset = static_cast<uint32_t>(mac_pos + 11);
  TEST_CHECK(mac_rw.ReplaceSpan(mac_span, "foo(a);").has_value());
  TEST_CHECK(!mac_rw.ApplyToString(mac_src).has_value());

  // 3. Transactional bridge: feed `SyntaxRewriter::Edits()` into `sv::refactor::AtomicChange`
  //    and commit atomically to `sv::VfsOverlay`.
  sv::syntax::SyntaxRewriter tx_rw(*parsed, src);
  TEST_CHECK(tx_rw.RenameModuleParam("pipe", "W", "DATA_W").has_value());
  TEST_CHECK(tx_rw.InsertModulePort("pipe", "input  logic         rst_n").has_value());
  TEST_CHECK(!tx_rw.Edits().empty());

  sv::VfsOverlay vfs;
  vfs.SetFile("rtl/pipe.sv", src, sv::Durability::kLow, 1);

  sv::refactor::AtomicChange change("rewriter-bridge-tx");
  for (const sv::syntax::TextReplacement& tr : tx_rw.Edits()) {
    change.AddEdit(sv::refactor::FileEdit{
        .path = "rtl/pipe.sv",
        .byte_offset = tr.byte_offset,
        .byte_length = tr.byte_length,
        .replacement = tr.replacement,
        .safety = sv::lint::FixSafety::kSafe,
        .rule_id = "SV-REWRITE",
        .rationale = tr.reason,
    });
  }

  const auto apply_res = change.ApplyToVfs(vfs, 2);
  TEST_CHECK(apply_res.has_value());
  if (!apply_res.has_value()) {
    return;
  }
  TEST_CHECK(apply_res->ok);
  TEST_CHECK(apply_res->conflicts.empty());
  TEST_CHECK(apply_res->files.size() == 1u);
  TEST_CHECK(apply_res->files[0].syntax_valid_before);
  TEST_CHECK(apply_res->files[0].syntax_valid_after);

  const auto committed = vfs.GetEntry("rtl/pipe.sv");
  TEST_CHECK(committed.has_value() && committed->content != nullptr);
  if (committed.has_value() && committed->content != nullptr) {
    TEST_CHECK(committed->modified_at == 2);
    TEST_CHECK(committed->content->find("parameter int DATA_W = 8") != std::string::npos);
    TEST_CHECK(committed->content->find("input  logic [DATA_W-1:0] d,") != std::string::npos);
    TEST_CHECK(committed->content->find("output logic [DATA_W-1:0] q,  // registered output\n"
                                        "  input  logic         rst_n\n"
                                        ");") != std::string::npos);
    TEST_CHECK(committed->content->find("logic [DATA_W-1:0] stage0;") != std::string::npos);
  }
}

}  // namespace

int main() {
  TestMultiFilePreviewDiffJsonAndAtomicApply();
  TestOverlapConflictAndAtomicRollback();
  TestMacroCallDropRejection();
  TestSpeculativeParseVerificationRejectsBrokenSyntax();
  TestFromLintFindingsRoundTripAndSafetyConflicts();
  TestCancellationReturnsCancelled();
  TestLosslessRoundTripComplexSvAndCorpus();
  TestSyntaxRewriterRenameIdentifier();
  TestSyntaxRewriterInsertModulePort();
  TestSyntaxRewriterRenameModuleParam();
  TestSyntaxRewriterReplaceSpanGuardsAndAtomicChangeBridge();

  if (g_failures != 0) {
    std::fprintf(stderr, "sv_refactor_test: %d failure(s)\n", g_failures);
    return 1;
  }
  std::puts("sv_refactor_test: ALL PASSED");
  return 0;
}
