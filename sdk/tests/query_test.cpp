#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "sv/base/cancel.hpp"
#include "sv/base/epoch_arena.hpp"
#include "sv/base/error.hpp"
#include "sv/base/vfs.hpp"
#include "sv/query/filelist.hpp"
#include "sv/query/host.hpp"

namespace {

std::atomic<int> g_failures{0};

void Check(bool cond, const char* expr, int line) {
  if (!cond) {
    std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
    g_failures.fetch_add(1, std::memory_order_relaxed);
  }
}

#define EXPECT_TRUE(expr) Check(static_cast<bool>(expr), #expr, __LINE__)

/// Strips `/* ... */` block comments and collapses ASCII whitespace so
/// comment-only edits keep an identical semantic digest.
std::string StripCommentsAndWhitespace(std::string_view src) {
  std::string out;
  out.reserve(src.size());
  size_t i = 0;
  bool in_space = false;
  while (i < src.size()) {
    if (i + 1u < src.size() && src[i] == '/' && src[i + 1u] == '*') {
      i += 2u;
      while (i + 1u < src.size() && (src[i] != '*' || src[i + 1u] != '/')) {
        ++i;
      }
      if (i + 1u < src.size()) {
        i += 2u;
      }
      in_space = !out.empty();
      continue;
    }
    const char ch = src[i++];
    if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r') {
      in_space = !out.empty();
      continue;
    }
    if (in_space) {
      out.push_back(' ');
      in_space = false;
    }
    out.push_back(ch);
  }
  return out;
}

void TestRevisionBumpAndNoOpStability() {
  sv::query::AnalysisHost host(4096);
  EXPECT_TRUE(host.CurrentRevision() == 0u);
  EXPECT_TRUE(host.Stats().revisions_committed == 0u);
  EXPECT_TRUE(host.Snapshot().Vfs().Empty());

  // Empty delta batch is a no-op.
  EXPECT_TRUE(host.ApplyChange({}) == 0u);
  EXPECT_TRUE(host.RemoveFile("missing.sv") == 0u);
  EXPECT_TRUE(host.CurrentRevision() == 0u);

  const auto r1 = host.SetFile("top.sv", "module top; endmodule", sv::Durability::kLow);
  EXPECT_TRUE(r1 == 1u);
  EXPECT_TRUE(host.CurrentRevision() == 1u);
  EXPECT_TRUE(host.Stats().revisions_committed == 1u);

  const auto snap1 = host.Snapshot();
  EXPECT_TRUE(snap1.GetRevision() == 1u);
  EXPECT_TRUE(snap1.Vfs().ReadFile("top.sv") ==
              std::optional<std::string_view>("module top; endmodule"));

  // Identical content + durability must NOT bump revision or cancel snap1.
  EXPECT_TRUE(host.SetFile("top.sv", "module top; endmodule", sv::Durability::kLow) == 1u);
  EXPECT_TRUE(host.Stats().revisions_committed == 1u);
  EXPECT_TRUE(!snap1.CancelToken().IsCancelled());

  // Batch delta: add one file, edit one file, remove non-existent file.
  const std::array<sv::query::FileDelta, 3> batch = {
      sv::query::FileDelta{
          .path = "pkg.sv",
          .content = "package p; endpackage",
          .durability = sv::Durability::kMedium,
      },
      sv::query::FileDelta{
          .path = "top.sv",
          .content = "module top; logic x; endmodule",
          .durability = sv::Durability::kLow,
      },
      sv::query::FileDelta{
          .path = "ghost.sv",
          .content = std::nullopt,
          .durability = sv::Durability::kHigh,
      },
  };
  const auto r2 = host.ApplyChange(batch);
  EXPECT_TRUE(r2 == 2u);
  EXPECT_TRUE(snap1.CancelToken().IsCancelled());
  EXPECT_TRUE(host.DurabilityChangedAt(sv::Durability::kLow) == 2u);
  EXPECT_TRUE(host.DurabilityChangedAt(sv::Durability::kMedium) == 2u);
  EXPECT_TRUE(host.DurabilityChangedAt(sv::Durability::kHigh) == 0u);

  const auto snap2 = host.Snapshot();
  EXPECT_TRUE(snap2.Vfs().FileCount() == 2u);
  EXPECT_TRUE(snap2.Vfs().Exists("pkg.sv"));
  EXPECT_TRUE(snap2.Vfs().Exists("top.sv"));

  // Promoting durability of an existing file bumps up to the higher durability tier.
  const auto r3 = host.SetFile("pkg.sv", "package p; endpackage", sv::Durability::kHigh);
  EXPECT_TRUE(r3 == 3u);
  EXPECT_TRUE(host.DurabilityChangedAt(sv::Durability::kHigh) == 3u);
  EXPECT_TRUE(host.DurabilityChangedAt(sv::Durability::kMedium) == 3u);
  EXPECT_TRUE(host.DurabilityChangedAt(sv::Durability::kLow) == 3u);

  // Removing a kHigh file bumps kHigh, kMedium, and kLow watermarks.
  const auto r4 = host.RemoveFile("pkg.sv");
  EXPECT_TRUE(r4 == 4u);
  EXPECT_TRUE(host.DurabilityChangedAt(sv::Durability::kHigh) == 4u);
  EXPECT_TRUE(host.DurabilityChangedAt(sv::Durability::kMedium) == 4u);
  EXPECT_TRUE(host.DurabilityChangedAt(sv::Durability::kLow) == 4u);
  EXPECT_TRUE(!host.Snapshot().Vfs().Exists("pkg.sv"));
}

