#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include "sv/base/cancel.hpp"
#include "sv/base/error.hpp"
#include "sv/base/vfs.hpp"
#include "sv/lint/linter.hpp"
#include "sv/refactor/atomic_change.hpp"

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

}  // namespace

int main() {
  TestMultiFilePreviewDiffJsonAndAtomicApply();
  TestOverlapConflictAndAtomicRollback();
  TestMacroCallDropRejection();
  TestSpeculativeParseVerificationRejectsBrokenSyntax();
  TestFromLintFindingsRoundTripAndSafetyConflicts();
  TestCancellationReturnsCancelled();

  if (g_failures != 0) {
    std::fprintf(stderr, "sv_refactor_test: %d failure(s)\n", g_failures);
    return 1;
  }
  std::puts("sv_refactor_test: ALL PASSED");
  return 0;
}
