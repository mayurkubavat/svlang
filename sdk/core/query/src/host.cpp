/// @file
/// @brief Salsa-style incremental `AnalysisHost` and `AnalysisSnapshot` memoization database.
///
/// Invariant: writer commits atomically bump revision, cancel active snapshots, and rotate
/// `EpochArena`.

#include "sv/query/host.hpp"

#include <array>
#include <atomic>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>

namespace sv::query {
namespace {

[[nodiscard]] constexpr size_t DurabilityIndex(Durability durability) noexcept {
  switch (durability) {
    case Durability::kLow:
      return 0u;
    case Durability::kMedium:
      return 1u;
    case Durability::kHigh:
      return 2u;
  }
  return 0u;
}

struct MemoKey {
  std::string query_kind;
  std::string key;
};

struct MemoKeyView {
  std::string_view query_kind;
  std::string_view key;
};

struct MemoKeyHash {
  using is_transparent = void;

  [[nodiscard]] size_t operator()(const MemoKey& k) const noexcept {
    return HashParts(k.query_kind, k.key);
  }

  [[nodiscard]] size_t operator()(const MemoKeyView& k) const noexcept {
    return HashParts(k.query_kind, k.key);
  }

 private:
  [[nodiscard]] static size_t HashParts(std::string_view kind, std::string_view key) noexcept {
    return static_cast<size_t>(HashCombine(Fnv1a64(kind), Fnv1a64(key)));
  }
};

struct MemoKeyEqual {
  using is_transparent = void;

  [[nodiscard]] bool operator()(const MemoKey& lhs, const MemoKey& rhs) const noexcept {
    return lhs.query_kind == rhs.query_kind && lhs.key == rhs.key;
  }

  [[nodiscard]] bool operator()(const MemoKey& lhs, const MemoKeyView& rhs) const noexcept {
    return lhs.query_kind == rhs.query_kind && lhs.key == rhs.key;
  }

  [[nodiscard]] bool operator()(const MemoKeyView& lhs, const MemoKey& rhs) const noexcept {
    return lhs.query_kind == rhs.query_kind && lhs.key == rhs.key;
  }
};

}  // namespace

namespace detail {

class QueryDatabase {
 public:
  void RecordQuery() noexcept { total_queries_.fetch_add(1u, std::memory_order_relaxed); }

  void RecordCancelled() noexcept { cancelled_queries_.fetch_add(1u, std::memory_order_relaxed); }

  void AdvanceRevision(Revision next_rev, Durability max_touched) {
    std::unique_lock lock(mu_);
    current_revision_ = next_rev;
    const size_t max_idx = DurabilityIndex(max_touched);
    for (size_t i = 0u; i <= max_idx; ++i) {
      durability_changed_at_[i] = next_rev;
    }
    revisions_committed_.fetch_add(1u, std::memory_order_relaxed);
  }

  [[nodiscard]] Revision DurabilityChangedAt(Durability durability) const {
    std::shared_lock lock(mu_);
    return durability_changed_at_[DurabilityIndex(durability)];
  }

  [[nodiscard]] QueryStats GetStats() const noexcept {
    return QueryStats{
        .total_queries = total_queries_.load(std::memory_order_relaxed),
        .cache_hits = cache_hits_.load(std::memory_order_relaxed),
        .early_cutoffs = early_cutoffs_.load(std::memory_order_relaxed),
        .recomputations = recomputations_.load(std::memory_order_relaxed),
        .cancelled_queries = cancelled_queries_.load(std::memory_order_relaxed),
        .revisions_committed = revisions_committed_.load(std::memory_order_relaxed),
    };
  }

  [[nodiscard]] size_t Size() const {
    std::shared_lock lock(mu_);
    return entries_.size();
  }

  void Clear() {
    std::unique_lock lock(mu_);
    entries_.clear();
  }

