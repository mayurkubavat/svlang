/// @file
/// @brief Salsa-Style Incremental Query Host & Memoized Snapshots
///
///
/// `sv::query` provides a zero-dependency, `-fno-exceptions -fno-rtti`,
/// thread-safe incremental computation engine layered directly over `sv::base`:
///   1. `AnalysisHost` owns the mutable `VfsOverlay`, monotonic `Revision`,
///      durability watermarks (`kLow`, `kMedium`, `kHigh`), active `EpochArena`,
///      and cooperative `CancellationSource`.
///   2. `AnalysisSnapshot` is a cheaply copyable immutable view pinned to one
///      revision that evaluates memoized queries with O(1) durability validation,
///      input-hash early cutoff, and `changed_at` backdating when semantic hashes
///      remain unchanged across edits.
///   3. Committing a real change cancels in-flight readers with
///      `CancelReason::kPendingWrite` and rotates the `EpochArena` so memory from
///      superseded revisions reclaims as soon as readers release old snapshots.

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include "sv/base/arena.hpp"
#include "sv/base/cancel.hpp"
#include "sv/base/epoch_arena.hpp"
#include "sv/base/error.hpp"
#include "sv/base/ids.hpp"
#include "sv/base/vfs.hpp"

namespace sv::query {

/// Cumulative telemetry counters for an `AnalysisHost` and its snapshots.
struct QueryStats {
  /// Total queries.
  uint64_t total_queries = 0;
  /// Cache hits.
  uint64_t cache_hits = 0;
  /// Early cutoffs.
  uint64_t early_cutoffs = 0;
  /// Recomputations.
  uint64_t recomputations = 0;
  /// Cancelled queries.
  uint64_t cancelled_queries = 0;
  /// Revisions committed.
  uint64_t revisions_committed = 0;
};

/// Single virtual file mutation applied atomically via `AnalysisHost::ApplyChange`.
struct FileDelta {
  /// File or hierarchical canonical path.
  std::string path;
  std::optional<std::string> content;  ///< `std::nullopt` removes the file.
  /// Durability.
  Durability durability = Durability::kLow;
};

/// Type-erased memoized query record stored in the shared query database.
struct MemoEntry {
  /// Payload.
  std::shared_ptr<const void> payload;
  /// Type id.
  uint64_t type_id = 0;
  /// Semantic hash.
  uint64_t semantic_hash = 0;
  /// Input hash.
  uint64_t input_hash = 0;
  /// Min durability.
  Durability min_durability = Durability::kLow;
  /// Verified at.
  Revision verified_at = 0;
  /// Changed at.
  Revision changed_at = 0;
};

/// Mixes `value` into a 64-bit FNV-1a-style seed for composing `input_hash` keys.
[[nodiscard]] constexpr uint64_t HashCombine(uint64_t seed, uint64_t value) noexcept {
  constexpr uint64_t kPrime = 1099511628211ULL;
  seed ^= value + 0x9e3779b97f4a7c15ULL + (seed << 6u) + (seed >> 2u);
  seed *= kPrime;
  return seed;
}

namespace detail {

template <typename T>
struct TypeTagAnchor {
  static inline const char kAnchor = 0;
};

/// Returns a deterministic, RTTI-free per-type identifier unique within the process.
template <typename T>
[[nodiscard]] uint64_t QueryTypeId() noexcept {
  using Bare = std::remove_cv_t<T>;
  return static_cast<uint64_t>(reinterpret_cast<std::uintptr_t>(&TypeTagAnchor<Bare>::kAnchor));
}

enum class LookupStatus : uint8_t {
  kMiss = 0,
  kCacheHit = 1,
  kEarlyCutoff = 2,
  kTypeMismatch = 3,
  kCancelled = 4,
};

struct LookupResult {
  LookupStatus status = LookupStatus::kMiss;
  std::shared_ptr<const void> payload;
};

struct CommitResult {
  bool committed = false;
  bool cancelled = false;
  bool type_mismatch = false;
  std::shared_ptr<const void> payload;
};

class QueryDatabase;

}  // namespace detail

class AnalysisHost;

/// Cheaply copyable immutable workspace view pinned to a single `Revision`.
class AnalysisSnapshot {
 public:
  /// Default constructor for `AnalysisSnapshot`.
  AnalysisSnapshot(const AnalysisSnapshot&) = default;
  /// Overloaded `=` operator.
  AnalysisSnapshot& operator=(const AnalysisSnapshot&) = default;
  /// Default constructor for `AnalysisSnapshot`.
  AnalysisSnapshot(AnalysisSnapshot&&) noexcept = default;
  /// Overloaded `=` operator.
  AnalysisSnapshot& operator=(AnalysisSnapshot&&) noexcept = default;
  ~AnalysisSnapshot() = default;