void TestDurabilityHighVsLowO1CacheHit() {
  sv::query::AnalysisHost host(4096);
  host.SetFile("uvm_pkg.sv", "package uvm_pkg; endpackage", sv::Durability::kHigh);
  host.SetFile("shared_pkg.sv", "package shared_pkg; endpackage", sv::Durability::kMedium);
  host.SetFile("top.sv", "module top; endmodule", sv::Durability::kLow);

  int uvm_compute_calls = 0;
  int shared_compute_calls = 0;

  auto query_uvm = [&](const sv::query::AnalysisSnapshot& snap) {
    const auto entry = snap.Vfs().GetEntry("uvm_pkg.sv");
    EXPECT_TRUE(entry.has_value());
    return snap.Memoize<std::string>(
        "parse_pkg", "uvm_pkg.sv", sv::Durability::kHigh, entry->content_hash,
        [&](const sv::query::AnalysisSnapshot& s) -> sv::Result<std::string> {
          ++uvm_compute_calls;
          const auto txt = s.Vfs().ReadFile("uvm_pkg.sv");
          if (!txt.has_value()) {
            return std::unexpected(sv::Error::Make(sv::ErrorCode::kIo, "missing uvm_pkg.sv"));
          }
          return StripCommentsAndWhitespace(*txt);
        },
        [](const std::string& parsed) { return sv::Fnv1a64(parsed); });
  };

  auto query_shared = [&](const sv::query::AnalysisSnapshot& snap) {
    const auto entry = snap.Vfs().GetEntry("shared_pkg.sv");
    EXPECT_TRUE(entry.has_value());
    return snap.Memoize<std::string>(
        "parse_pkg", "shared_pkg.sv", sv::Durability::kMedium, entry->content_hash,
        [&](const sv::query::AnalysisSnapshot& s) -> sv::Result<std::string> {
          ++shared_compute_calls;
          const auto txt = s.Vfs().ReadFile("shared_pkg.sv");
          return StripCommentsAndWhitespace(txt.value_or(""));
        },
        [](const std::string& parsed) { return sv::Fnv1a64(parsed); });
  };

  // Cold queries at rev 3.
  const auto snap3 = host.Snapshot();
  const auto uvm3 = query_uvm(snap3);
  const auto shared3 = query_shared(snap3);
  EXPECT_TRUE(uvm3.has_value() && shared3.has_value());
  EXPECT_TRUE(uvm_compute_calls == 1);
  EXPECT_TRUE(shared_compute_calls == 1);

  // Edit a kLow file -> rev 4. kHigh and kMedium watermarks must NOT advance.
  const auto r4 = host.SetFile("top.sv", "module top; logic a; endmodule", sv::Durability::kLow);
  EXPECT_TRUE(r4 == 4u);
  EXPECT_TRUE(host.DurabilityChangedAt(sv::Durability::kLow) == 4u);
  EXPECT_TRUE(host.DurabilityChangedAt(sv::Durability::kMedium) == 2u);
  EXPECT_TRUE(host.DurabilityChangedAt(sv::Durability::kHigh) == 1u);

  const auto stats_before = host.Stats();
  const auto snap4 = host.Snapshot();
  const auto uvm4 = query_uvm(snap4);
  const auto shared4 = query_shared(snap4);
  EXPECT_TRUE(uvm4.has_value() && shared4.has_value());
  EXPECT_TRUE(uvm_compute_calls == 1);
  EXPECT_TRUE(shared_compute_calls == 1);
  EXPECT_TRUE(uvm4->get() == uvm3->get());
  EXPECT_TRUE(shared4->get() == shared3->get());

  const auto stats_after = host.Stats();
  EXPECT_TRUE(stats_after.cache_hits == stats_before.cache_hits + 2u);
  EXPECT_TRUE(stats_after.early_cutoffs == stats_before.early_cutoffs);
  EXPECT_TRUE(stats_after.recomputations == stats_before.recomputations);

  // Edit a kMedium file -> rev 5. kHigh still hits O(1) cache!
  host.SetFile("shared_pkg.sv", "package shared_pkg; int x; endpackage", sv::Durability::kMedium);
  const auto snap5 = host.Snapshot();
  const auto hits_before_uvm5 = host.Stats().cache_hits;
  const auto uvm5 = query_uvm(snap5);
  EXPECT_TRUE(uvm5.has_value() && uvm_compute_calls == 1);
  EXPECT_TRUE(host.Stats().cache_hits == hits_before_uvm5 + 1u);

  // ClearCache evicts memo entries without bumping Revision.
  EXPECT_TRUE(host.CacheSize() == 2u);
  host.ClearCache();
  EXPECT_TRUE(host.CacheSize() == 0u);
  EXPECT_TRUE(host.CurrentRevision() == 5u);
  const auto uvm5_cold = query_uvm(host.Snapshot());
  EXPECT_TRUE(uvm5_cold.has_value() && uvm_compute_calls == 2);
}

