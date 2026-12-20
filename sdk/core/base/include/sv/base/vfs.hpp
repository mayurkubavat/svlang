/// @file
/// @brief Pure In-Memory Virtual Filesystem Snapshots & Durability
///
///
/// Core compiler & query layers (`sv_query`, `sv_syntax`, `sv_sema`, `sv_spine`)
/// perform zero direct filesystem I/O. An outer host (`AnalysisHost`) ingests
/// source text and virtual buffers into a `VfsOverlay` tagged with Salsa-style
/// `Durability` tiers and hands immutable `VfsSnapshot`s to concurrent readers.

#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "sv/base/ids.hpp"

namespace sv {

/// Salsa-style input durability tier for O(1) validation of stable dependencies.
enum class Durability : uint8_t {
  kLow = 0,     ///< Actively edited RTL, UPF, SystemC, or testbench sources.
  kMedium = 1,  ///< Shared project packages, interfaces, and local headers.
  kHigh = 2,    ///< Standard libraries (UVM), vendor IP, and Liberty/cell models.
};

/// Deterministic 64-bit FNV-1a content digest for early-cutoff & cache keying.
[[nodiscard]] uint64_t Fnv1a64(std::string_view bytes) noexcept;

/// Normalizes a virtual path to forward-slash canonical form without leading `./`.
[[nodiscard]] std::string NormalizeVfsPath(std::string_view raw_path);

/// Immutable metadata and content record for one virtual file.
struct VfsFileEntry {
  /// File or hierarchical canonical path.
  std::string path;
  /// Content.
  std::shared_ptr<const std::string> content;
  /// Content hash.
  uint64_t content_hash = 0;
  /// Durability.
  Durability durability = Durability::kLow;
  /// Modified at.
  Revision modified_at = 0;
};

/// Immutable, thread-safe snapshot of all files in a workspace revision.
class VfsSnapshot {
 public:
  VfsSnapshot() = default;
  /// Constructs a `VfsSnapshot` instance.
  VfsSnapshot(Revision revision, std::unordered_map<std::string, VfsFileEntry> files)
      : revision_(revision), files_(std::move(files)) {}

  /// Get revision.
  [[nodiscard]] Revision GetRevision() const noexcept { return revision_; }
  /// File count.
  [[nodiscard]] size_t FileCount() const noexcept { return files_.size(); }
  /// Returns `true` when empty.
  [[nodiscard]] bool Empty() const noexcept { return files_.empty(); }

  /// Exists.
  [[nodiscard]] bool Exists(std::string_view path) const;
  /// Get entry.
  [[nodiscard]] std::optional<VfsFileEntry> GetEntry(std::string_view path) const;
  /// Read file.
  [[nodiscard]] std::optional<std::string_view> ReadFile(std::string_view path) const;

  /// Returns all stored virtual file paths in deterministic lexicographical order.
  [[nodiscard]] std::vector<std::string> ListPaths() const;

  /// Deterministic hash across all stored file paths and content hashes.
  [[nodiscard]] uint64_t TreeHash() const noexcept;

 private:
  Revision revision_ = 0;
  std::unordered_map<std::string, VfsFileEntry> files_;
};

/// Mutable host-side virtual filesystem state producing immutable `VfsSnapshot`s.
class VfsOverlay {
 public:
  VfsOverlay() = default;

  /// Inserts or updates `path`. Returns true if content or durability actually changed.
  bool SetFile(std::string_view path, std::string content, Durability durability = Durability::kLow,
               Revision rev = 0);

  /// Removes `path`. Returns true if `path` existed.
  bool RemoveFile(std::string_view path);

  /// Removes all files.
  void Clear() noexcept { files_.clear(); }

  /// Exists.
  [[nodiscard]] bool Exists(std::string_view path) const;
  /// Get entry.
  [[nodiscard]] std::optional<VfsFileEntry> GetEntry(std::string_view path) const;
  /// File count.
  [[nodiscard]] size_t FileCount() const noexcept { return files_.size(); }

  /// Produces an immutable snapshot sharing file text buffers (`shared_ptr<const string>`).
  [[nodiscard]] std::shared_ptr<const VfsSnapshot> Freeze(Revision revision) const;

 private:
  std::unordered_map<std::string, VfsFileEntry> files_;
};

}  // namespace sv