  /// Get revision.
  [[nodiscard]] Revision GetRevision() const noexcept { return revision_; }
  /// Vfs.
  [[nodiscard]] const VfsSnapshot& Vfs() const noexcept { return *vfs_; }
  /// Vfs ptr.
  [[nodiscard]] const std::shared_ptr<const VfsSnapshot>& VfsPtr() const noexcept { return vfs_; }
  /// Arena.
  [[nodiscard]] const EpochArena& Arena() const noexcept { return arena_; }
  /// Arena.
  [[nodiscard]] EpochArena& Arena() noexcept { return arena_; }
  /// Cancel token.
  [[nodiscard]] const CancellationToken& CancelToken() const noexcept { return cancel_; }

  /// Returns `OkStatus()` if active, or `ErrorCode::kCancelled` if superseded/cancelled.
  [[nodiscard]] Status CheckCancelled(std::string_view operation = {}) const {
    return cancel_.Check(operation);
  }

  /// Returns the last revision at which `(query_kind, key)` semantically changed,
  /// or `std::nullopt` if no memoized entry exists yet.
  [[nodiscard]] std::optional<Revision> LastChangedAt(std::string_view query_kind,
                                                      std::string_view key) const;

  /// Evaluates or retrieves a memoized query result with Salsa-style durability
  /// fast-paths, input-hash early cutoff, and `changed_at` backdating.
  template <typename T, typename ComputeFn, typename HashFn>
  [[nodiscard]] Result<std::shared_ptr<const T>> Memoize(std::string_view query_kind,
                                                         std::string_view key,
                                                         Durability dep_durability,
                                                         uint64_t input_hash, ComputeFn&& compute,
                                                         HashFn&& semantic_hash_fn) const {
    using ValueT = std::remove_cv_t<T>;
    RecordQuery();

    if (auto cancel_st = cancel_.Check(query_kind); !cancel_st.has_value()) {
      RecordCancelled();
      return std::unexpected(std::move(cancel_st).error());
    }

    const uint64_t type_id = detail::QueryTypeId<ValueT>();
    auto lookup = LookupOrValidate(query_kind, key, type_id, dep_durability, input_hash);
    switch (lookup.status) {
      case detail::LookupStatus::kCacheHit:
      case detail::LookupStatus::kEarlyCutoff:
        return std::static_pointer_cast<const T>(std::move(lookup.payload));
      case detail::LookupStatus::kTypeMismatch:
        return std::unexpected(MakeTypeMismatchError(query_kind, key));
      case detail::LookupStatus::kCancelled:
        return std::unexpected(MakeCancelledError(query_kind));
      case detail::LookupStatus::kMiss:
        break;
    }

    auto computed = std::forward<ComputeFn>(compute)(*this);
    if (!computed.has_value()) {
      if (computed.error().code == ErrorCode::kCancelled) {
        RecordCancelled();
      }
      return std::unexpected(std::move(computed).error());
    }

    if (auto cancel_st = cancel_.Check(query_kind); !cancel_st.has_value()) {
      RecordCancelled();
      return std::unexpected(std::move(cancel_st).error());
    }

    auto typed_payload = std::make_shared<const ValueT>(std::move(*computed));
    const auto semantic_hash =
        static_cast<uint64_t>(std::forward<HashFn>(semantic_hash_fn)(*typed_payload));

    auto commit =
        CommitComputed(query_kind, key, type_id, dep_durability, input_hash, semantic_hash,
                       std::static_pointer_cast<const void>(typed_payload));
    if (commit.cancelled) {
      return std::unexpected(MakeCancelledError(query_kind));
    }
    if (commit.type_mismatch) {
      return std::unexpected(MakeTypeMismatchError(query_kind, key));
    }
    return std::static_pointer_cast<const T>(std::move(commit.payload));
  }

 private:
  friend class AnalysisHost;