void TestEarlyCutoffAndChangedAtBackdating() {
  sv::query::AnalysisHost host(4096);
  host.SetFile("top.sv", "module top; logic a; endmodule", sv::Durability::kLow);

  int parse_calls = 0;
  int elab_calls = 0;

  auto run_parse = [&](const sv::query::AnalysisSnapshot& snap) {
    const auto entry = snap.Vfs().GetEntry("top.sv");
    EXPECT_TRUE(entry.has_value());
    return snap.Memoize<std::string>(
        "parse_norm", "top.sv", sv::Durability::kLow, entry->content_hash,
        [&](const sv::query::AnalysisSnapshot& s) -> sv::Result<std::string> {
          ++parse_calls;
          return StripCommentsAndWhitespace(s.Vfs().ReadFile("top.sv").value_or(""));
        },
        [](const std::string& norm) { return sv::Fnv1a64(norm); });
  };

  auto run_elab = [&](const sv::query::AnalysisSnapshot& snap)
      -> sv::Result<std::shared_ptr<const std::string>> {
    SV_ASSIGN_OR_RETURN(const auto parsed, run_parse(snap));
    const auto upstream_changed = snap.LastChangedAt("parse_norm", "top.sv");
    EXPECT_TRUE(upstream_changed.has_value());
    const uint64_t elab_input_hash =
        sv::query::HashCombine(sv::Fnv1a64("elab:top.sv"), *upstream_changed);
    return snap.Memoize<std::string>(
        "elab_summary", "top.sv", sv::Durability::kLow, elab_input_hash,
        [&](const sv::query::AnalysisSnapshot&) -> sv::Result<std::string> {
          ++elab_calls;
          return std::string("ELAB(") + *parsed + ")";
        },
        [](const std::string& summary) { return sv::Fnv1a64(summary); });
  };

  // Revision 1: both stages compute.
  const auto snap1 = host.Snapshot();
  const auto e1 = run_elab(snap1);
  EXPECT_TRUE(e1.has_value());
  EXPECT_TRUE(parse_calls == 1);
  EXPECT_TRUE(elab_calls == 1);
  EXPECT_TRUE(snap1.LastChangedAt("parse_norm", "top.sv") == std::optional<sv::Revision>(1u));
  EXPECT_TRUE(snap1.LastChangedAt("elab_summary", "top.sv") == std::optional<sv::Revision>(1u));

  // Revision 2: comment-only edit. Stage 1 recomputes and backdates `changed_at`
  // to 1; Stage 2 sees unchanged input_hash and skips recomputation via early cutoff!
  const auto r2 = host.SetFile("top.sv", "module top; /* added doc comment */ logic a; endmodule",
                               sv::Durability::kLow);
  EXPECT_TRUE(r2 == 2u);
  const auto cutoffs_before = host.Stats().early_cutoffs;
  const auto snap2 = host.Snapshot();
  const auto e2 = run_elab(snap2);
  EXPECT_TRUE(e2.has_value());
  EXPECT_TRUE(parse_calls == 2);
  EXPECT_TRUE(elab_calls == 1);
  EXPECT_TRUE(e2->get() == e1->get());
  EXPECT_TRUE(snap2.LastChangedAt("parse_norm", "top.sv") == std::optional<sv::Revision>(1u));
  EXPECT_TRUE(snap2.LastChangedAt("elab_summary", "top.sv") == std::optional<sv::Revision>(1u));
  EXPECT_TRUE(host.Stats().early_cutoffs == cutoffs_before + 2u);

  // Re-running at Revision 2 hits Fast-path 1 (cache_hits) for both stages.
  const auto hits_before = host.Stats().cache_hits;
  const auto e2_again = run_elab(snap2);
  EXPECT_TRUE(e2_again.has_value());
  EXPECT_TRUE(parse_calls == 2);
  EXPECT_TRUE(elab_calls == 1);
  EXPECT_TRUE(host.Stats().cache_hits == hits_before + 2u);

  // Revision 3: real semantic edit. Both stages must recompute and advance `changed_at` to 3.
  const auto r3 =
      host.SetFile("top.sv", "module top; logic a; logic b; endmodule", sv::Durability::kLow);
  EXPECT_TRUE(r3 == 3u);
  const auto snap3 = host.Snapshot();
  const auto e3 = run_elab(snap3);
  EXPECT_TRUE(e3.has_value());
  EXPECT_TRUE(parse_calls == 3);
  EXPECT_TRUE(elab_calls == 2);
  EXPECT_TRUE(snap3.LastChangedAt("parse_norm", "top.sv") == std::optional<sv::Revision>(3u));
  EXPECT_TRUE(snap3.LastChangedAt("elab_summary", "top.sv") == std::optional<sv::Revision>(3u));
  EXPECT_TRUE(**e3 == "ELAB(module top; logic a; logic b; endmodule)");
}

void TestPendingWriteCooperativeCancellation() {
  sv::query::AnalysisHost host(4096);
  host.SetFile("top.sv", "module top; endmodule", sv::Durability::kLow);

  const auto snap1 = host.Snapshot();
  EXPECT_TRUE(!snap1.CancelToken().IsCancelled());
  EXPECT_TRUE(snap1.CheckCancelled("check").has_value());

  // Supersede snap1 via ApplyChange.
  host.SetFile("top.sv", "module top; logic q; endmodule", sv::Durability::kLow);
  EXPECT_TRUE(snap1.CancelToken().IsCancelled());
  EXPECT_TRUE(snap1.CancelToken().Reason() == sv::CancelReason::kPendingWrite);
  const auto st = snap1.CheckCancelled("parse");
  EXPECT_TRUE(!st.has_value() && st.error().code == sv::ErrorCode::kCancelled);

  int compute_calls = 0;
  const auto cancelled_before = host.Stats().cancelled_queries;
  const auto res1 = snap1.Memoize<int>(
      "stale_query", "top.sv", sv::Durability::kLow, 123u,
      [&](const sv::query::AnalysisSnapshot&) -> sv::Result<int> {
        ++compute_calls;
        return 7;
      },
      [](int v) { return static_cast<uint64_t>(v); });
  EXPECT_TRUE(!res1.has_value());
  EXPECT_TRUE(res1.error().code == sv::ErrorCode::kCancelled);
  EXPECT_TRUE(compute_calls == 0);
  EXPECT_TRUE(host.Stats().cancelled_queries == cancelled_before + 1u);
  EXPECT_TRUE(!host.Snapshot().LastChangedAt("stale_query", "top.sv").has_value());

  // Mid-compute cancellation: writer commits while reader's `compute` is running.
  const auto snap2 = host.Snapshot();
  const auto res2 = snap2.Memoize<int>(
      "mid_compute", "top.sv", sv::Durability::kLow, 456u,
      [&](const sv::query::AnalysisSnapshot&) -> sv::Result<int> {
        host.SetFile("top.sv", "module top; logic q, r; endmodule", sv::Durability::kLow);
        return 99;
      },
      [](int v) { return static_cast<uint64_t>(v); });
  EXPECT_TRUE(!res2.has_value());
  EXPECT_TRUE(res2.error().code == sv::ErrorCode::kCancelled);
  EXPECT_TRUE(snap2.CancelToken().Reason() == sv::CancelReason::kPendingWrite);
  // Stale result must NOT have been committed into the database.
  EXPECT_TRUE(!host.Snapshot().LastChangedAt("mid_compute", "top.sv").has_value());
}

void TestEpochArenaReclamationAcross200Edits() {
  const uint64_t baseline = sv::EpochArena::LiveEpochs();
  {
    sv::query::AnalysisHost host(4096);
    EXPECT_TRUE(sv::EpochArena::LiveEpochs() == baseline + 1u);

    std::optional<sv::query::AnalysisSnapshot> pinned = host.Snapshot();
    EXPECT_TRUE(pinned->Arena().EpochId() == 0u);
    EXPECT_TRUE(sv::EpochArena::LiveEpochs() == baseline + 1u);

    for (uint32_t i = 1u; i <= 200u; ++i) {
      host.SetFile("top.sv", "module top; localparam int N = " + std::to_string(i) + "; endmodule",
                   sv::Durability::kLow);
      auto transient = host.Snapshot();
      EXPECT_TRUE(transient.GetRevision() == i);
      EXPECT_TRUE(transient.Arena().EpochId() == i);
      (void)transient.Arena().GetArena().AllocString("transient_node");
    }

    // Only the active epoch and `pinned` should be live (all 199 intermediate epochs reclaimed).
    EXPECT_TRUE(sv::EpochArena::LiveEpochs() == baseline + 2u);

    pinned.reset();
    EXPECT_TRUE(sv::EpochArena::LiveEpochs() == baseline + 1u);
  }
  EXPECT_TRUE(sv::EpochArena::LiveEpochs() == baseline);
}

