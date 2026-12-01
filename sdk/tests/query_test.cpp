#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "sv/base/cancel.hpp"
#include "sv/base/epoch_arena.hpp"
#include "sv/base/error.hpp"
#include "sv/base/vfs.hpp"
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

}  // namespace

int main() {
  TestRevisionBumpAndNoOpStability();
  TestDurabilityHighVsLowO1CacheHit();
  TestEarlyCutoffAndChangedAtBackdating();
  TestPendingWriteCooperativeCancellation();
  TestEpochArenaReclamationAcross200Edits();
  TestTypeMismatchSafety();
  TestConcurrentReadersAndWriterStress();

  const int failures = g_failures.load(std::memory_order_relaxed);
  if (failures != 0) {
    std::fprintf(stderr, "sv_query_test: %d failure(s)\n", failures);
    return EXIT_FAILURE;
  }
  std::printf("sv_query_test: ALL PASSED\n");
  return EXIT_SUCCESS;
}
