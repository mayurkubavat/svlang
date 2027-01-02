/// @file
/// @brief NFS-Safe Disk-Backed Content-Addressed Semantic Partition Store
/// (`SemaPartitionCasStore`).
///
/// Persists AST-pointer-free `sema::PersistedSemaPartition` snapshots as 16-byte aligned,
/// BLAKE3-checksummed `.svdb` v3 containers (`SectionKind::kSemaPartition = 11`) sharded at
/// `<cas_root>/sema/<2-hex>/<64-hex>.svdb`.
///
/// Implements `sema::ISemaPartitionStore` out-of-crate so `sv::sema` stays strictly acyclic
/// with respect to `sv::db`. Corrupt or truncated files gracefully degrade to `std::nullopt`
/// on `Load` and are healed atomically on `Store`.

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "sv/base/error.hpp"
#include "sv/base/hash.hpp"
#include "sv/sema/elab.hpp"
#include "sv/sema/sema_partition.hpp"

namespace sv::db {

/// Serializes `partition` into a 16-byte aligned, BLAKE3-checksummed `.svdb` v3 container
/// containing `kMetadata` and `kSemaPartition` sections.
[[nodiscard]] Result<std::vector<uint8_t>> SerializeSemaPartitionSvdb(
    const sema::PersistedSemaPartition& partition, uint64_t source_tree_hash = 0,
    std::string_view producer = "svlang-sdk 0.11.0");

/// Validates and deserializes a `.svdb` v3 container buffer into a `PersistedSemaPartition`.
[[nodiscard]] Result<sema::PersistedSemaPartition> DeserializeSemaPartitionSvdb(
    std::span<const uint8_t> bytes);

/// NFS-safe content-addressed disk store implementing `sema::ISemaPartitionStore`.
class SemaPartitionCasStore : public sema::ISemaPartitionStore {
 public:
  /// Constructs a semantic partition store rooted at `cas_root`.
  explicit SemaPartitionCasStore(std::filesystem::path cas_root);

  /// Returns the store root directory.
  [[nodiscard]] const std::filesystem::path& Root() const noexcept { return cas_root_; }

  /// Returns the canonical sharded path `<cas_root>/sema/<2-hex>/<64-hex>.svdb`.
  [[nodiscard]] std::filesystem::path EntryPath(const Digest256& key) const;

  /// Returns `true` when an entry file exists on disk for `key`.
  [[nodiscard]] bool Contains(const Digest256& key) const noexcept;

  /// Loads and verifies a persisted semantic partition for `partition_key`.
  /// Returns `std::nullopt` on cache miss or corrupt/truncated file.
  [[nodiscard]] std::optional<sema::PersistedSemaPartition> Load(
      const Digest256& partition_key) const override;

  /// Atomically publishes `partition` under `partition_key`, healing any corrupt existing file.
  [[nodiscard]] Status Store(const Digest256& partition_key,
                             const sema::PersistedSemaPartition& partition) override;

 private:
  std::filesystem::path cas_root_;
};

/// Saves all persisted entries currently cached in `cache` into a `SemaPartitionCasStore` rooted
/// at `cas_root`.
[[nodiscard]] Status SavePartitionedElabCache(const sema::PartitionedElabCache& cache,
                                              const std::filesystem::path& cas_root);

/// Loads all valid `.svdb` `kSemaPartition` entries under `<cas_root>/sema/` into `cache`
/// (with AST pointers initially null until rebound on lookup). Returns the number of loaded
/// entries.
[[nodiscard]] Result<size_t> LoadPartitionedElabCache(sema::PartitionedElabCache& cache,
                                                      const std::filesystem::path& cas_root);

}  // namespace sv::db
