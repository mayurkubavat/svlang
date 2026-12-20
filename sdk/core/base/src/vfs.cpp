/// @file
/// @brief Immutable `VfsSnapshot` and copy-on-write `VfsOverlay` virtual filesystem.
///
/// Invariant: canonicalizes paths via `NormalizeVfsPath`; snapshots remain thread-safe after host
/// mutations.

#include "sv/base/vfs.hpp"

#include <algorithm>
#include <utility>

namespace sv {

uint64_t Fnv1a64(std::string_view bytes) noexcept {
  constexpr uint64_t kOffsetBasis = 14695981039346656037ULL;
  constexpr uint64_t kPrime = 1099511628211ULL;
  uint64_t h = kOffsetBasis;
  for (const char ch : bytes) {
    h ^= static_cast<uint64_t>(static_cast<unsigned char>(ch));
    h *= kPrime;
  }
  return h;
}

std::string NormalizeVfsPath(std::string_view raw_path) {
  std::string out;
  out.reserve(raw_path.size());
  for (const char ch : raw_path) {
    const char norm = (ch == '\\') ? '/' : ch;
    if (norm == '/' && !out.empty() && out.back() == '/') {
      continue;
    }
    out.push_back(norm);
  }
  while (out.size() >= 2 && out[0] == '.' && out[1] == '/') {
    out.erase(0, 2);
  }
  return out;
}

bool VfsSnapshot::Exists(std::string_view path) const {
  return files_.contains(NormalizeVfsPath(path));
}

std::optional<VfsFileEntry> VfsSnapshot::GetEntry(std::string_view path) const {
  const auto it = files_.find(NormalizeVfsPath(path));
  if (it == files_.end()) {
    return std::nullopt;
  }
  return it->second;
}

std::optional<std::string_view> VfsSnapshot::ReadFile(std::string_view path) const {
  const auto it = files_.find(NormalizeVfsPath(path));
  if (it == files_.end() || it->second.content == nullptr) {
    return std::nullopt;
  }
  return std::string_view(*it->second.content);
}

std::vector<std::string> VfsSnapshot::ListPaths() const {
  std::vector<std::string> paths;
  paths.reserve(files_.size());
  for (const auto& [path, _] : files_) {
    paths.push_back(path);
  }
  std::ranges::sort(paths);
  return paths;
}

uint64_t VfsSnapshot::TreeHash() const noexcept {
  auto paths = ListPaths();
  constexpr uint64_t kOffsetBasis = 14695981039346656037ULL;
  constexpr uint64_t kPrime = 1099511628211ULL;
  uint64_t h = kOffsetBasis;
  for (const auto& p : paths) {
    const auto& entry = files_.at(p);
    for (const char ch : p) {
      h ^= static_cast<uint64_t>(static_cast<unsigned char>(ch));
      h *= kPrime;
    }
    h ^= entry.content_hash;
    h *= kPrime;
    h ^= static_cast<uint64_t>(entry.durability);
    h *= kPrime;
  }
  return h;
}

bool VfsOverlay::SetFile(std::string_view path, std::string content, Durability durability,
                         Revision rev) {
  std::string norm = NormalizeVfsPath(path);
  const uint64_t hash = Fnv1a64(content);
  const auto it = files_.find(norm);
  if (it != files_.end() && it->second.content_hash == hash &&
      it->second.durability == durability && it->second.content != nullptr &&
      *it->second.content == content) {
    return false;
  }
  VfsFileEntry entry;
  entry.path = norm;
  entry.content = std::make_shared<const std::string>(std::move(content));
  entry.content_hash = hash;
  entry.durability = durability;
  entry.modified_at = rev;
  files_.insert_or_assign(std::move(norm), std::move(entry));
  return true;
}

bool VfsOverlay::RemoveFile(std::string_view path) {
  return files_.erase(NormalizeVfsPath(path)) > 0u;
}

bool VfsOverlay::Exists(std::string_view path) const {
  return files_.contains(NormalizeVfsPath(path));
}

std::optional<VfsFileEntry> VfsOverlay::GetEntry(std::string_view path) const {
  const auto it = files_.find(NormalizeVfsPath(path));
  if (it == files_.end()) {
    return std::nullopt;
  }
  return it->second;
}

std::shared_ptr<const VfsSnapshot> VfsOverlay::Freeze(Revision revision) const {
  return std::make_shared<const VfsSnapshot>(revision, files_);
}

}  // namespace sv