void TestTypeMismatchSafety() {
  sv::query::AnalysisHost host(4096);
  const auto snap = host.Snapshot();
  const auto r_int = snap.Memoize<int>(
      "shared_kind", "k", sv::Durability::kHigh, 1u,
      [](const sv::query::AnalysisSnapshot&) -> sv::Result<int> { return 42; },
      [](int v) { return static_cast<uint64_t>(v); });
  EXPECT_TRUE(r_int.has_value() && **r_int == 42);

  const auto r_str = snap.Memoize<std::string>(
      "shared_kind", "k", sv::Durability::kHigh, 1u,
      [](const sv::query::AnalysisSnapshot&) -> sv::Result<std::string> {
        return std::string("x");
      },
      [](const std::string& s) { return sv::Fnv1a64(s); });
  EXPECT_TRUE(!r_str.has_value());
  EXPECT_TRUE(r_str.error().code == sv::ErrorCode::kInternal);
}

void TestConcurrentReadersAndWriterStress() {
  sv::query::AnalysisHost host(4096);
  host.SetFile("uvm_pkg.sv", "package uvm_pkg; endpackage", sv::Durability::kHigh);
  host.SetFile("common.sv", "package common; localparam int W = 8; endpackage",
               sv::Durability::kMedium);
  host.SetFile("top.sv", "module top; logic [7:0] d; endmodule", sv::Durability::kLow);

  const sv::Revision initial_rev = host.CurrentRevision();
  constexpr uint32_t kNumEdits = 50u;
  constexpr int kNumReaders = 4;

  std::atomic<bool> writer_done{false};
  std::atomic<uint64_t> successful_reads{0u};

  auto reader_fn = [&](int reader_id) {
    uint32_t iters = 0;
    while (!writer_done.load(std::memory_order_acquire) || iters < 40u) {
      ++iters;
      const auto snap = host.Snapshot();
      const auto uvm_entry = snap.Vfs().GetEntry("uvm_pkg.sv");
      const auto top_entry = snap.Vfs().GetEntry("top.sv");
      EXPECT_TRUE(uvm_entry.has_value() && top_entry.has_value());
      if (!uvm_entry.has_value() || !top_entry.has_value()) {
        continue;
      }

      const auto uvm_res = snap.Memoize<std::string>(
          "tsan_uvm", "uvm_pkg.sv", sv::Durability::kHigh, uvm_entry->content_hash,
          [](const sv::query::AnalysisSnapshot& s) -> sv::Result<std::string> {
            return StripCommentsAndWhitespace(s.Vfs().ReadFile("uvm_pkg.sv").value_or(""));
          },
          [](const std::string& v) { return sv::Fnv1a64(v); });
      if (!uvm_res.has_value()) {
        EXPECT_TRUE(uvm_res.error().code == sv::ErrorCode::kCancelled);
        continue;
      }
      EXPECT_TRUE(**uvm_res == "package uvm_pkg; endpackage");

      const auto parse_res = snap.Memoize<std::string>(
          "tsan_parse", "top.sv", sv::Durability::kLow, top_entry->content_hash,
          [](const sv::query::AnalysisSnapshot& s) -> sv::Result<std::string> {
            SV_TRY(s.CheckCancelled("tsan_parse"));
            return StripCommentsAndWhitespace(s.Vfs().ReadFile("top.sv").value_or(""));
          },
          [](const std::string& v) { return sv::Fnv1a64(v); });
      if (!parse_res.has_value()) {
        EXPECT_TRUE(parse_res.error().code == sv::ErrorCode::kCancelled);
        continue;
      }

      const auto changed_at = snap.LastChangedAt("tsan_parse", "top.sv");
      const uint64_t downstream_key = sv::query::HashCombine(
          sv::Fnv1a64("tsan_downstream"), changed_at.value_or(snap.GetRevision()));
      const auto down_res = snap.Memoize<uint64_t>(
          "tsan_downstream", "top.sv", sv::Durability::kLow, downstream_key,
          [&](const sv::query::AnalysisSnapshot& s) -> sv::Result<uint64_t> {
            SV_TRY(s.CheckCancelled("tsan_downstream"));
            return sv::Fnv1a64(**parse_res);
          },
          [](uint64_t h) { return h; });
      if (!down_res.has_value()) {
        EXPECT_TRUE(down_res.error().code == sv::ErrorCode::kCancelled);
        continue;
      }

      if ((iters + static_cast<uint32_t>(reader_id)) % 10u == 0u) {
        const auto stats = host.Stats();
        EXPECT_TRUE(stats.total_queries > 0u);
      }
      successful_reads.fetch_add(1u, std::memory_order_relaxed);
    }
  };

  std::vector<std::thread> readers;
  readers.reserve(static_cast<size_t>(kNumReaders));
  for (int i = 0; i < kNumReaders; ++i) {
    readers.emplace_back(reader_fn, i);
  }

  std::thread writer([&]() {
    for (uint32_t step = 1u; step <= kNumEdits; ++step) {
      if (step % 3u == 0u) {
        // Comment-only edit (triggers semantic early cutoff).
        host.SetFile("top.sv",
                     "module top; /* rev " + std::to_string(step) + " */ logic [7:0] d; endmodule",
                     sv::Durability::kLow);
      } else if (step % 10u == 0u) {
        host.SetFile(
            "common.sv",
            "package common; localparam int W = " + std::to_string(8u + step) + "; endpackage",
            sv::Durability::kMedium);
      } else {
        host.SetFile("top.sv",
                     "module top; logic [" + std::to_string(7u + (step % 4u)) +
                         ":0] d; /* s=" + std::to_string(step) + " */ endmodule",
                     sv::Durability::kLow);
      }
      if (step == 25u) {
        host.ClearCache();
      }
      std::this_thread::yield();
    }
    writer_done.store(true, std::memory_order_release);
  });

  writer.join();
  for (auto& t : readers) {
    t.join();
  }

  EXPECT_TRUE(host.CurrentRevision() == initial_rev + kNumEdits);
  EXPECT_TRUE(host.Stats().revisions_committed == initial_rev + kNumEdits);
  EXPECT_TRUE(successful_reads.load(std::memory_order_relaxed) > 0u);

  const auto final_snap = host.Snapshot();
  EXPECT_TRUE(!final_snap.CancelToken().IsCancelled());
  EXPECT_TRUE(final_snap.GetRevision() == initial_rev + kNumEdits);
}