  AnalysisSnapshot(Revision revision, std::shared_ptr<const VfsSnapshot> vfs, EpochArena arena,
                   CancellationToken cancel, std::shared_ptr<detail::QueryDatabase> db) noexcept
      : revision_(revision),
        vfs_(std::move(vfs)),
        arena_(std::move(arena)),
        cancel_(std::move(cancel)),
        db_(std::move(db)) {}

  void RecordQuery() const noexcept;
  void RecordCancelled() const noexcept;
  [[nodiscard]] detail::LookupResult LookupOrValidate(std::string_view query_kind,
                                                      std::string_view key, uint64_t type_id,
                                                      Durability dep_durability,
                                                      uint64_t input_hash) const;
  [[nodiscard]] detail::CommitResult CommitComputed(std::string_view query_kind,
                                                    std::string_view key, uint64_t type_id,
                                                    Durability dep_durability, uint64_t input_hash,
                                                    uint64_t semantic_hash,
                                                    std::shared_ptr<const void> payload) const;
  [[nodiscard]] Error MakeCancelledError(std::string_view query_kind) const;
  [[nodiscard]] static Error MakeTypeMismatchError(std::string_view query_kind,
                                                   std::string_view key);

  Revision revision_ = 0;
  std::shared_ptr<const VfsSnapshot> vfs_;
  EpochArena arena_;
  CancellationToken cancel_;
  std::shared_ptr<detail::QueryDatabase> db_;
};

/// Thread-safe incremental analysis host managing workspace edits, revisions,
/// durability watermarks, snapshot epochs, and cooperative reader cancellation.
class AnalysisHost {
 public:
  /// Constructs a `AnalysisHost` instance.
  explicit AnalysisHost(size_t arena_chunk_bytes = Arena::kDefaultChunkBytes);
  ~AnalysisHost() = default;

  AnalysisHost(const AnalysisHost&) = delete;
  AnalysisHost& operator=(const AnalysisHost&) = delete;
  AnalysisHost(AnalysisHost&&) = delete;
  AnalysisHost& operator=(AnalysisHost&&) = delete;

  /// Applies a batch of file updates/removals atomically. Only bumps `Revision`,
  /// cancels active readers (`CancelReason::kPendingWrite`), updates durability
  /// watermarks, and rotates `EpochArena` if at least one file changed.
  Revision ApplyChange(std::span<const FileDelta> deltas);

  /// Atomically applies `deltas` only if `CurrentRevision() == expected_revision`.
  ///
  /// @param expected_revision Expected workspace revision captured when computing `deltas`.
  /// @param deltas Batch of file updates/removals to commit.
  /// @return Resulting `Revision` on success, or `std::nullopt` if another write intervened.
  [[nodiscard]] std::optional<Revision> ApplyChangeIfRevision(Revision expected_revision,
                                                              std::span<const FileDelta> deltas);

  /// Convenience single-file upsert; returns the resulting `Revision`.
  Revision SetFile(std::string_view path, std::string content,
                   Durability durability = Durability::kLow);

  /// Convenience single-file removal; returns the resulting `Revision`.
  Revision RemoveFile(std::string_view path);

  /// Captures an immutable snapshot pinned to the current revision.
  [[nodiscard]] AnalysisSnapshot Snapshot() const;

  /// Returns the current workspace revision (`0` before any committed change).
  [[nodiscard]] Revision CurrentRevision() const noexcept {
    return current_revision_.load(std::memory_order_acquire);
  }

  /// Returns the last revision at which any file at or above `durability` changed.
  [[nodiscard]] Revision DurabilityChangedAt(Durability durability) const;

  /// Returns cumulative query, cache, early-cutoff, cancellation, and revision stats.
  [[nodiscard]] QueryStats Stats() const noexcept;

  /// Returns the number of cached memo entries currently held by this host.
  [[nodiscard]] size_t CacheSize() const;

  /// Evicts all memoized entries without changing VFS files or bumping `Revision`.
  void ClearCache();

 private:
  void CommitRevisionLocked(Revision next_rev, Durability max_touched,
                            std::shared_ptr<const VfsSnapshot>& old_vfs,
                            std::optional<EpochArena>& old_arena);

  size_t arena_chunk_bytes_;
  mutable std::shared_mutex host_mu_;
  VfsOverlay vfs_;
  std::atomic<Revision> current_revision_{0u};
  std::shared_ptr<const VfsSnapshot> current_vfs_;
  EpochArena current_arena_;
  CancellationSource cancel_source_;
  std::shared_ptr<detail::QueryDatabase> db_;
};

}  // namespace sv::query