  [[nodiscard]] std::optional<Revision> LastChangedAt(std::string_view query_kind,
                                                      std::string_view key) const {
    std::shared_lock lock(mu_);
    const auto it = entries_.find(MemoKeyView{.query_kind = query_kind, .key = key});
    if (it == entries_.end()) {
      return std::nullopt;
    }
    return it->second.changed_at;
  }

  [[nodiscard]] LookupResult LookupOrValidate(std::string_view query_kind, std::string_view key,
                                              uint64_t type_id, Durability dep_durability,
                                              uint64_t input_hash, Revision snapshot_rev,
                                              const CancellationToken& cancel) {
    const size_t tier = DurabilityIndex(dep_durability);
    bool candidate_early_cutoff = false;

    {
      std::shared_lock lock(mu_);
      const auto it = entries_.find(MemoKeyView{.query_kind = query_kind, .key = key});
      if (it == entries_.end()) {
        return LookupResult{.status = LookupStatus::kMiss, .payload = {}};
      }
      const MemoEntry& entry = it->second;
      if (entry.type_id != type_id) {
        return LookupResult{.status = LookupStatus::kTypeMismatch, .payload = {}};
      }
      if (entry.verified_at >= durability_changed_at_[tier] && entry.input_hash == input_hash) {
        cache_hits_.fetch_add(1u, std::memory_order_relaxed);
        return LookupResult{.status = LookupStatus::kCacheHit, .payload = entry.payload};
      }
      if (entry.input_hash == input_hash) {
        candidate_early_cutoff = true;
      }
    }

    if (!candidate_early_cutoff) {
      return LookupResult{.status = LookupStatus::kMiss, .payload = {}};
    }

    std::unique_lock lock(mu_);
    if (cancel.IsCancelled() || snapshot_rev < current_revision_) {
      cancelled_queries_.fetch_add(1u, std::memory_order_relaxed);
      return LookupResult{.status = LookupStatus::kCancelled, .payload = {}};
    }

    const auto it = entries_.find(MemoKeyView{.query_kind = query_kind, .key = key});
    if (it == entries_.end()) {
      return LookupResult{.status = LookupStatus::kMiss, .payload = {}};
    }
    MemoEntry& entry = it->second;
    if (entry.type_id != type_id) {
      return LookupResult{.status = LookupStatus::kTypeMismatch, .payload = {}};
    }
    if (entry.input_hash != input_hash) {
      return LookupResult{.status = LookupStatus::kMiss, .payload = {}};
    }
    if (entry.verified_at >= durability_changed_at_[tier]) {
      cache_hits_.fetch_add(1u, std::memory_order_relaxed);
      return LookupResult{.status = LookupStatus::kCacheHit, .payload = entry.payload};
    }

    entry.verified_at = snapshot_rev;
    entry.min_durability = dep_durability;
    early_cutoffs_.fetch_add(1u, std::memory_order_relaxed);
    return LookupResult{.status = LookupStatus::kEarlyCutoff, .payload = entry.payload};
  }