void TestFilelistTokenizerQuotingAndPlusSplitting() {
  sv::VfsOverlay overlay;
  overlay.SetFile("work/adv.f",
                  "// leading comment\n"
                  "# hash comment\n"
                  "/* leading block\n"
                  "   comment */\n"
                  "+uvm_set_verbosity=uvm_test_top.env/*,ALL,UVM_HIGH,run\n"
                  "/proj//rtl/top.sv // trailing comment after whitespace\n"
                  "+define+URL=http://a\n"
                  "+define+NAME=\"hello\"\n"
                  "+define+GREET=\"hello world\"\n"
                  "-D TAG=\"v1\"\n"
                  "\"+define+QUOTED=\\\"abc\\\"\"\n"
                  "+define+A=1+B=2\n"
                  "+define+MSG=\"a+b\"\n"
                  "+define+EXPR=(1+2)\n"
                  "+define+ARITH=1+2\n"
                  "+define+ESC=X\\+Y\n"
                  "+define+BARE_FLAG\n"
                  "+incdir+/opt/g++/inc\n"
                  "\"+incdir+/opt/c++/v1\"\n"
                  "+incdir+/opt/g++/inc2+/opt/rtl\n"
                  "+incdir+\"/opt/my dir/a+b\"+/opt/other\n"
                  "'single quoted.sv'\n"
                  "\"double quoted.sv\"\n"
                  "escaped\\ dir/unit.sv\n");
  const auto snap = overlay.Freeze(1);

  sv::query::FilelistParseOptions opts;
  opts.base_dir = "work";
  opts.vfs = snap.get();

  auto res = sv::query::ParseFilelistFile("adv.f", false, opts);
  EXPECT_TRUE(res.has_value());
  if (!res.has_value()) {
    return;
  }
  EXPECT_TRUE(res->diagnostics.empty());

  // Mid-token `/*` must stay intact in plusargs, never parsed as a block comment.
  EXPECT_TRUE(res->plusargs.size() == 1u);
  if (res->plusargs.size() == 1u) {
    EXPECT_TRUE(res->plusargs[0] == "+uvm_set_verbosity=uvm_test_top.env/*,ALL,UVM_HIGH,run");
  }

  // Defines preserve inner quotes, mid-token `//`, and `+` inside quotes/parens/arithmetic/escapes.
  EXPECT_TRUE(res->defines.contains("URL") && res->defines.at("URL") == "http://a");
  EXPECT_TRUE(res->defines.contains("NAME") && res->defines.at("NAME") == "\"hello\"");
  EXPECT_TRUE(res->defines.contains("GREET") && res->defines.at("GREET") == "\"hello world\"");
  EXPECT_TRUE(res->defines.contains("TAG") && res->defines.at("TAG") == "\"v1\"");
  EXPECT_TRUE(res->defines.contains("QUOTED") && res->defines.at("QUOTED") == "\"abc\"");
  EXPECT_TRUE(res->defines.contains("A") && res->defines.at("A") == "1");
  EXPECT_TRUE(res->defines.contains("B") && res->defines.at("B") == "2");
  EXPECT_TRUE(res->defines.contains("MSG") && res->defines.at("MSG") == "\"a+b\"");
  EXPECT_TRUE(res->defines.contains("EXPR") && res->defines.at("EXPR") == "(1+2)");
  EXPECT_TRUE(res->defines.contains("ARITH") && res->defines.at("ARITH") == "1+2");
  EXPECT_TRUE(res->defines.contains("ESC") && res->defines.at("ESC") == "X+Y");
  EXPECT_TRUE(res->defines.contains("BARE_FLAG") && res->defines.at("BARE_FLAG").empty());

  // `+incdir+` preserves `++` (e.g. `/opt/g++/inc`) and quoted `+` paths.
  EXPECT_TRUE(res->include_dirs.size() == 6u);
  if (res->include_dirs.size() == 6u) {
    EXPECT_TRUE(res->include_dirs[0] == "/opt/g++/inc");
    EXPECT_TRUE(res->include_dirs[1] == "/opt/c++/v1");
    EXPECT_TRUE(res->include_dirs[2] == "/opt/g++/inc2");
    EXPECT_TRUE(res->include_dirs[3] == "/opt/rtl");
    EXPECT_TRUE(res->include_dirs[4] == "/opt/my dir/a+b");
    EXPECT_TRUE(res->include_dirs[5] == "/opt/other");
  }

  // Files: `/proj//rtl/top.sv`, single-quoted, double-quoted, and `\ ` escaped space.
  EXPECT_TRUE(res->files.size() == 4u);
  if (res->files.size() == 4u) {
    EXPECT_TRUE(res->files[0] == "/proj/rtl/top.sv");
    EXPECT_TRUE(res->files[1] == "work/single quoted.sv");
    EXPECT_TRUE(res->files[2] == "work/double quoted.sv");
    EXPECT_TRUE(res->files[3] == "work/escaped dir/unit.sv");
  }
}

