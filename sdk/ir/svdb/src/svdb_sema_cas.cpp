/// @file
/// @brief NFS-Safe Disk-Backed Content-Addressed Semantic Partition Store
/// (`SemaPartitionCasStore`).

#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "sv/base/error.hpp"
#include "sv/base/hash.hpp"
#include "sv/db/sema_cas.hpp"
#include "sv/db/svdb.hpp"
#include "sv/sema/elab.hpp"
#include "sv/sema/sema_partition.hpp"
#include "svdb_internal.hpp"

namespace sv::db {

SemaPartitionCasStore::SemaPartitionCasStore(std::filesystem::path cas_root)
    : cas_root_(std::move(cas_root)) {}

std::filesystem::path SemaPartitionCasStore::EntryPath(const Digest256& key) const {
  const std::string hex = key.ToHex();
  return cas_root_ / "sema" / hex.substr(0u, 2u) / (hex + ".svdb");
}

bool SemaPartitionCasStore::Contains(const Digest256& key) const noexcept {
  std::error_code ec;
  return std::filesystem::is_regular_file(EntryPath(key), ec) && !ec;
}

std::optional<sema::PersistedSemaPartition> SemaPartitionCasStore::Load(
    const Digest256& partition_key) const {
  const std::filesystem::path path = EntryPath(partition_key);
  std::error_code ec;
  if (!std::filesystem::is_regular_file(path, ec) || ec) {
    return std::nullopt;
  }
  auto view_res = MappedSvdbView::Open(path);
  if (!view_res.has_value()) {
    return std::nullopt;
  }
  auto part_res = view_res->ReadSemaPartition();
  if (!part_res.has_value()) {
    return std::nullopt;
  }
  if (part_res->partition_key != partition_key) {
    return std::nullopt;
  }
  return std::move(*part_res);
}

Status SemaPartitionCasStore::Store(const Digest256& partition_key,
                                    const sema::PersistedSemaPartition& partition) {
  const std::filesystem::path dest_path = EntryPath(partition_key);
  const bool incoming_is_thin = (partition.flags & sema::kSemaPartitionFlagThinElab) != 0u;
  // Short-circuit when an existing entry is fully valid AND either already carries the exact
  // same `subtree_hash` + `flags` OR is a full-elab entry that must not be overwritten by a
  // `thin_elab` partition (corrupt entries or updated subtrees are atomically replaced below).
  if (Contains(partition_key)) {
    if (auto existing = Load(partition_key); existing.has_value()) {
      const bool existing_is_thin = (existing->flags & sema::kSemaPartitionFlagThinElab) != 0u;
      if (incoming_is_thin && !existing_is_thin) {
        return OkStatus();
      }
      if (existing->subtree_hash == partition.subtree_hash && existing->flags == partition.flags) {
        return OkStatus();
      }
    }
  }

  SV_ASSIGN_OR_RETURN(const std::vector<uint8_t> bytes,
                      SerializeSemaPartitionSvdb(partition, partition_key.Truncate128().lo));
  return detail::AtomicWriteFile(dest_path, bytes, /*treat_valid_race_as_hit=*/true);
}

Status SavePartitionedElabCache(const sema::PartitionedElabCache& cache,
                                const std::filesystem::path& cas_root) {
  SemaPartitionCasStore store(cas_root);
  for (const auto& [_, entry] : cache.Entries()) {
    if (entry.persisted == nullptr || entry.partition_key.IsZero() ||
        (entry.persisted->flags & sema::kSemaPartitionFlagThinElab) != 0u) {
      continue;
    }
    SV_RETURN_IF_ERROR(store.Store(entry.partition_key, *entry.persisted));
  }
  return OkStatus();
}

Result<size_t> LoadPartitionedElabCache(sema::PartitionedElabCache& cache,
                                        const std::filesystem::path& cas_root) {
  const std::filesystem::path sema_dir = cas_root / "sema";
  std::error_code ec;
  if (!std::filesystem::is_directory(sema_dir, ec) || ec) {
    return size_t{0u};
  }

  size_t loaded_count = 0u;
  for (const auto& dir_ent : std::filesystem::recursive_directory_iterator(
           sema_dir, std::filesystem::directory_options::skip_permission_denied, ec)) {
    if (ec) {
      ec.clear();
      continue;
    }
    if (!dir_ent.is_regular_file(ec) || ec) {
      ec.clear();
      continue;
    }
    if (dir_ent.path().extension() != ".svdb") {
      continue;
    }
    auto view_res = MappedSvdbView::Open(dir_ent.path());
    if (!view_res.has_value()) {
      continue;
    }
    auto part_res = view_res->ReadSemaPartition();
    if (!part_res.has_value()) {
      continue;
    }
    if (dir_ent.path().stem().string() != part_res->partition_key.ToHex()) {
      continue;
    }
    if (part_res->compiler_abi_tag != sema::kDefaultSemaPartitionAbiTag ||
        (part_res->flags & sema::kSemaPartitionFlagThinElab) != 0u) {
      continue;
    }
    auto mat_res = sema::MaterializePersistedSemaPartition(*part_res);
    if (!mat_res.has_value() || mat_res->bodies.empty()) {
      continue;
    }

    sema::CachedPartitionEntry entry;
    entry.full_path = part_res->full_path;
    entry.module_name = part_res->module_name;
    entry.library_name = part_res->library_name;
    entry.partition_fingerprint = part_res->subtree_hash.lo;
    entry.partition_key = part_res->partition_key;
    entry.own_body_hash = part_res->own_body_hash;
    entry.param_env_hash = part_res->param_env_hash;
    entry.dep_interface_hash = part_res->dep_interface_hash;
    entry.subtree_hash = part_res->subtree_hash;
    entry.used_hier_lookup = (part_res->flags & sema::kSemaPartitionFlagUsedHierLookup) != 0u;
    entry.has_defparams = (part_res->flags & sema::kSemaPartitionFlagHasDefparams) != 0u;
    entry.canonical_body = mat_res->bodies[0];
    if (mat_res->root_instance.has_value()) {
      entry.subtree =
          std::make_shared<const sema::ElaboratedInstance>(std::move(*mat_res->root_instance));
    }
    entry.persisted = std::make_shared<const sema::PersistedSemaPartition>(std::move(*part_res));
    cache.Store(std::move(entry));
    ++loaded_count;
  }

  return loaded_count;
}

}  // namespace sv::db