  [[nodiscard]] CommitResult CommitComputed(std::string_view query_kind, std::string_view key,
                                            uint64_t type_id, Durability dep_durability,
                                            uint64_t input_hash, uint64_t semantic_hash,
                                            Revision snapshot_rev,
                                            std::shared_ptr<const void> payload,
                                            const CancellationToken& cancel) {
    std::unique_lock lock(mu_);
    if (cancel.IsCancelled() || snapshot_rev < current_revision_) {
      cancelled_queries_.fetch_add(1u, std::memory_order_relaxed);
      return CommitResult{
          .committed = false,
          .cancelled = true,
          .type_mismatch = false,
          .payload = {},
      };
    }

    const auto it = entries_.find(MemoKeyView{.query_kind = query_kind, .key = key});
    if (it != entries_.end()) {
      MemoEntry& existing = it->second;
      if (existing.type_id != type_id) {
        return CommitResult{
            .committed = false,
            .cancelled = false,
            .type_mismatch = true,
            .payload = {},
        };
      }
      if (existing.verified_at >= snapshot_rev && existing.input_hash == input_hash) {
        recomputations_.fetch_add(1u, std::memory_order_relaxed);
        return CommitResult{
            .committed = true,
            .cancelled = false,
            .type_mismatch = false,
            .payload = existing.payload,
        };
      }
      if (existing.semantic_hash == semantic_hash) {
        // Early cutoff: semantic output is identical, so backdate `changed_at`
        // to preserve downstream memoized entries.
        existing.payload = std::move(payload);
        existing.input_hash = input_hash;
        existing.min_durability = dep_durability;
        existing.verified_at = snapshot_rev;
        early_cutoffs_.fetch_add(1u, std::memory_order_relaxed);
        return CommitResult{
            .committed = true,
            .cancelled = false,
            .type_mismatch = false,
            .payload = existing.payload,
        };
      }

      existing.payload = std::move(payload);
      existing.semantic_hash = semantic_hash;
      existing.input_hash = input_hash;
      existing.min_durability = dep_durability;
      existing.verified_at = snapshot_rev;
      existing.changed_at = snapshot_rev;
      recomputations_.fetch_add(1u, std::memory_order_relaxed);
      return CommitResult{
          .committed = true,
          .cancelled = false,
          .type_mismatch = false,
          .payload = existing.payload,
      };
    }

    MemoEntry entry{
        .payload = std::move(payload),
        .type_id = type_id,
        .semantic_hash = semantic_hash,
        .input_hash = input_hash,
        .min_durability = dep_durability,
        .verified_at = snapshot_rev,
        .changed_at = snapshot_rev,
    };
    auto [inserted_it, _] = entries_.emplace(
        MemoKey{.query_kind = std::string(query_kind), .key = std::string(key)}, std::move(entry));
    recomputations_.fetch_add(1u, std::memory_order_relaxed);
    return CommitResult{
        .committed = true,
        .cancelled = false,
        .type_mismatch = false,
        .payload = inserted_it->second.payload,
    };
  }

 private:
  mutable std::shared_mutex mu_;
  Revision current_revision_ = 0;
  std::array<Revision, 3> durability_changed_at_ = {0u, 0u, 0u};
  std::unordered_map<MemoKey, MemoEntry, MemoKeyHash, MemoKeyEqual> entries_;