void TestFilelistEnvVarsDiamondDedupAndSymlinkCycle() {
  sv::VfsOverlay overlay;
  overlay.SetFile("top.f",
                  "-f a.f\n"
                  "-f b.f\n"
                  "-I $EMPTY\n"
                  "-y $EMPTY\n"
                  "-v $EMPTY\n"
                  "-libmap $EMPTY\n"
                  "+incdir+$EMPTY+$(RTL_ROOT)/inc\n"
                  "+define+DOLLAR=$$VAL\n"
                  "$(RTL_ROOT)/first.sv\n"
                  "${UNDEF_VAR}/warn_me.sv\n"
                  "$(UNDEF_MAKE)/warn_me2.sv\n");
  overlay.SetFile("a.f", "-f common.f\na.sv\n");
  overlay.SetFile("b.f", "-f common.f\nb.sv\n");
  overlay.SetFile("common.f", "common.sv\nshared.sv\n");
  const auto snap = overlay.Freeze(1);

  sv::query::FilelistParseOptions opts;
  opts.vfs = snap.get();
  opts.env_lookup = [](std::string_view key) -> std::optional<std::string> {
    if (key == "RTL_ROOT") {
      return std::string("/rtl");
    }
    if (key == "EMPTY") {
      return std::string();
    }
    return std::nullopt;
  };

  auto res = sv::query::ParseFilelistFile("top.f", false, opts);
  EXPECT_TRUE(res.has_value());
  if (res.has_value()) {
    // Undefined env vars must produce warnings.
    size_t undef_warns = 0;
    for (const auto& d : res->diagnostics) {
      if (d.severity == sv::DiagnosticSeverity::kWarning &&
          d.message.find("undefined environment variable") != std::string::npos) {
        ++undef_warns;
      }
    }
    EXPECT_TRUE(undef_warns == 2u);

    // Empty resolved paths skipped.
    EXPECT_TRUE(res->include_dirs.size() == 1u && res->include_dirs[0] == "/rtl/inc");
    EXPECT_TRUE(res->lib_dirs.empty());
    EXPECT_TRUE(res->lib_files.empty());
    EXPECT_TRUE(res->lib_maps.empty());
    EXPECT_TRUE(res->defines.contains("DOLLAR") && res->defines.at("DOLLAR") == "$VAL");

    // Diamond dedup preserves first-occurrence order (`common.sv`, `shared.sv`, `a.sv`, `b.sv`,
    // `/rtl/first.sv`, `/warn_me.sv`, `/warn_me2.sv`).
    EXPECT_TRUE(res->files.size() == 7u);
    if (res->files.size() == 7u) {
      EXPECT_TRUE(res->files[0] == "common.sv");
      EXPECT_TRUE(res->files[1] == "shared.sv");
      EXPECT_TRUE(res->files[2] == "a.sv");
      EXPECT_TRUE(res->files[3] == "b.sv");
      EXPECT_TRUE(res->files[4] == "/rtl/first.sv");
      EXPECT_TRUE(res->files[5] == "/warn_me.sv");
      EXPECT_TRUE(res->files[6] == "/warn_me2.sv");
    }
  }

  // Real-filesystem symlink cycle detection must trigger cycle error immediately (not max_depth).
  namespace fs = std::filesystem;
  std::error_code ec;
  const fs::path base_tmp = fs::temp_directory_path(ec);
  if (!ec && !base_tmp.empty()) {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path tmp = base_tmp / ("sv_query_symlink_test_" + std::to_string(stamp));
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp, ec);
    const fs::path real_f = tmp / "a.f";
    const fs::path link_f = tmp / "link_to_a.f";
    {
      std::ofstream out(real_f);
      out << "-f link_to_a.f\nrtl.sv\n";
    }
    fs::create_symlink(real_f, link_f, ec);
    if (!ec) {
      auto check_cycle = [&](const sv::VfsSnapshot* vfs_overlay) {
        sv::query::FilelistParseOptions disk_opts;
        disk_opts.base_dir = tmp.string();
        disk_opts.max_depth = 32;
        disk_opts.vfs = vfs_overlay;
        auto cyc = sv::query::ParseFilelistFile("a.f", false, disk_opts);
        EXPECT_TRUE(cyc.has_value());
        if (cyc.has_value()) {
          bool found_cycle = false;
          bool found_depth = false;
          for (const auto& d : cyc->diagnostics) {
            if (d.message.find("cycle detected") != std::string::npos) {
              found_cycle = true;
            }
            if (d.message.find("exceeds max_depth") != std::string::npos) {
              found_depth = true;
            }
          }
          EXPECT_TRUE(found_cycle);
          EXPECT_TRUE(!found_depth);
          EXPECT_TRUE(cyc->files.size() == 1u);
        }
      };
      check_cycle(nullptr);
      // Partial VFS overlay (not containing `a.f` / `link_to_a.f`) must still catch disk cycles.
      check_cycle(snap.get());
    }
    fs::remove_all(tmp, ec);
  }
}

