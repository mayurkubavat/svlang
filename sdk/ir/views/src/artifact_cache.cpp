/// @file
/// @brief Content-addressed LRU artifact cache for derived view projections and query slices.
///
/// Invariant: bounded memory budget with deterministic eviction.

#include "sv/views/artifact_cache.hpp"

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>

namespace sv::views {

namespace {

constexpr uint64_t kFnvOffsetBasis = 14695981039346656037ULL;
constexpr uint64_t kFnvPrime = 1099511628211ULL;

void MixByte(uint64_t& h, uint8_t byte) noexcept {
  h ^= static_cast<uint64_t>(byte);
  h *= kFnvPrime;
}

void MixU64Le(uint64_t& h, uint64_t v) noexcept {
  for (size_t i = 0; i < 8u; ++i) {
    MixByte(h, static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu));
  }
}

}  // namespace

uint64_t ArtifactKey::ComputeDigest() const noexcept {
  uint64_t h = kFnvOffsetBasis;
  MixU64Le(h, source_tree_hash);
  MixU64Le(h, dep_files_hash);
  MixU64Le(h, static_cast<uint64_t>(tool_id.size()));
  for (const char ch : tool_id) {
    MixByte(h, static_cast<uint8_t>(static_cast<unsigned char>(ch)));
  }
  MixU64Le(h, options_hash);
  return h;
}

ArtifactCache::ArtifactCache(size_t max_bytes) : max_bytes_(max_bytes) {}

bool ArtifactCache::Put(const ArtifactKey& key, std::vector<uint8_t> payload) {
  std::scoped_lock lock(mu_);

  const auto existing = index_.find(key);
  if (payload.size() > max_bytes_) {
    if (existing != index_.end()) {
      bytes_stored_ -= existing->second->payload.size();
      lru_.erase(existing->second);
      index_.erase(existing);
    }
    return false;
  }

  if (existing != index_.end()) {
    bytes_stored_ -= existing->second->payload.size();
    existing->second->payload = std::move(payload);
    bytes_stored_ += existing->second->payload.size();
    lru_.splice(lru_.begin(), lru_, existing->second);
    while (bytes_stored_ > max_bytes_ && lru_.size() > 1u) {
      const Entry& victim = lru_.back();
      bytes_stored_ -= victim.payload.size();
      index_.erase(victim.key);
      lru_.pop_back();
      ++evictions_;
    }
    return true;
  }

  while (!lru_.empty() && bytes_stored_ > (max_bytes_ - payload.size())) {
    const Entry& victim = lru_.back();
    bytes_stored_ -= victim.payload.size();
    index_.erase(victim.key);
    lru_.pop_back();
    ++evictions_;
  }

  const size_t payload_size = payload.size();
  lru_.push_front(Entry{.key = key, .payload = std::move(payload)});
  index_.emplace(lru_.front().key, lru_.begin());
  bytes_stored_ += payload_size;
  return true;
}

std::optional<std::vector<uint8_t>> ArtifactCache::Get(const ArtifactKey& key) {
  std::scoped_lock lock(mu_);
  const auto it = index_.find(key);
  if (it == index_.end()) {
    ++misses_;
    return std::nullopt;
  }
  ++hits_;
  lru_.splice(lru_.begin(), lru_, it->second);
  return it->second->payload;
}

bool ArtifactCache::Contains(const ArtifactKey& key) const {
  std::scoped_lock lock(mu_);
  return index_.contains(key);
}

void ArtifactCache::Clear() {
  std::scoped_lock lock(mu_);
  lru_.clear();
  index_.clear();
  bytes_stored_ = 0;
}

CacheStats ArtifactCache::Stats() const {
  std::scoped_lock lock(mu_);
  return CacheStats{
      .hits = hits_,
      .misses = misses_,
      .evictions = evictions_,
      .bytes_stored = bytes_stored_,
      .entry_count = lru_.size(),
  };
}

}  // namespace sv::views