  std::atomic<uint64_t> total_queries_{0u};
  std::atomic<uint64_t> cache_hits_{0u};
  std::atomic<uint64_t> early_cutoffs_{0u};
  std::atomic<uint64_t> recomputations_{0u};
  std::atomic<uint64_t> cancelled_queries_{0u};
  std::atomic<uint64_t> revisions_committed_{0u};
};

}  // namespace detail

// =============================================================================
// AnalysisSnapshot
// =============================================================================

std::optional<Revision> AnalysisSnapshot::LastChangedAt(std::string_view query_kind,
                                                        std::string_view key) const {
  return db_->LastChangedAt(query_kind, key);
}

void AnalysisSnapshot::RecordQuery() const noexcept {
  db_->RecordQuery();
}

void AnalysisSnapshot::RecordCancelled() const noexcept {
  db_->RecordCancelled();
}

detail::LookupResult AnalysisSnapshot::LookupOrValidate(std::string_view query_kind,
                                                        std::string_view key, uint64_t type_id,
                                                        Durability dep_durability,
                                                        uint64_t input_hash) const {
  return db_->LookupOrValidate(query_kind, key, type_id, dep_durability, input_hash, revision_,
                               cancel_);
}

detail::CommitResult AnalysisSnapshot::CommitComputed(std::string_view query_kind,
                                                      std::string_view key, uint64_t type_id,
                                                      Durability dep_durability,
                                                      uint64_t input_hash, uint64_t semantic_hash,
                                                      std::shared_ptr<const void> payload) const {
  return db_->CommitComputed(query_kind, key, type_id, dep_durability, input_hash, semantic_hash,
                             revision_, std::move(payload), cancel_);
}

Error AnalysisSnapshot::MakeCancelledError(std::string_view query_kind) const {
  if (auto st = cancel_.Check(query_kind); !st.has_value()) {
    return std::move(st).error();
  }
  std::string msg = "operation cancelled";
  if (!query_kind.empty()) {
    msg.append(": ");
    msg.append(query_kind);
  }
  msg.append(" (superseded by newer workspace revision)");
  return Error::Make(ErrorCode::kCancelled, std::move(msg));
}

Error AnalysisSnapshot::MakeTypeMismatchError(std::string_view query_kind, std::string_view key) {
  std::string msg = "query memo type mismatch for '";
  msg.append(query_kind);
  msg.append("' key '");
  msg.append(key);
  msg.push_back('\'');
  return Error::Make(ErrorCode::kInternal, std::move(msg));
}

// =============================================================================
// AnalysisHost
// =============================================================================

AnalysisHost::AnalysisHost(size_t arena_chunk_bytes)
    : arena_chunk_bytes_(arena_chunk_bytes),
      current_vfs_(vfs_.Freeze(0u)),
      current_arena_(0u, arena_chunk_bytes),
      db_(std::make_shared<detail::QueryDatabase>()) {}

void AnalysisHost::CommitRevisionLocked(Revision next_rev, Durability max_touched,
                                        std::shared_ptr<const VfsSnapshot>& old_vfs,
                                        std::optional<EpochArena>& old_arena) {
  // Cancel superseded readers BEFORE advancing database watermarks so any
  // concurrent snapshot immediately observes `kPendingWrite`.
  cancel_source_.Cancel(CancelReason::kPendingWrite);
  db_->AdvanceRevision(next_rev, max_touched);

  old_vfs = std::move(current_vfs_);
  old_arena.emplace(std::move(current_arena_));

  current_vfs_ = vfs_.Freeze(next_rev);
  current_arena_ = EpochArena(next_rev, arena_chunk_bytes_);
  cancel_source_ = CancellationSource{};
  current_revision_.store(next_rev, std::memory_order_release);
}

Revision AnalysisHost::ApplyChange(std::span<const FileDelta> deltas) {
  if (deltas.empty()) {
    return CurrentRevision();
  }

  std::shared_ptr<const VfsSnapshot> old_vfs;
  std::optional<EpochArena> old_arena;
  Revision resulting_rev = 0;

  {
    std::unique_lock lock(host_mu_);
    const Revision cur = current_revision_.load(std::memory_order_relaxed);
    const Revision next_rev = cur + 1u;
    bool any_changed = false;
    Durability max_touched = Durability::kLow;

    auto record_touched = [&](Durability d) noexcept {
      if (!any_changed || DurabilityIndex(d) > DurabilityIndex(max_touched)) {
        max_touched = d;
      }
      any_changed = true;
    };

    for (const auto& delta : deltas) {
      const auto existing = vfs_.GetEntry(delta.path);
      if (delta.content.has_value()) {
        if (vfs_.SetFile(delta.path, *delta.content, delta.durability, next_rev)) {
          record_touched(delta.durability);
          if (existing.has_value()) {
            record_touched(existing->durability);
          }
        }
      } else {
        if (vfs_.RemoveFile(delta.path)) {
          if (existing.has_value()) {
            record_touched(existing->durability);
          } else {
            record_touched(delta.durability);
          }
        }
      }
    }

    if (!any_changed) {
      return cur;
    }

    CommitRevisionLocked(next_rev, max_touched, old_vfs, old_arena);
    resulting_rev = next_rev;
  }

  return resulting_rev;
}

std::optional<Revision> AnalysisHost::ApplyChangeIfRevision(Revision expected_revision,
                                                            std::span<const FileDelta> deltas) {
  std::shared_ptr<const VfsSnapshot> old_vfs;
  std::optional<EpochArena> old_arena;
  Revision resulting_rev = 0;

  {
    std::unique_lock lock(host_mu_);
    const Revision cur = current_revision_.load(std::memory_order_relaxed);
    if (cur != expected_revision) {
      return std::nullopt;
    }
    if (deltas.empty()) {
      return cur;
    }

    const Revision next_rev = cur + 1u;
    bool any_changed = false;
    Durability max_touched = Durability::kLow;

    auto record_touched = [&](Durability d) noexcept {
      if (!any_changed || DurabilityIndex(d) > DurabilityIndex(max_touched)) {
        max_touched = d;
      }
      any_changed = true;
    };

    for (const auto& delta : deltas) {
      const auto existing = vfs_.GetEntry(delta.path);
      if (delta.content.has_value()) {
        if (vfs_.SetFile(delta.path, *delta.content, delta.durability, next_rev)) {
          record_touched(delta.durability);
          if (existing.has_value()) {
            record_touched(existing->durability);
          }
        }
      } else {
        if (vfs_.RemoveFile(delta.path)) {
          if (existing.has_value()) {
            record_touched(existing->durability);
          } else {
            record_touched(delta.durability);
          }
        }
      }
    }

    if (!any_changed) {
      return cur;
    }

    CommitRevisionLocked(next_rev, max_touched, old_vfs, old_arena);
    resulting_rev = next_rev;
  }

  return resulting_rev;
}

Revision AnalysisHost::SetFile(std::string_view path, std::string content, Durability durability) {
  std::shared_ptr<const VfsSnapshot> old_vfs;
  std::optional<EpochArena> old_arena;
  Revision resulting_rev = 0;

  {
    std::unique_lock lock(host_mu_);
    const Revision cur = current_revision_.load(std::memory_order_relaxed);
    const Revision next_rev = cur + 1u;
    const auto existing = vfs_.GetEntry(path);
    if (!vfs_.SetFile(path, std::move(content), durability, next_rev)) {
      return cur;
    }

    Durability touched = durability;
    if (existing.has_value() && DurabilityIndex(existing->durability) > DurabilityIndex(touched)) {
      touched = existing->durability;
    }
    CommitRevisionLocked(next_rev, touched, old_vfs, old_arena);
    resulting_rev = next_rev;
  }

  return resulting_rev;
}

Revision AnalysisHost::RemoveFile(std::string_view path) {
  std::shared_ptr<const VfsSnapshot> old_vfs;
  std::optional<EpochArena> old_arena;
  Revision resulting_rev = 0;

  {
    std::unique_lock lock(host_mu_);
    const Revision cur = current_revision_.load(std::memory_order_relaxed);
    const Revision next_rev = cur + 1u;
    const auto existing = vfs_.GetEntry(path);
    if (!vfs_.RemoveFile(path)) {
      return cur;
    }

    const Durability touched = existing.has_value() ? existing->durability : Durability::kLow;
    CommitRevisionLocked(next_rev, touched, old_vfs, old_arena);
    resulting_rev = next_rev;
  }

  return resulting_rev;
}

AnalysisSnapshot AnalysisHost::Snapshot() const {
  std::shared_lock lock(host_mu_);
  return {current_revision_.load(std::memory_order_relaxed), current_vfs_, current_arena_,
          cancel_source_.Token(), db_};
}

Revision AnalysisHost::DurabilityChangedAt(Durability durability) const {
  return db_->DurabilityChangedAt(durability);
}

QueryStats AnalysisHost::Stats() const noexcept {
  return db_->GetStats();
}

size_t AnalysisHost::CacheSize() const {
  return db_->Size();
}

void AnalysisHost::ClearCache() {
  db_->Clear();
}

}  // namespace sv::query