void TestFilelistStructuredFieldsAndOptionArities() {
  const std::vector<std::string_view> args = {
      "-sv_lib",
      "libdpi",
      "-sv_lib",
      "dpi/libext.so",
      "-sv_root",
      "dpi_root",
      "-sv_liblist",
      "dpi/libs.list",
      "-L",
      "work",
      "-Lrtl_lib",
      "-work",
      "mywork",
      "-config",
      "cfg_a",
      "--config=cfg_b",
      "-uvmhome",
      "uvm_src",
      "-uvm-2020",
      "-uvm-ms",
      "-ntb_opts",
      "uvm-2020",
      "-override_timescale",
      "1ns/1ps",
      "-sv23",
      "-xprop=xmerge",
      "-upf",
      "pwr/top.upf",
      "-sdf",
      "min:top:a.sdf",
      "-sdfmin",
      "top=b.sdf",
      "-sdfmax",
      "top=c.sdf",
      "-sdftyp",
      "top=d.sdf",
      "-Wno-WIDTH",
      "-suppress",
      "W100",
      "-nowarn",
      "W200",
      "-Werror",
      "-vcs-compat",
      "-l",
      "sim.log",
      "-incdir",
      "inc_two",
      "--top-module",
      "top_a",
      "--top-module=top_b",
      "-top=top_c",
      "--top=top_d",
      "-pvalue+top.u_sub.P=9",
      "-G",
      "W=8",
      "-GD=4",
      "-full64",
      "-64bit",
      "-kdb",
      "-lca",
      "-linedebug",
      "-debug_all",
      "-debug_access+all",
      "-access",
      "+rwc",
      "--timing",
      "-Wall",
      "-R",
      "-c",
      "-compile",
      "-licqueue",
      "-licwait",
      "-uvmnoautocompile",
      "-maxdelays",
      "-mindelays",
      "-typdelays",
      "-nospecify",
      "-notimingchecks",
      "-cm",
      "line+cond",
      "-cm_dir",
      "cov.vdb",
      "-cm_name",
      "run1",
      "-coverage",
      "all",
      "-covoverwrite",
      "-covtest",
      "smoke",
      "-Mdir",
      "csrc",
      "-Mdir=csrc2",
      "+UVM_TESTNAME=smoke_test",
      "+ntb_random_seed=42",
      "rtl/top.sv",
  };
  sv::query::FilelistParseOptions opts;
  opts.base_dir = "proj";
  auto res = sv::query::ParseFilelistArgs(args, opts);
  EXPECT_TRUE(res.has_value());
  if (!res.has_value()) {
    return;
  }
  EXPECT_TRUE(res->diagnostics.empty());

  // None of the 2-token switch arguments may leak into `files`.
  EXPECT_TRUE(res->files.size() == 1u && res->files[0] == "proj/rtl/top.sv");
  EXPECT_TRUE(res->sv_libs.size() == 2u && res->sv_libs[0] == "libdpi" &&
              res->sv_libs[1] == "proj/dpi/libext.so");
  EXPECT_TRUE(res->sv_root == std::optional<std::string>("proj/dpi_root"));
  EXPECT_TRUE(res->sv_liblists.size() == 1u && res->sv_liblists[0] == "proj/dpi/libs.list");
  EXPECT_TRUE(res->lib_search_order.size() == 2u && res->lib_search_order[0] == "work" &&
              res->lib_search_order[1] == "rtl_lib");
  EXPECT_TRUE(res->work_lib == std::optional<std::string>("mywork"));
  EXPECT_TRUE(res->config_name == std::optional<std::string>("cfg_b"));
  EXPECT_TRUE(res->uvm_home == std::optional<std::string>("proj/uvm_src"));
  EXPECT_TRUE(res->enable_uvm && res->enable_uvm_2020 && res->enable_uvm_ms);
  EXPECT_TRUE(res->override_timescale == std::optional<std::string>("1ns/1ps"));
  EXPECT_TRUE(res->lrm_edition == std::optional<std::string>("sv23"));
  EXPECT_TRUE(res->xprop_mode == std::optional<std::string>("xmerge"));
  EXPECT_TRUE(res->upf_file == std::optional<std::string>("proj/pwr/top.upf"));
  EXPECT_TRUE(res->sdf_specs.size() == 4u);
  if (res->sdf_specs.size() == 4u) {
    EXPECT_TRUE(res->sdf_specs[0] == "min:top:a.sdf");
    EXPECT_TRUE(res->sdf_specs[1] == "min:top=b.sdf");
    EXPECT_TRUE(res->sdf_specs[2] == "max:top=c.sdf");
    EXPECT_TRUE(res->sdf_specs[3] == "typ:top=d.sdf");
  }
  EXPECT_TRUE(res->suppress_warnings.size() == 3u && res->suppress_warnings[0] == "WIDTH" &&
              res->suppress_warnings[1] == "W100" && res->suppress_warnings[2] == "W200");
  EXPECT_TRUE(res->warnings_as_errors);
  EXPECT_TRUE(res->compat_ops);
  EXPECT_TRUE(res->log_file == std::optional<std::string>("proj/sim.log"));
  EXPECT_TRUE(res->include_dirs.size() == 1u && res->include_dirs[0] == "proj/inc_two");
  EXPECT_TRUE(res->top_modules.size() == 4u && res->top_modules[0] == "top_a" &&
              res->top_modules[1] == "top_b" && res->top_modules[2] == "top_c" &&
              res->top_modules[3] == "top_d");
  EXPECT_TRUE(res->param_overrides.size() == 3u);
  if (res->param_overrides.size() == 3u) {
    EXPECT_TRUE(res->param_overrides[0].first == "top.u_sub.P" &&
                res->param_overrides[0].second == "9");
    EXPECT_TRUE(res->param_overrides[1].first == "W" && res->param_overrides[1].second == "8");
    EXPECT_TRUE(res->param_overrides[2].first == "D" && res->param_overrides[2].second == "4");
  }
  EXPECT_TRUE(res->plusargs.size() == 2u && res->plusargs[0] == "+UVM_TESTNAME=smoke_test" &&
              res->plusargs[1] == "+ntb_random_seed=42");
  EXPECT_TRUE(!res->extra_flags.empty());
}

void TestFilelistSvLiteralsAndEmptyPlusSeparators() {
  sv::VfsOverlay overlay;
  overlay.SetFile("literals.f",
                  "-G TWOSTATE=4'b1x01\n"
                  "-G ZERO='0\n"
                  "-pvalue+top.P=4'd9\n"
                  "+define+A=4'd1+B=8'hFF\n"
                  "+define+RE=\"a\\+b\"\n"
                  "rtl.sv\n");
  overlay.SetFile("empty_mid.f",
                  "+define+A=1+$EMPTY+B=2\n"
                  "+incdir+$(RTL_ROOT)/a+$EMPTY+$(RTL_ROOT)/b\n"
                  "+incdir+/opt/g++/inc+$INCDIRS\n");
  overlay.SetFile("empty_tail.f",
                  "+define+A=1+$EMPTY+\n"
                  "+incdir+$(RTL_ROOT)/a+$EMPTY+\n");
  const auto snap = overlay.Freeze(1);

  sv::query::FilelistParseOptions opts;
  opts.vfs = snap.get();
  opts.env_lookup = [](std::string_view key) -> std::optional<std::string> {
    if (key == "RTL_ROOT") {
      return std::string("/rtl");
    }
    if (key == "EMPTY") {
      return std::string();
    }
    if (key == "INCDIRS") {
      return std::string("/x+/y");
    }
    return std::nullopt;
  };

  // 1. Mid-token `'` in SV sized/unsized literals must never open single-quoted strings.
  {
    auto res = sv::query::ParseFilelistFile("literals.f", false, opts);
    EXPECT_TRUE(res.has_value());
    if (res.has_value()) {
      EXPECT_TRUE(res->diagnostics.empty());
      EXPECT_TRUE(res->param_overrides.size() == 3u);
      if (res->param_overrides.size() == 3u) {
        EXPECT_TRUE(res->param_overrides[0].first == "TWOSTATE" &&
                    res->param_overrides[0].second == "4'b1x01");
        EXPECT_TRUE(res->param_overrides[1].first == "ZERO" &&
                    res->param_overrides[1].second == "'0");
        EXPECT_TRUE(res->param_overrides[2].first == "top.P" &&
                    res->param_overrides[2].second == "4'd9");
      }
      EXPECT_TRUE(res->defines.contains("A") && res->defines.at("A") == "4'd1");
      EXPECT_TRUE(res->defines.contains("B") && res->defines.at("B") == "8'hFF");
      EXPECT_TRUE(res->defines.contains("RE") && res->defines.at("RE") == "\"a\\+b\"");
      EXPECT_TRUE(res->files.size() == 1u && res->files[0] == "rtl.sv");
    }
  }

  // 2. `$EMPTY` in the middle of `+define+` and `+incdir+` splits cleanly while preserving
  // `/opt/g++/inc` and multi-entry `$INCDIRS`.
  {
    auto res = sv::query::ParseFilelistFile("empty_mid.f", false, opts);
    EXPECT_TRUE(res.has_value());
    if (res.has_value()) {
      EXPECT_TRUE(res->diagnostics.empty());
      EXPECT_TRUE(res->defines.size() == 2u);
      EXPECT_TRUE(res->defines.contains("A") && res->defines.at("A") == "1");
      EXPECT_TRUE(res->defines.contains("B") && res->defines.at("B") == "2");
      EXPECT_TRUE(res->include_dirs.size() == 5u);
      if (res->include_dirs.size() == 5u) {
        EXPECT_TRUE(res->include_dirs[0] == "/rtl/a");
        EXPECT_TRUE(res->include_dirs[1] == "/rtl/b");
        EXPECT_TRUE(res->include_dirs[2] == "/opt/g++/inc");
        EXPECT_TRUE(res->include_dirs[3] == "/x");
        EXPECT_TRUE(res->include_dirs[4] == "/y");
      }
    }
  }

  // 3. `$EMPTY` at the tail of `+define+` and `+incdir+` leaves no bogus `+` / `++`.
  {
    auto res = sv::query::ParseFilelistFile("empty_tail.f", false, opts);
    EXPECT_TRUE(res.has_value());
    if (res.has_value()) {
      EXPECT_TRUE(res->diagnostics.empty());
      EXPECT_TRUE(res->defines.size() == 1u);
      EXPECT_TRUE(res->defines.contains("A") && res->defines.at("A") == "1");
      EXPECT_TRUE(res->include_dirs.size() == 1u && res->include_dirs[0] == "/rtl/a");
    }
  }
}

