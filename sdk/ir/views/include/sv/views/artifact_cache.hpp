/// @file
/// @brief DICE-Style Content-Addressed Artifact Cache
///
///
/// Thread-safe in-memory content-addressed store (CAS) with strict byte-budget
/// LRU eviction for incremental analysis, elaboration, and view artifacts:
///
///   * `ArtifactKey`: deterministic 64-bit FNV-1a composite key over
///     `(source_tree_hash, dep_files_hash, tool_id, options_hash)`.
///   * `ArtifactCache`: `std::mutex`-protected LRU cache supporting `Put`, `Get`,
///     `Contains`, `Clear`, and `Stats` (`hits`, `misses`, `evictions`,
///     `bytes_stored`, `entry_count`).

#pragma once

#include <cstddef>
#include <cstdint>
#include <list>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace sv::views {

/// Composite content-addressed key identifying a cached build/analysis artifact.
struct ArtifactKey {
  /// Content-addressed hash of the input source tree.
  uint64_t source_tree_hash = 0;
  /// Dep files hash.
  uint64_t dep_files_hash = 0;
  /// Tool id.
  std::string tool_id;
  /// Options hash.
  uint64_t options_hash = 0;

  /// Computes a deterministic 64-bit FNV-1a digest over all key fields.
  [[nodiscard]] uint64_t ComputeDigest() const noexcept;

  /// Equality comparison operator.
  bool operator==(const ArtifactKey&) const noexcept = default;
};

/// Hash functor for `ArtifactKey` backed by `ArtifactKey::ComputeDigest()`.
struct ArtifactKeyHash {
  /// Overloaded `` operator.
  size_t operator()(const ArtifactKey& key) const noexcept {
    return static_cast<size_t>(key.ComputeDigest());
  }
};

/// Snapshot of cache hit/miss/eviction and byte-accounting metrics.
struct CacheStats {
  /// Hits.
  uint64_t hits = 0;
  /// Misses.
  uint64_t misses = 0;
  /// Evictions.
  uint64_t evictions = 0;
  /// Bytes stored.
  size_t bytes_stored = 0;
  /// Entry count.
  size_t entry_count = 0;
};

/// Thread-safe DICE-style in-memory CAS with strict `max_bytes` LRU eviction.
class ArtifactCache {
 public:
  /// Constructs a `ArtifactCache` instance.
  explicit ArtifactCache(size_t max_bytes = size_t{64u} * 1024u * 1024u);

  /// Inserts or replaces `payload` under `key`, evicting LRU entries as needed.
  /// Returns `false` if `payload.size() > max_bytes`.
  bool Put(const ArtifactKey& key, std::vector<uint8_t> payload);

  /// Looks up `key`, promoting it to MRU on hit and updating `hits`/`misses`.
  [[nodiscard]] std::optional<std::vector<uint8_t>> Get(const ArtifactKey& key);

  /// Returns `true` iff `key` is currently cached (does not alter stats or LRU order).
  [[nodiscard]] bool Contains(const ArtifactKey& key) const;

  /// Removes all cached entries and resets `bytes_stored` to zero.
  void Clear();

  /// Returns a consistent snapshot of cache counters and storage utilization.
  [[nodiscard]] CacheStats Stats() const;

  /// Returns the configured byte budget for this cache.
  [[nodiscard]] size_t MaxBytes() const noexcept { return max_bytes_; }

 private:
  struct Entry {
    ArtifactKey key;
    std::vector<uint8_t> payload;
  };

  size_t max_bytes_ = 0;
  mutable std::mutex mu_;
  std::list<Entry> lru_;
  std::unordered_map<ArtifactKey, std::list<Entry>::iterator, ArtifactKeyHash> index_;
  uint64_t hits_ = 0;
  uint64_t misses_ = 0;
  uint64_t evictions_ = 0;
  size_t bytes_stored_ = 0;
};

}  // namespace sv::views