void TestFilelistOrderedWarningFlagsAndWaivers() {
  const std::vector<std::string_view> args = {
      "-Wall",
      "-Wno-width",
      "-Wwidth-truncation",
      "-Werror",
      "-Wno-error=shadow",
      "-Werror=ports",
      "-Wwarn=E3018",
      "-suppress",
      "W3001",
      "-nowarn",
      "W3002",
      "--strict-ieee",
      "-Wno-error",
      "--waivers",
      "cfg/waivers.toml",
      "--waivers=cfg/extra.toml",
      "rtl/top.sv",
  };
  sv::query::FilelistParseOptions opts;
  opts.base_dir = "proj";
  const auto res = sv::query::ParseFilelistArgs(args, opts);
  EXPECT_TRUE(res.has_value());
  if (!res.has_value()) {
    return;
  }
  EXPECT_TRUE(res->diagnostics.empty());
  EXPECT_TRUE(res->strict_ieee);
  EXPECT_TRUE(!res->warnings_as_errors);  // last global toggle was -Wno-error
  EXPECT_TRUE(res->waiver_files.size() == 2u);
  if (res->waiver_files.size() == 2u) {
    EXPECT_TRUE(res->waiver_files[0] == "proj/cfg/waivers.toml");
    EXPECT_TRUE(res->waiver_files[1] == "proj/cfg/extra.toml");
  }

  const std::vector<std::string> expected_flags = {
      "-Wall",         "-Wno-width",   "-Wwidth-truncation", "-Werror",    "-Wno-error=shadow",
      "-Werror=ports", "-Wwarn=E3018", "-Wno-W3001",         "-Wno-W3002", "--strict-ieee",
      "-Wno-error",
  };
  EXPECT_TRUE(res->warning_flags == expected_flags);
  EXPECT_TRUE(res->suppress_warnings.size() == 3u && res->suppress_warnings[0] == "width" &&
              res->suppress_warnings[1] == "W3001" && res->suppress_warnings[2] == "W3002");

  // Unrecognized dash options emit kCliUsage warnings and do not enter warning_flags.
  {
    const std::vector<std::string_view> unknown_args = {
        "-unknown-bind-option",
        "--unknown-bind-option",
        "top.sv",
    };
    const auto unknown = sv::query::ParseFilelistArgs(unknown_args, opts);
    EXPECT_TRUE(unknown.has_value());
    if (unknown.has_value()) {
      EXPECT_TRUE(unknown->diagnostics.size() == 2u);
      EXPECT_TRUE(unknown->warning_flags.empty());
    }
  }

  // Empty-target flags emit CLI warnings instead of leaking into warning_flags; -Werror=all /
  // -Wno-error=all keep warnings_as_errors in sync.
  {
    const std::vector<std::string_view> edge_args = {
        "-Wno-", "-Werror=", "-Wno-error=", "-Wwarn=", "-Werror=all", "top.sv",
    };
    const auto edge = sv::query::ParseFilelistArgs(edge_args, opts);
    EXPECT_TRUE(edge.has_value());
    if (edge.has_value()) {
      EXPECT_TRUE(edge->diagnostics.size() == 4u);
      EXPECT_TRUE(edge->warnings_as_errors);
      EXPECT_TRUE(edge->warning_flags.size() == 1u && edge->warning_flags[0] == "-Werror=all");
    }

    const std::vector<std::string_view> off_args = {"-Werror=all", "-Wno-error=all", "top.sv"};
    const auto off = sv::query::ParseFilelistArgs(off_args, opts);
    EXPECT_TRUE(off.has_value() && !off->warnings_as_errors && off->diagnostics.empty());
  }
}

}  // namespace

int main() {
  TestRevisionBumpAndNoOpStability();
  TestDurabilityHighVsLowO1CacheHit();
  TestEarlyCutoffAndChangedAtBackdating();
  TestPendingWriteCooperativeCancellation();
  TestEpochArenaReclamationAcross200Edits();
  TestTypeMismatchSafety();
  TestConcurrentReadersAndWriterStress();
  TestFilelistTokenizerQuotingAndPlusSplitting();
  TestFilelistEnvVarsDiamondDedupAndSymlinkCycle();
  TestFilelistStructuredFieldsAndOptionArities();
  TestFilelistSvLiteralsAndEmptyPlusSeparators();
  TestFilelistOrderedWarningFlagsAndWaivers();

  const int failures = g_failures.load(std::memory_order_relaxed);
  if (failures != 0) {
    std::fprintf(stderr, "sv_query_test: %d failure(s)\n", failures);
    return EXIT_FAILURE;
  }
  std::printf("sv_query_test: ALL PASSED\n");
  return EXIT_SUCCESS;
}
